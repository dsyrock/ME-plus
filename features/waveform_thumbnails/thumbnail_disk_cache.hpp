#pragma once
#include "reapeaks_reader.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mwt {
// Single-file append-only thumbnail cache (MWT2) with async startup load into an
// in-memory hash index so runtime lookups perform zero disk I/O.
class ThumbnailDiskCache {
  static constexpr uint32_t magic = 0x3254574d; // MWT2
  static constexpr size_t maxEntries = 200000;
  struct RecordHeader {
    uint32_t version;
    uint32_t pathBytes;
    uint64_t size;
    uint64_t time;
    std::array<int16_t, peakBins * 2> samples;
  };
  struct Entry {
    FileStamp stamp;
    std::array<int16_t, peakBins * 2> samples;
  };
  struct DirtyItem {
    std::string keyUtf8;
    Entry entry;
  };

  mutable std::mutex mutex;
  std::filesystem::path filePath;
  std::unordered_map<std::string, Entry> index;
  // Optional unique-filename -> full-path index (empty value means ambiguous).
  // Used for zero-I/O paint-time hydration in database/search views.
  std::unordered_map<std::string, std::string> uniqueNames;
  std::vector<DirtyItem> dirty;
  std::thread loader;
  std::atomic<bool> loadStop{false};
  std::atomic<bool> loaded{false};
  size_t totalRecordsOnDisk = 0;
  std::chrono::steady_clock::time_point lastFlush = std::chrono::steady_clock::now();

  static std::string baseNameLower(const std::string& utf8Path) {
    auto pos = utf8Path.find_last_of("/\\");
    std::string name = (pos == std::string::npos) ? utf8Path : utf8Path.substr(pos + 1);
    for (char& c : name) {
      if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return name;
  }
  static void registerUniqueName(std::unordered_map<std::string, std::string>& names,
                                 const std::string& fullKey) {
    auto base = baseNameLower(fullKey);
    if (base.empty()) return;
    auto [it, inserted] = names.try_emplace(std::move(base), fullKey);
    if (!inserted && !it->second.empty() && it->second != fullKey) {
      it->second.clear(); // mark ambiguous
    }
  }

  static bool encode(const PeakData& data, std::array<int16_t, peakBins * 2>& out) {
    for (int i = 0; i < peakBins; ++i) {
      if (!std::isfinite(data.high[i]) || !std::isfinite(data.low[i])) return false;
      out[i] = int16_t(std::lround(std::clamp(data.high[i], 0.f, 1.f) * 32767));
      out[i + peakBins] = int16_t(std::lround(std::clamp(data.low[i], -1.f, 0.f) * 32767));
    }
    return true;
  }
  static bool decode(const std::array<int16_t, peakBins * 2>& samples, PeakData& data) {
    PeakData result;
    for (int i = 0; i < peakBins; ++i) {
      if (samples[i] < 0 || samples[i + peakBins] > 0 || samples[i + peakBins] < -32767) return false;
      result.high[i] = samples[i] / 32767.f;
      result.low[i] = samples[i + peakBins] / 32767.f;
      result.peak = std::max({result.peak, result.high[i], -result.low[i]});
    }
    data = result;
    return true;
  }
  static std::string keyFromWide(const std::wstring& path) {
#ifdef _WIN32
    if (path.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, path.data(), int(path.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, path.data(), int(path.size()), out.data(), n, nullptr, nullptr);
    return out;
#else
    return pathUtf8(path);
#endif
  }

  void loadFile(std::filesystem::path path) {
    std::unordered_map<std::string, Entry> map;
    std::unordered_map<std::string, std::string> names;
    size_t count = 0;
    std::ifstream in(path, std::ios::binary);
    if (in) {
      std::vector<char> ioBuf(1024 * 1024);
      in.rdbuf()->pubsetbuf(ioBuf.data(), std::streamsize(ioBuf.size()));
      RecordHeader hdr{};
      std::string key;
      while (!loadStop.load(std::memory_order_relaxed) &&
             in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
        if (hdr.version != magic || hdr.pathBytes == 0 || hdr.pathBytes > 32768) break;
        key.resize(hdr.pathBytes);
        if (!in.read(key.data(), std::streamsize(hdr.pathBytes))) break;
        ++count;
        if (map.size() < maxEntries || map.find(key) != map.end()) {
          map[key] = Entry{{hdr.size, hdr.time}, hdr.samples};
          registerUniqueName(names, key);
        }
      }
    }
    if (loadStop.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(mutex);
    // Preserve any entries generated while the background load was running.
    for (auto& [k, v] : index) {
      map[k] = v;
      registerUniqueName(names, k);
    }
    index.swap(map);
    uniqueNames.swap(names);
    totalRecordsOnDisk += count;
    loaded.store(true, std::memory_order_release);
  }

  static void appendBatch(const std::filesystem::path& path, const std::vector<DirtyItem>& batch) {
    if (batch.empty() || path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return;
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) return;
    std::vector<char> ioBuf(256 * 1024);
    out.rdbuf()->pubsetbuf(ioBuf.data(), std::streamsize(ioBuf.size()));
    for (const auto& item : batch) {
      RecordHeader hdr{magic, uint32_t(item.keyUtf8.size()), item.entry.stamp.size, item.entry.stamp.time, item.entry.samples};
      out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
      out.write(item.keyUtf8.data(), std::streamsize(item.keyUtf8.size()));
    }
    out.flush();
  }

  static bool compactSnapshot(const std::filesystem::path& path, const std::vector<DirtyItem>& snapshot) {
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    auto temp = path;
    temp += ".tmp";
    {
      std::ofstream out(temp, std::ios::binary | std::ios::trunc);
      if (!out) return false;
      std::vector<char> ioBuf(1024 * 1024);
      out.rdbuf()->pubsetbuf(ioBuf.data(), std::streamsize(ioBuf.size()));
      for (const auto& item : snapshot) {
        RecordHeader hdr{magic, uint32_t(item.keyUtf8.size()), item.entry.stamp.size, item.entry.stamp.time, item.entry.samples};
        out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        out.write(item.keyUtf8.data(), std::streamsize(item.keyUtf8.size()));
      }
      out.flush();
      if (!out) return false;
    }
#ifdef _WIN32
    if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
#else
    std::filesystem::rename(temp, path, ec);
    if (!ec) return true;
#endif
    std::filesystem::remove(temp, ec);
    return false;
  }

public:
  ~ThumbnailDiskCache() { stop(); }

  void setDirectory(std::filesystem::path directory) {
    stop();
    std::lock_guard<std::mutex> lock(mutex);
    filePath = directory.empty() ? std::filesystem::path{} : (std::move(directory) / "cache.bin");
    index.clear();
    uniqueNames.clear();
    dirty.clear();
    totalRecordsOnDisk = 0;
    loaded.store(false, std::memory_order_release);
    if (!filePath.empty()) {
      loadStop.store(false, std::memory_order_release);
      auto target = filePath;
      loader = std::thread([this, target]() { loadFile(target); });
    }
  }

  bool enabled() const {
    std::lock_guard<std::mutex> lock(mutex);
    return !filePath.empty();
  }

  bool isLoaded() const { return loaded.load(std::memory_order_acquire); }

  // Pure in-memory lookup: zero disk I/O on the UI thread.
  bool lookup(const std::wstring& source, const FileStamp& stamp, PeakData& data) const {
    if (source.empty()) return false;
    auto key = keyFromWide(source);
    Entry copy{};
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (filePath.empty()) return false;
      auto it = index.find(key);
      if (it == index.end() || !(it->second.stamp == stamp)) return false;
      copy = it->second;
    }
    return decode(copy.samples, data);
  }

  // Zero-stat paint-time lookup by normalized full path.
  bool lookupByPath(const std::wstring& source, FileStamp& outStamp, PeakData& data) const {
    if (source.empty()) return false;
    auto key = keyFromWide(source);
    Entry copy{};
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (filePath.empty()) return false;
      auto it = index.find(key);
      if (it == index.end()) return false;
      copy = it->second;
    }
    if (!decode(copy.samples, data)) return false;
    outStamp = copy.stamp;
    return true;
  }

  // Zero-stat paint-time lookup by unique filename (for database/search views).
  bool lookupByFilename(const std::wstring& filename, std::string& outFullKeyUtf8,
                        FileStamp& outStamp, PeakData& data) const {
    if (filename.empty()) return false;
    auto base = baseNameLower(keyFromWide(filename));
    if (base.empty()) return false;
    Entry copy{};
    std::string fullKey;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (filePath.empty()) return false;
      auto nameIt = uniqueNames.find(base);
      if (nameIt == uniqueNames.end() || nameIt->second.empty()) return false;
      auto it = index.find(nameIt->second);
      if (it == index.end()) return false;
      fullKey = nameIt->second;
      copy = it->second;
    }
    if (!decode(copy.samples, data)) return false;
    outFullKeyUtf8 = std::move(fullKey);
    outStamp = copy.stamp;
    return true;
  }

  // Record in memory immediately and stage for batched disk append.
  void put(const std::wstring& source, const FileStamp& stamp, const PeakData& data) {
    if (source.empty() || source.size() > 32767) return;
    Entry entry{stamp, {}};
    if (!encode(data, entry.samples)) return;
    auto key = keyFromWide(source);
    if (key.empty() || key.size() > 32768) return;
    std::lock_guard<std::mutex> lock(mutex);
    if (filePath.empty()) return;
    if (index.size() < maxEntries || index.find(key) != index.end()) {
      index[key] = entry;
      registerUniqueName(uniqueNames, key);
      dirty.push_back({std::move(key), entry});
    }
  }

  bool flushDue(bool force = false) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (filePath.empty() || dirty.empty()) return false;
    if (force || dirty.size() >= 64) return true;
    return std::chrono::steady_clock::now() - lastFlush >= std::chrono::seconds(4);
  }

  // Called on a worker thread (or at shutdown) to batch-append or compact to disk.
  void flush(bool force = false) {
    std::filesystem::path path;
    std::vector<DirtyItem> batch;
    bool needCompact = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (filePath.empty() || dirty.empty()) return;
      auto now = std::chrono::steady_clock::now();
      if (!force && dirty.size() < 64 && now - lastFlush < std::chrono::seconds(4)) return;
      path = filePath;
      batch.swap(dirty);
      lastFlush = now;
      totalRecordsOnDisk += batch.size();
      needCompact = loaded.load(std::memory_order_acquire) &&
                    totalRecordsOnDisk > index.size() * 2 + 2000;
      if (needCompact) {
        batch.clear();
        batch.reserve(index.size());
        for (const auto& [k, v] : index) batch.push_back({k, v});
      }
    }
    if (needCompact) {
      if (compactSnapshot(path, batch)) {
        std::lock_guard<std::mutex> lock(mutex);
        totalRecordsOnDisk = index.size();
      }
    } else {
      appendBatch(path, batch);
    }
  }

  void stop() {
    loadStop.store(true, std::memory_order_release);
    if (loader.joinable()) loader.join();
    flush(true);
  }
};
}
