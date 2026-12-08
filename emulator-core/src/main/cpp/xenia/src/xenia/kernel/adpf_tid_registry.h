/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_ADPF_TID_REGISTRY_H_
#define XENIA_KERNEL_ADPF_TID_REGISTRY_H_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "xenia/base/android_thermal.h"

#if defined(__ANDROID__) && !defined(XE_DISABLE_ANDROID_DLOPEN)
#include <dlfcn.h>
#include <unistd.h>
#elif defined(__ANDROID__) || defined(__linux__)
#include <unistd.h>
#endif

namespace xe {
namespace kernel {

// ADPF real frame-cap deadline and active-thread filtering constants (BUG-16).
// Target work duration is derived from the effective frame-rate cap (never the
// observed slow frame average!) and capped at 33.33 ms so Android PowerHAL
// keeps dominant CPU threads and GPU Commands on big/prime cores when frames
// run slower than 30 FPS.
inline constexpr int64_t kAdpfMinTargetNs = 1'000'000;
inline constexpr int64_t kAdpfDefault60HzTargetNs = 16'666'667;
inline constexpr int64_t kAdpfMaxTargetNs = 33'333'333;
inline constexpr uint32_t kAdpfActiveThreadLoadMinPercent = 35u;
inline constexpr uint64_t kAdpfLoadSampleIntervalMs = 1000u;
inline constexpr uint64_t kAdpfThermalSampleIntervalMs = 2000u;
inline constexpr float kAdpfThermalStepDownStart = 0.85f;
inline constexpr float kAdpfThermalStepDownFull = 1.00f;

struct AdpfThreadEntry {
  int32_t tid = 0;
  uint32_t load_percent = 0;
  bool has_load_sample = false;
  bool pinned = false;
};

inline uint32_t ComputeEffectiveAdpfTargetFps(uint32_t framerate_limit,
                                              uint32_t zerofg_fps_limit,
                                              uint32_t guest_vblank_hz,
                                              bool guest_display_refresh_cap) {
  if (framerate_limit > 0 && zerofg_fps_limit > 0) {
    return std::min(framerate_limit, zerofg_fps_limit);
  }
  if (framerate_limit > 0) {
    return framerate_limit;
  }
  if (zerofg_fps_limit > 0) {
    return zerofg_fps_limit;
  }
  if (guest_display_refresh_cap && guest_vblank_hz > 0) {
    return guest_vblank_hz;
  }
  return 60u;
}

// Computes the ADPF target frame work duration in nanoseconds from
// |effective_target_fps| (0 = unlimited -> 60 FPS = 16.67 ms), applying a
// smooth step-down toward 33.33 ms only when Android thermal headroom enters
// [0.85, 1.00]. Always clamped to [1 ms, 33.333333 ms].
inline int64_t ComputeAdpfFrameTargetNs(uint32_t effective_target_fps,
                                        float thermal_headroom = -1.0f) {
  uint64_t base_ns =
      effective_target_fps > 0
          ? (UINT64_C(1'000'000'000) + uint64_t(effective_target_fps) / 2u) /
                uint64_t(effective_target_fps)
          : static_cast<uint64_t>(kAdpfDefault60HzTargetNs);
  base_ns = std::clamp<uint64_t>(base_ns,
                                 static_cast<uint64_t>(kAdpfMinTargetNs),
                                 static_cast<uint64_t>(kAdpfMaxTargetNs));
  if (std::isfinite(thermal_headroom) &&
      thermal_headroom >= kAdpfThermalStepDownStart &&
      base_ns < static_cast<uint64_t>(kAdpfMaxTargetNs)) {
    const double span =
        static_cast<double>(kAdpfThermalStepDownFull - kAdpfThermalStepDownStart);
    const double t = std::clamp(
        static_cast<double>(thermal_headroom - kAdpfThermalStepDownStart) / span,
        0.0, 1.0);
    const uint64_t delta = static_cast<uint64_t>(
        static_cast<double>(static_cast<uint64_t>(kAdpfMaxTargetNs) - base_ns) *
        t);
    base_ns = std::min<uint64_t>(base_ns + delta,
                                 static_cast<uint64_t>(kAdpfMaxTargetNs));
  }
  return static_cast<int64_t>(base_ns);
}

// Parses utime (field 14) + stime (field 15) in clock ticks from a Linux
// /proc/self/task/<tid>/stat line. Portable (no strtok_r) and safe with
// spaces/parentheses inside the comm field.
inline bool ParseProcTaskStatCpuTicks(const char* stat_buf,
                                      uint64_t& ticks_out) {
  ticks_out = 0;
  if (!stat_buf) {
    return false;
  }
  const char* p = std::strrchr(stat_buf, ')');
  if (!p || !p[1]) {
    return false;
  }
  ++p;
  uint64_t total = 0;
  bool got_utime = false;
  bool got_stime = false;
  for (int field = 3; *p != '\0' && field <= 15; ++field) {
    while (*p == ' ' || *p == '\t') {
      ++p;
    }
    if (*p == '\0' || *p == '\n' || *p == '\r') {
      break;
    }
    const char* tok_start = p;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
      ++p;
    }
    if (field == 14 || field == 15) {
      char* end = nullptr;
      const unsigned long long val = std::strtoull(tok_start, &end, 10);
      if (end != p) {
        return false;
      }
      total += static_cast<uint64_t>(val);
      if (field == 14) {
        got_utime = true;
      } else {
        got_stime = true;
      }
    }
  }
  if (!got_utime || !got_stime) {
    return false;
  }
  ticks_out = total;
  return true;
}

inline bool ReadProcSelfTaskCpuTicks(int32_t tid, uint64_t& ticks_out) {
  ticks_out = 0;
#if defined(__ANDROID__) || defined(__linux__)
  if (tid <= 0) {
    return false;
  }
  char path[48];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* file = std::fopen(path, "r");
  if (!file) {
    return false;
  }
  char buf[512];
  const size_t length = std::fread(buf, 1, sizeof(buf) - 1, file);
  std::fclose(file);
  buf[length] = '\0';
  return ParseProcTaskStatCpuTicks(buf, ticks_out);
#else
  (void)tid;
  return false;
#endif
}

inline uint32_t ComputeThreadLoadPercent(uint64_t prev_ticks,
                                         uint64_t curr_ticks,
                                         uint64_t clock_ticks_per_sec,
                                         uint64_t interval_ms) {
  if (curr_ticks <= prev_ticks || clock_ticks_per_sec == 0 ||
      interval_ms == 0) {
    return 0u;
  }
  const double delta = static_cast<double>(curr_ticks - prev_ticks);
  const double denom =
      static_cast<double>(clock_ticks_per_sec) * static_cast<double>(interval_ms);
  const double pct = (delta * 100000.0) / denom;
  if (!std::isfinite(pct) || pct <= 0.0) {
    return 0u;
  }
  if (pct >= 100.0) {
    return 100u;
  }
  return static_cast<uint32_t>(pct);
}

template <typename Pred>
std::vector<int32_t> FilterAliveTids(const std::vector<int32_t>& candidate_tids,
                                     Pred&& is_alive) {
  std::vector<int32_t> result;
  result.reserve(candidate_tids.size());
  for (int32_t tid : candidate_tids) {
    if (tid <= 0) {
      continue;
    }
    if (std::find(result.begin(), result.end(), tid) != result.end()) {
      continue;
    }
    if (is_alive(tid)) {
      result.push_back(tid);
    }
  }
  return result;
}

template <typename Pred>
std::vector<int32_t> FilterActiveAdpfTids(
    const std::vector<AdpfThreadEntry>& entries, uint32_t min_load_percent,
    Pred&& is_alive) {
  std::vector<int32_t> result;
  result.reserve(entries.size());
  for (const AdpfThreadEntry& entry : entries) {
    if (entry.tid <= 0) {
      continue;
    }
    if (!entry.pinned && entry.has_load_sample &&
        entry.load_percent < min_load_percent) {
      continue;
    }
    if (std::find(result.begin(), result.end(), entry.tid) != result.end()) {
      continue;
    }
    if (is_alive(entry.tid)) {
      result.push_back(entry.tid);
    }
  }
  return result;
}

inline bool IsProcSelfTaskAlive(int32_t tid) {
#if defined(__ANDROID__) || defined(__linux__)
  if (tid <= 0) {
    return false;
  }
  char path[48];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d", tid);
  return access(path, F_OK) == 0;
#else
  (void)tid;
  return false;
#endif
}

class GuestCpuTidRegistry {
 public:
  void RegisterTid(int32_t tid) { RegisterTidInternal(tid, /*pinned=*/false); }

  // Registers a latency-critical thread (e.g. GPU Commands) that stays in the
  // ADPF boost session whenever alive, even if its CPU% dips below 35%.
  void RegisterPinnedTid(int32_t tid) {
    RegisterTidInternal(tid, /*pinned=*/true);
  }

  void UpdateTidLoad(
      int32_t tid, uint32_t load_percent,
      uint32_t min_load_percent = kAdpfActiveThreadLoadMinPercent) {
    if (tid <= 0) {
      return;
    }
    const uint32_t clamped_load = std::min<uint32_t>(load_percent, 100u);
    std::lock_guard<std::mutex> lock(mutex_);
    for (AdpfThreadEntry& entry : entries_) {
      if (entry.tid == tid) {
        const bool was_active = entry.pinned || !entry.has_load_sample ||
                                entry.load_percent >= min_load_percent;
        entry.load_percent = clamped_load;
        entry.has_load_sample = true;
        const bool now_active =
            entry.pinned || entry.load_percent >= min_load_percent;
        if (was_active != now_active) {
          generation_.fetch_add(1, std::memory_order_acq_rel);
        }
        return;
      }
    }
  }

  void UnregisterTid(int32_t tid) {
    if (tid <= 0) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(
        entries_.begin(), entries_.end(),
        [tid](const AdpfThreadEntry& entry) { return entry.tid == tid; });
    if (it != entries_.end()) {
      entries_.erase(it);
      generation_.fetch_add(1, std::memory_order_acq_rel);
    }
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!entries_.empty()) {
      entries_.clear();
      generation_.fetch_add(1, std::memory_order_acq_rel);
    }
  }

  std::vector<AdpfThreadEntry> SnapshotEntries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_;
  }

  template <typename Pred>
  std::vector<int32_t> SnapshotLiveTids(Pred&& is_alive) const {
    std::vector<int32_t> copy;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      copy.reserve(entries_.size());
      for (const AdpfThreadEntry& entry : entries_) {
        copy.push_back(entry.tid);
      }
    }
    return FilterAliveTids(copy, std::forward<Pred>(is_alive));
  }

  std::vector<int32_t> SnapshotLiveTids() const {
    return SnapshotLiveTids(IsProcSelfTaskAlive);
  }

  template <typename Pred>
  std::vector<int32_t> SnapshotActiveTids(
      Pred&& is_alive,
      uint32_t min_load_percent = kAdpfActiveThreadLoadMinPercent) const {
    std::vector<AdpfThreadEntry> copy = SnapshotEntries();
    return FilterActiveAdpfTids(copy, min_load_percent,
                                std::forward<Pred>(is_alive));
  }

  std::vector<int32_t> SnapshotActiveTids(
      uint32_t min_load_percent = kAdpfActiveThreadLoadMinPercent) const {
    return SnapshotActiveTids(IsProcSelfTaskAlive, min_load_percent);
  }

  uint64_t generation() const {
    return generation_.load(std::memory_order_acquire);
  }

 private:
  void RegisterTidInternal(int32_t tid, bool pinned) {
    if (tid <= 0) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (AdpfThreadEntry& entry : entries_) {
      if (entry.tid == tid) {
        if (pinned && !entry.pinned) {
          entry.pinned = true;
          generation_.fetch_add(1, std::memory_order_acq_rel);
        }
        return;
      }
    }
    AdpfThreadEntry entry;
    entry.tid = tid;
    entry.pinned = pinned;
    entries_.push_back(entry);
    generation_.fetch_add(1, std::memory_order_acq_rel);
  }

  mutable std::mutex mutex_;
  std::vector<AdpfThreadEntry> entries_;
  std::atomic<uint64_t> generation_{0};
};

class CpuPerformanceHintSession {
 public:
  struct Ops {
    void* (*create_session)(void* user, const int32_t* tids, size_t count,
                            int64_t target_ns) = nullptr;
    int (*set_threads)(void* user, void* session, const int32_t* tids,
                       size_t count) = nullptr;
    int (*report_actual_work)(void* user, void* session,
                              int64_t actual_duration_ns) = nullptr;
    int (*update_target_work)(void* user, void* session,
                              int64_t target_duration_ns) = nullptr;
    void (*close_session)(void* user, void* session) = nullptr;
    bool (*is_tid_alive)(void* user, int32_t tid) = nullptr;
    bool (*read_tid_cpu_ticks)(void* user, int32_t tid,
                               uint64_t& ticks_out) = nullptr;
    float (*read_thermal_headroom)(void* user) = nullptr;
    uint64_t (*now_ms)(void* user) = nullptr;
    uint64_t clock_ticks_per_sec = 0;
    uint32_t min_load_percent = kAdpfActiveThreadLoadMinPercent;
    void* user = nullptr;
  };

  static constexpr uint32_t kWarmupFrames = 5u;

  CpuPerformanceHintSession() : ops_(DefaultAndroidOps()) {}
  explicit CpuPerformanceHintSession(Ops ops) : ops_(ops) {}
  ~CpuPerformanceHintSession() { Shutdown(); }

  CpuPerformanceHintSession(const CpuPerformanceHintSession&) = delete;
  CpuPerformanceHintSession& operator=(const CpuPerformanceHintSession&) =
      delete;

  void OnFrameTick(bool enabled, uint64_t frame_duration_ns,
                   const GuestCpuTidRegistry& registry,
                   uint32_t effective_target_fps = 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled) {
      ShutdownLocked();
      failed_ = false;
      return;
    }
    if (failed_) {
      return;
    }
    if (!ops_.create_session || !ops_.report_actual_work ||
        !ops_.close_session) {
      failed_ = true;
      return;
    }

    const uint64_t now_ms = QueryNowMsLocked();
    if (ops_.read_thermal_headroom &&
        (!has_thermal_sample_ ||
         (now_ms >= last_thermal_sample_ms_ &&
          (now_ms - last_thermal_sample_ms_) >= kAdpfThermalSampleIntervalMs))) {
      cached_thermal_headroom_ = ops_.read_thermal_headroom(ops_.user);
      last_thermal_sample_ms_ = now_ms;
      has_thermal_sample_ = true;
    }
    const int64_t desired_target_ns =
        ComputeAdpfFrameTargetNs(effective_target_fps, cached_thermal_headroom_);

    if (frame_duration_ns > 0) {
      ++frame_count_;
    }

    auto is_alive = [this](int32_t tid) -> bool {
      return ops_.is_tid_alive ? ops_.is_tid_alive(ops_.user, tid)
                               : IsProcSelfTaskAlive(tid);
    };

    const bool load_sample_due =
        ops_.read_tid_cpu_ticks != nullptr && ops_.clock_ticks_per_sec > 0 &&
        (!has_load_sample_ts_ ||
         (now_ms >= last_load_sample_ms_ &&
          (now_ms - last_load_sample_ms_) >= kAdpfLoadSampleIntervalMs));

    if (!session_) {
      if (frame_count_ < kWarmupFrames) {
        return;
      }
      const uint64_t gen = registry.generation();
      std::vector<int32_t> live_tids =
          CollectActiveTidsLocked(registry, now_ms, load_sample_due, is_alive);
      if (live_tids.empty()) {
        last_generation_ = gen;
        return;
      }
      session_ = ops_.create_session(ops_.user, live_tids.data(),
                                     live_tids.size(), desired_target_ns);
      if (!session_) {
        std::vector<int32_t> retried = FilterAliveTids(live_tids, is_alive);
        if (!retried.empty() && retried.size() != live_tids.size()) {
          live_tids.swap(retried);
          session_ = ops_.create_session(ops_.user, live_tids.data(),
                                         live_tids.size(), desired_target_ns);
        }
      }
      if (!session_) {
        failed_ = true;
        return;
      }
      target_ns_ = desired_target_ns;
      active_tids_ = std::move(live_tids);
      last_generation_ = gen;
      if (frame_duration_ns > 0) {
        ReportActualWorkLocked(frame_duration_ns);
      }
      return;
    }

    const uint64_t gen = registry.generation();
    if (gen != last_generation_ || load_sample_due) {
      std::vector<int32_t> live_tids =
          CollectActiveTidsLocked(registry, now_ms, load_sample_due, is_alive);
      if (live_tids.empty()) {
        CloseSessionOnlyLocked();
        last_generation_ = gen;
        return;
      }
      if (live_tids != active_tids_) {
        if (!UpdateSessionThreadsLocked(live_tids, is_alive)) {
          CloseSessionOnlyLocked();
          live_tids =
              CollectActiveTidsLocked(registry, now_ms, false, is_alive);
          if (live_tids.empty()) {
            last_generation_ = gen;
            return;
          }
          session_ = ops_.create_session(ops_.user, live_tids.data(),
                                         live_tids.size(), desired_target_ns);
          if (!session_) {
            failed_ = true;
            return;
          }
          target_ns_ = desired_target_ns;
        }
        active_tids_ = std::move(live_tids);
      }
      last_generation_ = gen;
    }

    if (session_ && ops_.update_target_work &&
        desired_target_ns != target_ns_) {
      if (ops_.update_target_work(ops_.user, session_, desired_target_ns) ==
          0) {
        target_ns_ = desired_target_ns;
      }
    }
    if (session_ && frame_duration_ns > 0) {
      ReportActualWorkLocked(frame_duration_ns);
    }
  }

  void Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();
    failed_ = false;
  }

  bool active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ != nullptr;
  }

  int64_t target_ns() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return target_ns_;
  }

  std::vector<int32_t> active_tids() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_tids_;
  }

 private:
  uint64_t QueryNowMsLocked() const {
    if (ops_.now_ms) {
      return ops_.now_ms(ops_.user);
    }
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }

  void ReportActualWorkLocked(uint64_t frame_duration_ns) {
    const uint64_t clamped = std::min<uint64_t>(
        frame_duration_ns,
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
    ops_.report_actual_work(ops_.user, session_, static_cast<int64_t>(clamped));
  }

  template <typename Pred>
  std::vector<int32_t> CollectActiveTidsLocked(
      const GuestCpuTidRegistry& registry, uint64_t now_ms, bool sample_loads,
      Pred&& is_alive) {
    std::vector<AdpfThreadEntry> entries = registry.SnapshotEntries();
    if (sample_loads && ops_.read_tid_cpu_ticks &&
        ops_.clock_ticks_per_sec > 0) {
      const uint64_t interval_ms =
          (has_load_sample_ts_ && now_ms > last_load_sample_ms_)
              ? (now_ms - last_load_sample_ms_)
              : 0u;
      std::unordered_map<int32_t, uint64_t> next_ticks;
      next_ticks.reserve(entries.size());
      std::unordered_map<int32_t, uint32_t> next_loads;
      next_loads.reserve(entries.size());
      for (const AdpfThreadEntry& entry : entries) {
        if (entry.tid <= 0 || entry.pinned || entry.has_load_sample) {
          continue;
        }
        uint64_t curr_ticks = 0;
        if (!ops_.read_tid_cpu_ticks(ops_.user, entry.tid, curr_ticks)) {
          continue;
        }
        next_ticks[entry.tid] = curr_ticks;
        const auto prev_it = prev_cpu_ticks_.find(entry.tid);
        if (prev_it != prev_cpu_ticks_.end() && interval_ms > 0) {
          next_loads[entry.tid] = ComputeThreadLoadPercent(
              prev_it->second, curr_ticks, ops_.clock_ticks_per_sec,
              interval_ms);
        }
      }
      prev_cpu_ticks_.swap(next_ticks);
      sampled_loads_.swap(next_loads);
      last_load_sample_ms_ = now_ms;
      has_load_sample_ts_ = true;
    }

    for (AdpfThreadEntry& entry : entries) {
      if (!entry.pinned && !entry.has_load_sample) {
        const auto load_it = sampled_loads_.find(entry.tid);
        if (load_it != sampled_loads_.end()) {
          entry.load_percent = load_it->second;
          entry.has_load_sample = true;
        }
      }
    }
    return FilterActiveAdpfTids(entries, ops_.min_load_percent,
                                std::forward<Pred>(is_alive));
  }

  template <typename Pred>
  bool UpdateSessionThreadsLocked(std::vector<int32_t>& live_tids,
                                  Pred&& is_alive) {
    if (!session_ || !ops_.set_threads || live_tids.empty()) {
      return false;
    }
    if (ops_.set_threads(ops_.user, session_, live_tids.data(),
                         live_tids.size()) == 0) {
      return true;
    }
    std::vector<int32_t> retried =
        FilterAliveTids(live_tids, std::forward<Pred>(is_alive));
    if (!retried.empty() && retried.size() != live_tids.size() &&
        ops_.set_threads(ops_.user, session_, retried.data(), retried.size()) ==
            0) {
      live_tids.swap(retried);
      return true;
    }
    return false;
  }

  void CloseSessionOnlyLocked() {
    if (session_ && ops_.close_session) {
      ops_.close_session(ops_.user, session_);
    }
    session_ = nullptr;
    active_tids_.clear();
  }

  void ShutdownLocked() {
    CloseSessionOnlyLocked();
    frame_count_ = 0;
    last_generation_ = 0;
    target_ns_ = kAdpfDefault60HzTargetNs;
    last_load_sample_ms_ = 0;
    has_load_sample_ts_ = false;
    last_thermal_sample_ms_ = 0;
    has_thermal_sample_ = false;
    cached_thermal_headroom_ = -1.0f;
    prev_cpu_ticks_.clear();
    sampled_loads_.clear();
  }

  static Ops DefaultAndroidOps() {
    Ops ops;
#if defined(__ANDROID__) && !defined(XE_DISABLE_ANDROID_DLOPEN)
    struct AndroidApi {
      void* manager = nullptr;
      void* (*create)(void*, const int32_t*, size_t, int64_t) = nullptr;
      int (*set_threads)(void*, const int32_t*, size_t) = nullptr;
      int (*report_actual)(void*, int64_t) = nullptr;
      int (*update_target)(void*, int64_t) = nullptr;
      void (*close)(void*) = nullptr;
    };
    static AndroidApi api = []() -> AndroidApi {
      AndroidApi a;
      void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
      if (!lib) {
        lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
      }
      if (!lib) {
        return a;
      }
      auto get_manager = reinterpret_cast<void* (*)()>(
          dlsym(lib, "APerformanceHint_getManager"));
      a.create = reinterpret_cast<decltype(a.create)>(
          dlsym(lib, "APerformanceHint_createSession"));
      a.set_threads = reinterpret_cast<decltype(a.set_threads)>(
          dlsym(lib, "APerformanceHint_setThreads"));
      a.report_actual = reinterpret_cast<decltype(a.report_actual)>(
          dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
      a.update_target = reinterpret_cast<decltype(a.update_target)>(
          dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
      a.close = reinterpret_cast<decltype(a.close)>(
          dlsym(lib, "APerformanceHint_closeSession"));
      a.manager = get_manager ? get_manager() : nullptr;
      return a;
    }();
    if (api.manager && api.create && api.report_actual && api.close) {
      ops.user = &api;
      ops.create_session = [](void* u, const int32_t* tids, size_t count,
                              int64_t target_ns) -> void* {
        auto* a = static_cast<AndroidApi*>(u);
        return a->create(a->manager, tids, count, target_ns);
      };
      if (api.set_threads) {
        ops.set_threads = [](void* u, void* session, const int32_t* tids,
                             size_t count) -> int {
          auto* a = static_cast<AndroidApi*>(u);
          return a->set_threads(session, tids, count);
        };
      }
      ops.report_actual_work = [](void* u, void* session,
                                  int64_t actual_ns) -> int {
        auto* a = static_cast<AndroidApi*>(u);
        return a->report_actual(session, actual_ns);
      };
      if (api.update_target) {
        ops.update_target_work = [](void* u, void* session,
                                    int64_t target_ns) -> int {
          auto* a = static_cast<AndroidApi*>(u);
          return a->update_target(session, target_ns);
        };
      }
      ops.close_session = [](void* u, void* session) {
        auto* a = static_cast<AndroidApi*>(u);
        a->close(session);
      };
      ops.read_tid_cpu_ticks = [](void*, int32_t tid,
                                  uint64_t& ticks_out) -> bool {
        return ReadProcSelfTaskCpuTicks(tid, ticks_out);
      };
      ops.read_thermal_headroom = [](void*) -> float {
        return xe::ReadAndroidThermalHeadroom(10);
      };
      const long clk_tck = sysconf(_SC_CLK_TCK);
      ops.clock_ticks_per_sec =
          clk_tck > 0 ? static_cast<uint64_t>(clk_tck) : 100u;
    }
#endif
    return ops;
  }

  Ops ops_{};
  mutable std::mutex mutex_;
  void* session_ = nullptr;
  bool failed_ = false;
  uint32_t frame_count_ = 0;
  int64_t target_ns_ = kAdpfDefault60HzTargetNs;
  uint64_t last_generation_ = 0;
  uint64_t last_load_sample_ms_ = 0;
  bool has_load_sample_ts_ = false;
  uint64_t last_thermal_sample_ms_ = 0;
  bool has_thermal_sample_ = false;
  float cached_thermal_headroom_ = -1.0f;
  std::unordered_map<int32_t, uint64_t> prev_cpu_ticks_;
  std::unordered_map<int32_t, uint32_t> sampled_loads_;
  std::vector<int32_t> active_tids_;
};

// Reusable helper for APerformanceHint_setPreferPowerEfficiency (Android API 35+
// via dlsym). Returns false on host, API < 35, null session, or call failure.
using AdpfPreferPowerEfficiencyFn = int (*)(void*, bool);
using AdpfPowerEfficiencyCallbackFn = int (*)(void* user, void* session,
                                            bool enabled);

inline AdpfPreferPowerEfficiencyFn ResolveAdpfPreferPowerEfficiency() {
#if defined(__ANDROID__) && !defined(XE_DISABLE_ANDROID_DLOPEN)
  static AdpfPreferPowerEfficiencyFn fn = []() -> AdpfPreferPowerEfficiencyFn {
    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
    if (!lib) {
      lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!lib) {
      return nullptr;
    }
    return reinterpret_cast<AdpfPreferPowerEfficiencyFn>(
        dlsym(lib, "APerformanceHint_setPreferPowerEfficiency"));
  }();
  return fn;
#else
  return nullptr;
#endif
}

inline bool SetAdpfPreferPowerEfficiency(void* session, bool enabled,
                                         AdpfPowerEfficiencyCallbackFn fn,
                                         void* user) {
  if (!session || !fn) {
    return false;
  }
  return fn(user, session, enabled) == 0;
}

inline bool SetAdpfPreferPowerEfficiency(void* session, bool enabled) {
  if (!session) {
    return false;
  }
  const auto fn = ResolveAdpfPreferPowerEfficiency();
  if (!fn) {
    return false;
  }
  return fn(session, enabled) == 0;
}

// ADPF session configured with PreferPowerEfficiency (API 35+) for background
// threads such as Guest I/O*. Never opens a boost session on API < 35.
class BackgroundPowerHintSession {
 public:
  struct Ops {
    void* (*create_session)(void* user, const int32_t* tids, size_t count,
                            int64_t target_ns) = nullptr;
    int (*set_threads)(void* user, void* session, const int32_t* tids,
                       size_t count) = nullptr;
    int (*set_prefer_power_efficiency)(void* user, void* session,
                                       bool enabled) = nullptr;
    void (*close_session)(void* user, void* session) = nullptr;
    bool (*is_tid_alive)(void* user, int32_t tid) = nullptr;
    void* user = nullptr;
  };

  BackgroundPowerHintSession() : ops_(DefaultAndroidOps()) {}
  explicit BackgroundPowerHintSession(Ops ops) : ops_(ops) {}
  ~BackgroundPowerHintSession() { Shutdown(); }

  BackgroundPowerHintSession(const BackgroundPowerHintSession&) = delete;
  BackgroundPowerHintSession& operator=(const BackgroundPowerHintSession&) =
      delete;

  void SyncThreads(bool enabled, const GuestCpuTidRegistry& registry) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled) {
      ShutdownLocked();
      failed_ = false;
      return;
    }
    if (failed_) {
      return;
    }
    if (!ops_.create_session || !ops_.set_prefer_power_efficiency ||
        !ops_.close_session) {
      failed_ = true;
      return;
    }

    auto is_alive = [this](int32_t tid) -> bool {
      return ops_.is_tid_alive ? ops_.is_tid_alive(ops_.user, tid)
                               : IsProcSelfTaskAlive(tid);
    };

    const uint64_t gen = registry.generation();
    if (!session_) {
      std::vector<int32_t> live_tids = registry.SnapshotLiveTids(is_alive);
      if (live_tids.empty()) {
        return;
      }
      if (!CreatePowerEfficientSessionLocked(live_tids, is_alive, registry)) {
        failed_ = true;
        return;
      }
      active_tids_ = std::move(live_tids);
      last_generation_ = gen;
      return;
    }

    if (gen != last_generation_) {
      std::vector<int32_t> live_tids = registry.SnapshotLiveTids(is_alive);
      if (live_tids.empty()) {
        CloseSessionOnlyLocked();
        last_generation_ = gen;
        return;
      }
      if (live_tids != active_tids_) {
        bool updated = false;
        if (ops_.set_threads) {
          if (ops_.set_threads(ops_.user, session_, live_tids.data(),
                               live_tids.size()) == 0) {
            updated = true;
          } else {
            std::vector<int32_t> retried =
                registry.SnapshotLiveTids(is_alive);
            if (!retried.empty() && retried != live_tids &&
                ops_.set_threads(ops_.user, session_, retried.data(),
                                 retried.size()) == 0) {
              live_tids.swap(retried);
              updated = true;
            }
          }
        }
        if (!updated) {
          CloseSessionOnlyLocked();
          live_tids = registry.SnapshotLiveTids(is_alive);
          if (live_tids.empty()) {
            last_generation_ = gen;
            return;
          }
          if (!CreatePowerEfficientSessionLocked(live_tids, is_alive,
                                                 registry)) {
            failed_ = true;
            return;
          }
        }
        active_tids_ = std::move(live_tids);
      }
      last_generation_ = gen;
    }
  }

  void Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();
    failed_ = false;
  }

  bool active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ != nullptr;
  }

 private:
  static constexpr int64_t kBackgroundTargetNs = 16'666'667;

  template <typename Pred>
  bool CreatePowerEfficientSessionLocked(std::vector<int32_t>& live_tids,
                                         Pred&& is_alive,
                                         const GuestCpuTidRegistry& registry) {
    session_ = ops_.create_session(ops_.user, live_tids.data(),
                                   live_tids.size(), kBackgroundTargetNs);
    if (!session_) {
      std::vector<int32_t> retried = registry.SnapshotLiveTids(is_alive);
      if (!retried.empty() && retried != live_tids) {
        live_tids.swap(retried);
        session_ = ops_.create_session(ops_.user, live_tids.data(),
                                       live_tids.size(), kBackgroundTargetNs);
      }
    }
    if (!session_) {
      return false;
    }
    if (ops_.set_prefer_power_efficiency(ops_.user, session_, true) != 0) {
      CloseSessionOnlyLocked();
      return false;
    }
    return true;
  }

  void CloseSessionOnlyLocked() {
    if (session_ && ops_.close_session) {
      ops_.close_session(ops_.user, session_);
    }
    session_ = nullptr;
    active_tids_.clear();
  }

  void ShutdownLocked() {
    CloseSessionOnlyLocked();
    last_generation_ = 0;
  }

  static Ops DefaultAndroidOps() {
    Ops ops;
#if defined(__ANDROID__) && !defined(XE_DISABLE_ANDROID_DLOPEN)
    struct AndroidApi {
      void* manager = nullptr;
      void* (*create)(void*, const int32_t*, size_t, int64_t) = nullptr;
      int (*set_threads)(void*, const int32_t*, size_t) = nullptr;
      AdpfPreferPowerEfficiencyFn set_power_eff = nullptr;
      void (*close)(void*) = nullptr;
    };
    static AndroidApi api = []() -> AndroidApi {
      AndroidApi a;
      void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
      if (!lib) {
        lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
      }
      if (!lib) {
        return a;
      }
      auto get_manager = reinterpret_cast<void* (*)()>(
          dlsym(lib, "APerformanceHint_getManager"));
      a.create = reinterpret_cast<decltype(a.create)>(
          dlsym(lib, "APerformanceHint_createSession"));
      a.set_threads = reinterpret_cast<decltype(a.set_threads)>(
          dlsym(lib, "APerformanceHint_setThreads"));
      a.set_power_eff = ResolveAdpfPreferPowerEfficiency();
      a.close = reinterpret_cast<decltype(a.close)>(
          dlsym(lib, "APerformanceHint_closeSession"));
      a.manager = get_manager ? get_manager() : nullptr;
      return a;
    }();
    if (api.manager && api.create && api.set_power_eff && api.close) {
      ops.user = &api;
      ops.create_session = [](void* u, const int32_t* tids, size_t count,
                              int64_t target_ns) -> void* {
        auto* a = static_cast<AndroidApi*>(u);
        return a->create(a->manager, tids, count, target_ns);
      };
      if (api.set_threads) {
        ops.set_threads = [](void* u, void* session, const int32_t* tids,
                             size_t count) -> int {
          auto* a = static_cast<AndroidApi*>(u);
          return a->set_threads(session, tids, count);
        };
      }
      ops.set_prefer_power_efficiency = [](void* u, void* session,
                                           bool enabled) -> int {
        auto* a = static_cast<AndroidApi*>(u);
        return a->set_power_eff(session, enabled);
      };
      ops.close_session = [](void* u, void* session) {
        auto* a = static_cast<AndroidApi*>(u);
        a->close(session);
      };
    }
#endif
    return ops;
  }

  Ops ops_{};
  mutable std::mutex mutex_;
  void* session_ = nullptr;
  bool failed_ = false;
  uint64_t last_generation_ = 0;
  std::vector<int32_t> active_tids_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_ADPF_TID_REGISTRY_H_
