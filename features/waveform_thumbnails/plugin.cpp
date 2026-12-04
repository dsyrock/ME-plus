#include <reaper_plugin.h>
#include "peak_reader_pool.hpp"
#include "fast_peaks.hpp"
#include "cpu_profile.hpp"
#include "wave_raster.hpp"
#include "dc_state.hpp"
#include "waveform_file.hpp"
#include "preview_seek.hpp"
#include "color_dialog.hpp"
#include "actions.hpp"
#include <commctrl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// PCM_source remains opaque: call only the SDK's C API (MinGW compatible).
namespace {
constexpr char section[] = "MediaWaveThumbnails";
constexpr wchar_t columnTitle[] = L"Waveform";
constexpr char version[] = "0.4.3";
constexpr int bins = 192;
constexpr size_t bitmapLimit = 512, bitmapBudget = 16 * 1024 * 1024;
constexpr UINT_PTR subclassId = 0x4D575431;
reaper_plugin_info_t host{};
HWND explorer{}, list{};
bool enabled = true, busy{}, rowsDirty = true;
bool pipelinePending=true,statusDirty=true;
uint64_t lastValidation{},lastDirectoryCheck{},lastLayoutCheck{};
uint64_t nextIdleCheck{};
int column = -1;
int waveWidth = 196, columnMenuDepth{};
int waveOrder = -1;
bool layoutPending{};
uint64_t layoutChangedAt{};
bool changingColumns{};
char columnCookie{};
uint64_t columnsReadyAfter{};
uint64_t waveRevision{}, bitmapTick{}, draws{}, builds{}, pathLookups{}, lastScan{}, lastStatus{};
uint64_t sourceOpens{}, peakReads{}, bitmapBuilds{}, bitmapHits{}, bitmapEvictions{};
uint64_t fastPeakHits{}, peakBuildStarts{}, peakBuildProbes{};
uint64_t peakCacheInvalidations{};
uint64_t directPeakReads{},directPeakBytes{},directFallbacks{},jobTicket{};
uint64_t pageChangedAt{},pageReadyMs{},pagePublications{};
int firstDrawReady=-1;
bool pageNativeRefreshDone=false,pageHadDataWork=false;
bool nativeItemDraw{};
LRESULT nativeItemFlags{};
mwt::CpuCost timerCost,paintCost,rasterCost,scanCost,statusCost;
uint64_t rowScans{},fileStats{},textQueries{},statusWrites{};
mwt::PeakReaderPool peakReaders;
mwt::FastSourceDecoder fastDecoder;
mwt::PreviewSeek previewSeek;
int seekRow=-1;
uint64_t dirtySince{}, restoreLatency{};
int observedTop = -1, observedCount = -1;
int visibleFirst=0,visibleEnd=0,observedPage=-1;
int windowFirst=0,windowEnd=0;
constexpr int prefetchRows=12;
constexpr int rowCacheMargin=512;
constexpr uint64_t scrollCooldownMs=250;
uint64_t scrollingUntil{};
bool postScrollScanPending=false;
uint64_t diskPeakHits=0;
bool visibleRow(int row){return row>=visibleFirst&&row<visibleEnd;}
bool isScrolling(uint64_t now){return now<scrollingUntil;}
std::string lastError;
std::wstring currentDirectory;
gaccel_register_t toggleAction{}, refreshAction{},colorAction{},resetColorAction{};
mwt::ColorSettings colors;
uint32_t defaultColor(int selected){if(!selected)return 0x37a698;auto c=GetSysColor(COLOR_HIGHLIGHTTEXT);return (GetRValue(c)<<16)|(GetGValue(c)<<8)|GetBValue(c);}

HWND (*OpenMediaExplorer)(const char*, bool);
PCM_source* (*CreateSource)(const char*, bool);
void (*DestroySource)(PCM_source*);
double (*SourceLength)(PCM_source*, bool*);
int (*SourceChannels)(PCM_source*);
int (*SourceSampleRate)(PCM_source*);
int (*BuildPeaks)(PCM_source*, int);
int (*GetPeaks)(PCM_source*, double, double, int, int, int, double*);
const char* (*GetExtState)(const char*, const char*);
void (*SetExtState)(const char*, const char*, const char*, bool);
int (*GetToggleState)(int, int);
bool (*IsMediaExtension)(const char*, bool);
void (*GetPeakFileNameEx)(const char*, char*, int, bool);
void (*ClearPeakCache)();

std::string utf8(const std::wstring& s) {
  if (s.empty()) return {};
  int n=WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),nullptr,0,nullptr,nullptr);
  std::string out(n,'\0');
  WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),out.data(),n,nullptr,nullptr);
  return out;
}
std::wstring wide(const char* text) {
  int length=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text,-1,nullptr,0);
  if(length<=0)return {};
  std::wstring result(length,L'\0');
  MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text,-1,result.data(),length);
  result.resize(length-1);return result;
}
std::wstring windowText(HWND w) {
  int n=GetWindowTextLengthW(w); std::wstring s(n+1,L'\0');
  s.resize(GetWindowTextW(w,s.data(),n+1)); return s;
}
std::string json(const std::string& s) {
  std::string out="\"";
  for (unsigned char c:s) {
    if (c=='"'||c=='\\') {out+='\\';out+=char(c);}
    else if(c=='\n')out+="\\n";
    else if(c>=32)out+=char(c);
  }
  return out+'"';
}
using Stamp=mwt::FileStamp;
bool stamp(const std::wstring& path,Stamp& out){++fileStats;return mwt::fileStamp(path,out);}
struct Wave {
  Stamp stamp;
  std::array<float,bins> high{},low{};
  int state{}; // 0 queued, 1 ready, -1 unsupported/error
  int attempts{};
  uint64_t retryAfter{};
  uint64_t revision{};
  float peak{};
  bool sourceChanged{};
  bool diskChecked{},directTried{},fastTried{},loading{},published{},stampVerified{true};
  uint64_t ticket{};
};
// Peak arrays live for the whole session. Only disposable render surfaces use
// LRU eviction; losing a surface must never cause another source/peak read.
std::map<std::wstring,Wave> cache;
size_t publishedCacheCount{};
std::map<int,std::wstring> rows;
std::set<std::wstring> skipDiskOnce;
std::map<int,Wave*> rowWaves;
void resetWave(Wave& wave,const Stamp& s,uint64_t rev) {
  if(wave.state==1&&wave.published&&publishedCacheCount>0)--publishedCacheCount;
  wave=Wave{};wave.stamp=s;wave.revision=rev;
}
void markWavePublished(Wave& wave) {
  if(wave.state==1&&!wave.published){wave.published=true;++publishedCacheCount;}
}
void pruneRowMaps(int first,int last) {
  if(rows.size()<=size_t(rowCacheMargin*3))return;
  const int keepFirst=std::max(0,first-rowCacheMargin);
  const int keepLast=last+rowCacheMargin;
  rows.erase(rows.begin(),rows.lower_bound(keepFirst));
  rows.erase(rows.lower_bound(keepLast),rows.end());
  rowWaves.erase(rowWaves.begin(),rowWaves.lower_bound(keepFirst));
  rowWaves.erase(rowWaves.lower_bound(keepLast),rowWaves.end());
}
using BitmapKey = std::tuple<uint64_t,int,int,COLORREF,COLORREF>;
struct Raster {
  HBITMAP handle{};
  size_t bytes{};
  uint64_t used{};
  Raster(HBITMAP h,size_t n,uint64_t tick):handle(h),bytes(n),used(tick){}
  Raster(const Raster&)=delete;
  Raster& operator=(const Raster&)=delete;
  Raster(Raster&& other) noexcept:handle(std::exchange(other.handle,nullptr)),bytes(other.bytes),used(other.used){}
  ~Raster(){if(handle)DeleteObject(handle);}
};
std::map<BitmapKey,Raster> bitmaps;
size_t bitmapBytes{};
HDC bitmapDC{};

void clearBitmaps(){bitmaps.clear();bitmapBytes=0;}
void discardBitmaps(const std::wstring& path) {
  auto wave=cache.find(path);if(wave==cache.end())return;
  for(auto it=bitmaps.begin();it!=bitmaps.end();) {
    if(std::get<0>(it->first)==wave->second.revision){bitmapBytes-=it->second.bytes;it=bitmaps.erase(it);}
    else ++it;
  }
}
void reserveBitmap(size_t bytes) {
  while(!bitmaps.empty()&&(bitmaps.size()>=bitmapLimit||bitmapBytes+bytes>bitmapBudget)) {
    auto victim=std::min_element(bitmaps.begin(),bitmaps.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});
    bitmapBytes-=victim->second.bytes;bitmaps.erase(victim);++bitmapEvictions;
  }
}
void dirtyRows() {
  windowFirst=0;windowEnd=0;postScrollScanPending=false;
  rowWaves.clear();rows.clear();rowsDirty=true;pipelinePending=true;statusDirty=true;
  pageChangedAt=GetTickCount64();firstDrawReady=-1;
  pageNativeRefreshDone=false;pageHadDataWork=false;
  if(!dirtySince)dirtySince=GetTickCount64();
}
PCM_source* activeSource{};
std::wstring activePath;
bool building{};
uint64_t buildStarted{};
bool currentPeakFile(const std::wstring& path,const Wave& wave,bool& stale,std::wstring& peakPath) {
  std::array<char,32768> name{};
  GetPeakFileNameEx(utf8(path).c_str(),name.data(),int(name.size()),false);
  peakPath=wide(name.data());
  Stamp peaks;
  bool exists=stamp(peakPath,peaks);
  stale=exists&&peaks.time<wave.stamp.time;
  return !wave.sourceChanged&&exists&&!stale;
}

// OWNERDATA list text belongs to REAPER. Ask its existing notification handler
// for each original cell instead of reading private row pointers.
std::wstring textAt(int row,int subitem) {
  ++textQueries;
  std::array<wchar_t,2048> buffer;
  buffer.front()=0;
  NMLVDISPINFOW n{};
  n.hdr={list,UINT_PTR(GetDlgCtrlID(list)),LVN_GETDISPINFOW};
  n.item.mask=LVIF_TEXT;n.item.iItem=row;n.item.iSubItem=subitem;
  n.item.pszText=buffer.data();n.item.cchTextMax=int(buffer.size());
  SendMessageW(explorer,WM_NOTIFY,n.hdr.idFrom,LPARAM(&n));
  buffer.back()=0;
  if(n.item.pszText && n.item.pszText!=LPSTR_TEXTCALLBACKW)return n.item.pszText;
  return {};
}
std::wstring resolveFile(int row,Stamp* found=nullptr) {
  std::wstring name=textAt(row,0),ext=textAt(row,3);
  if(name.empty()||name==L"..")return {};
  if(!ext.empty() && ext.front()==L'.')ext.erase(0,1);
  std::vector<std::wstring> names{name};
  if(!ext.empty()&&ext.find_first_of(L"\\/: *?<>|")==std::wstring::npos)names.push_back(name+L"."+ext);
  for(const auto& n:names) {
    auto suffix=std::filesystem::path(n).extension().wstring();
    if(suffix.empty()||!mwt::waveformExtension(utf8(suffix))||!IsMediaExtension(utf8(suffix.substr(1)).c_str(),false))continue;
    std::filesystem::path candidate(n);
    if(!candidate.is_absolute()) {
      std::filesystem::path directory(currentDirectory);
      if(!directory.is_absolute())continue;
      candidate=directory/candidate;
    }
    Stamp value;
    if(stamp(candidate.wstring(),value)){if(found)*found=value;return candidate.lexically_normal().wstring();}
  }
  return {};
}
void stopBuild() {
  if(activeSource) {
    if(building)BuildPeaks(activeSource,2);
    DestroySource(activeSource);
  }
  activeSource=nullptr;activePath.clear();building=false;
}
void invalidate(int row=-1) {
  statusDirty=true;
  if(!IsWindow(list)||column<0||ListView_GetItemCount(list)<=0)return;
  RECT cell{},client{};
  if(!ListView_GetSubItemRect(list,row>=0?row:std::max(0,ListView_GetTopIndex(list)),column,LVIR_BOUNDS,&cell)||!GetClientRect(list,&client))return;
  RECT rect{std::max(cell.left,client.left),std::max(cell.top,client.top),std::min(cell.right,client.right),row>=0?std::min(cell.bottom,client.bottom):client.bottom};
  if(rect.left<rect.right&&rect.top<rect.bottom)InvalidateRect(list,&rect,FALSE);
}
bool readWave(bool retryOnEmpty) {
  auto it=cache.find(activePath);
  if(it==cache.end()){stopBuild();return true;}
  auto& wave=it->second;
  bool qn=false;double length=SourceLength(activeSource,&qn);
  int channels=SourceChannels(activeSource);
  if(qn||!std::isfinite(length)||length<=0||channels<=0||channels>128) {wave.state=-1;stopBuild();return true;}
  std::vector<double> buffer(size_t(bins)*channels*2,0.0);
  ++peakReads;
  int result=GetPeaks(activeSource,bins/length,0,channels,bins,0,buffer.data());
  int count=result&0xfffff;
  if(count>0&&count<=bins) {
    for(int x=0;x<bins;++x) {
      int i=std::min(x,count-1);
      double hi=0,lo=0;
      for(int ch=0;ch<channels;++ch) {
        hi=std::max(hi,buffer[size_t(i)*channels+ch]);
        lo=std::min(lo,buffer[size_t(bins)*channels+size_t(i)*channels+ch]);
      }
      wave.high[x]=float(std::clamp(hi,-1.0,1.0));
      wave.low[x]=float(std::clamp(lo,-1.0,1.0));
      wave.peak=std::max({wave.peak,std::abs(wave.high[x]),std::abs(wave.low[x])});
    }
    wave.state=1;++builds;pageHadDataWork=true;
    peakReaders.saveThumbnail(activePath,wave.stamp,{wave.high,wave.low,wave.peak});
  }else {
    if(!retryOnEmpty)return false;
    // A simultaneous Media Explorer preview may still be publishing its peak
    // cache. Retry transient empty reads before treating the source as missing.
    wave.state=++wave.attempts>=5?-1:0;
    wave.retryAfter=GetTickCount64()+500;
  }
  stopBuild();return true;
}
bool processNext() {
  if(activeSource) {
    statusDirty=true;
    if(GetTickCount64()-buildStarted>30000) {
      cache[activePath].state=-1;lastError="Peak build exceeded 30 seconds";stopBuild();return true;
    }
    if(building && BuildPeaks(activeSource,1)!=0)return false;
    if(building){BuildPeaks(activeSource,2);building=false;}
    readWave(true);return true;
  }
  for(int foreground=1;foreground>=0;--foreground) {
    for(auto rowIt=rows.lower_bound(windowFirst);rowIt!=rows.end()&&rowIt->first<windowEnd;++rowIt) {
      int row=rowIt->first;
      const auto& path=rowIt->second;
      if(visibleRow(row)!=bool(foreground))continue;
      auto it=cache.find(path);
      if(it==cache.end()||it->second.state!=0||it->second.loading||!it->second.directTried||it->second.retryAfter>GetTickCount64())continue;
      if(SourceSampleRate&&fastDecoder.usable()&&!it->second.fastTried)continue;
      if(!mwt::waveformPath(utf8(path))){it->second.state=-1;continue;}
      statusDirty=true;
      bool stale=false;
      std::wstring peakPath;
      bool haveCurrentPeaks=currentPeakFile(path,it->second,stale,peakPath);
      // REAPER may retain a peak object even after its source file changed.
      // Drop those stale global references BEFORE creating the new source.
      if(it->second.sourceChanged||stale) {
        ClearPeakCache();++peakCacheInvalidations;
        // BuildPeaks(0) can accept a stale peak file. Remove only the derived
        // .reapeaks file reported by REAPER for this changed source.
        auto extension=std::filesystem::path(peakPath).extension().wstring();
        if(_wcsicmp(extension.c_str(),L".reapeaks")==0&&peakPath!=path&&!DeleteFileW(peakPath.c_str())) {
          DWORD error=GetLastError();
          if(error!=ERROR_FILE_NOT_FOUND&&error!=ERROR_PATH_NOT_FOUND) {
            it->second.state=-1;
            lastError="Unable to invalidate stale REAPER peak file (Windows error "+std::to_string(error)+")";
            return true;
          }
        }
      }
      activePath=path;++sourceOpens;activeSource=CreateSource(utf8(path).c_str(),true);
      if(!activeSource){it->second.state=-1;activePath.clear();return true;}
      bool qn=false;double length=SourceLength(activeSource,&qn);
      if(qn||length<=0||SourceChannels(activeSource)<=0){it->second.state=-1;stopBuild();return true;}
      // Existing .reapeaks (or already available source peaks) can be read
      // immediately. Do not send every visited source through the builder first.
      if(haveCurrentPeaks&&readWave(false)) {
        if(it->second.state==1)++fastPeakHits;
        return true;
      }
      ++peakBuildProbes;
      buildStarted=GetTickCount64();building=BuildPeaks(activeSource,0)!=0;
      if(building)++peakBuildStarts;
      else readWave(true);
      return !building;
    }
  }
  return false;
}
void processQueue() {
  // Cache hits are already restored as one row map by scanRows(). For misses,
  // batch inexpensive existing-peak reads, yielding after 8 ms or 64 steps.
  auto started=GetTickCount64();
  for(int n=0;n<4;++n) {
    if(!processNext()||GetTickCount64()-started>=8)break;
  }
}
void drawCellDirect(int row);
void releaseCanceledJobs(const std::vector<mwt::PeakJob>& jobs) {
  for(const auto& job:jobs) {
    if(job.source&&DestroySource)DestroySource(job.source);
    auto it=cache.find(job.path);
    if(it!=cache.end()&&it->second.ticket==job.ticket){
      it->second.loading=false;
      if(job.source)it->second.fastTried=false;
      else it->second.directTried=false;
      it->second.ticket=0;
    }
  }
}
void retainVisibleReads() {
  std::set<std::wstring> paths;
  for(auto it=rows.lower_bound(windowFirst);it!=rows.end()&&it->first<windowEnd;++it)paths.insert(it->second);
  releaseCanceledJobs(peakReaders.retain(paths));
}
void takeDirectResults() {
  for(auto& result:peakReaders.take()) {
    const bool fromFastSource=result.job.source!=nullptr;
    if(result.job.source&&DestroySource){DestroySource(result.job.source);result.job.source=nullptr;}
    auto it=cache.find(result.job.path);
    if(it==cache.end()||it->second.revision!=result.job.revision||it->second.ticket!=result.job.ticket)continue;
    auto& wave=it->second;wave.loading=false;
    pipelinePending=true;statusDirty=true;
    Stamp now;
    if(!stamp(result.job.path,now)||!(now==wave.stamp)) {
      discardBitmaps(result.job.path);
      resetWave(wave,now,++waveRevision);wave.sourceChanged=true;wave.directTried=true;
      rowsDirty=true;continue;
    }
    if(result.result==mwt::PeakResult::Ready) {
      wave.high=result.data.high;wave.low=result.data.low;wave.peak=result.data.peak;
      wave.state=1;wave.published=false;pageHadDataWork=true;++builds;
      if(result.diskHit)++diskPeakHits;
      else{
        ++directPeakReads;directPeakBytes+=result.data.bytesRead;
        peakReaders.saveThumbnail(result.job.path,wave.stamp,result.data);
      }
    }else if(result.job.thumbnailOnly){
      wave.diskChecked=true;
    }else if(fromFastSource){
      if(result.canceled){wave.fastTried=false;}
      else{wave.fastTried=true;wave.state=-1;++directFallbacks;}
    }else {
      if(result.result==mwt::PeakResult::Stale)wave.sourceChanged=true;
      ++directFallbacks;
    }
  }
}
void queueDirectReads(bool scrolling=false) {
  const auto started=GetTickCount64();
  const uint64_t budgetMs=scrolling?2:6;
  const unsigned maxInflight=std::max<unsigned>(2,peakReaders.workerCount()*2);
  for(auto it=rows.lower_bound(windowFirst);it!=rows.end()&&it->first<windowEnd;++it) {
    int row=it->first;
    if(scrolling&&!visibleRow(row))continue;
    const auto& path=it->second;
    auto& wave=cache.at(path);
    if(wave.state!=0||wave.loading)continue;
    if(peakReaders.diskEnabled()&&!wave.diskChecked){
      if(peakReaders.diskLoaded())wave.diskChecked=true;
      mwt::PeakData cachedData;
      if(peakReaders.lookupThumbnail(path,wave.stamp,cachedData)){
        wave.high=cachedData.high;wave.low=cachedData.low;wave.peak=cachedData.peak;
        wave.state=1;wave.published=false;wave.diskChecked=true;pageHadDataWork=true;++builds;++diskPeakHits;
        continue;
      }
    }
    if(!wave.directTried){
      if(GetTickCount64()-started>=budgetMs){pipelinePending=true;break;}
      wave.directTried=true;
      bool stale=false;std::wstring peakPath;
      if(currentPeakFile(path,wave,stale,peakPath)){
        wave.ticket=++jobTicket;
        wave.loading=peakReaders.submit({path,peakPath,wave.stamp,wave.revision,wave.ticket},visibleRow(row));
        continue;
      }
    }
    if(!scrolling&&!wave.fastTried&&SourceSampleRate&&fastDecoder.usable()){
      if(peakReaders.inflightSourceCount()>=maxInflight||GetTickCount64()-started>=budgetMs){pipelinePending=true;break;}
      wave.fastTried=true;
      std::string pathUtf8=utf8(path);
      if(!mwt::waveformPath(pathUtf8)){wave.state=-1;continue;}
      ++sourceOpens;
      PCM_source* src=CreateSource(pathUtf8.c_str(),true);
      if(!src){wave.state=-1;continue;}
      bool qn=false;double length=SourceLength(src,&qn);
      int channels=SourceChannels(src);
      double sr=double(SourceSampleRate(src));
      if(qn||!std::isfinite(length)||length<=0.0||channels<=0||channels>128||sr<1.0){
        DestroySource(src);wave.state=-1;continue;
      }
      if(!fastDecoder.verifyAbi(src,length,channels,sr)){
        DestroySource(src);continue;
      }
      wave.ticket=++jobTicket;
      mwt::PeakJob job;
      job.path=path;job.stamp=wave.stamp;job.revision=wave.revision;job.ticket=wave.ticket;
      job.source=src;job.length=length;job.sampleRate=sr;job.channels=channels;
      job.isPcm=mwt::FastSourceDecoder::isPcmExtension(pathUtf8);
      job.decodeFn=&mwt::FastSourceDecoder::compute;
      if(!peakReaders.submit(std::move(job),visibleRow(row))){DestroySource(src);wave.fastTried=false;}
      else wave.loading=true;
    }
  }
}
int publishedRows() {
  int ready=0;
  for(auto it=rowWaves.lower_bound(visibleFirst);it!=rowWaves.end()&&it->first<visibleEnd;++it)
    if(it->second->state==1&&it->second->published)++ready;
  return ready;
}
void publishPreparedPage() {
  std::vector<int> changedRows;
  for(auto it=rows.lower_bound(windowFirst);it!=rows.end()&&it->first<windowEnd;++it) {
    auto& wave=cache.at(it->second);
    if(wave.state==1&&!wave.published){
      markWavePublished(wave);
      if(visibleRow(it->first))changedRows.push_back(it->first);
    }
  }
  if(!changedRows.empty()) {
    ++pagePublications;pageReadyMs=GetTickCount64()-pageChangedAt;
    pageNativeRefreshDone=true;
    for(int r:changedRows)drawCellDirect(r);
  }
  pipelinePending=activeSource!=nullptr;
  if(!pipelinePending) {
    for(auto it=rowWaves.lower_bound(windowFirst);it!=rowWaves.end()&&it->first<windowEnd;++it){
      if(it->second->state==0){
        pipelinePending=true;break;
      }
    }
  }
}
void drawEnvelope(HDC dc,const RECT& r,const Wave& wave,COLORREF color) {
  HPEN pen=CreatePen(PS_SOLID,1,color);
  if(!pen)return;
  HGDIOBJ old=SelectObject(dc,pen);
  int mid=(r.top+r.bottom)/2;
  double scale=std::max<int>(1,(r.bottom-r.top)/2)/std::max(0.01f,wave.peak);
  for(int x=r.left;x<r.right;++x) {
    int bin=std::clamp<int>((x-r.left)*bins/std::max<int>(1,r.right-r.left),0,bins-1);
    int top=mid-int(std::round(wave.high[bin]*scale));
    int bottom=mid-int(std::round(wave.low[bin]*scale));
    MoveToEx(dc,x,std::clamp<int>(top,r.top,r.bottom-1),nullptr);
    LineTo(dc,x,std::clamp<int>(std::max(top+1,bottom),r.top+1,r.bottom));
  }
  SelectObject(dc,old);DeleteObject(pen);
}
bool blitWave(HDC target,const RECT& r,const Wave& wave,COLORREF fg,COLORREF bg) {
  int width=r.right-r.left,height=r.bottom-r.top;
  size_t bytes=size_t(width)*height*4;
  if(bytes>bitmapBudget)return false;
  if(!bitmapDC)bitmapDC=CreateCompatibleDC(target);
  if(!bitmapDC)return false;
  BitmapKey key{wave.revision,width,height,fg,bg};
  auto it=bitmaps.find(key);
  bool hit=it!=bitmaps.end();
  if(!hit) {
    mwt::CpuScope measure(rasterCost);
    Raster raster(mwt::rasterWave(target,width,height,wave.high,wave.low,wave.peak,fg,bg),bytes,++bitmapTick);
    if(!raster.handle)return false;
    reserveBitmap(bytes);
    it=bitmaps.try_emplace(std::move(key),std::move(raster)).first;
    bitmapBytes+=bytes;++bitmapBuilds;
  }
  it->second.used=++bitmapTick;
  HGDIOBJ old=SelectObject(bitmapDC,it->second.handle);
  bool copied=BitBlt(target,r.left,r.top,width,height,bitmapDC,0,0,SRCCOPY)!=FALSE;
  SelectObject(bitmapDC,old);
  if(copied&&hit)++bitmapHits;
  return copied;
}
Wave* hydrateWaveForPaint(int row,bool& isMediaAudio) {
  isMediaAudio=false;
  auto rowIt=rowWaves.find(row);
  if(rowIt!=rowWaves.end())return rowIt->second;
  if(row<0||!IsWindow(explorer))return nullptr;
  if(currentDirectory.empty())currentDirectory=windowText(GetDlgItem(explorer,1002));
  std::wstring name=textAt(row,0),ext=textAt(row,3);
  if(name.empty()||name==L"..")return nullptr;
  if(!ext.empty()&&ext.front()==L'.')ext.erase(0,1);
  std::vector<std::wstring> names{name};
  if(!ext.empty()&&ext.find_first_of(L"\\/: *?<>|")==std::wstring::npos)names.push_back(name+L"."+ext);
  std::vector<std::wstring> mediaNames;
  std::vector<std::wstring> fullCandidates;
  std::filesystem::path dirPath(currentDirectory);
  const bool hasAbsDir=dirPath.is_absolute();
  for(const auto& n:names) {
    auto suffix=std::filesystem::path(n).extension().wstring();
    if(suffix.empty()||!mwt::waveformExtension(utf8(suffix)))continue;
    isMediaAudio=true;
    mediaNames.push_back(n);
    std::filesystem::path candidate(n);
    if(candidate.is_absolute())fullCandidates.push_back(candidate.lexically_normal().wstring());
    else if(hasAbsDir)fullCandidates.push_back((dirPath/candidate).lexically_normal().wstring());
  }
  if(!isMediaAudio)return nullptr;
  auto attachFromCache=[&](const std::wstring& path)->Wave* {
    auto it=cache.find(path);
    if(it==cache.end())return nullptr;
    rows[row]=path;
    rowWaves[row]=&it->second;
    if(it->second.state==1)markWavePublished(it->second);
    return &it->second;
  };
  for(const auto& full:fullCandidates) {
    if(Wave* hit=attachFromCache(full))return hit;
  }
  if(peakReaders.diskEnabled()) {
    for(const auto& full:fullCandidates) {
      Stamp cachedStamp{};
      mwt::PeakData cachedData;
      if(peakReaders.lookupThumbnailByPath(full,cachedStamp,cachedData)) {
        auto [entry,inserted]=cache.try_emplace(full);
        auto& wave=entry->second;
        if(inserted||wave.state!=1) {
          wave.stamp=cachedStamp;wave.high=cachedData.high;wave.low=cachedData.low;wave.peak=cachedData.peak;
          wave.revision=++waveRevision;wave.state=1;wave.diskChecked=true;wave.stampVerified=false;
          ++builds;++diskPeakHits;
        }
        markWavePublished(wave);
        rows[row]=full;rowWaves[row]=&wave;
        postScrollScanPending=true;
        return &wave;
      }
    }
    if(fullCandidates.empty()) {
      for(const auto& n:mediaNames) {
        std::string matchedKeyUtf8;
        Stamp cachedStamp{};
        mwt::PeakData cachedData;
        if(peakReaders.lookupThumbnailByFilename(n,matchedKeyUtf8,cachedStamp,cachedData)) {
          std::wstring full=wide(matchedKeyUtf8.c_str());
          if(full.empty())continue;
          auto [entry,inserted]=cache.try_emplace(full);
          auto& wave=entry->second;
          if(inserted||wave.state!=1) {
            wave.stamp=cachedStamp;wave.high=cachedData.high;wave.low=cachedData.low;wave.peak=cachedData.peak;
            wave.revision=++waveRevision;wave.state=1;wave.diskChecked=true;wave.stampVerified=false;
            ++builds;++diskPeakHits;
          }
          markWavePublished(wave);
          rows[row]=full;rowWaves[row]=&wave;
          postScrollScanPending=true;
          return &wave;
        }
      }
    }
  }
  return nullptr;
}
void paintWaveCell(HDC dc,int row,const RECT& bounds) {
  mwt::CpuScope measure(paintCost);
  mwt::DcState state(dc);
  if(!state)return;
  RECT r=bounds;
  IntersectClipRect(dc,r.left,r.top,r.right,r.bottom);
  COLORREF bg=ListView_GetTextBkColor(list);
  if(bg==CLR_NONE)bg=ListView_GetBkColor(list);
  bool selected=ListView_GetItemState(list,row,LVIS_SELECTED)!=0;
  if(selected)bg=GetSysColor(COLOR_HIGHLIGHT);
  COLORREF oldBrush=SetDCBrushColor(dc,bg);
  FillRect(dc,&r,reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
  SetDCBrushColor(dc,oldBrush);
  bool isMediaAudio=false;
  Wave* wavePtr=hydrateWaveForPaint(row,isMediaAudio);
  r.left+=6;r.right-=6;r.top+=3;r.bottom-=3;
  if(r.right<=r.left||r.bottom<=r.top)return;
  COLORREF color=mwt::colorui::native(colors.resolve(selected?1:0,defaultColor(selected)));
  if(wavePtr&&wavePtr->state==1&&wavePtr->published) {
    if(firstDrawReady<0)firstDrawReady=publishedRows();
    if(!blitWave(dc,r,*wavePtr,color,bg))drawEnvelope(dc,r,*wavePtr,color);
    ++draws;
  }else if((wavePtr&&wavePtr->state==0)||(!wavePtr&&isMediaAudio)) {
    HGDIOBJ oldPen=SelectObject(dc,GetStockObject(DC_PEN));
    COLORREF oldPenColor=SetDCPenColor(dc,color);
    int mid=(r.top+r.bottom)/2;
    MoveToEx(dc,r.left,mid,nullptr);LineTo(dc,r.right,mid);
    SetDCPenColor(dc,oldPenColor);
    SelectObject(dc,oldPen);
  }
}
void paintWave(NMLVCUSTOMDRAW* n) {
  int row=int(n->nmcd.dwItemSpec);RECT r{};
  if(!ListView_GetSubItemRect(list,row,column,LVIR_BOUNDS,&r))return;
  paintWaveCell(n->nmcd.hdc,row,r);
}
void drawCellDirect(int row) {
  if(!IsWindow(list)||!IsWindowVisible(list)||column<0||row<0)return;
  RECT cell{},client{};
  if(!ListView_GetSubItemRect(list,row,column,LVIR_BOUNDS,&cell)||!GetClientRect(list,&client))return;
  HWND header=ListView_GetHeader(list);
  if(header&&IsWindowVisible(header)) {
    RECT hr{};
    if(GetWindowRect(header,&hr)) {
      MapWindowPoints(nullptr,list,reinterpret_cast<POINT*>(&hr),2);
      client.top=std::max(client.top,hr.bottom);
    }
  }
  RECT clip{};
  if(!IntersectRect(&clip,&cell,&client))return;
  int cw=cell.right-cell.left,ch=cell.bottom-cell.top;
  if(cw<=0||ch<=0)return;
  HDC dc=GetDC(list);
  if(!dc){invalidate(row);return;}
  HDC mem=CreateCompatibleDC(dc);
  HBITMAP bmp=mem?CreateCompatibleBitmap(dc,cw,ch):nullptr;
  if(!mem||!bmp) {
    if(bmp)DeleteObject(bmp);
    if(mem)DeleteDC(mem);
    ReleaseDC(list,dc);
    invalidate(row);
    return;
  }
  HGDIOBJ old=SelectObject(mem,bmp);
  paintWaveCell(mem,row,RECT{0,0,cw,ch});
  BitBlt(dc,clip.left,clip.top,clip.right-clip.left,clip.bottom-clip.top,
         mem,clip.left-cell.left,clip.top-cell.top,SRCCOPY);
  SelectObject(mem,old);
  DeleteObject(bmp);
  DeleteDC(mem);
  ReleaseDC(list,dc);
}
bool ownsColumn() {
  if(!IsWindow(list))return false;
  HWND header=ListView_GetHeader(list);
  auto isOurs=[&](int i) {
    HDITEMW item{};item.mask=HDI_LPARAM;
    return i>=0&&Header_GetItem(header,i,&item)&&item.lParam==reinterpret_cast<LPARAM>(&columnCookie);
  };
  if(isOurs(column))return true;
  for(int i=0,n=Header_GetItemCount(header);i<n;++i)if(isOurs(i)){column=i;return true;}
  column=-1;return false;
}
void saveWaveLayout(bool force=false) {
  if(!changingColumns&&ownsColumn()) {
    HDITEMW item{};item.mask=HDI_ORDER;
    if(Header_GetItem(ListView_GetHeader(list),column,&item)) {
      int width=ListView_GetColumnWidth(list,column);
      if(item.iOrder!=waveOrder||width!=waveWidth) {
        waveOrder=item.iOrder;waveWidth=width;
        layoutPending=true;layoutChangedAt=GetTickCount64();statusDirty=true;
      }
    }
  }
  if(layoutPending&&(force||GetTickCount64()-layoutChangedAt>=250)) {
    auto order=std::to_string(waveOrder),width=std::to_string(waveWidth);
    SetExtState(section,"wave_order",order.c_str(),true);
    SetExtState(section,"wave_width",width.c_str(),true);
    layoutPending=false;statusDirty=true;
  }
}
void removeWaveColumn() {
  previewSeek.cancel();
  if(!ownsColumn())return;
  saveWaveLayout(true);
  int own=column;column=-1;
  bool prior=std::exchange(changingColumns,true);
  ListView_DeleteColumn(list,own);
  changingColumns=prior;
}
bool addWaveColumn() {
  if(ownsColumn())return true;
  int count=Header_GetItemCount(ListView_GetHeader(list));
  if(count<=0)return false;
  // Capture the ORIGINAL order before extending the native schema. In
  // particular, Mark/Fav can precede File and must retain their positions.
  std::vector<int> order(count);
  if(!ListView_GetColumnOrderArray(list,count,order.data()))return false;
  auto file=std::find(order.begin(),order.end(),0);
  auto slot=waveOrder>=0?order.begin()+std::min(waveOrder,count):(file==order.end()?order.end():file+1);
  order.insert(slot,count);
  bool prior=std::exchange(changingColumns,true);
  column=count;
  LVCOLUMNW c{};c.mask=LVCF_TEXT|LVCF_WIDTH|LVCF_SUBITEM|LVCF_ORDER;
  c.pszText=const_cast<wchar_t*>(columnTitle);c.cx=waveWidth;c.iSubItem=column;c.iOrder=count;
  if(ListView_InsertColumn(list,column,&c)<0){column=-1;changingColumns=prior;return false;}
  HDITEMW tag{};tag.mask=HDI_LPARAM;tag.lParam=reinterpret_cast<LPARAM>(&columnCookie);
  Header_SetItem(ListView_GetHeader(list),column,&tag);
  ListView_SetColumnOrderArray(list,int(order.size()),order.data());
  changingColumns=prior;
  dirtyRows();return true;
}
void detach();
void scanRows(bool scrolling=false);
LRESULT CALLBACK parentProc(HWND w,UINT m,WPARAM wp,LPARAM lp,UINT_PTR,DWORD_PTR) {
  if(m==WM_CLOSE||m==WM_DESTROY) {
    // Native shutdown saves column preferences. It must see only native
    // columns, rather than our extra logical index/order positions.
    detach();return DefSubclassProc(w,m,wp,lp);
  }
  if(m==WM_COMMAND) {
    int cmd=LOWORD(wp);
    if(cmd==42172||(cmd>=42338&&cmd<=42347)||cmd==42359) {
      removeWaveColumn();++columnMenuDepth;
      LRESULT result=DefSubclassProc(w,m,wp,lp);
      --columnMenuDepth;columnsReadyAfter=GetTickCount64()+100;
      return result;
    }
  }
  if(m==WM_NOTIFY && lp && reinterpret_cast<NMHDR*>(lp)->hwndFrom==list) {
    auto hdr=reinterpret_cast<NMHDR*>(lp);
    if(hdr->code==LVN_BEGINDRAG)previewSeek.cancel();
    if(hdr->code==NM_CLICK||hdr->code==NM_DBLCLK){
      auto* click=reinterpret_cast<NMITEMACTIVATE*>(lp);
      if(click->iSubItem==column&&column>=0){
        if(!mwt::previewModifiers()&&ownsColumn()){
          scanRows(); // refresh hidden full paths in database/search results
          RECT cell{};auto it=rowWaves.find(click->iItem);
          if(it!=rowWaves.end()&&it->second->state==1&&it->second->published&&ListView_GetSubItemRect(list,click->iItem,column,LVIR_BOUNDS,&cell)){
            auto path=rows.count(click->iItem)?rows.at(click->iItem):std::wstring{};
            if(!path.empty()&&previewSeek.beginGesture(w,GetTickCount64())){
              double fraction=mwt::thumbnailRatio(click->ptAction.x,cell.left,cell.right);
              NMITEMACTIVATE native=*click;native.hdr.code=NM_CLICK;native.iSubItem=0;
              // Let REAPER commit its current preview selection using a valid
              // native column, without forwarding a double-click insertion.
              DefSubclassProc(w,m,wp,reinterpret_cast<LPARAM>(&native));
              SendMessage(w,WM_COMMAND,1009,0);
              seekRow=click->iItem;previewSeek.request(utf8(path),fraction,GetTickCount64());statusDirty=true;
              return 0;
            }
          }
        }
        previewSeek.cancel();
        return 0; // double-clicking a waveform must not insert into the project
      }
      previewSeek.cancel();
    }
    if(hdr->code==LVN_GETDISPINFOW) {
      auto n=reinterpret_cast<NMLVDISPINFOW*>(lp);
      if(n->item.iSubItem==column && column>=0) {
        if((n->item.mask&LVIF_TEXT)&&n->item.pszText&&n->item.cchTextMax>0)n->item.pszText[0]=0;
        return 0;
      }
    }
    if(hdr->code==LVN_GETDISPINFOA) {
      auto n=reinterpret_cast<NMLVDISPINFOA*>(lp);
      if(n->item.iSubItem==column && column>=0) {
        if((n->item.mask&LVIF_TEXT)&&n->item.pszText&&n->item.cchTextMax>0)n->item.pszText[0]=0;
        return 0;
      }
    }
    if(hdr->code==LVN_COLUMNCLICK) {
      if(reinterpret_cast<NMLISTVIEW*>(lp)->iSubItem==column)return 0;
      dirtyRows();
    }
    if(hdr->code==NM_CUSTOMDRAW && column>=0) {
      auto n=reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
      // Do not force subitem notifications or skip the native cell paint.
      // Native theme/font/color setup must run with its original draw stages.
      if((n->nmcd.dwDrawStage&CDDS_SUBITEM)&&n->iSubItem==column)return CDRF_DODEFAULT;
      LRESULT result=CDRF_DODEFAULT;
      if(n->nmcd.dwDrawStage==CDDS_PREPAINT) {
        result=DefSubclassProc(w,m,wp,lp);
        nativeItemDraw=(result&CDRF_NOTIFYITEMDRAW)!=0;
        return result|CDRF_NOTIFYITEMDRAW;
      }
      if(n->nmcd.dwDrawStage==CDDS_ITEMPREPAINT) {
        if(nativeItemDraw)result=DefSubclassProc(w,m,wp,lp);
        nativeItemFlags=result;
        return result|CDRF_NOTIFYPOSTPAINT;
      }
      if(n->nmcd.dwDrawStage==CDDS_ITEMPOSTPAINT) {
        if(nativeItemDraw&&(nativeItemFlags&CDRF_NOTIFYPOSTPAINT))result=DefSubclassProc(w,m,wp,lp);
        try {paintWave(n);}catch(const std::exception& e){lastError=e.what();statusDirty=true;}
        return result;
      }
      return DefSubclassProc(w,m,wp,lp);
    }
  }
  if(m==WM_NCDESTROY)RemoveWindowSubclass(w,parentProc,subclassId);
  return DefSubclassProc(w,m,wp,lp);
}
LRESULT CALLBACK listProc(HWND w,UINT m,WPARAM wp,LPARAM lp,UINT_PTR,DWORD_PTR) {
  if(!changingColumns) {
    bool order=m==LVM_SETCOLUMNORDERARRAY;
    bool structural=m==LVM_INSERTCOLUMNA||m==LVM_INSERTCOLUMNW||m==LVM_DELETECOLUMN;
    if(structural||(order&&int(wp)!=Header_GetItemCount(ListView_GetHeader(w)))) {
      bool deletingOurs=m==LVM_DELETECOLUMN&&ownsColumn()&&int(wp)==column;
      removeWaveColumn();columnsReadyAfter=GetTickCount64()+100;
      dirtyRows();
      if(deletingOurs)return TRUE;
      return DefSubclassProc(w,m,wp,lp);
    }
    if(m==WM_CONTEXTMENU&&reinterpret_cast<HWND>(wp)==ListView_GetHeader(w)) {
      removeWaveColumn();++columnMenuDepth;
      LRESULT result=DefSubclassProc(w,m,wp,lp);
      --columnMenuDepth;columnsReadyAfter=GetTickCount64()+100;
      return result;
    }
  }
  if(m==LVM_SETITEMCOUNT||m==LVM_DELETEALLITEMS||m==LVM_SORTITEMS||m==LVM_SORTITEMSEX) {
    dirtyRows();
  }
  if(m==WM_VSCROLL||m==WM_MOUSEWHEEL||m==LVM_ENSUREVISIBLE||m==WM_KEYDOWN) {
    auto now=GetTickCount64();
    nextIdleCheck=0;
    bool navKey=m==WM_KEYDOWN&&(wp==VK_UP||wp==VK_DOWN||wp==VK_PRIOR||wp==VK_NEXT||wp==VK_HOME||wp==VK_END);
    if(m!=WM_KEYDOWN||navKey){scrollingUntil=now+scrollCooldownMs;postScrollScanPending=true;}
    if(!dirtySince)dirtySince=now;
  }
  if(m==WM_NCDESTROY)RemoveWindowSubclass(w,listProc,subclassId);
  if(m==WM_PAINT&&!busy&&rowsDirty&&ownsColumn()){
    busy=true;
    try{scanRows();}
    catch(const std::exception& e){lastError=e.what();statusDirty=true;}
    busy=false;
  }
  const bool press=m==WM_LBUTTONDOWN||m==WM_LBUTTONUP||m==WM_LBUTTONDBLCLK;
  if(press &&
     !(wp&(MK_CONTROL|MK_SHIFT)) && !mwt::previewModifiers() && ownsColumn()) {
    LVHITTESTINFO hit{};
    hit.pt={short(LOWORD(lp)),short(HIWORD(lp))};
    int row=ListView_SubItemHitTest(w,&hit);
    RECT cell{};
    if(row>=0 && ListView_GetSubItemRect(w,row,column,LVIR_BOUNDS,&cell) && PtInRect(&cell,hit.pt)) {
      auto wave=rowWaves.find(row);
      if(wave!=rowWaves.end() && wave->second->state==1 && wave->second->published) {
        // Selection can start playback before NM_CLICK reaches the parent.
        const HWND owner=explorer;
        if(previewSeek.beginGesture(owner,GetTickCount64())){
          const LRESULT result=DefSubclassProc(w,m,wp,lp);
          if(IsWindow(owner)) SendMessage(owner,WM_COMMAND,1009,0);
          if(m==WM_LBUTTONUP&&!previewSeek.pending())previewSeek.cancel();
          return result;
        }
      }
    }
  }
  if(press||m==WM_CANCELMODE||m==WM_KEYDOWN)previewSeek.cancel();
  return DefSubclassProc(w,m,wp,lp);
}
void detach() {
  previewSeek.cancel();seekRow=-1;
  stopBuild();dirtyRows();
  removeWaveColumn();
  if(IsWindow(list))RemoveWindowSubclass(list,listProc,subclassId);
  if(IsWindow(explorer)) {
    RemoveWindowSubclass(explorer,parentProc,subclassId);
  }
  explorer=nullptr;list=nullptr;column=-1;currentDirectory.clear();
}
BOOL CALLBACK findExplorer(HWND w,LPARAM) {
  HWND child=GetDlgItem(w,1001);
  if(child&&GetDlgItem(w,1002)) {
    wchar_t name[64]{};GetClassNameW(child,name,64);
    if(std::wstring(name)==L"SysListView32") {explorer=w;list=child;return FALSE;}
  }
  return TRUE;
}
BOOL CALLBACK findRoot(HWND w,LPARAM) {
  findExplorer(w,0);
  if(!explorer)EnumChildWindows(w,findExplorer,0);
  return explorer?FALSE:TRUE;
}
bool attach() {
  EnumThreadWindows(GetCurrentThreadId(),findRoot,0);
  if(!list)return false;
  if(!SetWindowSubclass(explorer,parentProc,subclassId,0)){explorer=list=nullptr;return false;}
  if(!SetWindowSubclass(list,listProc,subclassId,0)){detach();return false;}
  // Let native startup finish applying saved widths and order first.
  columnsReadyAfter=GetTickCount64()+100;
  observedTop=observedCount=-1;rowsDirty=true;lastScan=0;return true;
}
void scanRows(bool scrolling) {
  mwt::CpuScope measure(scanCost);++rowScans;
  const bool dataChanged=rowsDirty;
  rowsDirty=false;
  auto directory=windowText(GetDlgItem(explorer,1002));
  const bool sameDirectory=directory==currentDirectory;
  const int total=ListView_GetItemCount(list),page=ListView_GetCountPerPage(list);
  const bool dataReset=!sameDirectory||dataChanged||observedCount!=total;
  if(dataReset){
    rowWaves.clear();rows.clear();
  }
  currentDirectory=std::move(directory);
  std::map<int,std::wstring> next;
  const int top=std::max(0,ListView_GetTopIndex(list));
  visibleFirst=top;visibleEnd=std::min(total,top+page+2);
  int first=scrolling?visibleFirst:std::max(0,top-prefetchRows);
  int last=scrolling?visibleEnd:std::min(total,visibleEnd+prefetchRows);
  windowFirst=first;windowEnd=last;
  std::map<int,Stamp> stamps;
  std::vector<int> scan;
  scan.reserve(size_t(std::max(0,last-first)));
  for(int row=first;row<last;++row)scan.push_back(row);
  postScrollScanPending=scrolling;
  std::vector<int> unresolved;
  for(int row:scan) {
    Stamp value;
    if(!dataReset){
      auto prior=rows.find(row);
      if(prior!=rows.end()){
        auto& priorWave=cache.at(prior->second);
        if(scrolling||priorWave.stampVerified){
          next.emplace(*prior);
          stamps[row]=priorWave.stamp;
          continue;
        }
      }
    }
    auto path=resolveFile(row,&value);
    if(path.empty()) {
      auto ext=textAt(row,3);
      if(mwt::waveformExtension(utf8(ext))&&IsMediaExtension(utf8(ext).c_str(),false)) {
        auto previous=rows.find(row);
        if(previous!=rows.end()) {
          auto name=textAt(row,0),base=std::filesystem::path(previous->second).filename().wstring();
          if((name==base||name+L"."+ext==base)&&stamp(previous->second,value))path=previous->second;
        }
        if(path.empty())unresolved.push_back(row);
      }
    }
    if(!path.empty()){next.emplace(row,path);stamps[row]=value;}
  }
  if(!unresolved.empty()) {
    if(scrolling) {
      postScrollScanPending=true;
    }else if(GetToggleState(32063,42026)==0) {
      // Query the native database/search rows synchronously, then restore both
      // display preferences before returning to the UI message loop.
      bool leading=GetToggleState(32063,42134)==1;
      SendMessageW(explorer,WM_COMMAND,42026,0);
      ++pathLookups;
      try {
        for(int row:unresolved) {
          Stamp value;auto path=resolveFile(row,&value);
          if(!path.empty()){next[row]=path;stamps[row]=value;}
        }
      }catch(...) {
        SendMessageW(explorer,WM_COMMAND,42026,0);
        if(leading&&GetToggleState(32063,42134)!=1)SendMessageW(explorer,WM_COMMAND,42134,0);
        throw;
      }
      SendMessageW(explorer,WM_COMMAND,42026,0);
      if(leading&&GetToggleState(32063,42134)!=1)SendMessageW(explorer,WM_COMMAND,42134,0);
    }
  }
  for(auto it=next.begin();it!=next.end();++it) {
    const auto& path=it->second;
    Stamp fileStamp=stamps.at(it->first);
    auto [entry,inserted]=cache.try_emplace(path);
    if(inserted||!(entry->second.stamp==fileStamp)) {
      if(path==activePath)stopBuild();
      discardBitmaps(path);
      resetWave(entry->second,fileStamp,++waveRevision);
      entry->second.sourceChanged=!inserted;
      entry->second.diskChecked=skipDiskOnce.erase(path)!=0;
      pipelinePending=true;statusDirty=true;
    }else if(!scrolling) {
      entry->second.stampVerified=true;
    }
  }
  bool changed=observedTop!=top||dataReset;
  std::vector<int> justRevealed;
  for(const auto& row:next){
    auto prior=rows.find(row.first);
    bool rowChanged=prior==rows.end()||prior->second!=row.second;
    if(rowChanged){
      if(visibleRow(row.first))changed=true;
      rows[row.first]=row.second;
    }
    Wave* wave=&cache.at(row.second);
    auto prevWave=rowWaves.find(row.first);
    bool newlyAttached=prevWave==rowWaves.end()||prevWave->second!=wave;
    rowWaves[row.first]=wave;
    if(newlyAttached&&visibleRow(row.first)&&wave->state==1) {
      markWavePublished(*wave);
      justRevealed.push_back(row.first);
    }
  }
  pruneRowMaps(first,last);
  if(changed){
    pageChangedAt=GetTickCount64();firstDrawReady=-1;pageNativeRefreshDone=false;pageHadDataWork=false;
    retainVisibleReads();
    pipelinePending=true;
    if(dataReset)invalidate();
    else for(int r:justRevealed)drawCellDirect(r);
  }
  if(activeSource && std::none_of(rows.lower_bound(windowFirst),rows.lower_bound(windowEnd),[](const auto& row){return row.second==activePath;}))stopBuild();
  observedTop=top;observedCount=total;observedPage=page;
  pipelinePending=true;statusDirty=true;
  if(dirtySince){restoreLatency=GetTickCount64()-dirtySince;dirtySince=0;}
}
void validateVisibleRows() {
  for(auto it=rows.lower_bound(visibleFirst);it!=rows.end()&&it->first<visibleEnd;++it) {
    Stamp now;
    if(!stamp(it->second,now)){rowsDirty=true;pipelinePending=true;return;}
    auto& wave=*rowWaves.at(it->first);
    if(!(wave.stamp==now)) {
      if(it->second==activePath)stopBuild();
      discardBitmaps(it->second);
      resetWave(wave,now,++waveRevision);wave.sourceChanged=true;
      pipelinePending=true;invalidate(it->first);
    }
  }
}
void publishStatus() {
  mwt::CpuScope measure(statusCost);++statusWrites;
  std::ostringstream s;
  int ready=0,visible=0;
  for(auto it=rowWaves.lower_bound(visibleFirst);it!=rowWaves.end()&&it->first<visibleEnd;++it){
    ++visible;
    if(it->second->state==1)++ready;
  }
  s<<"{\"version\":"<<json(version)<<",\"enabled\":"<<(enabled?"true":"false")
   <<",\"attached\":"<<(ownsColumn()?"true":"false")<<",\"column\":"<<column
   <<",\"visible_files\":"<<visible<<",\"ready\":"<<ready<<",\"cache\":"<<cache.size()
   <<",\"prefetch_files\":"<<(rows.size()>size_t(visible)?rows.size()-size_t(visible):0)<<",\"thumbnail_disk_hits\":"<<diskPeakHits
   <<",\"index_scanned\":"<<rows.size()<<",\"index_total\":"<<observedCount<<",\"index_complete\":true"
   <<",\"index_files\":"<<rows.size()<<",\"index_ready\":"<<publishedCacheCount
   <<",\"builds\":"<<builds<<",\"draws\":"<<draws<<",\"path_lookups\":"<<pathLookups
   <<",\"source_opens\":"<<sourceOpens<<",\"peak_reads\":"<<peakReads
   <<",\"fast_peak_hits\":"<<fastPeakHits<<",\"peak_build_probes\":"<<peakBuildProbes<<",\"peak_build_starts\":"<<peakBuildStarts
   <<",\"peak_cache_invalidations\":"<<peakCacheInvalidations
   <<",\"direct_peak_reads\":"<<directPeakReads<<",\"direct_peak_bytes\":"<<directPeakBytes<<",\"direct_fallbacks\":"<<directFallbacks
   <<",\"published_ready\":"<<publishedRows()<<",\"first_draw_ready\":"<<firstDrawReady<<",\"page_ready_ms\":"<<pageReadyMs
   <<",\"page_publications\":"<<pagePublications
   <<",\"row_scans\":"<<rowScans<<",\"file_stats\":"<<fileStats<<",\"text_queries\":"<<textQueries<<",\"status_writes\":"<<statusWrites
   <<",\"cpu_timer_ms\":"<<mwt::milliseconds(timerCost)<<",\"cpu_paint_ms\":"<<mwt::milliseconds(paintCost)
   <<",\"cpu_raster_ms\":"<<mwt::milliseconds(rasterCost)<<",\"cpu_scan_ms\":"<<mwt::milliseconds(scanCost)
   <<",\"cpu_status_ms\":"<<mwt::milliseconds(statusCost)
   <<",\"cpu_timer_cycles\":"<<timerCost.cycles<<",\"cpu_paint_cycles\":"<<paintCost.cycles
#ifdef MWT_PROFILE
   <<",\"profile_enabled\":true"
#endif
   <<",\"wave_order\":"<<waveOrder<<",\"wave_width\":"<<waveWidth<<",\"layout_pending\":"<<(layoutPending?"true":"false")
   <<",\"bitmap_builds\":"<<bitmapBuilds<<",\"bitmap_hits\":"<<bitmapHits
   <<",\"bitmap_cache\":"<<bitmaps.size()<<",\"bitmap_bytes\":"<<bitmapBytes<<",\"bitmap_evictions\":"<<bitmapEvictions
   <<",\"peak_array_bytes\":"<<cache.size()*bins*2*sizeof(float)<<",\"restore_latency_ms\":"<<restoreLatency
   <<",\"color_normal\":"<<json(colors.text(0))<<",\"color_selected\":"<<json(colors.text(1))<<",\"color_editing\":"<<(colors.editing?"true":"false")
   <<",\"seek_requests\":"<<previewSeek.requests<<",\"seek_completed\":"<<previewSeek.completed<<",\"seek_cancelled\":"<<previewSeek.cancelled
   <<",\"seek_pending\":"<<(previewSeek.pending()?"true":"false")<<",\"seek_ratio\":"<<previewSeek.lastRatio<<",\"seek_path\":"<<json(previewSeek.lastPath)<<",\"seek_error\":"<<json(previewSeek.error)
   <<",\"directory\":"<<json(utf8(currentDirectory))<<",\"error\":"<<json(lastError)<<",\"files\":[";
  bool first=true;
  for(auto it=rows.lower_bound(visibleFirst);it!=rows.end()&&it->first<visibleEnd;++it) {
    if(!first)s<<',';
    first=false;const auto& wave=cache.at(it->second);
    s<<"{\"row\":"<<it->first<<",\"path\":"<<json(utf8(it->second))<<",\"state\":"<<wave.state<<",\"peak\":"<<wave.peak<<'}';
  }
  s<<"]}";SetExtState(section,"status",s.str().c_str(),false);statusDirty=false;
}
void timer() {
  if(busy)return;
  mwt::CpuScope measure(timerCost);
  busy=true;
  try {
    auto now=GetTickCount64();
    previewSeek.expireGesture(now);
#ifdef MWT_PROFILE
    const char* command=GetExtState(section,"profile_command");
    if(command&&std::string(command)=="drop_bitmaps") {
      clearBitmaps();invalidate();SetExtState(section,"profile_command","",false);
    }
#endif
    bool scrolling=isScrolling(now);
    bool statusDue=statusDirty&&!scrolling&&now-lastStatus>=300;
    if(!postScrollScanPending&&!scrolling&&!previewSeek.pending()&&!rowsDirty&&!pipelinePending&&!layoutPending&&!statusDue&&now<nextIdleCheck){busy=false;return;}
    nextIdleCheck=now+100;
    takeDirectResults();
    if(enabled) {
      if(list&&!IsWindow(list))detach();
      if(!list && now-lastScan>=500){lastScan=now;attach();}
      if(list) {
        bool haveColumn=ownsColumn();
        if(!haveColumn&&!columnMenuDepth&&now>=columnsReadyAfter)haveColumn=addWaveColumn();
        if(haveColumn&&(layoutPending||now-lastLayoutCheck>=500)){lastLayoutCheck=now;saveWaveLayout();}
        if(haveColumn&&IsWindowVisible(list)) {
          const int curTop=ListView_GetTopIndex(list);
          const int curCount=ListView_GetItemCount(list);
          const int curPage=ListView_GetCountPerPage(list);
          if(observedTop>=0&&curTop!=observedTop) {
            scrollingUntil=now+scrollCooldownMs;
            scrolling=true;
            postScrollScanPending=true;
          }
          bool changed=rowsDirty||curTop!=observedTop||curCount!=observedCount||curPage!=observedPage;
          if(!changed&&!scrolling&&now-lastDirectoryCheck>=250) {
            lastDirectoryCheck=now;changed=windowText(GetDlgItem(explorer,1002))!=currentDirectory;
          }
          if(scrolling) {
            if(changed){lastScan=lastDirectoryCheck=now;scanRows(true);}
            if(pipelinePending){queueDirectReads(true);publishPreparedPage();}
          }else {
            if(changed||postScrollScanPending){lastScan=lastDirectoryCheck=now;scanRows(false);}
            else if(now-lastValidation>=1000){lastValidation=now;validateVisibleRows();}
            if(pipelinePending){queueDirectReads(false);processQueue();publishPreparedPage();}
          }
          if(previewSeek.pending()){
            auto row=rows.find(seekRow);
            auto path=(row!=rows.end()&&ListView_GetItemState(list,seekRow,LVIS_SELECTED))?utf8(row->second):std::string{};
            if(previewSeek.tick(explorer,path,now))statusDirty=true;
          }
        } else if(previewSeek.muting())previewSeek.cancel();
      }
    }
    bool update=statusDirty&&!scrolling;
#ifdef MWT_PROFILE
    update=true;
#endif
    if(update&&now-lastStatus>=300){lastStatus=now;publishStatus();}
  }catch(const std::exception& e){previewSeek.cancel();lastError=e.what();statusDirty=true;stopBuild();}
  busy=false;
}
bool hookCommand(int cmd,int) {
  if(cmd==colorAction.accel.cmd){mwt::colorui::show(host.hwnd_main,colors,defaultColor);return true;}
  if(cmd==resetColorAction.accel.cmd){mwt::colorui::close();colors.resetSaved();return true;}
  if(cmd==toggleAction.accel.cmd) {
    enabled=!enabled;if(!enabled)detach();
    SetExtState(section,"enabled",enabled?"1":"0",true);mwt::actions::refreshToggle();publishStatus();return true;
  }
  if(cmd==refreshAction.accel.cmd) {
    previewSeek.cancel();
    skipDiskOnce.clear();
    for(const auto& row:rows)skipDiskOnce.insert(row.second);
    stopBuild();releaseCanceledJobs(peakReaders.retain({}));clearBitmaps();dirtyRows();cache.clear();publishedCacheCount=0;lastScan=0;lastError.clear();invalidate();publishStatus();return true;
  }
  return false;
}
int toggleState(int cmd){return mwt::actions::isToggle(cmd)?int(enabled):-1;}
template<typename T> bool load(T& fn,const char* name){fn=reinterpret_cast<T>(host.GetFunc(name));return fn!=nullptr;}
int layoutSetting(const char* key,int fallback,int max) {
  const char* text=GetExtState(section,key);
  if(!text||!*text)return fallback;
  char* end=nullptr;long n=std::strtol(text,&end,10);
  return *end==0&&n>=0&&n<=max?int(n):fallback;
}
}
static int waveformEntry(HINSTANCE,reaper_plugin_info_t* rec) {
  if(!rec) {
    if(host.Register) {
      mwt::colorui::close();
      host.Register("-accelerator",&mwt::colorui::accelerator);
      host.Register("-timer",reinterpret_cast<void*>(timer));
      peakReaders.stop();detach();saveWaveLayout(true);clearBitmaps();
      if(bitmapDC){DeleteDC(bitmapDC);bitmapDC=nullptr;}
      host.Register("-hookcommand",reinterpret_cast<void*>(hookCommand));
      host.Register("-toggleaction",reinterpret_cast<void*>(toggleState));
      mwt::actions::unregisterActions(host);
    }
    return 0;
  }
  if(rec->caller_version!=REAPER_PLUGIN_VERSION)return 0;
  host=*rec;
  if(!load(OpenMediaExplorer,"OpenMediaExplorer")||!load(CreateSource,"PCM_Source_CreateFromFileEx")||
     !load(DestroySource,"PCM_Source_Destroy")||!load(SourceLength,"GetMediaSourceLength")||
     !load(SourceChannels,"GetMediaSourceNumChannels")||!load(BuildPeaks,"PCM_Source_BuildPeaks")||
     !load(GetPeaks,"PCM_Source_GetPeaks")||!load(GetExtState,"GetExtState")||
     !load(SetExtState,"SetExtState")||!load(GetToggleState,"GetToggleCommandStateEx")||
     !load(IsMediaExtension,"IsMediaExtension")||!load(GetPeakFileNameEx,"GetPeakFileNameEx")||
     !load(ClearPeakCache,"ClearPeakCache"))return 0;
  load(SourceSampleRate,"GetMediaSourceSampleRate");
  load(previewSeek.getPreviewInfo,"MediaExplorerGetLastPlayedFileInfo");
  peakReaders.setSourceDestroyer(DestroySource);
  enabled=std::string(GetExtState(section,"enabled"))!="0";
  colors.get=GetExtState;colors.set=SetExtState;colors.load();colors.changed=[] {clearBitmaps();invalidate();statusDirty=true;};
  waveOrder=layoutSetting("wave_order",-1,65535);
  waveWidth=layoutSetting("wave_width",196,65535);
  const char* (*getResourcePath)()=nullptr;
  if(load(getResourcePath,"GetResourcePath")){
    const char* resource=getResourcePath();
    if(resource&&*resource){
      auto cacheDir=std::filesystem::u8path(resource)/"UserPlugins"/"ME+"/"MediaWaveThumbnailsCache"/"v2";
      int (*recursiveCreateDirectory)(const char*,size_t)=nullptr;
      if(load(recursiveCreateDirectory,"RecursiveCreateDirectory")){
        recursiveCreateDirectory(cacheDir.u8string().c_str(),0);
      }else{
        std::error_code ec;
        std::filesystem::create_directories(cacheDir,ec);
      }
      peakReaders.setCacheDirectory(std::move(cacheDir));
    }
  }
  try {peakReaders.start();}catch(const std::exception& e){lastError=e.what();return 0;}
  mwt::actions::registerActions(host,hookCommand,toggleAction,refreshAction,colorAction,resetColorAction);
  host.Register("accelerator",&mwt::colorui::accelerator);
  host.Register("hookcommand",reinterpret_cast<void*>(hookCommand));
  host.Register("toggleaction",reinterpret_cast<void*>(toggleState));
  host.Register("timer",reinterpret_cast<void*>(timer));
  publishStatus();return 1;
}
namespace meplus::waveform_thumbnails {
bool load(REAPER_PLUGIN_HINSTANCE instance, reaper_plugin_info_t& info) {
    return waveformEntry(instance, &info) != 0;
}
void unload() {
    waveformEntry(nullptr, nullptr);
}
}