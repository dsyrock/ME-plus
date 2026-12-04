#import <Cocoa/Cocoa.h>
#include "reaper/reaper_plugin.h" // staged official SDK + pinned host-provided SWELL
#include "peak_reader_pool.hpp"
#include "fast_peaks.hpp"
#include "wave_geometry.hpp"
#include "waveform_file.hpp"
#include "preview_seek.hpp"
#include "color_dialog.hpp"
#include "actions.hpp"
#include <chrono>
#include <filesystem>
#include <map>
#include <sstream>
#include <tuple>
#include <cstdlib>

namespace mac {void draw(NSRect,NSTableView*,NSInteger);void layoutChanged();void scrollStarted();void scrollEnded();}
@interface MWTWaveCell : NSCell @end
@implementation MWTWaveCell
- (BOOL)isOpaque{return NO;}
- (void)drawWithFrame:(NSRect)frame inView:(NSView*)view {
  if([view isKindOfClass:[NSTableView class]])mac::draw(frame,(NSTableView*)view,[(NSTableView*)view rowAtPoint:NSMakePoint(NSMidX(frame),NSMidY(frame))]);
}
@end
@interface MWTLayoutObserver : NSObject
- (void)changed:(NSNotification*)note;
- (void)scrollStarted:(NSNotification*)note;
- (void)scrollEnded:(NSNotification*)note;
@end
@implementation MWTLayoutObserver
- (void)changed:(NSNotification*)note{(void)note;mac::layoutChanged();}
- (void)scrollStarted:(NSNotification*)note{(void)note;mac::scrollStarted();}
- (void)scrollEnded:(NSNotification*)note{(void)note;mac::scrollEnded();}
@end

namespace mac {
constexpr char section[]="MediaWaveThumbnails";
constexpr char version[]="0.4.3";
reaper_plugin_info_t host{};
NSHashTable *roots=nil,*tables=nil;
NSTableColumn* own=nil;
MWTLayoutObserver* observer=nil;
WNDPROC original=nullptr;
bool enabled=true,editing=false,busy=false;
int logical=-1;
double savedWidth=196;
int savedOrder=-1;
bool layoutPending=false;
uint64_t layoutAt=0;
uint64_t nextScan{},revision{},ticket{},draws{},directReads{},sourceOpens{},rasterTick{};
constexpr uint64_t scrollCooldownMs=250;
uint64_t scrollingUntil{};
bool liveScrolling=false,postScrollScanPending=false,rowsDirty=true;
NSRange observedRange=NSMakeRange(NSNotFound,0);
NSInteger observedRows=-1;
std::string currentDirectory,error;
gaccel_register_t toggle{},refresh{},colorAction{},resetColorAction{};
mwt::ColorSettings colors;
mwt::PeakReaderPool readers;
mwt::FastSourceDecoder fastDecoder;
mwt::PreviewSeek previewSeek;
int seekRow=-1;
struct Wave {mwt::FileStamp stamp;mwt::PeakData data;int state=0;bool loading=false,diskChecked=false,tried=false,fastTried=false,published=false,changed=false,stampVerified=true;uint64_t revision=0,ticket=0;};
std::map<std::string,Wave> cache;
std::map<NSInteger,std::string> rows;
std::map<NSInteger,std::string> rowPathCache;
using Key=std::tuple<uint64_t,int,int,uint32_t>;
struct Image {
  NSImage* image;size_t bytes;uint64_t used;
  Image(NSImage* p,size_t n):image(p),bytes(n),used(++rasterTick){}
  Image(const Image&)=delete;
  ~Image(){[image release];}
};
std::map<Key,Image> images;
size_t imageBytes=0;
const char* (*GetExtState)(const char*,const char*);
void (*SetExtState)(const char*,const char*,const char*,bool);
int (*GetToggleState)(int,int);
bool (*IsMediaExtension)(const char*,bool);
void (*PeakName)(const char*,char*,int,bool);
void (*ClearPeakCache)();
PCM_source* (*CreateSource)(const char*,bool);
void (*DestroySource)(PCM_source*);
double (*SourceLength)(PCM_source*,bool*);
int (*Channels)(PCM_source*);
int (*SampleRate)(PCM_source*);
int (*BuildPeaks)(PCM_source*,int);
int (*GetPeaks)(PCM_source*,double,double,int,int,int,double*);
PCM_source* source=nullptr;
std::string sourcePath;
bool building=false;
uint64_t buildStart=0;
uint64_t now(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
NSTableView* table(){return (NSTableView*)[tables anyObject];}
HWND root(){return (HWND)[roots anyObject];}
std::string text(HWND h){std::array<char,32768> b{};GetWindowText(h,b.data(),int(b.size()));return b.data();}
std::string item(int row,int sub){std::array<char,2048> b{};ListView_GetItemText((HWND)table(),row,sub,b.data(),int(b.size()));return b.data();}
std::string quote(const std::string& s){std::string out="\"";for(unsigned char c:s){if(c=='"'||c=='\\')out+='\\';if(c>=32)out+=char(c);}return out+'"';}
void status(){std::ostringstream s;int ready=0;for(const auto& r:rows)if(cache.at(r.second).state==1)++ready;
  s<<"{\"platform\":\"macos\",\"version\":"<<quote(version)<<",\"experimental\":false,\"enabled\":"<<(enabled?"true":"false")
   <<",\"attached\":"<<(own&&table()?"true":"false")<<",\"cache\":"<<cache.size()<<",\"visible_files\":"<<rows.size()
   <<",\"ready\":"<<ready<<",\"direct_peak_reads\":"<<directReads<<",\"source_opens\":"<<sourceOpens<<",\"draws\":"<<draws
   <<",\"color_normal\":"<<quote(colors.text(0))<<",\"color_selected\":"<<quote(colors.text(1))<<",\"color_editing\":"<<(colors.editing?"true":"false")
   <<",\"seek_requests\":"<<previewSeek.requests<<",\"seek_completed\":"<<previewSeek.completed<<",\"seek_cancelled\":"<<previewSeek.cancelled
   <<",\"seek_pending\":"<<(previewSeek.pending()?"true":"false")<<",\"seek_ratio\":"<<previewSeek.lastRatio<<",\"seek_path\":"<<quote(previewSeek.lastPath)<<",\"seek_error\":"<<quote(previewSeek.error)<<",\"error\":"<<quote(error)<<'}';
  SetExtState(section,"status",s.str().c_str(),false);
}
int ownIndex(){
  auto* t=table();if(!own||!t)return -1;
  NSInteger visual=[[t tableColumns] indexOfObjectIdenticalTo:own];if(visual==NSNotFound)return -1;
  std::vector<int> order([t numberOfColumns]);
  // SWELL macOS returns logical -> visual (unlike the Windows order array).
  if(!ListView_GetColumnOrderArray((HWND)t,int(order.size()),order.data()))return -1;
  for(size_t i=0;i<order.size();++i)if(order[i]==visual)return int(i);
  return -1;
}
void saveLayout(bool force=false){auto* t=table();if(editing||!own||!t)return;NSInteger index=[[t tableColumns] indexOfObjectIdenticalTo:own];if(index==NSNotFound)return;
  double width=[own width];if(savedOrder!=index||std::abs(savedWidth-width)>.5){savedOrder=int(index);savedWidth=width;
    layoutPending=true;layoutAt=now();}
  if(layoutPending&&(force||now()-layoutAt>=250)){auto a=std::to_string(savedOrder),b=std::to_string(savedWidth);SetExtState(section,"mac_wave_order",a.c_str(),true);SetExtState(section,"mac_wave_width",b.c_str(),true);layoutPending=false;}}
void layoutChanged(){if(!editing)saveLayout();}
bool isScrolling(uint64_t t){return liveScrolling||t<scrollingUntil;}
void scrollStarted(){liveScrolling=true;scrollingUntil=now()+scrollCooldownMs;postScrollScanPending=true;}
void scrollEnded(){liveScrolling=false;scrollingUntil=now()+80;postScrollScanPending=true;}
void invalidateCell(NSInteger row){
  auto* t=table();if(!own||!t||row<0)return;
  NSInteger visual=[[t tableColumns] indexOfObjectIdenticalTo:own];
  if(visual==NSNotFound)return;
  NSRect rect=[t frameOfCellAtColumn:visual row:row];
  if(!NSIsEmptyRect(rect))[t setNeedsDisplayInRect:rect];
}
void removeColumn(){previewSeek.cancel();if(!own)return;saveLayout(true);editing=true;int index=ownIndex();if(index>=0)ListView_DeleteColumn((HWND)table(),index);[own release];own=nil;logical=-1;editing=false;}
void clearImages(){images.clear();imageBytes=0;}
void stopSource(){if(source){if(building)BuildPeaks(source,2);DestroySource(source);}source=nullptr;building=false;sourcePath.clear();}
void releaseCanceledJobs(const std::vector<mwt::PeakJob>& jobs){
  for(const auto& job:jobs){
    if(job.source&&DestroySource)DestroySource(job.source);
    auto i=cache.find(mwt::pathUtf8(job.path));
    if(i!=cache.end()&&i->second.ticket==job.ticket){
      i->second.loading=false;
      if(job.source)i->second.fastTried=false;
      else i->second.tried=false;
      i->second.ticket=0;
    }
  }
}
LRESULT parentProc(HWND,UINT,WPARAM,LPARAM);
std::string resolve(int,const std::string&,mwt::FileStamp* out=nullptr);
void scan(bool scrolling=false,bool revalidate=false);
void detach(){
  previewSeek.cancel();seekRow=-1;
  stopSource();releaseCanceledJobs(readers.retain({}));
  rows.clear();rowPathCache.clear();currentDirectory.clear();rowsDirty=true;liveScrolling=false;scrollingUntil=0;postScrollScanPending=false;removeColumn();
  if(observer)[[NSNotificationCenter defaultCenter] removeObserver:observer];
  HWND r=root();if(r&&original&&(WNDPROC)GetWindowLong(r,GWL_WNDPROC)==&parentProc)SetWindowLong(r,GWL_WNDPROC,(LONG_PTR)original);
  [tables removeAllObjects];[roots removeAllObjects];original=nullptr;nextScan=0;observedRange=NSMakeRange(NSNotFound,0);observedRows=-1;
}
LRESULT parentProc(HWND w,UINT message,WPARAM wp,LPARAM lp){
  WNDPROC next=original;
  if(message==WM_CLOSE||message==WM_DESTROY){detach();return next?next(w,message,wp,lp):0;}
  if(message==WM_NOTIFY&&lp){auto* hdr=(NMHDR*)lp;if(hdr->hwndFrom==(HWND)table()){
    if(hdr->code==LVN_BEGINDRAG)previewSeek.cancel();
    if(hdr->code==NM_CLICK||hdr->code==NM_DBLCLK){
      auto* click=(NMLISTVIEW*)lp;previewSeek.cancel();auto* t=table();
      NSInteger visual=own?[[t tableColumns] indexOfObjectIdenticalTo:own]:NSNotFound;
      if(visual!=NSNotFound&&click->iSubItem==visual){
        scan();
        auto row=rows.find(click->iItem);
        if(!mwt::previewModifiers()&&row!=rows.end()&&cache.at(row->second).state==1&&cache.at(row->second).published){
          NSRect cell=[t frameOfCellAtColumn:visual row:click->iItem];
          auto path=row->second;
          if(!path.empty()){
            double fraction=mwt::thumbnailRatio(click->ptAction.x,cell.origin.x,NSMaxX(cell));
            std::vector<int> order([t numberOfColumns]);
            if(ListView_GetColumnOrderArray((HWND)t,int(order.size()),order.data())){
              NMLISTVIEW native=*click;native.hdr.code=NM_CLICK;native.iSubItem=order[0];
              if(next)next(w,message,wp,(LPARAM)&native);
              seekRow=click->iItem;previewSeek.request(path,fraction,now());
            }
          }
        }
        return 0;
      }
    }
    int index=ownIndex();
    if(hdr->code==LVN_GETDISPINFO){auto* n=(NMLVDISPINFO*)lp;if(index>=0&&n->item.iSubItem==index){if(n->item.pszText&&n->item.cchTextMax)n->item.pszText[0]=0;n->item.state=0;n->item.iImage=-1;return 0;}}
    if(hdr->code==NM_CUSTOMDRAW&&index>=0&&((NMLVCUSTOMDRAW*)lp)->iSubItem==index)return 0;
    if(hdr->code==LVN_COLUMNCLICK&&index>=0&&((NMLISTVIEW*)lp)->iSubItem==index)return 0;
    if(hdr->code==LVN_COLUMNCLICK){rowsDirty=true;nextScan=0;}
  }}
  if(message==WM_COMMAND){int cmd=LOWORD(wp);if(cmd==42172||(cmd>=42338&&cmd<=42347)||cmd==42359){removeColumn();editing=true;LRESULT result=next?next(w,message,wp,lp):0;editing=false;rowsDirty=true;nextScan=now()+150;return result;}}
  if(message==WM_COMMAND){rowsDirty=true;nextScan=0;}
  return next?next(w,message,wp,lp):0;
}
bool addColumn(){auto* t=table();if(!t||editing)return false;if(ownIndex()>=0)return true;
  int count=int([t numberOfColumns]);if(count<4)return false;
  [own release];own=nil;editing=true;
  std::vector<int> nativeOrder(count);int filePosition=0;
  if(count>0&&ListView_GetColumnOrderArray((HWND)t,count,nativeOrder.data()))filePosition=nativeOrder[0];
  LVCOLUMN c{};c.mask=LVCF_TEXT|LVCF_WIDTH;c.pszText=const_cast<char*>("Waveform");c.cx=int(savedWidth);
  ListView_InsertColumn((HWND)t,count,&c);
  if([t numberOfColumns]!=count+1){editing=false;error="SWELL could not insert the waveform column";return false;}
  own=[[[t tableColumns] lastObject] retain];[own setIdentifier:@"MediaWaveThumbnails.waveform"];[own setWidth:savedWidth];
  MWTWaveCell* cell=[[MWTWaveCell alloc] init];[own setDataCell:cell];[cell release];
  int slot=savedOrder<0?std::min(count,filePosition+1):std::clamp(savedOrder,0,count);[t moveColumn:count toColumn:slot];
  logical=count;editing=false;saveLayout();return true;
}
bool findView(NSView* view){
  id list=(id)GetDlgItem((HWND)view,1001);
  if([list isKindOfClass:[NSTableView class]]&&GetDlgItem((HWND)view,1002)){
    if([[(NSTableView*)list delegate] respondsToSelector:@selector(tableView:viewForTableColumn:row:)]){error="View-based Media Explorer tables are not supported by this backend";return false;}
    WNDPROC proc=(WNDPROC)GetWindowLong((HWND)view,GWL_WNDPROC);
    if(!proc){error="Media Explorer does not expose a SWELL window procedure";return false;}
    [roots addObject:view];[tables addObject:list];original=proc;SetWindowLong((HWND)view,GWL_WNDPROC,(LONG_PTR)&parentProc);nextScan=now()+150;
    [[NSNotificationCenter defaultCenter] addObserver:observer selector:@selector(changed:) name:NSTableViewColumnDidMoveNotification object:list];
    [[NSNotificationCenter defaultCenter] addObserver:observer selector:@selector(changed:) name:NSTableViewColumnDidResizeNotification object:list];
    if(NSScrollView* sv=[(NSTableView*)list enclosingScrollView]){
      [[NSNotificationCenter defaultCenter] addObserver:observer selector:@selector(scrollStarted:) name:NSScrollViewWillStartLiveScrollNotification object:sv];
      [[NSNotificationCenter defaultCenter] addObserver:observer selector:@selector(scrollEnded:) name:NSScrollViewDidEndLiveScrollNotification object:sv];
    }
    return true;
  }
  for(NSView* child in [view subviews])if(findView(child))return true;
  return false;
}
std::string resolve(int row,const std::string& directory,mwt::FileStamp* out){
  std::string name=item(row,0),ext=item(row,3);if(name.empty()||name=="..")return {};
  if(!ext.empty()&&ext[0]=='.')ext.erase(0,1);
  std::vector<std::string> names{name};if(!ext.empty()&&ext.find_first_of("/\\ <>|")==std::string::npos)names.push_back(name+"."+ext);
  for(const auto& value:names){std::filesystem::path p(value);std::string suffix=p.extension().string();if(suffix.empty()||!mwt::waveformExtension(suffix)||!IsMediaExtension(suffix.c_str()+1,false))continue;
    if(!p.is_absolute()){std::filesystem::path d(directory);if(!d.is_absolute())continue;p=d/p;}
    mwt::FileStamp stamp;if(mwt::fileStamp(mwt::pathWide(p.string()),stamp)){if(out)*out=stamp;return p.lexically_normal().string();}}
  return {};
}
void scan(bool scrolling,bool revalidate){
  auto* t=table();NSRange range=[t rowsInRect:[t visibleRect]];
  NSInteger count=[t numberOfRows];
  std::string directory=text(GetDlgItem(root(),1002));
  bool dataReset=rowsDirty||directory!=currentDirectory||count!=observedRows;
  rowsDirty=false;
  if(dataReset){rowPathCache.clear();currentDirectory=directory;}
  if(range.location==NSNotFound){rows.clear();return;}
  int first=int(range.location),last=std::min(int(count),first+int(range.length)+2);
  std::map<NSInteger,std::string> next;std::map<NSInteger,mwt::FileStamp> stamps;std::vector<int> missing;
  for(int row=first;row<last;++row){
    if(!dataReset&&!revalidate){
      auto cached=rowPathCache.find(row);
      if(cached!=rowPathCache.end()){
        auto w=cache.find(cached->second);
        if(w!=cache.end()&&(scrolling||w->second.stampVerified)){next.emplace(row,cached->second);stamps[row]=w->second.stamp;continue;}
      }
    }
    mwt::FileStamp st{};
    auto path=resolve(row,directory,&st);
    if(path.empty()){
      auto ext=item(row,3);
      if(mwt::waveformExtension(ext)&&IsMediaExtension(ext.c_str(),false)){
        auto cached=rowPathCache.find(row);
        if(cached!=rowPathCache.end()&&mwt::fileStamp(mwt::pathWide(cached->second),st))path=cached->second;
        else missing.push_back(row);
      }
    }
    if(!path.empty()){next[row]=path;stamps[row]=st;rowPathCache[row]=path;}
  }
  if(!missing.empty()){
    if(scrolling){postScrollScanPending=true;}
    else if(GetToggleState(32063,42026)==0){
      bool leading=GetToggleState(32063,42134)==1;
      SendMessage(root(),WM_COMMAND,42026,0);
      try {for(int row:missing){mwt::FileStamp st{};auto path=resolve(row,directory,&st);if(!path.empty()){next[row]=path;stamps[row]=st;rowPathCache[row]=path;}}}
      catch(...){SendMessage(root(),WM_COMMAND,42026,0);if(leading&&GetToggleState(32063,42134)!=1)SendMessage(root(),WM_COMMAND,42134,0);throw;}
      SendMessage(root(),WM_COMMAND,42026,0);if(leading&&GetToggleState(32063,42134)!=1)SendMessage(root(),WM_COMMAND,42134,0);
    }
  }
  if(!scrolling)postScrollScanPending=false;
  for(const auto& [row,path]:next){
    auto stamp=stamps.at(row);
    auto [entry,inserted]=cache.try_emplace(path);
    if(inserted||!(entry->second.stamp==stamp)){if(sourcePath==path)stopSource();entry->second=Wave{};entry->second.stamp=stamp;entry->second.revision=++revision;entry->second.changed=!inserted;}
    else if(!scrolling){entry->second.stampVerified=true;}
  }
  std::vector<NSInteger> justRevealed;
  for(const auto& [row,path]:next){
    auto prev=rows.find(row);
    auto& wave=cache.at(path);
    if((prev==rows.end()||prev->second!=path)&&wave.state==1){wave.published=true;justRevealed.push_back(row);}
  }
  bool changed=rows!=next;rows=std::move(next);
  if(rowPathCache.size()>1536){
    NSInteger keepFirst=std::max<NSInteger>(0,first-512),keepLast=last+512;
    rowPathCache.erase(rowPathCache.begin(),rowPathCache.lower_bound(keepFirst));
    rowPathCache.erase(rowPathCache.lower_bound(keepLast),rowPathCache.end());
  }
  if(dataReset){if(changed)[t setNeedsDisplay:YES];}
  else for(NSInteger r:justRevealed)invalidateCell(r);
  std::set<std::wstring> paths;for(const auto& row:rows)paths.insert(mwt::pathWide(row.second));
  if(source&&paths.find(mwt::pathWide(sourcePath))==paths.end())stopSource();
  releaseCanceledJobs(readers.retain(paths));
}
void dataTick(bool scrolling){
  for(auto& result:readers.take()){
    const bool fromFast=result.job.source!=nullptr;
    if(result.job.source&&DestroySource){DestroySource(result.job.source);result.job.source=nullptr;}
    auto i=cache.find(mwt::pathUtf8(result.job.path));if(i==cache.end()||i->second.ticket!=result.job.ticket||i->second.revision!=result.job.revision)continue;
    auto& wave=i->second;wave.loading=false;
    mwt::FileStamp current;
    if(!mwt::fileStamp(result.job.path,current)||!(current==wave.stamp)){nextScan=0;wave.tried=false;wave.fastTried=false;continue;}
    if(result.result==mwt::PeakResult::Ready){
      wave.data=result.data;wave.state=1;++directReads;
      if(!result.diskHit)readers.saveThumbnail(result.job.path,wave.stamp,result.data);
    }else if(fromFast){
      if(result.canceled){wave.fastTried=false;}
      else{wave.fastTried=true;wave.state=-1;}
    }
    else if(result.result==mwt::PeakResult::Stale)wave.changed=true;
  }
  const auto started=now();const uint64_t budgetMs=scrolling?2:6;
  const unsigned maxInflight=std::max<unsigned>(2,readers.workerCount()*2);
  for(const auto& row:rows){auto& wave=cache.at(row.second);if(wave.state||wave.loading)continue;
    auto widePath=mwt::pathWide(row.second);
    if(readers.diskEnabled()&&!wave.diskChecked){
      if(readers.diskLoaded())wave.diskChecked=true;
      mwt::PeakData cachedData;
      if(readers.lookupThumbnail(widePath,wave.stamp,cachedData)){wave.data=cachedData;wave.state=1;wave.diskChecked=true;continue;}
    }
    if(!wave.tried){
      if(now()-started>=budgetMs)break;
      wave.tried=true;
      std::array<char,32768> peak{};PeakName(row.second.c_str(),peak.data(),int(peak.size()),false);mwt::FileStamp stamp;
      if(!wave.changed&&mwt::fileStamp(mwt::pathWide(peak.data()),stamp)&&stamp.time>=wave.stamp.time){
        wave.ticket=++ticket;wave.loading=true;
        if(!readers.submit({widePath,mwt::pathWide(peak.data()),wave.stamp,wave.revision,wave.ticket},true))wave.loading=false;
        continue;
      }
    }
    if(!scrolling&&!wave.fastTried&&SampleRate&&fastDecoder.usable()){
      if(readers.inflightSourceCount()>=maxInflight||now()-started>=budgetMs)break;
      wave.fastTried=true;
      if(!mwt::waveformPath(row.second)){wave.state=-1;continue;}
      ++sourceOpens;
      PCM_source* src=CreateSource(row.second.c_str(),true);
      if(!src){wave.state=-1;continue;}
      bool qn=false;double length=SourceLength(src,&qn);int ch=Channels(src);double sr=double(SampleRate(src));
      if(qn||!std::isfinite(length)||length<=0.0||ch<=0||ch>128||sr<1.0){DestroySource(src);wave.state=-1;continue;}
      if(!fastDecoder.verifyAbi(src,length,ch,sr)){DestroySource(src);continue;}
      wave.ticket=++ticket;
      mwt::PeakJob job;
      job.path=widePath;job.stamp=wave.stamp;job.revision=wave.revision;job.ticket=wave.ticket;
      job.source=src;job.length=length;job.sampleRate=sr;job.channels=ch;
      job.isPcm=mwt::FastSourceDecoder::isPcmExtension(row.second);
      job.decodeFn=&mwt::FastSourceDecoder::compute;
      if(!readers.submit(std::move(job),true)){DestroySource(src);wave.fastTried=false;}
      else wave.loading=true;
    }
  }
  if(!scrolling){
    // Only one unfinished REAPER builder is advanced per main-thread tick.
    if(source){if(now()-buildStart>30000){cache[sourcePath].state=-1;stopSource();}
      else if(!building||BuildPeaks(source,1)==0){if(building){BuildPeaks(source,2);building=false;}
        auto& wave=cache.at(sourcePath);bool qn=false;double length=SourceLength(source,&qn);int channels=Channels(source);
        if(!qn&&length>0&&channels>0&&channels<=128){std::vector<double> b(mwt::peakBins*channels*2);int count=GetPeaks(source,mwt::peakBins/length,0,channels,mwt::peakBins,0,b.data())&0xfffff;
          if(count>0&&count<=mwt::peakBins){for(int x=0;x<mwt::peakBins;++x){int k=std::min(x,count-1);float hi=0,lo=0;for(int ch=0;ch<channels;++ch){hi=std::max(hi,float(b[k*channels+ch]));lo=std::min(lo,float(b[mwt::peakBins*channels+k*channels+ch]));}wave.data.high[x]=std::clamp(hi,-1.f,1.f);wave.data.low[x]=std::clamp(lo,-1.f,1.f);wave.data.peak=std::max({wave.data.peak,hi,-lo});}wave.state=1;readers.saveThumbnail(mwt::pathWide(sourcePath),wave.stamp,wave.data);}else wave.state=-1;
        }else wave.state=-1;stopSource();}}
    if(!source)for(const auto& row:rows){auto& wave=cache.at(row.second);if(wave.state||wave.loading||!wave.tried)continue;
      if(SampleRate&&fastDecoder.usable()&&!wave.fastTried)continue;
      if(!mwt::waveformPath(row.second)){wave.state=-1;continue;}
      std::array<char,32768> peak{};PeakName(row.second.c_str(),peak.data(),int(peak.size()),false);mwt::FileStamp peakStamp;
      if(wave.changed||(mwt::fileStamp(mwt::pathWide(peak.data()),peakStamp)&&peakStamp.time<wave.stamp.time)){
        ClearPeakCache();std::filesystem::path p(peak.data());std::error_code ec;
        mwt::FileStamp existing;if(p.extension()==".reapeaks"&&mwt::fileStamp(mwt::pathWide(p.string()),existing))std::filesystem::remove(p,ec);
        if(ec){wave.state=-1;error="Cannot invalidate stale REAPER peak cache: "+ec.message();continue;}}
      sourcePath=row.second;++sourceOpens;source=CreateSource(sourcePath.c_str(),true);if(!source){wave.state=-1;sourcePath.clear();continue;}buildStart=now();building=BuildPeaks(source,0)!=0;break;}
  }
  for(const auto& row:rows){auto& wave=cache.at(row.second);if(wave.state==1&&!wave.published){wave.published=true;invalidateCell(row.first);}}
}
Wave* hydrateWaveForPaint(NSInteger row){
  auto r=rows.find(row);
  if(r!=rows.end()){auto it=cache.find(r->second);return it!=cache.end()?&it->second:nullptr;}
  if(row<0||!root())return nullptr;
  if(currentDirectory.empty())currentDirectory=text(GetDlgItem(root(),1002));
  std::string name=item(int(row),0),ext=item(int(row),3);
  if(name.empty()||name=="..")return nullptr;
  if(!ext.empty()&&ext[0]=='.')ext.erase(0,1);
  std::vector<std::string> names{name};
  if(!ext.empty()&&ext.find_first_of("/\\ <>|")==std::string::npos)names.push_back(name+"."+ext);
  std::vector<std::string> mediaNames,fullCandidates;
  std::filesystem::path dirPath(currentDirectory);
  bool hasAbsDir=dirPath.is_absolute();
  for(const auto& value:names){
    std::filesystem::path p(value);
    std::string suffix=p.extension().string();
    if(suffix.empty()||!mwt::waveformExtension(suffix))continue;
    mediaNames.push_back(value);
    if(p.is_absolute())fullCandidates.push_back(p.lexically_normal().string());
    else if(hasAbsDir)fullCandidates.push_back((dirPath/p).lexically_normal().string());
  }
  if(mediaNames.empty())return nullptr;
  for(const auto& full:fullCandidates){
    auto it=cache.find(full);
    if(it!=cache.end()){
      rows[row]=full;rowPathCache[row]=full;
      if(it->second.state==1)it->second.published=true;
      return &it->second;
    }
  }
  if(readers.diskEnabled()){
    for(const auto& full:fullCandidates){
      mwt::FileStamp st{};mwt::PeakData data;
      if(readers.lookupThumbnailByPath(mwt::pathWide(full),st,data)){
        auto [entry,inserted]=cache.try_emplace(full);
        auto& wave=entry->second;
        if(inserted||wave.state!=1){wave.stamp=st;wave.data=data;wave.revision=++revision;wave.state=1;wave.diskChecked=true;wave.stampVerified=false;}
        wave.published=true;rows[row]=full;rowPathCache[row]=full;postScrollScanPending=true;
        return &wave;
      }
    }
    if(fullCandidates.empty()){
      for(const auto& value:mediaNames){
        std::string matchedKey;mwt::FileStamp st{};mwt::PeakData data;
        if(readers.lookupThumbnailByFilename(mwt::pathWide(value),matchedKey,st,data)&&!matchedKey.empty()){
          auto [entry,inserted]=cache.try_emplace(matchedKey);
          auto& wave=entry->second;
          if(inserted||wave.state!=1){wave.stamp=st;wave.data=data;wave.revision=++revision;wave.state=1;wave.diskChecked=true;wave.stampVerified=false;}
          wave.published=true;rows[row]=matchedKey;rowPathCache[row]=matchedKey;postScrollScanPending=true;
          return &wave;
        }
      }
    }
  }
  return nullptr;
}
void draw(NSRect frame,NSTableView* t,NSInteger row){
  if(t!=table()||row<0)return;
  Wave* wavePtr=hydrateWaveForPaint(row);
  if(!wavePtr||wavePtr->state!=1||!wavePtr->published)return;
  auto& wave=*wavePtr;
  frame=NSInsetRect(frame,6,3);if(frame.size.width<=0||frame.size.height<=0)return;
  double scale=t.window.backingScaleFactor;if(scale<=0)scale=1;
  int width=int(std::ceil(frame.size.width*scale)),height=int(std::ceil(frame.size.height*scale));
  if(uint64_t(width)*height>4ULL*1024*1024)return;
  NSColor* color=([t isRowSelected:row]?[NSColor selectedControlTextColor]:[NSColor systemTealColor]);
  color=[color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];if(!color)return;
  CGFloat red=0,green=0,blue=0,alpha=0;[color getRed:&red green:&green blue:&blue alpha:&alpha];
  uint32_t fallback=(uint32_t(red*255)<<16)|(uint32_t(green*255)<<8)|uint32_t(blue*255);
  uint32_t rgba=(colors.resolve([t isRowSelected:row]?1:0,fallback)<<8)|255;
  Key key{wave.revision,width,height,rgba};auto image=images.find(key);
  if(image==images.end()){
    size_t bytes=size_t(width)*height*4;
    while(!images.empty()&&(images.size()>=512||imageBytes+bytes>16*1024*1024)){auto old=std::min_element(images.begin(),images.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});imageBytes-=old->second.bytes;images.erase(old);}
    NSBitmapImageRep* rep=[[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr pixelsWide:width pixelsHigh:height bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:NSBitmapFormatAlphaNonpremultiplied bytesPerRow:width*4 bitsPerPixel:32];
    if(!rep)return;auto* pixels=[rep bitmapData];std::memset(pixels,0,bytes);
    mwt::waveColumns(width,height,wave.data.high,wave.data.low,wave.data.peak,[&](int x,int y){auto* p=pixels+(size_t(y)*width+x)*4;p[0]=rgba>>24;p[1]=rgba>>16;p[2]=rgba>>8;p[3]=rgba;});
    NSImage* bitmap=[[NSImage alloc] initWithSize:frame.size];[bitmap addRepresentation:rep];[rep release];
    image=images.try_emplace(key,bitmap,bytes).first;imageBytes+=bytes;
  }
  image->second.used=++rasterTick;[NSGraphicsContext saveGraphicsState];
  @try{[NSBezierPath clipRect:frame];[image->second.image drawInRect:frame fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1 respectFlipped:YES hints:nil];}
  @finally{[NSGraphicsContext restoreGraphicsState];}
  ++draws;
}
void tick(){if(busy||![NSThread isMainThread])return;busy=true;
  @autoreleasepool {try {
    auto t=now();
    bool scrolling=isScrolling(t);
    if(enabled){if(!table()||!root()){if(original)detach();for(NSWindow* w in [NSApp windows])if(findView([w contentView]))break;}
      if(table()&&root()&&!editing){if(!own&&t>=nextScan)addColumn();
        if(own&&[table() window]&&![table() isHiddenOrHasHiddenAncestor]){
          saveLayout();NSRange visible=[table() rowsInRect:[table() visibleRect]];NSInteger count=[table() numberOfRows];
          bool rangeChanged=!NSEqualRanges(visible,observedRange);
          bool countChanged=count!=observedRows;
          if(observedRange.location!=NSNotFound&&rangeChanged&&!countChanged&&!rowsDirty){
            scrollingUntil=t+scrollCooldownMs;scrolling=true;postScrollScanPending=true;
          }
          bool needScan=rowsDirty||rangeChanged||countChanged;
          if(scrolling){
            if(needScan){scan(true,false);observedRange=visible;observedRows=count;nextScan=t+1000;}
            dataTick(true);
          }else{
            if(needScan||postScrollScanPending){scan(false,false);observedRange=visible;observedRows=count;nextScan=t+1000;}
            else if(t>=nextScan){scan(false,true);observedRange=visible;observedRows=count;nextScan=t+1000;}
            dataTick(false);
          }
          if(previewSeek.pending()){
            auto row=rows.find(seekRow);
            auto path=row!=rows.end()&&[table() isRowSelected:seekRow]?row->second:std::string{};
            previewSeek.tick(root(),path,t);
          }}}}
    static uint64_t report=0;if(!scrolling&&t-report>=300){report=t;status();}
  }catch(const std::exception& e){error=e.what();stopSource();}}
  busy=false;
}
bool command(int cmd,int){if(cmd==toggle.accel.cmd){enabled=!enabled;if(!enabled)detach();SetExtState(section,"enabled",enabled?"1":"0",true);mwt::actions::refreshToggle();status();return true;}
  if(cmd==colorAction.accel.cmd){mwt::colorui::show(host.hwnd_main,colors,[](int selected)->uint32_t {NSColor* c=[(selected?[NSColor selectedControlTextColor]:[NSColor systemTealColor]) colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];CGFloat r=0,g=0,b=0,a=0;[c getRed:&r green:&g blue:&b alpha:&a];return (uint32_t(r*255)<<16)|(uint32_t(g*255)<<8)|uint32_t(b*255);});return true;}
  if(cmd==resetColorAction.accel.cmd){mwt::colorui::close();colors.resetSaved();return true;}
  if(cmd==refresh.accel.cmd){previewSeek.cancel();stopSource();releaseCanceledJobs(readers.retain({}));rows.clear();rowPathCache.clear();cache.clear();clearImages();rowsDirty=true;postScrollScanPending=false;nextScan=0;return true;}return false;}
int toggled(int cmd){return mwt::actions::isToggle(cmd)?int(enabled):-1;}
template<class T>bool load(T& f,const char* name){f=reinterpret_cast<T>(host.GetFunc(name));return f!=nullptr;}
}
static int waveformEntry(REAPER_PLUGIN_HINSTANCE,reaper_plugin_info_t* rec){
  using namespace mac;
  if(!rec){if(host.Register){mwt::colorui::close();host.Register("-accelerator",&mwt::colorui::accelerator);host.Register("-timer",(void*)tick);readers.stop();detach();clearImages();host.Register("-hookcommand",(void*)command);host.Register("-toggleaction",(void*)toggled);mwt::actions::unregisterActions(host);}
    [[NSNotificationCenter defaultCenter] removeObserver:observer];[observer release];observer=nil;[roots release];roots=nil;[tables release];tables=nil;return 0;}
  if(rec->caller_version!=REAPER_PLUGIN_VERSION)return 0;host=*rec;
  if(!load(GetExtState,"GetExtState")||!load(SetExtState,"SetExtState")||!load(GetToggleState,"GetToggleCommandStateEx")||!load(IsMediaExtension,"IsMediaExtension")||!load(PeakName,"GetPeakFileNameEx")||!load(ClearPeakCache,"ClearPeakCache")||!load(CreateSource,"PCM_Source_CreateFromFileEx")||!load(DestroySource,"PCM_Source_Destroy")||!load(SourceLength,"GetMediaSourceLength")||!load(Channels,"GetMediaSourceNumChannels")||!load(BuildPeaks,"PCM_Source_BuildPeaks")||!load(GetPeaks,"PCM_Source_GetPeaks"))return 0;
  load(SampleRate,"GetMediaSourceSampleRate");
  readers.setSourceDestroyer(DestroySource);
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
      readers.setCacheDirectory(std::move(cacheDir));
    }
  }
  roots=[[NSHashTable weakObjectsHashTable] retain];tables=[[NSHashTable weakObjectsHashTable] retain];observer=[[MWTLayoutObserver alloc] init];
  enabled=std::string(GetExtState(section,"enabled"))!="0";
  colors.get=GetExtState;colors.set=SetExtState;colors.load();colors.changed=[] {clearImages();if(table())[table() setNeedsDisplay:YES];};
  const char* order=GetExtState(section,"mac_wave_order");if(order&&*order)savedOrder=std::clamp(std::atoi(order),0,1024);
  const char* width=GetExtState(section,"mac_wave_width");if(width&&*width)savedWidth=std::clamp(std::atof(width),24.0,4096.0);
  try{readers.start();}catch(...){return 0;}
  mwt::actions::registerActions(host,command,toggle,refresh,colorAction,resetColorAction);
  host.Register("accelerator",&mwt::colorui::accelerator);
  host.Register("hookcommand",(void*)command);host.Register("toggleaction",(void*)toggled);host.Register("timer",(void*)tick);status();return 1;
}
namespace meplus::waveform_thumbnails {
bool load(REAPER_PLUGIN_HINSTANCE instance, reaper_plugin_info_t& info) {
    return waveformEntry(instance, &info) != 0;
}
void unload() {
    waveformEntry(nullptr, nullptr);
}
}