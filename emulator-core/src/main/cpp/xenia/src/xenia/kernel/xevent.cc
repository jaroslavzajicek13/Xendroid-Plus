/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xevent.h"

#include <atomic>

#include "xenia/base/byte_stream.h"
#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/guest_scheduler.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"

namespace xe {
namespace kernel {

XEvent::XEvent(KernelState* kernel_state, bool host_object)
    : XObject(kernel_state, kObjectType, host_object) {}

XEvent::~XEvent() = default;

void XEvent::Initialize(bool manual_reset, bool initial_state) {
  assert_false(event_);

  manual_reset_ = manual_reset;
  CreateNative<X_KEVENT>();
  auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
  // Don't touch header.wait_list: SetNativePointer stashes the handle there.
  kevent->header.type = manual_reset
                            ? X_DISPATCHER_FLAGS::DISPATCHER_MANUAL_RESET_EVENT
                            : X_DISPATCHER_FLAGS::DISPATCHER_AUTO_RESET_EVENT;
  kevent->header.signal_state = initial_state ? 1 : 0;
  coop_state_.ResetTo(manual_reset, initial_state);

  if (manual_reset) {
    event_ = xe::threading::Event::CreateManualResetEvent(initial_state);
  } else {
    event_ = xe::threading::Event::CreateAutoResetEvent(initial_state);
  }
  assert_not_null(event_);
  RecordCreator();
}

void XEvent::InitializeNative(void* native_ptr,
                              const X_DISPATCH_HEADER* header) {
  assert_false(event_);

  switch (header->type) {
    case X_DISPATCHER_FLAGS::DISPATCHER_MANUAL_RESET_EVENT:
      manual_reset_ = true;
      break;
    case X_DISPATCHER_FLAGS::DISPATCHER_AUTO_RESET_EVENT:
      manual_reset_ = false;
      break;
    default:
      assert_always();
      return;
  }

  bool initial_state = header->signal_state ? true : false;
  coop_state_.ResetTo(manual_reset_, initial_state);
  if (manual_reset_) {
    event_ = xe::threading::Event::CreateManualResetEvent(initial_state);
  } else {
    event_ = xe::threading::Event::CreateAutoResetEvent(initial_state);
  }
  assert_not_null(event_);
  RecordCreator();
  SetNativePointer(memory()->HostToGuestVirtual(native_ptr), true);
}

void XEvent::RecordCreator() {
  auto* thread = XThread::GetCurrentThread();
  if (thread && thread->thread_state()) {
    creator_thread_ = thread->handle();
    creator_lr_ = uint32_t(thread->thread_state()->context()->lr);
  } else {
    creator_thread_ = 0xFFFFFFFF;  // host-side creator
    creator_lr_ = 0;
  }
}

void XEvent::RecordSetter() {
  auto* thread = XThread::GetCurrentThread();
  if (thread && thread->thread_state()) {
    last_set_thread_ = thread->handle();
    last_set_lr_ = uint32_t(thread->thread_state()->context()->lr);
  } else {
    last_set_thread_ = 0xFFFFFFFF;  // host-side setter
    last_set_lr_ = 0;
  }
  last_set_uptime_ms_ = Clock::QueryGuestUptimeMillis();

  // Boot-window signal trace: which events get set, by whom, and where each
  // was created. Lets a never-signaled event be matched against signaled
  // "cousins" from the same creation site to name the missing signaler code
  // path. Budgeted so steady-state titles aren't flooded.
  static std::atomic<int> trace_budget{6000};
  if (trace_budget.fetch_sub(1) > 0) {
    XELOGI("XEvent signal: handle={:08X} by={:08X} lr={:08X} (creator={:08X} "
           "lr={:08X})",
           handle(), last_set_thread_, last_set_lr_, creator_thread_,
           creator_lr_);
  }
}

void XEvent::SyncHostEventLocked() {
  if (!event_) {
    return;
  }
  switch (coop_state_.OnSyncHostEventForWaiter()) {
    case XEventCooperativeState::HostEventSyncOp::kSet:
      event_->Set();
      break;
    case XEventCooperativeState::HostEventSyncOp::kReset:
      event_->Reset();
      break;
    case XEventCooperativeState::HostEventSyncOp::kNone:
      break;
  }
}

void XEvent::BeginHostWait() {
  host_waiter_count_.fetch_add(1, std::memory_order_acq_rel);
  auto global_lock = global_critical_region_.Acquire();
  SyncHostEventLocked();
}

void XEvent::EndHostWait() {
  host_waiter_count_.fetch_sub(1, std::memory_order_acq_rel);
}

void XEvent::SyncFromHostEventAfterDirectSignal() {
  bool wake = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    if (!event_) {
      return;
    }
    const auto [type, state] = event_->Query();
    (void)type;
    const bool signaled = state != 0;
    coop_state_.host_event_synced = true;
    if (signaled && !coop_state_.host_signaled) {
      if (guest_object()) {
        memory()->TranslateVirtual<X_KEVENT*>(guest_object())
            ->header.signal_state = 1;
      }
      const size_t waiter_count = !manual_reset_ ? waiters_.Count() : 0;
      const auto action = coop_state_.OnSet(waiter_count);
      if (action.bump_pulse_epoch) {
        pulse_epoch_.fetch_add(1);
      }
      wake = true;
    }
  }
  if (wake) {
    WakeCooperativeWaiters();
  }
}

XObject::CooperativePollResult XEvent::TryCooperativePoll() {
  bool wake_next = false;
  CooperativePollResult result = CooperativePollResult::kUseHostWait;
  {
    auto global_lock = global_critical_region_.Acquire();
    const uint32_t host_waiters =
        host_waiter_count_.load(std::memory_order_acquire);
    XThread* self = XThread::GetCurrentFiberThread();
    const bool caller_in_waiters =
        self && self->cooperative_wait_object() == this;
    const auto action = coop_state_.TryCooperativePollLocked(
        GuestScheduler::enabled(), host_waiters, waiters_.Count(),
        caller_in_waiters);
    if (action.outcome ==
        XEventCooperativeState::CooperativePollOutcome::kUseHostWait) {
      SyncHostEventLocked();
      return CooperativePollResult::kUseHostWait;
    }
    if (action.outcome ==
        XEventCooperativeState::CooperativePollOutcome::kNotSignaled) {
      return CooperativePollResult::kNotSignaled;
    }
    if (action.clear_guest_signal && guest_object()) {
      memory()->TranslateVirtual<X_KEVENT*>(guest_object())
          ->header.signal_state = 0;
    }
    wake_next = action.wake_next_waiter;
    result = CooperativePollResult::kAcquired;
  }
  if (wake_next) {
    WakeCooperativeWaiters();
  }
  return result;
}

int32_t XEvent::Set(uint32_t priority_increment, bool wait) {
  set_priority_increment(priority_increment);
  RecordSetter();
  // KeSetEvent returns the signal state from before.
  int32_t old_signal_state;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
    old_signal_state = kevent->header.signal_state;
    kevent->header.signal_state = 1;
    const size_t waiter_count = !manual_reset_ ? waiters_.Count() : 0;
    const auto action = coop_state_.OnSet(waiter_count);
    const bool elide_host_event =
        XEventCooperativeState::ShouldElideHostEventSyscall(
            GuestScheduler::enabled(),
            host_waiter_count_.load(std::memory_order_acquire));
    if (action.signal_host_event) {
      if (elide_host_event) {
        coop_state_.host_event_synced = false;
      } else {
        event_->Set();
        coop_state_.host_event_synced = true;
      }
    }
    if (action.bump_pulse_epoch) {
      // Releases every waiter parked right now, even if the event is reset
      // before they run. Must follow signal_state under global_lock and precede
      // the wake below.
      pulse_epoch_.fetch_add(1);
    }
  }
  WakeCooperativeWaiters();
  return old_signal_state;
}

int32_t XEvent::Pulse(uint32_t priority_increment, bool wait) {
  set_priority_increment(priority_increment);
  RecordSetter();
  auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
  // KePulseEvent returns the pre-pulse signal state.
  int32_t old_signal_state;
  {
    // Check cooperative waiters inside global_critical_region_ to eliminate
    // the TOCTOU window where an auto-reset pulse could drop its signal while
    // a waiter is entering or leaving the cooperative wait queue.
    auto global_lock = global_critical_region_.Acquire();
    old_signal_state = kevent->header.signal_state;
    const size_t waiter_count = !manual_reset_ ? waiters_.Count() : 0;
    const auto action = coop_state_.OnPulse(waiter_count);
    const bool elide_host_event =
        XEventCooperativeState::ShouldElideHostEventSyscall(
            GuestScheduler::enabled(),
            host_waiter_count_.load(std::memory_order_acquire));
    if (action.set_guest_signaled) {
      kevent->header.signal_state = 1;
      if (action.signal_host_event) {
        if (elide_host_event) {
          coop_state_.host_event_synced = false;
        } else {
          event_->Set();
          coop_state_.host_event_synced = true;
        }
      }
    } else {
      if (action.pulse_host_event) {
        if (elide_host_event) {
          coop_state_.host_event_synced = false;
        } else {
          event_->Pulse();
          coop_state_.host_event_synced = true;
        }
      }
      // Pulse leaves the event reset after releasing waiters.
      kevent->header.signal_state = 0;
    }
    if (action.bump_pulse_epoch) {
      // Releases every waiter parked right now. Must follow signal_state under
      // global_lock and precede the wake below.
      pulse_epoch_.fetch_add(1);
    }
  }
  WakeCooperativeWaiters();
  return old_signal_state;
}

int32_t XEvent::Reset() {
  auto global_lock = global_critical_region_.Acquire();
  // KeResetEvent returns the signal state from before.
  auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
  const int32_t old_signal_state = kevent->header.signal_state;
  const size_t waiter_count = !manual_reset_ ? waiters_.Count() : 0;
  const auto action = coop_state_.OnReset(waiter_count);
  if (action.clear_guest_signal) {
    kevent->header.signal_state = 0;
  }
  if (action.reset_host_event) {
    if (XEventCooperativeState::ShouldElideHostEventSyscall(
            GuestScheduler::enabled(),
            host_waiter_count_.load(std::memory_order_acquire))) {
      coop_state_.host_event_synced = false;
    } else {
      event_->Reset();
      coop_state_.host_event_synced = true;
    }
  }
  return old_signal_state;
}

void XEvent::WaitCallback() {
  // Auto-reset events atomically clear on successful wait; manual stay set.
  if (!manual_reset_) {
    bool wake_next = false;
    {
      auto global_lock = global_critical_region_.Acquire();
      XThread* self = XThread::GetCurrentFiberThread();
      const bool caller_in_waiters =
          self && self->cooperative_wait_object() == this;
      const bool os_event_still_signaled =
          event_ && event_->Query().state != 0;
      const auto action = coop_state_.OnHostAutoResetConsumed(
          waiters_.Count(), caller_in_waiters, os_event_still_signaled);
      const bool elide_host_event =
          XEventCooperativeState::ShouldElideHostEventSyscall(
              GuestScheduler::enabled(),
              host_waiter_count_.load(std::memory_order_acquire));
      if (action.set_guest_signal) {
        if (guest_object()) {
          memory()->TranslateVirtual<X_KEVENT*>(guest_object())
              ->header.signal_state = 1;
        }
      } else if (action.clear_guest_signal) {
        if (guest_object()) {
          memory()->TranslateVirtual<X_KEVENT*>(guest_object())
              ->header.signal_state = 0;
        }
      }
      if (action.resync_host_event_set) {
        if (elide_host_event) {
          coop_state_.host_event_synced = false;
        } else if (event_) {
          event_->Set();
          coop_state_.host_event_synced = true;
        }
      }
      wake_next = action.wake_next_waiter;
    }
    if (wake_next) {
      WakeCooperativeWaiters();
    }
  }
}

void XEvent::SyncFromGuest() {
  if (!guest_object()) {
    return;
  }
  bool wake_waiters = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
    if (!kevent) {
      return;
    }
    const bool guest_signaled = kevent->header.signal_state ? true : false;
    if (guest_signaled == coop_state_.host_signaled) {
      return;
    }
    const bool elide_host_event =
        XEventCooperativeState::ShouldElideHostEventSyscall(
            GuestScheduler::enabled(),
            host_waiter_count_.load(std::memory_order_acquire));
    if (guest_signaled) {
      const size_t waiter_count = !manual_reset_ ? waiters_.Count() : 0;
      const auto action = coop_state_.OnSet(waiter_count);
      if (action.signal_host_event) {
        if (elide_host_event) {
          coop_state_.host_event_synced = false;
        } else {
          event_->Set();
          coop_state_.host_event_synced = true;
        }
      }
      if (action.bump_pulse_epoch) {
        // Releases every parked cooperative waiter even if the event is reset
        // before it runs; mirrors Set()/Pulse() ordering under global_lock.
        pulse_epoch_.fetch_add(1);
      }
      wake_waiters = true;
    } else {
      const size_t waiter_count = !manual_reset_ ? waiters_.Count() : 0;
      const auto action = coop_state_.OnReset(waiter_count);
      if (action.kept_for_waiter) {
        kevent->header.signal_state = 1;
      } else if (action.reset_host_event) {
        if (elide_host_event) {
          coop_state_.host_event_synced = false;
        } else {
          event_->Reset();
          coop_state_.host_event_synced = true;
        }
      }
    }
  }
  if (wake_waiters) {
    WakeCooperativeWaiters();
  }
}

void XEvent::CooperativeWaitBegin(XThread* thread) { waiters_.Add(thread); }

void XEvent::CooperativeWaitEnd(XThread* thread) {
  waiters_.Remove(thread);
  if (manual_reset_) {
    return;
  }
  bool wake_next = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    const auto action = coop_state_.OnCooperativeWaitEnd(waiters_.Count());
    if (action.clear_guest_signal && guest_object()) {
      memory()->TranslateVirtual<X_KEVENT*>(guest_object())
          ->header.signal_state = 0;
    }
    if (action.reset_host_event) {
      if (XEventCooperativeState::ShouldElideHostEventSyscall(
              GuestScheduler::enabled(),
              host_waiter_count_.load(std::memory_order_acquire))) {
        coop_state_.host_event_synced = false;
      } else if (event_) {
        event_->Reset();
        coop_state_.host_event_synced = true;
      }
    }
    wake_next = action.wake_next_waiter;
  }
  if (wake_next) {
    WakeCooperativeWaiters();
  }
}

// An auto-reset set with a parked waiter belongs to the front of the queue.
// NT wakes the first waiter directly, so a later poller must not steal it.
bool XEvent::CooperativeMayAcquire(XThread* thread) {
  return manual_reset_ || waiters_.MayAcquire(thread);
}
void XEvent::Query(uint32_t* out_type, uint32_t* out_state) {
  auto global_lock = global_critical_region_.Acquire();
  if (XEventCooperativeState::ShouldElideHostEventSyscall(
          GuestScheduler::enabled(),
          host_waiter_count_.load(std::memory_order_acquire))) {
    *out_type = manual_reset_ ? 0u : 1u;
    *out_state = coop_state_.host_signaled ? 1u : 0u;
    return;
  }
  SyncHostEventLocked();
  auto [type, state] = event_->Query();

  *out_type = type;
  *out_state = state;
}
void XEvent::Clear() { Reset(); }

bool XEvent::Save(ByteStream* stream) {
  XELOGD("XEvent {:08X} ({})", handle(), manual_reset_ ? "manual" : "auto");
  if (!SaveObject(stream)) {
    return false;
  }

  bool signaled = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    if (!coop_state_.host_event_synced ||
        coop_state_.pending_cooperative_wakes > 0) {
      signaled = coop_state_.host_signaled ||
                 coop_state_.pending_cooperative_wakes > 0;
    } else if (event_) {
      auto result = xe::threading::Wait(event_.get(), false,
                                        std::chrono::milliseconds(0));
      if (result == xe::threading::WaitResult::kSuccess) {
        signaled = true;
      } else if (result == xe::threading::WaitResult::kTimeout) {
        signaled = false;
      } else {
        assert_always();
      }

      if (signaled) {
        // Restore the event in-case it's an auto-reset.
        event_->Set();
      }
    }
  }

  stream->Write<bool>(signaled);
  stream->Write<bool>(manual_reset_);

  return true;
}

object_ref<XEvent> XEvent::Restore(KernelState* kernel_state,
                                   ByteStream* stream) {
  auto evt = new XEvent(nullptr);
  evt->kernel_state_ = kernel_state;

  evt->RestoreObject(stream);
  bool signaled = stream->Read<bool>();
  evt->manual_reset_ = stream->Read<bool>();

  if (evt->manual_reset_) {
    evt->event_ = xe::threading::Event::CreateManualResetEvent(false);
  } else {
    evt->event_ = xe::threading::Event::CreateAutoResetEvent(false);
  }
  assert_not_null(evt->event_);

  if (signaled) {
    evt->event_->Set();
  }
  evt->coop_state_.ResetTo(evt->manual_reset_, signaled);

  return object_ref<XEvent>(evt);
}

}  // namespace kernel
}  // namespace xe
