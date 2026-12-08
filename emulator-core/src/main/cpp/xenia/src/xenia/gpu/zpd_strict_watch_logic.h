/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_ZPD_STRICT_WATCH_LOGIC_H_
#define XENIA_GPU_ZPD_STRICT_WATCH_LOGIC_H_

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace xe::gpu {

// Decision returned by ZpdStrictReadWatchState for retiring a pending strict
// ZPD (occlusion query) report handle (BUG-19).
enum class StrictZpdRetireReason : uint8_t {
  kDefer = 0,
  kCpuReadObserved = 1,
  kWatchArmFailed = 2,
  kIdleTimeout = 3,
  kSameSlotReuse = 4,
};

// Page-aligned 4 KiB physical memory range covering a strict ZPD report record
// (may span two consecutive 4 KiB pages when a record straddles a boundary).
struct StrictZpdWatchRange {
  bool valid = false;
  uint32_t page_base = 0;
  uint32_t page_length = 0;
  uint32_t page_first = 0;
  uint32_t page_last = 0;

  constexpr bool operator==(const StrictZpdWatchRange& other) const noexcept {
    return valid == other.valid && page_base == other.page_base &&
           page_length == other.page_length && page_first == other.page_first &&
           page_last == other.page_last;
  }
  constexpr bool operator!=(const StrictZpdWatchRange& other) const noexcept {
    return !(*this == other);
  }
};

// Action plan emitted by ZpdStrictReadWatchState::PrepareArm so the caller can
// apply Memory::DisarmPhysicalReadWatches (always first, in case ranges
// partially overlap across a 4 KiB boundary) followed by
// Memory::EnablePhysicalMemoryAccessCallbacks after watched_range_ is already
// published.
struct StrictZpdArmPlan {
  StrictZpdWatchRange disarm_previous{};
  StrictZpdWatchRange arm{};
  bool should_enable_watch = false;
  bool same_page_as_previous = false;
  bool previous_read_observed = false;
};

// Anti-deadlock continuous idle threshold for strict ZPD pending retire
// (covers guest reads through unwatched aliases).
inline constexpr uint64_t kDefaultStrictZpdIdleTimeoutNs = 2'000'000ull;

inline constexpr uint32_t kStrictZpdPhysicalMemoryMask = 0x1FFFFFFFu;
inline constexpr uint32_t kStrictZpdPageShift = 12u;
inline constexpr uint32_t kStrictZpdPageSize = 1u << kStrictZpdPageShift;

inline constexpr StrictZpdWatchRange ComputeStrictZpdWatchRange(
    uint32_t phys_addr, uint32_t length_bytes) noexcept {
  const uint32_t start = phys_addr & kStrictZpdPhysicalMemoryMask;
  if (phys_addr == 0u || start == 0u || length_bytes == 0u) {
    return {};
  }
  const uint64_t end_inclusive = std::min<uint64_t>(
      uint64_t(start) + uint64_t(length_bytes) - 1ull,
      uint64_t(kStrictZpdPhysicalMemoryMask));
  const uint32_t page_first = start >> kStrictZpdPageShift;
  const uint32_t page_last =
      static_cast<uint32_t>(end_inclusive >> kStrictZpdPageShift);
  const uint32_t page_base = page_first << kStrictZpdPageShift;
  const uint32_t page_length =
      (page_last - page_first + 1u) << kStrictZpdPageShift;
  return StrictZpdWatchRange{true, page_base, page_length, page_first,
                             page_last};
}

// Lock-free, signal-safe read-watch state for on-demand strict ZPD retirement.
//
// Threading contract:
// - All mutators/evaluators except OnPhysicalMemoryRead() are called solely by
//   the GPU command processor thread.
// - OnPhysicalMemoryRead() executes inside the guest CPU fault handler under
//   Memory's global critical region. It touches ONLY always-lock-free atomics
//   (zero mutexes, zero heap allocations, zero syscalls).
class ZpdStrictReadWatchState {
 public:
  static constexpr uint32_t kGenBits = 29u;
  static constexpr uint32_t kPageBits = 17u;
  static constexpr uint32_t kPageFirstShift = kGenBits;
  static constexpr uint32_t kPageLastShift = kGenBits + kPageBits;
  static constexpr uint32_t kArmedShift = kGenBits + kPageBits + kPageBits;
  static constexpr uint32_t kGenMask32 = (uint32_t{1} << kGenBits) - 1u;
  static constexpr uint64_t kGenMask64 = (uint64_t{1} << kGenBits) - 1u;
  static constexpr uint64_t kPageMask64 = (uint64_t{1} << kPageBits) - 1u;
  static constexpr uint32_t kMaxGenerationLag = uint32_t{1} << (kGenBits - 2u);

  static_assert(kArmedShift == 63u, "Packed watch range must fit in 64 bits");
  static_assert(
      (kStrictZpdPhysicalMemoryMask >> kStrictZpdPageShift) <= kPageMask64,
      "17-bit page index must span full 512 MiB Xbox 360 physical memory");
  static_assert(std::atomic<uint64_t>::is_always_lock_free,
                "watched_range_ must be lock-free for fault handler safety");
  static_assert(
      std::atomic<uint32_t>::is_always_lock_free,
      "read_observed_generation_ must be lock-free for fault handler safety");

  static constexpr bool IsGenerationNewer(uint32_t candidate,
                                          uint32_t current) noexcept {
    candidate &= kGenMask32;
    current &= kGenMask32;
    if (candidate == 0u) {
      return false;
    }
    if (current == 0u) {
      return true;
    }
    const uint32_t diff = (candidate - current) & kGenMask32;
    return diff != 0u && diff < (uint32_t{1} << (kGenBits - 1u));
  }

  static constexpr bool ShouldAdvanceStaleObservedGeneration(
      uint32_t active_gen, uint32_t observed_gen) noexcept {
    active_gen &= kGenMask32;
    observed_gen &= kGenMask32;
    if (active_gen == 0u || observed_gen == 0u) {
      return false;
    }
    const uint32_t diff = (active_gen - observed_gen) & kGenMask32;
    return diff >= kMaxGenerationLag;
  }

  // Signal-safe fault-handler entrypoint. Returns true if [physical_address_start,
  // physical_address_start + length) overlaps the currently armed ZPD watch range.
  bool OnPhysicalMemoryRead(uint32_t physical_address_start,
                            uint32_t length) noexcept {
    if (length == 0u) {
      return false;
    }
    const uint64_t packed = watched_range_.load(std::memory_order_acquire);
    if ((packed >> kArmedShift) == 0u) {
      return false;
    }
    const uint32_t gen = static_cast<uint32_t>(packed & kGenMask64);
    if (gen == 0u) {
      return false;
    }
    const uint32_t watch_first =
        static_cast<uint32_t>((packed >> kPageFirstShift) & kPageMask64);
    const uint32_t watch_last =
        static_cast<uint32_t>((packed >> kPageLastShift) & kPageMask64);

    const uint32_t fault_start =
        physical_address_start & kStrictZpdPhysicalMemoryMask;
    const uint64_t fault_end_inclusive = std::min<uint64_t>(
        uint64_t(fault_start) + uint64_t(length) - 1ull,
        uint64_t(kStrictZpdPhysicalMemoryMask));
    const uint32_t fault_first = fault_start >> kStrictZpdPageShift;
    const uint32_t fault_last =
        static_cast<uint32_t>(fault_end_inclusive >> kStrictZpdPageShift);

    if (fault_last < watch_first || fault_first > watch_last) {
      return false;
    }

    // Advance read_observed_generation_ monotonically so a delayed fault thread
    // carrying an older generation can never overwrite a newer arm's observation.
    uint32_t observed =
        read_observed_generation_.load(std::memory_order_acquire);
    while (IsGenerationNewer(gen, observed)) {
      if (read_observed_generation_.compare_exchange_weak(
              observed, gen, std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        break;
      }
    }
    return true;
  }

  // Publishes the new watched range before the caller enables OS page
  // protection (zero TOCTOU window).
  StrictZpdArmPlan PrepareArm(uint32_t report_record_base,
                              uint32_t record_size_bytes,
                              bool callback_registered) noexcept {
    StrictZpdArmPlan plan{};
    const StrictZpdWatchRange new_range =
        ComputeStrictZpdWatchRange(report_record_base, record_size_bytes);
    if (!callback_registered || !new_range.valid) {
      plan.disarm_previous = Disarm();
      watch_arm_failed_ = true;
      return plan;
    }

    const bool prev_read = HasObservedCpuRead();
    plan.same_page_as_previous = armed_ && armed_range_ == new_range;
    if (armed_ && armed_range_.valid && !plan.same_page_as_previous) {
      plan.disarm_previous = armed_range_;
    }

    const uint32_t prev_generation = active_generation_;
    active_generation_ = NextGeneration(active_generation_);
    uint32_t observed =
        read_observed_generation_.load(std::memory_order_acquire);
    if (prev_generation != 0u &&
        ShouldAdvanceStaleObservedGeneration(active_generation_, observed)) {
      // Keep read_observed_generation_ within the forward half-window of
      // IsGenerationNewer so 2^28 consecutive unread arms can never wrap past
      // a stale observation and suppress future fault recording (P2-1).
      while (ShouldAdvanceStaleObservedGeneration(active_generation_,
                                                  observed)) {
        if (read_observed_generation_.compare_exchange_weak(
                observed, prev_generation, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
          observed = prev_generation;
          break;
        }
      }
    }
    if (active_generation_ == observed) {
      active_generation_ = NextGeneration(active_generation_);
    }

    const uint64_t packed =
        (uint64_t{1} << kArmedShift) |
        (uint64_t(new_range.page_last) << kPageLastShift) |
        (uint64_t(new_range.page_first) << kPageFirstShift) |
        uint64_t(active_generation_);
    watched_range_.store(packed, std::memory_order_release);

    armed_ = true;
    watch_arm_failed_ = false;
    armed_range_ = new_range;
    ResetIdleTimer();

    plan.arm = new_range;
    plan.should_enable_watch = true;
    plan.previous_read_observed = prev_read;
    return plan;
  }

  // Clears the atomic watch descriptor and returns the previously armed range
  // (if any) so the caller can invoke Memory::DisarmPhysicalReadWatches.
  StrictZpdWatchRange Disarm() noexcept {
    watched_range_.store(0u, std::memory_order_release);
    const StrictZpdWatchRange previous =
        armed_ ? armed_range_ : StrictZpdWatchRange{};
    armed_ = false;
    watch_arm_failed_ = false;
    armed_range_ = {};
    ResetIdleTimer();
    return previous;
  }

  bool HasObservedCpuRead() const noexcept {
    return active_generation_ != 0u &&
           read_observed_generation_.load(std::memory_order_acquire) ==
               active_generation_;
  }

  void ResetIdleTimer() noexcept {
    idle_wait_active_ = false;
    idle_wait_start_ns_ = 0u;
  }

  bool is_armed() const noexcept { return armed_; }
  bool watch_arm_failed() const noexcept { return watch_arm_failed_; }
  uint32_t active_generation() const noexcept { return active_generation_; }
  StrictZpdWatchRange armed_range() const noexcept {
    return armed_ ? armed_range_ : StrictZpdWatchRange{};
  }

  // Evaluation at active execution boundaries (OnPrimaryBufferEnd /
  // EndSubmission): retires immediately if a guest CPU read fault was already
  // observed or the watch could not be armed, without touching the idle timer.
  StrictZpdRetireReason EvaluateActiveRetire(
      bool has_pending_retire) const noexcept {
    if (!has_pending_retire) {
      return StrictZpdRetireReason::kDefer;
    }
    if (watch_arm_failed_ || !armed_) {
      return StrictZpdRetireReason::kWatchArmFailed;
    }
    if (HasObservedCpuRead()) {
      return StrictZpdRetireReason::kCpuReadObserved;
    }
    return StrictZpdRetireReason::kDefer;
  }

  // Evaluation at idle wait boundaries (PrepareForWait / WorkerThreadMain idle
  // loop) and same-slot reuse checks.
  StrictZpdRetireReason EvaluateIdleRetire(
      bool has_pending_retire, uint64_t now_ns, bool same_slot_reuse,
      uint64_t idle_timeout_ns = kDefaultStrictZpdIdleTimeoutNs) noexcept {
    if (!has_pending_retire) {
      ResetIdleTimer();
      return StrictZpdRetireReason::kDefer;
    }
    if (same_slot_reuse) {
      return StrictZpdRetireReason::kSameSlotReuse;
    }
    if (watch_arm_failed_ || !armed_) {
      return StrictZpdRetireReason::kWatchArmFailed;
    }
    if (HasObservedCpuRead()) {
      return StrictZpdRetireReason::kCpuReadObserved;
    }
    if (!idle_wait_active_) {
      idle_wait_active_ = true;
      idle_wait_start_ns_ = now_ns;
      return StrictZpdRetireReason::kDefer;
    }
    if (now_ns >= idle_wait_start_ns_ &&
        (now_ns - idle_wait_start_ns_) >= idle_timeout_ns) {
      return StrictZpdRetireReason::kIdleTimeout;
    }
    return StrictZpdRetireReason::kDefer;
  }

 private:
  static constexpr uint32_t NextGeneration(uint32_t gen) noexcept {
    const uint32_t next = (gen + 1u) & kGenMask32;
    return next == 0u ? 1u : next;
  }

  // Packed descriptor: [63]=armed, [62:46]=page_last, [45:29]=page_first,
  // [28:0]=generation (non-zero when armed).
  std::atomic<uint64_t> watched_range_{0u};
  std::atomic<uint32_t> read_observed_generation_{0u};

  // GPU command-processor-thread-only fields.
  uint32_t active_generation_ = 0u;
  StrictZpdWatchRange armed_range_{};
  bool armed_ = false;
  bool watch_arm_failed_ = false;
  bool idle_wait_active_ = false;
  uint64_t idle_wait_start_ns_ = 0u;
};

}  // namespace xe::gpu

#endif  // XENIA_GPU_ZPD_STRICT_WATCH_LOGIC_H_
