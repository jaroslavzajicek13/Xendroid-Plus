/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_GUEST_SCHEDULER_WAVE_C_LOGIC_H_
#define XENIA_KERNEL_GUEST_SCHEDULER_WAVE_C_LOGIC_H_

#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#if defined(_M_ARM64)
#include <intrin.h>
#elif defined(_M_X64)
#include <immintrin.h>
#endif
#endif

namespace xe {
namespace kernel {

// ---------------------------------------------------------------------------
// BUG-18: Direct-ready WakeForSignal target selection.
// ---------------------------------------------------------------------------

struct DirectReadyCandidate {
  int cpu_index = -1;
  int priority = 0;
  // WaitAll waiters may fail to acquire if another handle in their wait set
  // is still unsignaled, so they must not suppress waking a single/WaitAny
  // consumer on an auto-reset event.
  bool is_wait_all = false;
  // True while a fiber is in the brief window between BlockCurrentThread()
  // linking onto cpu.blocked_head and SwitchTo() saving its fiber context
  // (links.running == true). Such a fiber must be re-readied by its owning
  // CPU via repoll_now rather than unlinked from another CPU.
  bool is_running_transition = false;
  // True when this candidate matches the object's FIFO front waiter
  // (CooperativeWaiterFifo::Front()).
  bool is_fifo_preferred = false;
  // True when this candidate is a single-object waiter behind a different
  // FIFO front waiter, so CooperativeMayAcquire() would reject it anyway.
  bool is_single_wait_non_preferred = false;
};

enum class DirectReadyAction : uint8_t {
  kKeepBlocked = 0,
  kDirectReady,
  kDeferRepoll,
};

inline void SelectDirectReadyTargets(
    const DirectReadyCandidate* candidates, size_t count, bool single_waiter,
    DirectReadyAction* out_actions) noexcept {
  for (size_t i = 0; i < count; ++i) {
    out_actions[i] = DirectReadyAction::kKeepBlocked;
  }
  if (!candidates || !out_actions || count == 0) {
    return;
  }

  if (!single_waiter) {
    for (size_t i = 0; i < count; ++i) {
      out_actions[i] = candidates[i].is_running_transition
                           ? DirectReadyAction::kDeferRepoll
                           : DirectReadyAction::kDirectReady;
    }
    return;
  }

  // Auto-reset single-waiter mode (anti-thundering-herd):
  // 1. Always wake WaitAll watchers so they can re-evaluate their wait set.
  // 2. Among non-WaitAll eligible consumers, wake at most ONE:
  //    - If the FIFO front waiter is blocked here, wake it (preserving exact
  //      CooperativeWaiterFifo::MayAcquire semantics with zero deadlock).
  //    - Otherwise wake the single highest-priority eligible watcher
  //      (breaking ties in list order).
  size_t best_idx = count;
  for (size_t i = 0; i < count; ++i) {
    const auto& c = candidates[i];
    if (c.is_wait_all) {
      out_actions[i] = c.is_running_transition
                           ? DirectReadyAction::kDeferRepoll
                           : DirectReadyAction::kDirectReady;
      continue;
    }
    if (c.is_single_wait_non_preferred) {
      continue;
    }
    if (c.is_fifo_preferred) {
      best_idx = i;
      break;
    }
    if (best_idx == count || c.priority > candidates[best_idx].priority) {
      best_idx = i;
    }
  }

  // Still ensure any remaining WaitAll watchers after a fifo_preferred break
  // are woken.
  if (best_idx < count && candidates[best_idx].is_fifo_preferred) {
    for (size_t i = best_idx + 1; i < count; ++i) {
      if (candidates[i].is_wait_all) {
        out_actions[i] = candidates[i].is_running_transition
                             ? DirectReadyAction::kDeferRepoll
                             : DirectReadyAction::kDirectReady;
      }
    }
  }

  if (best_idx < count) {
    out_actions[best_idx] = candidates[best_idx].is_running_transition
                                ? DirectReadyAction::kDeferRepoll
                                : DirectReadyAction::kDirectReady;
  }
}

// ---------------------------------------------------------------------------
// BUG-18: Zero-timeout idle wait skip and adaptive pre-futex spin-wait.
// ---------------------------------------------------------------------------

inline constexpr bool ShouldSkipZeroTimeoutIdleWait(
    uint64_t sleep_ms) noexcept {
  return sleep_ms == 0;
}

// Hot-wake cadence threshold (150 us ~= 6.7k+ wakes/s, covering GoW1 13.5k/s
// and RoF 8.5k/s) and bounded spin duration (20 us) before entering a kernel
// futex sleep in GuestScheduler::RunLoop.
inline constexpr uint64_t kAdaptiveSpinHotIntervalUs = 150;
inline constexpr uint64_t kAdaptiveSpinBudgetUs = 20;

struct AdaptivePreFutexSpinState {
  uint64_t last_wake_tick = 0;
  uint64_t last_wake_interval_ticks = UINT64_MAX;

  void Reset() noexcept {
    last_wake_tick = 0;
    last_wake_interval_ticks = UINT64_MAX;
  }

  void RecordWake(uint64_t now_tick) noexcept {
    if (last_wake_tick != 0 && now_tick >= last_wake_tick) {
      last_wake_interval_ticks = now_tick - last_wake_tick;
    } else {
      last_wake_interval_ticks = UINT64_MAX;
    }
    last_wake_tick = now_tick;
  }

  bool ShouldSpin(uint64_t now_tick,
                  uint64_t hot_interval_ticks) const noexcept {
    if (last_wake_tick == 0 || hot_interval_ticks == 0 ||
        now_tick < last_wake_tick) {
      return false;
    }
    const uint64_t since_last_wake = now_tick - last_wake_tick;
    return last_wake_interval_ticks < hot_interval_ticks &&
           since_last_wake < hot_interval_ticks;
  }
};

inline void AdaptiveSpinPauseHint() noexcept {
#if defined(__aarch64__) || defined(_M_ARM64)
#if defined(_MSC_VER)
  __yield();
#else
  __asm__ __volatile__("yield" ::: "memory");
#endif
#elif defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
  _mm_pause();
#else
  __builtin_ia32_pause();
#endif
#else
  std::this_thread::yield();
#endif
}

// ---------------------------------------------------------------------------
// BUG-18: WakeCpu no-phantom-latch routing & IdleWaitOnFiber exit recheck.
// ---------------------------------------------------------------------------

enum class WakeCpuAction : uint8_t {
  kNone = 0,
  kNotifyIdleWaiter,
  kSetReadyEvent,
};

inline constexpr WakeCpuAction ChooseWakeCpuAction(
    bool idle_waiting, bool has_ready_event) noexcept {
  if (idle_waiting) {
    return WakeCpuAction::kNotifyIdleWaiter;
  }
  if (has_ready_event) {
    return WakeCpuAction::kSetReadyEvent;
  }
  return WakeCpuAction::kNone;
}

inline constexpr bool IdleWaitExitShouldYield(bool woken_early, bool can_wait,
                                              uint32_t ready_summary,
                                              bool repoll_now,
                                              bool stop_world_requested,
                                              bool shutting_down) noexcept {
  return woken_early || !can_wait || ready_summary != 0 || repoll_now ||
         stop_world_requested || shutting_down;
}

// ---------------------------------------------------------------------------
// BUG-18: XEvent cooperative state machine (Pulse TOCTOU + Set/Reset race).
// Guarded by XEvent::global_critical_region_.
// ---------------------------------------------------------------------------

struct XEventCooperativeState {
  bool manual_reset = false;
  bool host_signaled = false;
  uint32_t pending_cooperative_wakes = 0;
  bool reset_deferred = false;
  // Mirrors whether the underlying OS Event matches |host_signaled|. When
  // GuestScheduler is enabled and host_waiter_count == 0, Set/Reset/Pulse
  // skip event_->Set()/Reset() syscalls and set host_event_synced = false;
  // any host waiter arriving later syncs event_ on demand under the lock.
  bool host_event_synced = true;

  struct SetAction {
    bool bump_pulse_epoch = false;
    bool signal_host_event = false;
  };

  struct PulseAction {
    bool set_guest_signaled = false;
    bool signal_host_event = false;
    bool pulse_host_event = false;
    bool bump_pulse_epoch = false;
  };

  struct ResetAction {
    bool clear_guest_signal = false;
    bool reset_host_event = false;
    bool kept_for_waiter = false;
  };

  struct ConsumeAction {
    bool clear_guest_signal = false;
    bool resync_host_event_set = false;
    bool wake_next_waiter = false;
  };

  struct HostConsumeAction {
    bool clear_guest_signal = false;
    bool set_guest_signal = false;
    bool resync_host_event_set = false;
    bool wake_next_waiter = false;
  };

  struct WaitEndAction {
    bool clear_guest_signal = false;
    bool reset_host_event = false;
    bool wake_next_waiter = false;
  };

  enum class HostEventSyncOp : uint8_t {
    kNone = 0,
    kSet,
    kReset,
  };

  enum class CooperativePollOutcome : uint8_t {
    kUseHostWait = 0,
    kNotSignaled,
    kAcquired,
  };

  struct CooperativePollAction {
    CooperativePollOutcome outcome = CooperativePollOutcome::kUseHostWait;
    bool clear_guest_signal = false;
    bool wake_next_waiter = false;
  };

  static constexpr bool ShouldElideHostEventSyscall(
      bool scheduler_enabled, uint32_t host_waiter_count) noexcept {
    return scheduler_enabled && host_waiter_count == 0;
  }

  void ResetTo(bool is_manual_reset, bool initial_signaled) noexcept {
    manual_reset = is_manual_reset;
    host_signaled = initial_signaled;
    pending_cooperative_wakes = 0;
    reset_deferred = false;
    host_event_synced = true;
  }

  HostEventSyncOp OnSyncHostEventForWaiter() noexcept {
    if (host_event_synced) {
      return HostEventSyncOp::kNone;
    }
    host_event_synced = true;
    return host_signaled ? HostEventSyncOp::kSet : HostEventSyncOp::kReset;
  }

  CooperativePollAction TryCooperativePollLocked(
      bool scheduler_enabled, uint32_t host_waiter_count, size_t waiters_count,
      bool caller_in_waiters) noexcept {
    if (!ShouldElideHostEventSyscall(scheduler_enabled, host_waiter_count)) {
      return {CooperativePollOutcome::kUseHostWait, false, false};
    }
    if (!host_signaled) {
      return {CooperativePollOutcome::kNotSignaled, false, false};
    }
    if (manual_reset) {
      return {CooperativePollOutcome::kAcquired, false, false};
    }
    const auto consume = OnAutoResetConsumed(waiters_count, caller_in_waiters);
    host_event_synced = false;
    return {CooperativePollOutcome::kAcquired, consume.clear_guest_signal,
            consume.wake_next_waiter};
  }

  SetAction OnSet(size_t cooperative_waiter_count) noexcept {
    host_signaled = true;
    if (manual_reset) {
      pending_cooperative_wakes = 0;
      reset_deferred = false;
      return {true, true};
    }
    if (cooperative_waiter_count > 0 &&
        pending_cooperative_wakes < cooperative_waiter_count) {
      ++pending_cooperative_wakes;
    }
    reset_deferred = false;
    return {false, true};
  }

  PulseAction OnPulse(size_t cooperative_waiter_count) noexcept {
    if (!manual_reset && cooperative_waiter_count > 0) {
      host_signaled = true;
      if (pending_cooperative_wakes < cooperative_waiter_count) {
        ++pending_cooperative_wakes;
      }
      reset_deferred = true;
      return {true, true, false, false};
    }
    host_signaled = false;
    pending_cooperative_wakes = 0;
    reset_deferred = false;
    return {false, false, true, manual_reset};
  }

  ResetAction OnReset(size_t cooperative_waiter_count) noexcept {
    if (!manual_reset && host_signaled && pending_cooperative_wakes > 0 &&
        cooperative_waiter_count > 0) {
      // A parked cooperative waiter already owns this auto-reset signal; keep
      // host_signaled true until that waiter consumes it, and clear it if all
      // waiters leave without consuming.
      reset_deferred = true;
      return {false, false, true};
    }
    host_signaled = false;
    pending_cooperative_wakes = 0;
    reset_deferred = false;
    return {true, true, false};
  }

  ConsumeAction OnAutoResetConsumed(size_t waiters_count,
                                    bool caller_in_waiters) noexcept {
    if (manual_reset) {
      return {false, false, false};
    }
    if (pending_cooperative_wakes > 0) {
      --pending_cooperative_wakes;
    }
    const size_t other_waiters =
        (caller_in_waiters && waiters_count > 0) ? (waiters_count - 1)
                                                 : waiters_count;
    if (pending_cooperative_wakes > 0 && other_waiters > 0) {
      host_signaled = true;
      return {false, true, !caller_in_waiters};
    }
    pending_cooperative_wakes = 0;
    reset_deferred = false;
    host_signaled = false;
    return {true, false, false};
  }

  HostConsumeAction OnHostAutoResetConsumed(
      size_t waiters_count, bool caller_in_waiters,
      bool os_event_still_signaled) noexcept {
    if (manual_reset) {
      return {};
    }
    const size_t other_waiters =
        (caller_in_waiters && waiters_count > 0) ? (waiters_count - 1)
                                                 : waiters_count;
    if (os_event_still_signaled) {
      // A concurrent Set()/Pulse() re-signaled the OS event after this waiter's
      // Wait() consumed the prior signal and before WaitCallback() acquired
      // global_critical_region_. Preserve that live signal and mark
      // host_event_synced = true so SyncHostEventLocked() never wipes it.
      if (pending_cooperative_wakes > 0) {
        --pending_cooperative_wakes;
      }
      if (other_waiters > 0 && pending_cooperative_wakes == 0) {
        pending_cooperative_wakes = 1;
      } else if (pending_cooperative_wakes > other_waiters) {
        pending_cooperative_wakes = static_cast<uint32_t>(other_waiters);
      }
      host_signaled = true;
      host_event_synced = true;
      return {false, true, false, !caller_in_waiters && other_waiters > 0};
    }
    const auto consume = OnAutoResetConsumed(waiters_count, caller_in_waiters);
    if (consume.clear_guest_signal) {
      // OS auto-reset event is already unsignaled and host_signaled is false.
      host_event_synced = true;
    }
    return {consume.clear_guest_signal, false, consume.resync_host_event_set,
            consume.wake_next_waiter};
  }

  WaitEndAction OnCooperativeWaitEnd(size_t remaining_waiters) noexcept {
    if (manual_reset) {
      return {false, false, false};
    }
    if (remaining_waiters == 0) {
      if (reset_deferred && pending_cooperative_wakes > 0) {
        host_signaled = false;
        pending_cooperative_wakes = 0;
        reset_deferred = false;
        return {true, true, false};
      }
      pending_cooperative_wakes = 0;
      reset_deferred = false;
      return {false, false, false};
    }
    if (pending_cooperative_wakes > remaining_waiters) {
      pending_cooperative_wakes = static_cast<uint32_t>(remaining_waiters);
    }
    if (host_signaled || pending_cooperative_wakes > 0) {
      return {false, false, true};
    }
    return {false, false, false};
  }
};

// ---------------------------------------------------------------------------
// BUG-17: KeSetCurrentStackPointers host stack depth reentry threshold.
// ---------------------------------------------------------------------------

// Only trigger PrepareForReentry() + Reenter() (longjmp / DWARF exception
// unwind) once consumed host stack depth reaches 64 KB on the active fiber or
// thread stack, protecting against host stack overflow while avoiding unwind
// overhead on 99%+ of shallow guest fiber switches.
inline constexpr size_t kFiberReentryStackThresholdBytes = 64u * 1024u;

inline constexpr bool ShouldReenterForFiberStackSwitch(
    uintptr_t stack_top, uintptr_t current_sp,
    size_t threshold_bytes = kFiberReentryStackThresholdBytes) noexcept {
  if (stack_top == 0 || current_sp == 0 || current_sp >= stack_top) {
    return true;
  }
  return (stack_top - current_sp) >= threshold_bytes;
}

// ---------------------------------------------------------------------------
// BUG-17: NtYieldExecution fast-path predicate (C++ & A64 inline mirror).
// ---------------------------------------------------------------------------

inline constexpr bool CanFastNoYieldExecution(
    bool scheduler_enabled, bool on_dispatch_fiber, uint32_t yield_sleep_us,
    bool terminate_pending, bool kernel_apc_deliverable, bool preempted,
    uint32_t suspend_count, uint8_t preempt_requested, uint32_t ready_summary,
    bool repoll_now, bool stop_world_requested) noexcept {
  return scheduler_enabled && on_dispatch_fiber && yield_sleep_us == 0 &&
         !terminate_pending && !kernel_apc_deliverable && !preempted &&
         suspend_count == 0 && preempt_requested == 0 && ready_summary == 0 &&
         !repoll_now && !stop_world_requested;
}

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_GUEST_SCHEDULER_WAVE_C_LOGIC_H_
