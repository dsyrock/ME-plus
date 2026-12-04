#pragma once
#include "reapeaks_reader.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

class PCM_source;
struct _PCM_source_transfer_t;
typedef struct _PCM_source_transfer_t PCM_source_transfer_t;

namespace mwt {
// Direct PCM_source::GetSamples decoding on background worker threads,
// with windowed subsampling for long audio files and one-time ABI self-test.
struct FastSourceDecoder {
  static constexpr int chunkFrames = 32768;
  static constexpr int64_t fullLimitPcm = 8000000;     // ~3 min @ 44.1 kHz
  static constexpr int64_t fullLimitOther = 2000000;   // ~45 s @ 44.1 kHz

  // Padded transfer struct for forward compatibility with newer REAPER builds.
  struct PaddedTransfer {
    PCM_source_transfer_t t;
    unsigned char pad[256];
  };

#if defined(_WIN32) && !defined(_MSC_VER)
  // REAPER on Windows is MSVC-built; MinGW uses Itanium vtables (2 destructor
  // slots vs MSVC's 1). Address the MSVC vtable slots explicitly after a
  // runtime self-test against the exported C APIs.
  using VtInt = int(__attribute__((ms_abi)) *)(void*);
  using VtDbl = double(__attribute__((ms_abi)) *)(void*);
  using VtGetSamples = void(__attribute__((ms_abi)) *)(void*, PCM_source_transfer_t*);
  static constexpr int vtGetNumChannels = 9;
  static constexpr int vtGetSampleRate = 10;
  static constexpr int vtGetLength = 11;
  static constexpr int vtGetSamples = 16;
  static inline void* vtSlot(PCM_source* s, int index) {
    return (*reinterpret_cast<void***>(s))[index];
  }
#endif

  // 0 = untested, 1 = verified usable, -1 = disabled (use BuildPeaks fallback)
  std::atomic<int> abiState{0};

  static bool isPcmExtension(const std::string& utf8Path) {
    auto dot = utf8Path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = utf8Path.substr(dot + 1);
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext == "wav" || ext == "aif" || ext == "aiff" || ext == "w64" || ext == "rf64" || ext == "flac";
  }

  static inline void callGetSamples(PCM_source* src, PCM_source_transfer_t* xfer) {
#if defined(_WIN32) && !defined(_MSC_VER)
    reinterpret_cast<VtGetSamples>(vtSlot(src, vtGetSamples))(src, xfer);
#else
    src->GetSamples(xfer);
#endif
  }

  // Must be called on the main thread with a freshly opened PCM_source before
  // submitting the first fast-decode job.
  bool verifyAbi(PCM_source* src, double len, int nch, double sr) {
    int cur = abiState.load(std::memory_order_acquire);
    if (cur != 0) return cur > 0;
    if (!src || len <= 0.0 || nch <= 0 || sr < 1.0) return false;
    bool ok = true;
#if defined(_WIN32) && !defined(_MSC_VER)
    int n2 = reinterpret_cast<VtInt>(vtSlot(src, vtGetNumChannels))(src);
    double sr2 = reinterpret_cast<VtDbl>(vtSlot(src, vtGetSampleRate))(src);
    double len2 = reinterpret_cast<VtDbl>(vtSlot(src, vtGetLength))(src);
    ok = (n2 == nch) && std::fabs(sr2 - sr) < 1.0 && std::fabs(len2 - len) < 1e-3 + len * 1e-6;
#else
    int n2 = src->GetNumChannels();
    double sr2 = src->GetSampleRate();
    double len2 = src->GetLength();
    ok = (n2 == nch) && std::fabs(sr2 - sr) < 1.0 && std::fabs(len2 - len) < 1e-3 + len * 1e-6;
#endif
    if (ok) {
      const int testCh = std::min(nch, 2);
      std::vector<double> sm(size_t(64) * testCh, 0.0);
      PaddedTransfer xb{};
      std::memset(&xb, 0, sizeof(xb));
      xb.t.time_s = 0.0;
      xb.t.samplerate = sr;
      xb.t.nch = testCh;
      xb.t.length = 64;
      xb.t.samples = sm.data();
      callGetSamples(src, &xb.t);
      int got = xb.t.samples_out;
      ok = got >= 0 && got <= 64;
      for (int i = 0; ok && i < got * testCh; ++i) {
        if (!std::isfinite(sm[i])) ok = false;
      }
    }
    abiState.store(ok ? 1 : -1, std::memory_order_release);
    return ok;
  }

  bool usable() const { return abiState.load(std::memory_order_acquire) >= 0; }

  // Worker-thread peak extraction via PCM_source::GetSamples with windowed
  // subsampling for long files, per-job cancellation, and a hard wall-clock cap.
  static bool compute(PCM_source* src, double len, double sr, int channels, bool isPcm,
                      const std::atomic<bool>& stopFlag, const std::atomic<bool>& cancelFlag,
                      PeakData& out) {
    if (!src || !std::isfinite(len) || len <= 0.0 || !std::isfinite(sr) || sr < 1.0 || channels <= 0) {
      return false;
    }
    const int nch = std::max(1, std::min(channels, 2));
    const int64_t total = int64_t(len * sr);
    if (total < 1) return false;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto aborted = [&]() -> bool {
      return stopFlag.load(std::memory_order_relaxed) ||
             cancelFlag.load(std::memory_order_relaxed) ||
             std::chrono::steady_clock::now() >= deadline;
    };

    std::vector<double> buf(size_t(chunkFrames) * nch, 0.0);
    std::array<double, peakBins> hi{}, lo{};
    std::array<bool, peakBins> seen{};
    hi.fill(-1.0);
    lo.fill(1.0);

    PaddedTransfer xb{};
    auto readAt = [&](int64_t start, int frames) -> int {
      std::memset(&xb, 0, sizeof(xb));
      xb.t.time_s = double(start) / sr;
      xb.t.samplerate = sr;
      xb.t.nch = nch;
      xb.t.length = frames;
      xb.t.samples = buf.data();
      callGetSamples(src, &xb.t);
      int got = xb.t.samples_out;
      if (got < 0) got = 0;
      if (got > frames) got = frames;
      return got;
    };

    const int64_t fullLimit = isPcm ? fullLimitPcm : fullLimitOther;
    if (total <= fullLimit) {
      auto colOf = [&](int64_t f) -> int {
        int64_t c = f * peakBins / total;
        return int(c >= peakBins ? peakBins - 1 : c);
      };
      auto colEnd = [&](int c) -> int64_t {
        return (int64_t(c + 1) * total + peakBins - 1) / peakBins;
      };
      for (int64_t pos = 0; pos < total && !aborted(); ) {
        int want = int(std::min<int64_t>(chunkFrames, total - pos));
        int got = readAt(pos, want);
        if (got <= 0) break;
        int i = 0;
        int64_t f = pos;
        while (i < got) {
          int c = colOf(f);
          int64_t e = colEnd(c);
          int n = int(std::min<int64_t>(int64_t(got - i), e - f));
          if (c == peakBins - 1) n = got - i;
          if (n <= 0) n = 1;
          double curLo = lo[c], curHi = hi[c];
          const double* p = buf.data() + size_t(i) * nch;
          for (int k = 0; k < n * nch; ++k) {
            double v = p[k];
            if (v < curLo) curLo = v;
            if (v > curHi) curHi = v;
          }
          lo[c] = curLo;
          hi[c] = curHi;
          seen[c] = true;
          i += n;
          f += n;
        }
        pos += got;
      }
    } else {
      // Long compressed files are expensive to random-seek; sample fewer strata
      // and fill neighboring bins to avoid thrashing HDDs.
      const int step = isPcm ? 1 : 4;
      const int64_t win = std::max<int64_t>(2048, std::min<int64_t>(32768, fullLimit / (peakBins / step)));
      for (int c = 0; c < peakBins && !aborted(); c += step) {
        int64_t rs = int64_t(c) * total / peakBins;
        int64_t re = int64_t(std::min(peakBins, c + step)) * total / peakBins;
        int64_t rl = re - rs;
        int64_t w = std::min(win, rl);
        if (w <= 0) continue;
        int64_t s = rs + (rl - w) / 2;
        double curLo = 1.0, curHi = -1.0;
        bool blockSeen = false;
        for (int64_t pos = s; pos < s + w && !aborted(); ) {
          int want = int(std::min<int64_t>(chunkFrames, s + w - pos));
          int got = readAt(pos, want);
          if (got <= 0) break;
          for (int k = 0; k < got * nch; ++k) {
            double v = buf[k];
            if (v < curLo) curLo = v;
            if (v > curHi) curHi = v;
          }
          blockSeen = true;
          pos += got;
        }
        if (blockSeen) {
          for (int j = c; j < std::min(peakBins, c + step); ++j) {
            lo[j] = curLo;
            hi[j] = curHi;
            seen[j] = true;
          }
        }
      }
    }

    if (stopFlag.load(std::memory_order_relaxed) || cancelFlag.load(std::memory_order_relaxed)) {
      return false;
    }
    PeakData result;
    int countSeen = 0;
    for (int i = 0; i < peakBins; ++i) {
      if (seen[i]) {
        ++countSeen;
        float h = float(std::clamp(hi[i], 0.0, 1.0));
        float l = float(std::clamp(lo[i], -1.0, 0.0));
        result.high[i] = h;
        result.low[i] = l;
        result.peak = std::max({result.peak, h, -l});
      }
    }
    if (countSeen == 0) return false;
    out = result;
    return true;
  }
};
}
