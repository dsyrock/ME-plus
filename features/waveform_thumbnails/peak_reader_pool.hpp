#pragma once
#include "reapeaks_reader.hpp"
#include "thumbnail_disk_cache.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

class PCM_source;

namespace mwt {
using FastDecodeFn = bool(*)(PCM_source*, double, double, int, bool,
                             const std::atomic<bool>&, const std::atomic<bool>&, PeakData&);
using SourceDestroyFn = void(*)(PCM_source*);

struct PeakJob {
  std::wstring path, peakPath;
  FileStamp stamp;
  uint64_t revision{}, ticket{};
  bool thumbnailOnly = false;
  PCM_source* source = nullptr;
  double length = 0.0;
  double sampleRate = 0.0;
  int channels = 0;
  bool isPcm = false;
  FastDecodeFn decodeFn = nullptr;
};
struct PeakCompletion {
  PeakJob job;
  PeakResult result = PeakResult::Unsupported;
  PeakData data;
  bool diskHit = false;
  bool fastDecoded = false;
  bool canceled = false;
};
class PeakReaderPool {
  struct ActiveJob {
    std::wstring path;
    std::shared_ptr<std::atomic<bool>> cancel;
  };
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<PeakJob> pending;
  std::vector<ActiveJob> activeJobs;
  std::vector<PeakCompletion> completed;
  std::vector<std::thread> threads;
  std::atomic<unsigned> readyCount{0};
  std::atomic<unsigned> activeWorkers{0};
  std::atomic<unsigned> inflightSources{0};
  std::atomic<bool> stoppingFlag{true};
  bool stopping = true;
  ThumbnailDiskCache disk;
  SourceDestroyFn destroySource = nullptr;

  void run() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    for (;;) {
      PeakJob job;
      std::shared_ptr<std::atomic<bool>> jobCancel;
      {
        std::unique_lock<std::mutex> lock(mutex);
        if (pending.empty() && !stopping) {
          wake.wait_for(lock, std::chrono::seconds(4), [&] {
            return stopping || !pending.empty();
          });
        }
        if (pending.empty()) {
          if (stopping) return;
          lock.unlock();
          try { disk.flush(false); } catch (const std::exception&) {}
          continue;
        }
        job = std::move(pending.front());
        pending.pop_front();
        jobCancel = std::make_shared<std::atomic<bool>>(false);
        activeJobs.push_back({job.path, jobCancel});
        activeWorkers.fetch_add(1, std::memory_order_relaxed);
      }
      PeakCompletion result;
      result.job = std::move(job);
      try {
        if (result.job.source && result.job.decodeFn) {
          if (result.job.decodeFn(result.job.source, result.job.length, result.job.sampleRate,
                                  result.job.channels, result.job.isPcm, stoppingFlag, *jobCancel, result.data)) {
            result.result = PeakResult::Ready;
            result.fastDecoded = true;
          } else if (jobCancel->load(std::memory_order_relaxed)) {
            result.canceled = true;
          }
        } else if (result.job.thumbnailOnly) {
          if (disk.lookup(result.job.path, result.job.stamp, result.data)) {
            result.result = PeakResult::Ready;
            result.diskHit = true;
          }
        } else {
          result.result = readPeaks(result.job.path, result.job.peakPath, result.job.stamp, result.data);
        }
      } catch (const std::exception&) {
        result.result = PeakResult::Unsupported;
      }
      activeWorkers.fetch_sub(1, std::memory_order_relaxed);
      std::lock_guard<std::mutex> lock(mutex);
      for (auto it = activeJobs.begin(); it != activeJobs.end(); ++it) {
        if (it->cancel == jobCancel) { activeJobs.erase(it); break; }
      }
      if (!stopping) {
        completed.push_back(std::move(result));
        readyCount.fetch_add(1, std::memory_order_release);
      } else if (result.job.source) {
        // Keep source for main-thread cleanup in stop().
        completed.push_back(std::move(result));
      }
    }
  }

public:
  void setCacheDirectory(std::filesystem::path path) { disk.setDirectory(std::move(path)); }
  void setSourceDestroyer(SourceDestroyFn fn) { destroySource = fn; }
  bool diskEnabled() const { return disk.enabled(); }
  bool diskLoaded() const { return disk.isLoaded(); }

  // Pure in-memory lookup: zero disk I/O.
  bool lookupThumbnail(const std::wstring& path, const FileStamp& stamp, PeakData& data) const {
    return disk.lookup(path, stamp, data);
  }
  bool lookupThumbnailByPath(const std::wstring& path, FileStamp& outStamp, PeakData& data) const {
    return disk.lookupByPath(path, outStamp, data);
  }
  bool lookupThumbnailByFilename(const std::wstring& filename, std::string& outFullKeyUtf8,
                                 FileStamp& outStamp, PeakData& data) const {
    return disk.lookupByFilename(filename, outFullKeyUtf8, outStamp, data);
  }
  void saveThumbnail(const std::wstring& path, const FileStamp& stamp, const PeakData& data) {
    if (!disk.enabled()) return;
    disk.put(path, stamp, data);
    if (disk.flushDue(false)) wake.notify_one();
  }
  unsigned workerCount() const { return unsigned(threads.size()); }
  unsigned inflightSourceCount() const { return inflightSources.load(std::memory_order_acquire); }
  void releaseSourceSlot() {
    unsigned cur = inflightSources.load(std::memory_order_relaxed);
    while (cur > 0 && !inflightSources.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {}
  }

  ~PeakReaderPool() { stop(); }

  void start() {
    stopping = false;
    stoppingFlag.store(false, std::memory_order_release);
    unsigned hw = std::thread::hardware_concurrency();
    unsigned count = std::clamp<unsigned>(hw > 1 ? hw / 2 : 2, 2, 4);
    try {
      for (unsigned i = 0; i < count; ++i) threads.emplace_back([this] { run(); });
    } catch (...) {
      stop();
      throw;
    }
  }

  bool submit(PeakJob job, bool foreground = false) {
    std::lock_guard<std::mutex> lock(mutex);
    if (stopping) return false;
    if (job.source) inflightSources.fetch_add(1, std::memory_order_relaxed);
    if (foreground) pending.push_front(std::move(job));
    else pending.push_back(std::move(job));
    wake.notify_one();
    return true;
  }

  std::vector<PeakJob> retain(const std::set<std::wstring>& paths) {
    std::vector<PeakJob> dropped;
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = pending.begin(); it != pending.end();) {
      if (paths.find(it->path) == paths.end()) {
        if (it->source) releaseSourceSlot();
        dropped.push_back(std::move(*it));
        it = pending.erase(it);
      } else {
        ++it;
      }
    }
    for (auto& active : activeJobs) {
      if (paths.find(active.path) == paths.end() && active.cancel) {
        active.cancel->store(true, std::memory_order_relaxed);
      }
    }
    return dropped;
  }

  std::vector<PeakCompletion> take() {
    std::vector<PeakCompletion> result;
    if (!readyCount.load(std::memory_order_acquire)) return result;
    std::lock_guard<std::mutex> lock(mutex);
    result.swap(completed);
    readyCount.store(0, std::memory_order_relaxed);
    for (const auto& r : result) {
      if (r.job.source) releaseSourceSlot();
    }
    return result;
  }

  void stop() {
    std::vector<PeakJob> leftoverJobs;
    std::vector<PeakCompletion> leftoverDone;
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
      stoppingFlag.store(true, std::memory_order_release);
      while (!pending.empty()) {
        leftoverJobs.push_back(std::move(pending.front()));
        pending.pop_front();
      }
      wake.notify_all();
    }
    for (auto& thread : threads) {
      if (thread.joinable()) thread.join();
    }
    threads.clear();
    {
      std::lock_guard<std::mutex> lock(mutex);
      leftoverDone.swap(completed);
      readyCount.store(0, std::memory_order_relaxed);
      inflightSources.store(0, std::memory_order_relaxed);
    }
    if (destroySource) {
      for (auto& j : leftoverJobs) if (j.source) destroySource(j.source);
      for (auto& c : leftoverDone) if (c.job.source) destroySource(c.job.source);
    }
    disk.stop();
  }
};
}
