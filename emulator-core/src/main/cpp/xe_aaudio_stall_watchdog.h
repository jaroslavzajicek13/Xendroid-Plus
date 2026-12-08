/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xendroid+ Contributors. All rights reserved.                *
 * Ported from dfdx047/Xenolith (0085d3b71).                                  *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */
#ifndef XENDROID_XE_AAUDIO_STALL_WATCHDOG_H_
#define XENDROID_XE_AAUDIO_STALL_WATCHDOG_H_

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace xe {
namespace apu {
namespace aaudio {

struct SilentDrainResult {
  uint32_t played = 0;
  uint32_t gaps = 0;
  uint32_t granted = 0;
};

// Consumes up to `periods` queued guest blocks from the SPSC ring and grants
// one semaphore credit per period, one Release(1) call at a time.
//
// Why one credit at a time (dfdx047/Xenolith 0085d3b71):
// A batch Semaphore::Release(N) fails as a whole when current_count + N exceeds
// the semaphore's maximum_count (for example after adaptive top-ups queue more
// blocks than credits), granting 0 credits and deadlocking audio-paced guest
// titles. Releasing 1 credit per period matches AudioCallback semantics and
// guarantees credits are granted up to maximum_count.
template <typename ReleaseOneFn>
inline SilentDrainResult DrainRingAndGrantCredits(
    std::atomic<uint32_t>& ring_read,
    const std::atomic<uint32_t>& ring_write,
    uint32_t periods,
    ReleaseOneFn&& release_one) {
  SilentDrainResult result;
  const uint32_t r = ring_read.load(std::memory_order_relaxed);
  const uint32_t w = ring_write.load(std::memory_order_acquire);
  const uint32_t played = std::min(w - r, periods);
  if (played > 0) {
    ring_read.store(r + played, std::memory_order_release);
  }
  uint32_t granted = 0;
  for (uint32_t i = 0; i < periods; ++i) {
    if (release_one()) {
      ++granted;
    }
  }
  result.played = played;
  result.gaps = periods - played;
  result.granted = granted;
  return result;
}

// Pure-logic state machine for AAudioRecoveryThread stall detection, silent
// real-time guest pacing, shared-mode fallback, and exponential rebuild
// backoff (dfdx047/Xenolith 0085d3b71).
class AAudioStallWatchdog {
 public:
  static constexpr uint64_t kRebuildRetryUs = 50'000;      // 50 ms
  static constexpr uint64_t kStallTimeoutUs = 500'000;     // 500 ms
  static constexpr uint64_t kStallForgivenUs = 5'000'000;  // 5 s
  static constexpr uint64_t kStallRetryFirstUs = 1'000'000;  // 1 s
  static constexpr uint64_t kStallRetryMaxUs = 30'000'000;   // 30 s
  static constexpr uint32_t kDisconnectedTickMs = 10;
  static constexpr uint32_t kConnectedTickMs = 50;

  struct StallDecision {
    bool stalled = false;
    bool forgiven = false;
    uint64_t elapsed_ms = 0;
    uint32_t consecutive_stalls = 0;
    uint64_t retry_delay_ms = 0;
  };

  explicit AAudioStallWatchdog(uint32_t frame_frequency,
                               uint32_t channel_samples,
                               uint64_t initial_seq = 0,
                               uint64_t now_us = 0)
      : block_us_(std::max<uint64_t>(
            1, uint64_t(channel_samples) * 1'000'000ULL /
                   std::max<uint32_t>(1, frame_frequency))),
        drain_last_us_(now_us),
        seq_seen_(initial_seq),
        seq_moved_us_(now_us),
        stream_built_us_(now_us) {}

  uint64_t block_us() const { return block_us_; }
  bool disconnected() const { return disconnected_; }
  bool prefer_shared() const { return prefer_shared_; }
  uint32_t consecutive_stalls() const { return stalls_; }
  uint64_t stall_retry_us() const { return stall_retry_us_; }
  uint64_t next_rebuild_us() const { return next_rebuild_us_; }

  uint32_t WaitIntervalMs() const {
    return disconnected_ ? kDisconnectedTickMs : kConnectedTickMs;
  }

  void OnStreamOpened(bool opened, uint64_t seq, uint64_t now_us) {
    disconnected_ = !opened;
    seq_seen_ = seq;
    seq_moved_us_ = now_us;
    stream_built_us_ = now_us;
    drain_last_us_ = now_us;
    drain_owed_us_ = 0;
  }

  void OnErrorRestartCompleted(bool opened, uint64_t seq, uint64_t now_us) {
    OnStreamOpened(opened, seq, now_us);
    next_rebuild_us_ = now_us + kRebuildRetryUs;
  }

  // Computes how many guest block periods should be drained in silence at
  // `now_us`. Always advances `drain_last_us_` so paused intervals do not
  // accumulate a backlog burst on resume.
  uint32_t ConsumeSilentDrainPeriods(uint64_t now_us, bool stream_initialized,
                                     bool paused, uint32_t max_periods) {
    uint32_t periods = 0;
    if (!stream_initialized && !paused) {
      const uint64_t delta_us =
          now_us >= drain_last_us_ ? (now_us - drain_last_us_) : 0;
      drain_owed_us_ += delta_us;
      const uint64_t blocks = drain_owed_us_ / block_us_;
      drain_owed_us_ -= blocks * block_us_;
      if (blocks > 0) {
        periods = static_cast<uint32_t>(
            std::min<uint64_t>(blocks, static_cast<uint64_t>(max_periods)));
      }
    }
    drain_last_us_ = now_us;
    return periods;
  }

  bool ShouldAttemptRebuild(uint64_t now_us, bool paused) const {
    return disconnected_ && !paused && now_us >= next_rebuild_us_;
  }

  void OnDisconnectedRebuildAttempted(bool opened, uint64_t seq,
                                      uint64_t now_us) {
    OnStreamOpened(opened, seq, now_us);
    next_rebuild_us_ =
        now_us + (opened || stalls_ == 0 ? kRebuildRetryUs : stall_retry_us_);
  }

  // Evaluates whether an open stream has stalled (500 ms without advancing
  // callback_seq_ while !paused) or whether a previously stalled driver has
  // stayed healthy long enough (5 s) to forgive the backoff.
  StallDecision CheckConnectedStream(uint64_t seq, bool paused,
                                     bool was_exclusive, uint64_t now_us) {
    StallDecision decision;
    if (seq != seq_seen_ || paused) {
      seq_seen_ = seq;
      seq_moved_us_ = now_us;
      if (stalls_ > 0 && now_us >= stream_built_us_ &&
          (now_us - stream_built_us_) >= kStallForgivenUs) {
        stalls_ = 0;
        stall_retry_us_ = kStallRetryFirstUs;
        decision.forgiven = true;
      }
      return decision;
    }

    if (now_us >= seq_moved_us_ && (now_us - seq_moved_us_) >= kStallTimeoutUs) {
      ++stalls_;
      if (was_exclusive) {
        prefer_shared_ = true;
      }
      const uint64_t retry_now = stall_retry_us_;
      disconnected_ = true;
      // The blocks queued since the last callback are owed too.
      drain_last_us_ = seq_moved_us_;
      drain_owed_us_ = 0;
      next_rebuild_us_ = now_us + retry_now;
      stall_retry_us_ = std::min(stall_retry_us_ * 2, kStallRetryMaxUs);

      decision.stalled = true;
      decision.elapsed_ms = (now_us - seq_moved_us_) / 1000;
      decision.consecutive_stalls = stalls_;
      decision.retry_delay_ms = retry_now / 1000;
    }
    return decision;
  }

 private:
  const uint64_t block_us_;
  bool disconnected_ = false;
  bool prefer_shared_ = false;
  uint64_t next_rebuild_us_ = 0;
  uint64_t drain_last_us_ = 0;
  uint64_t drain_owed_us_ = 0;
  uint64_t seq_seen_ = 0;
  uint64_t seq_moved_us_ = 0;
  uint64_t stream_built_us_ = 0;
  uint32_t stalls_ = 0;
  uint64_t stall_retry_us_ = kStallRetryFirstUs;
};

}  // namespace aaudio
}  // namespace apu
}  // namespace xe

#endif  // XENDROID_XE_AAUDIO_STALL_WATCHDOG_H_
