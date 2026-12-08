/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XEVENT_H_
#define XENIA_KERNEL_XEVENT_H_

#include "xenia/base/mutex.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/guest_scheduler_wave_c_logic.h"
#include "xenia/kernel/xobject.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

// https://www.nirsoft.net/kernel_struct/vista/KEVENT.html
struct X_KEVENT {
  X_DISPATCH_HEADER header;
};
static_assert_size(X_KEVENT, 0x10);

class XEvent : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Event;

  explicit XEvent(KernelState* kernel_state, bool host_object = false);
  ~XEvent() override;

  void Initialize(bool manual_reset, bool initial_state);
  void InitializeNative(void* native_ptr, const X_DISPATCH_HEADER* header);

  int32_t Set(uint32_t priority_increment, bool wait);
  // Diagnostics: who last signaled this event (guest thread handle + lr,
  // guest uptime ms). Read by the long-wait reporter in XObject::Wait.
  uint32_t last_set_thread() const { return last_set_thread_; }
  uint32_t last_set_lr() const { return last_set_lr_; }
  uint32_t last_set_uptime_ms() const { return last_set_uptime_ms_; }
  // Diagnostics: who created this event (guest thread handle + lr). A
  // never-signaled event's creator names the subsystem that owns it.
  uint32_t creator_thread() const { return creator_thread_; }
  uint32_t creator_lr() const { return creator_lr_; }
  // Public so XObject::SignalAndWait (which signals the host handle directly,
  // bypassing Set()) can keep the setter bookkeeping accurate.
  void RecordSetter();
  int32_t Pulse(uint32_t priority_increment, bool wait);
  int32_t Reset();
  void Query(uint32_t* out_type, uint32_t* out_state);
  void Clear();

  bool Save(ByteStream* stream) override;
  static object_ref<XEvent> Restore(KernelState* kernel_state,
                                    ByteStream* stream);

  uint32_t cooperative_pulse_epoch() const override {
    return pulse_epoch_.load();
  }
  bool wake_single_waiter_on_signal() const override { return !manual_reset_; }
  XThread* CooperativePreferredWaiter() const override {
    return manual_reset_ ? nullptr : waiters_.Front();
  }
  // Reconciles host_signaled_ after host-path XObject::SignalAndWait signaled
  // event_ directly without going through XEvent::Set().
  void SyncFromHostEventAfterDirectSignal();
  CooperativePollResult TryCooperativePoll() override;
  void BeginHostWait() override;
  void EndHostWait() override;

 protected:
  xe::threading::WaitHandle* GetWaitHandle() override { return event_.get(); }
  void WaitCallback() override;
  void SyncFromGuest() override;

  void CooperativeWaitBegin(XThread* thread) override;
  void CooperativeWaitEnd(XThread* thread) override;
  bool CooperativeMayAcquire(XThread* thread) override;

 private:
  void RecordCreator();
  // Synchronizes event_ to coop_state_.host_signaled when a non-fiber host
  // waiter or Query/Save arrives after elided Set/Reset calls. Caller holds
  // global_critical_region_.
  void SyncHostEventLocked();

  bool manual_reset_ = false;
  uint32_t last_set_thread_ = 0;
  uint32_t last_set_lr_ = 0;
  uint32_t last_set_uptime_ms_ = 0;
  uint32_t creator_thread_ = 0;
  uint32_t creator_lr_ = 0;
  std::unique_ptr<xe::threading::Event> event_;
  // Guards the guest header, the mirror below and the host event together, so
  // a reconcile never samples a kernel write half done. A private mutex would
  // deadlock, since SyncFromGuest runs under the global region and a header
  // access can fault into the watch handler, which takes it too.
  xe::global_critical_region global_critical_region_;
  // Last signal_state this kernel wrote and cooperative auto-reset handoff
  // state, so SyncFromGuest can tell a guest write from ours and concurrent
  // Reset/Pulse cannot drop a parked waiter's wake. Guarded by
  // global_critical_region_.
  XEventCooperativeState coop_state_;
  // Parked cooperative waiters, so Pulse knows one will consume a set.
  CooperativeWaiterFifo waiters_;
  std::atomic<uint32_t> pulse_epoch_{0};
  // Count of non-fiber host threads (and WaitAll polls) currently using
  // |event_|. When 0 under GuestScheduler, Set/Reset/Pulse elide event_
  // syscalls and synchronize on demand in BeginHostWait().
  std::atomic<uint32_t> host_waiter_count_{0};
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XEVENT_H_
