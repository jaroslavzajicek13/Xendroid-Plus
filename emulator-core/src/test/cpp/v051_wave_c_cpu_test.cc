// SPDX-License-Identifier: BSD-3-Clause
// Unit & TSan concurrency stress tests for v0.5.1 Wave C CPU / Kernel:
// - BUG-18: Direct-ready WakeForSignal (single-waiter auto-reset FIFO/priority,
//   WaitAll safety, running-transition safety), zero-timeout Wait(0ms) skip,
//   adaptive pre-futex spin-wait, WakeCpu else-if no-phantom-latch + TSan
//   lost-wakeup stress, XEvent::Pulse TOCTOU & Set/Reset race stress.
// - BUG-17: XEvent host-waiter syscall elision & on-demand sync TSan stress,
//   RtlEnterCriticalSection same-CPU zero-spin, KeSetCurrentStackPointers 64 KB
//   stack-depth reentry threshold, NtYieldExecution fast-path & A64 inline
//   ARMv8.0-A baseline contracts.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define XENIA_KERNEL_GUEST_SCHEDULER_PURE_LOGIC_ONLY 1
#include "xenia/cpu/backend/a64/a64_hle_sync_layout.h"
#include "xenia/kernel/guest_scheduler.h"
#include "xenia/kernel/guest_scheduler_wave_c_logic.h"
#include "xenia/kernel/xboxkrnl/critical_section_spin.h"

namespace {

#define WAVE_C_CHECK(cond)                                                  \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "v051_wave_c_cpu_test FAILED (%s:%d): %s\n",     \
                   __FILE__, __LINE__, #cond);                              \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

namespace fs = std::filesystem;
using namespace xe::kernel;

std::string NormalizeNewlines(std::string s) {
  s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
  return s;
}

std::string ReadSourceText(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  WAVE_C_CHECK(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  return NormalizeNewlines(ss.str());
}

std::string ExtractFunctionBody(const std::string& text,
                                const std::string& signature_anchor) {
  const size_t pos = text.find(signature_anchor);
  WAVE_C_CHECK(pos != std::string::npos);
  const size_t open = text.find('{', pos);
  WAVE_C_CHECK(open != std::string::npos);
  int depth = 0;
  for (size_t i = open; i < text.size(); ++i) {
    if (text[i] == '{') {
      ++depth;
    } else if (text[i] == '}') {
      if (--depth == 0) {
        return text.substr(open, i - open + 1);
      }
    }
  }
  WAVE_C_CHECK(false);
  return {};
}

// 1. Direct-ready selection in WakeForSignal (BUG-18).
void TestDirectReadySelection() {
  // (a) Broadcast mode (manual-reset event / semaphore / mutant):
  //     all off-CPU watchers go direct-ready; running transition defers to
  //     repoll_now so no other CPU touches an unsaved fiber stack.
  {
    const std::array<DirectReadyCandidate, 3> cands = {{
        {0, 8, false, false, false, false},
        {1, 16, false, true, false, false},
        {2, 12, true, false, false, false},
    }};
    std::array<DirectReadyAction, 3> actions{};
    SelectDirectReadyTargets(cands.data(), cands.size(),
                             /*single_waiter=*/false, actions.data());
    WAVE_C_CHECK(actions[0] == DirectReadyAction::kDirectReady);
    WAVE_C_CHECK(actions[1] == DirectReadyAction::kDeferRepoll);
    WAVE_C_CHECK(actions[2] == DirectReadyAction::kDirectReady);
  }

  // (b) Auto-reset single-waiter (no FIFO front — e.g. WaitAny): wakes ONLY
  //     the single highest-priority waiter (anti-thundering-herd).
  {
    const std::array<DirectReadyCandidate, 4> cands = {{
        {0, 8, false, false, false, false},
        {1, 16, false, false, false, false},
        {2, 16, false, false, false, false},  // tie: earlier index wins
        {3, 12, false, false, false, false},
    }};
    std::array<DirectReadyAction, 4> actions{};
    SelectDirectReadyTargets(cands.data(), cands.size(),
                             /*single_waiter=*/true, actions.data());
    WAVE_C_CHECK(actions[0] == DirectReadyAction::kKeepBlocked);
    WAVE_C_CHECK(actions[1] == DirectReadyAction::kDirectReady);
    WAVE_C_CHECK(actions[2] == DirectReadyAction::kKeepBlocked);
    WAVE_C_CHECK(actions[3] == DirectReadyAction::kKeepBlocked);
  }

  // (c) Auto-reset with FIFO front waiter: must wake FIFO front even if a
  //     higher-priority single-waiter is queued behind it, because
  //     CooperativeMayAcquire() only permits the FIFO front.
  {
    const std::array<DirectReadyCandidate, 3> cands = {{
        {0, 20, false, false, false, /*is_single_wait_non_preferred=*/true},
        {1, 8, false, false, /*is_fifo_preferred=*/true, false},
        {2, 18, false, false, false, /*is_single_wait_non_preferred=*/true},
    }};
    std::array<DirectReadyAction, 3> actions{};
    SelectDirectReadyTargets(cands.data(), cands.size(),
                             /*single_waiter=*/true, actions.data());
    WAVE_C_CHECK(actions[0] == DirectReadyAction::kKeepBlocked);
    WAVE_C_CHECK(actions[1] == DirectReadyAction::kDirectReady);
    WAVE_C_CHECK(actions[2] == DirectReadyAction::kKeepBlocked);
  }

  // (d) Auto-reset with WaitAll + FIFO front: WaitAll watchers before AND
  //     after the FIFO front are still woken so WaitAll never stalls, while
  //     only the single FIFO consumer is woken among single/WaitAny waiters.
  {
    const std::array<DirectReadyCandidate, 4> cands = {{
        {0, 10, /*is_wait_all=*/true, false, false, false},
        {1, 8, false, false, /*is_fifo_preferred=*/true, false},
        {2, 14, false, false, false, /*is_single_wait_non_preferred=*/true},
        {3, 12, /*is_wait_all=*/true, /*is_running_transition=*/true, false,
         false},
    }};
    std::array<DirectReadyAction, 4> actions{};
    SelectDirectReadyTargets(cands.data(), cands.size(),
                             /*single_waiter=*/true, actions.data());
    WAVE_C_CHECK(actions[0] == DirectReadyAction::kDirectReady);
    WAVE_C_CHECK(actions[1] == DirectReadyAction::kDirectReady);
    WAVE_C_CHECK(actions[2] == DirectReadyAction::kKeepBlocked);
    WAVE_C_CHECK(actions[3] == DirectReadyAction::kDeferRepoll);
  }

  // (e) Auto-reset where selected consumer is mid-transition (links.running):
  //     defers to repoll_now instead of direct-readying an active fiber.
  {
    const std::array<DirectReadyCandidate, 2> cands = {{
        {0, 15, false, /*is_running_transition=*/true, true, false},
        {1, 20, false, false, false, true},
    }};
    std::array<DirectReadyAction, 2> actions{};
    SelectDirectReadyTargets(cands.data(), cands.size(),
                             /*single_waiter=*/true, actions.data());
    WAVE_C_CHECK(actions[0] == DirectReadyAction::kDeferRepoll);
    WAVE_C_CHECK(actions[1] == DirectReadyAction::kKeepBlocked);
  }

  // (f) Auto-reset where FIFO front is already running/ready (not blocked)
  //     and only non-preferred single waiters are blocked -> wake none.
  {
    const std::array<DirectReadyCandidate, 2> cands = {{
        {0, 10, false, false, false, true},
        {1, 14, false, false, false, true},
    }};
    std::array<DirectReadyAction, 2> actions{};
    SelectDirectReadyTargets(cands.data(), cands.size(),
                             /*single_waiter=*/true, actions.data());
    WAVE_C_CHECK(actions[0] == DirectReadyAction::kKeepBlocked);
    WAVE_C_CHECK(actions[1] == DirectReadyAction::kKeepBlocked);
  }
}

// 2. Skip Wait(0ms) and adaptive pre-futex spin-wait (BUG-18).
void TestZeroTimeoutSkipAndAdaptiveSpin() {
  WAVE_C_CHECK(ShouldSkipZeroTimeoutIdleWait(0));
  WAVE_C_CHECK(!ShouldSkipZeroTimeoutIdleWait(1));
  WAVE_C_CHECK(!ShouldSkipZeroTimeoutIdleWait(64));

  // Assume 10 ticks/us -> 150 us hot threshold = 1500 ticks.
  constexpr uint64_t kHotTicks = kAdaptiveSpinHotIntervalUs * 10;
  AdaptivePreFutexSpinState spin;

  // Cold state never spins.
  WAVE_C_CHECK(!spin.ShouldSpin(10000, kHotTicks));

  // Single wake from idle has no prior interval -> does not spin yet.
  spin.RecordWake(10000);
  WAVE_C_CHECK(!spin.ShouldSpin(10050, kHotTicks));

  // Second wake 200 us later (>= 150 us) -> still cold, does not spin.
  spin.RecordWake(12000);
  WAVE_C_CHECK(!spin.ShouldSpin(12050, kHotTicks));

  // Third wake 80 us later (< 150 us, GoW1/RoF cadence) -> spins when parking
  // promptly (30 us after wake).
  spin.RecordWake(12800);
  WAVE_C_CHECK(spin.ShouldSpin(13100, kHotTicks));

  // Same state after going idle >= 150 us -> stops spinning to save power.
  WAVE_C_CHECK(!spin.ShouldSpin(12800 + kHotTicks, kHotTicks));
  WAVE_C_CHECK(!spin.ShouldSpin(12800 + kHotTicks + 500, kHotTicks));

  // Reset clears history cleanly (e.g. after pause/resume).
  spin.Reset();
  WAVE_C_CHECK(!spin.ShouldSpin(13200, kHotTicks));
}

// 3. WakeCpu no-phantom-latch + IdleWaitOnFiber TSan race stress (BUG-18).
void TestWakeCpuNoPhantomLatchAndTsanStress() {
  // Pure routing truth table.
  WAVE_C_CHECK(ChooseWakeCpuAction(/*idle_waiting=*/true,
                                   /*has_ready_event=*/true) ==
               WakeCpuAction::kNotifyIdleWaiter);
  WAVE_C_CHECK(ChooseWakeCpuAction(/*idle_waiting=*/true,
                                   /*has_ready_event=*/false) ==
               WakeCpuAction::kNotifyIdleWaiter);
  WAVE_C_CHECK(ChooseWakeCpuAction(/*idle_waiting=*/false,
                                   /*has_ready_event=*/true) ==
               WakeCpuAction::kSetReadyEvent);
  WAVE_C_CHECK(ChooseWakeCpuAction(/*idle_waiting=*/false,
                                   /*has_ready_event=*/false) ==
               WakeCpuAction::kNone);

  // IdleWaitExitShouldYield truth table.
  WAVE_C_CHECK(!IdleWaitExitShouldYield(false, true, 0, false, false, false));
  WAVE_C_CHECK(IdleWaitExitShouldYield(true, true, 0, false, false, false));
  WAVE_C_CHECK(IdleWaitExitShouldYield(false, false, 0, false, false, false));
  WAVE_C_CHECK(IdleWaitExitShouldYield(false, true, 1u, false, false, false));
  WAVE_C_CHECK(IdleWaitExitShouldYield(false, true, 0, true, false, false));
  WAVE_C_CHECK(IdleWaitExitShouldYield(false, true, 0, false, true, false));
  WAVE_C_CHECK(IdleWaitExitShouldYield(false, true, 0, false, false, true));

  // Multi-threaded TSan stress: exact mirror of WakeCpu + IdleWaitOnFiber +
  // RunLoop park handshake. Verifies:
  //   (a) zero ready_event latches while idle_waiting == true;
  //   (b) zero lost wakeups across racing timeout vs WakeCpu;
  //   (c) zero TSan data races.
  struct MockCpu {
    std::mutex sched_lock;
    InterruptibleIdleWaiter idle_waiter;
    std::mutex ready_event_mutex;
    std::condition_variable ready_event_cv;
    bool ready_event_signaled = false;
    std::atomic<uint32_t> ready_summary{0};
    std::atomic<bool> repoll_now{false};
    std::atomic<bool> idle_waiting{false};
    std::atomic<bool> parked{false};
    std::atomic<uint64_t> idle_wakes_delivered{0};
    std::atomic<uint64_t> ready_event_sets_while_idle_waiting{0};

    void SetReadyEvent() {
      {
        std::lock_guard<std::mutex> lk(ready_event_mutex);
        ready_event_signaled = true;
      }
      ready_event_cv.notify_one();
    }

    bool WaitReadyEventMs(uint32_t ms) {
      std::unique_lock<std::mutex> lk(ready_event_mutex);
      const bool ok = ready_event_cv.wait_for(
          lk, std::chrono::milliseconds(ms),
          [this]() { return ready_event_signaled; });
      if (ok) {
        ready_event_signaled = false;
      }
      return ok;
    }

    void WakeCpu() {
      const bool iw = idle_waiting.load(std::memory_order_seq_cst);
      switch (ChooseWakeCpuAction(iw, /*has_ready_event=*/true)) {
        case WakeCpuAction::kNotifyIdleWaiter:
          idle_waiter.Notify();
          break;
        case WakeCpuAction::kSetReadyEvent:
          SetReadyEvent();
          break;
        case WakeCpuAction::kNone:
          break;
      }
    }
  };

  MockCpu cpu;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> items_produced{0};
  std::atomic<uint64_t> items_consumed{0};

  constexpr uint64_t kTargetItems = 2500;

  // Producer thread: enqueues work under sched_lock and calls WakeCpu() if
  // parked, alternating rapid bursts with microsecond pauses to hit the
  // IdleWaitOnFiber exit window repeatedly.
  std::thread producer([&]() {
    for (uint64_t i = 0; i < kTargetItems; ++i) {
      {
        std::lock_guard<std::mutex> lk(cpu.sched_lock);
        cpu.ready_summary.store(1u, std::memory_order_seq_cst);
      }
      items_produced.fetch_add(1, std::memory_order_release);
      if (cpu.parked.load(std::memory_order_seq_cst)) {
        cpu.WakeCpu();
      }
      // Wait for consumer to drain this item before next iteration.
      uint32_t spins = 0;
      while (cpu.ready_summary.load(std::memory_order_acquire) != 0) {
        if (++spins > 200) {
          std::this_thread::yield();
        }
      }
    }
    stop.store(true, std::memory_order_seq_cst);
    cpu.WakeCpu();
  });

  // Consumer (dispatch CPU) thread: alternates IdleWaitOnFiber and RunLoop
  // park, checking that no work is ever stranded and no phantom ready_event
  // latch happens while idle_waiting is strictly owned.
  std::thread consumer([&]() {
    uint64_t iter = 0;
    while (true) {
      bool drained = false;
      {
        std::lock_guard<std::mutex> lk(cpu.sched_lock);
        if (cpu.ready_summary.load(std::memory_order_relaxed) != 0) {
          cpu.ready_summary.store(0, std::memory_order_relaxed);
          drained = true;
        }
      }
      if (drained) {
        items_consumed.fetch_add(1, std::memory_order_release);
        continue;
      }
      if (stop.load(std::memory_order_seq_cst) &&
          cpu.ready_summary.load(std::memory_order_seq_cst) == 0) {
        break;
      }

      if ((iter++ & 1u) == 0) {
        // Simulate IdleWaitOnFiber(10 us).
        cpu.idle_waiter.Reset();
        cpu.idle_waiting.store(true, std::memory_order_seq_cst);
        cpu.parked.store(true, std::memory_order_seq_cst);
        bool can_wait = false;
        {
          std::lock_guard<std::mutex> lk(cpu.sched_lock);
          can_wait = cpu.ready_summary.load(std::memory_order_relaxed) == 0 &&
                     !cpu.repoll_now.load(std::memory_order_relaxed) &&
                     !stop.load(std::memory_order_acquire);
        }
        bool woken_early = false;
        if (can_wait) {
          woken_early = cpu.idle_waiter.WaitForMicros(10);
        }
        cpu.parked.store(false, std::memory_order_seq_cst);
        cpu.idle_waiting.store(false, std::memory_order_seq_cst);
        if (IdleWaitExitShouldYield(
                woken_early, can_wait,
                cpu.ready_summary.load(std::memory_order_seq_cst),
                cpu.repoll_now.load(std::memory_order_seq_cst), false,
                stop.load(std::memory_order_seq_cst))) {
          cpu.idle_wakes_delivered.fetch_add(1, std::memory_order_relaxed);
        }
      } else {
        // Simulate RunLoop park on ready_event.
        cpu.parked.store(true, std::memory_order_seq_cst);
        bool have_work = false;
        {
          std::lock_guard<std::mutex> lk(cpu.sched_lock);
          have_work = cpu.ready_summary.load(std::memory_order_relaxed) != 0 ||
                      cpu.repoll_now.load(std::memory_order_relaxed) ||
                      stop.load(std::memory_order_acquire);
        }
        if (have_work) {
          cpu.parked.store(false, std::memory_order_seq_cst);
          continue;
        }
        // Bounded safety timeout so a lost wakeup fails loudly instead of
        // hanging CI.
        const bool signaled = cpu.WaitReadyEventMs(2000);
        cpu.parked.store(false, std::memory_order_seq_cst);
        WAVE_C_CHECK(signaled || stop.load(std::memory_order_acquire));
      }
    }
  });

  producer.join();
  consumer.join();
  WAVE_C_CHECK(items_produced.load() == kTargetItems);
  WAVE_C_CHECK(items_consumed.load() == kTargetItems);

  // Verify deterministic no-phantom-latch: waking while idle_waiting == true
  // must notify idle_waiter and leave ready_event completely unsignaled.
  {
    MockCpu solo;
    solo.idle_waiter.Reset();
    solo.idle_waiting.store(true, std::memory_order_seq_cst);
    solo.WakeCpu();
    solo.idle_waiting.store(false, std::memory_order_seq_cst);
    WAVE_C_CHECK(solo.idle_waiter.WaitForMicros(0));
    WAVE_C_CHECK(!solo.WaitReadyEventMs(1));
  }
}

// 4. XEvent::Pulse TOCTOU & Set/Reset concurrent race (BUG-18).
void TestXEventCooperativeStateAndTsanStress() {
  // (a) Deterministic state-machine unit tests.
  {
    XEventCooperativeState st;
    st.ResetTo(/*is_manual_reset=*/false, /*initial_signaled=*/false);

    // Pulse with 0 waiters leaves event reset.
    auto p0 = st.OnPulse(0);
    WAVE_C_CHECK(!p0.set_guest_signaled && p0.pulse_host_event &&
                 !p0.bump_pulse_epoch && !st.host_signaled);

    // Pulse with 1 cooperative waiter delivers as signaled with deferred reset.
    auto p1 = st.OnPulse(1);
    WAVE_C_CHECK(p1.set_guest_signaled && p1.signal_host_event &&
                 !p1.pulse_host_event && st.host_signaled &&
                 st.pending_cooperative_wakes == 1 && st.reset_deferred);

    // Concurrent Reset() before waiter consumes must NOT drop host_signaled!
    auto r1 = st.OnReset(1);
    WAVE_C_CHECK(r1.kept_for_waiter && !r1.clear_guest_signal &&
                 !r1.reset_host_event && st.host_signaled);

    // Waiter consumes -> clears signal cleanly.
    auto c1 = st.OnAutoResetConsumed(/*waiters_count=*/1,
                                     /*caller_in_waiters=*/true);
    WAVE_C_CHECK(c1.clear_guest_signal && !c1.resync_host_event_set &&
                 !st.host_signaled && st.pending_cooperative_wakes == 0);

    // Waiter leaves -> nothing extra to wake or reset.
    auto e1 = st.OnCooperativeWaitEnd(0);
    WAVE_C_CHECK(!e1.clear_guest_signal && !e1.reset_host_event &&
                 !e1.wake_next_waiter);
  }

  // (b) Pulse with 1 waiter that exits via APC/timeout without consuming ->
  //     deferred reset clears host_signaled when last waiter leaves.
  {
    XEventCooperativeState st;
    st.ResetTo(false, false);
    auto p = st.OnPulse(1);
    WAVE_C_CHECK(p.set_guest_signaled && st.host_signaled);
    auto e = st.OnCooperativeWaitEnd(0);
    WAVE_C_CHECK(e.clear_guest_signal && e.reset_host_event &&
                 !st.host_signaled && st.pending_cooperative_wakes == 0);
  }

  // (c) Set() with 0 waiters followed by Reset() clears normally.
  {
    XEventCooperativeState st;
    st.ResetTo(false, false);
    auto s = st.OnSet(0);
    WAVE_C_CHECK(s.signal_host_event && !s.bump_pulse_epoch &&
                 st.host_signaled && st.pending_cooperative_wakes == 0);
    auto r = st.OnReset(0);
    WAVE_C_CHECK(r.clear_guest_signal && r.reset_host_event &&
                 !r.kept_for_waiter && !st.host_signaled);
  }

  // (d) Double Set() with 2 waiters -> waiter 1 consumes, waiter 2 still gets
  //     the second signal and is woken when waiter 1 leaves.
  {
    XEventCooperativeState st;
    st.ResetTo(false, false);
    st.OnSet(2);
    st.OnSet(2);
    WAVE_C_CHECK(st.pending_cooperative_wakes == 2 && st.host_signaled);
    auto c1 = st.OnAutoResetConsumed(2, true);
    WAVE_C_CHECK(!c1.clear_guest_signal && c1.resync_host_event_set &&
                 st.host_signaled && st.pending_cooperative_wakes == 1);
    auto e1 = st.OnCooperativeWaitEnd(1);
    WAVE_C_CHECK(e1.wake_next_waiter && st.host_signaled);
    auto c2 = st.OnAutoResetConsumed(1, true);
    WAVE_C_CHECK(c2.clear_guest_signal && !st.host_signaled &&
                 st.pending_cooperative_wakes == 0);
  }

  // (e) Manual-reset Set() and Pulse() bump pulse_epoch_.
  {
    XEventCooperativeState st;
    st.ResetTo(true, false);
    auto s = st.OnSet(3);
    WAVE_C_CHECK(s.bump_pulse_epoch && st.host_signaled);
    auto p = st.OnPulse(3);
    WAVE_C_CHECK(p.bump_pulse_epoch && p.pulse_host_event && !st.host_signaled);
  }

  // (f) Multi-threaded TSan stress: Pulse() + concurrent Reset() vs parked
  //     auto-reset cooperative waiter (models the RoF f:8 boot race!).
  struct MockAutoEvent {
    std::mutex global_lock;
    std::mutex waiters_lock;
    std::deque<int> waiters;
    XEventCooperativeState state;
    std::condition_variable cv;
    uint32_t guest_signal_state = 0;

    MockAutoEvent() { state.ResetTo(false, false); }

    size_t WaiterCount() {
      std::lock_guard<std::mutex> lk(waiters_lock);
      return waiters.size();
    }

    bool MayAcquire(int id) {
      std::lock_guard<std::mutex> lk(waiters_lock);
      return waiters.empty() || waiters.front() == id;
    }

    void WaitBegin(int id) {
      std::lock_guard<std::mutex> lk(waiters_lock);
      waiters.push_back(id);
    }

    void WaitEnd(int id) {
      {
        std::lock_guard<std::mutex> lk(waiters_lock);
        auto it = std::find(waiters.begin(), waiters.end(), id);
        if (it != waiters.end()) {
          waiters.erase(it);
        }
      }
      bool wake = false;
      {
        std::lock_guard<std::mutex> gl(global_lock);
        const auto action = state.OnCooperativeWaitEnd(WaiterCount());
        if (action.clear_guest_signal) {
          guest_signal_state = 0;
        }
        wake = action.wake_next_waiter;
      }
      if (wake) {
        cv.notify_all();
      }
    }

    void Pulse() {
      {
        std::lock_guard<std::mutex> gl(global_lock);
        const auto action = state.OnPulse(WaiterCount());
        guest_signal_state = action.set_guest_signaled ? 1u : 0u;
      }
      cv.notify_all();
    }

    void Set() {
      {
        std::lock_guard<std::mutex> gl(global_lock);
        guest_signal_state = 1u;
        state.OnSet(WaiterCount());
      }
      cv.notify_all();
    }

    void Reset() {
      std::lock_guard<std::mutex> gl(global_lock);
      const auto action = state.OnReset(WaiterCount());
      if (action.clear_guest_signal) {
        guest_signal_state = 0u;
      }
    }

    void WaitConsume(int id) {
      WaitBegin(id);
      std::unique_lock<std::mutex> gl(global_lock);
      const bool ok = cv.wait_for(gl, std::chrono::seconds(2), [&]() {
        if (!MayAcquire(id) || !state.host_signaled) {
          return false;
        }
        const auto action = state.OnAutoResetConsumed(WaiterCount(), true);
        if (action.clear_guest_signal) {
          guest_signal_state = 0u;
        }
        return true;
      });
      gl.unlock();
      WAVE_C_CHECK(ok);
      WaitEnd(id);
    }
  };

  MockAutoEvent ev;
  constexpr int kRounds = 1500;
  std::atomic<int> consumed{0};
  std::atomic<bool> waiter_entered{false};

  std::thread consumer([&]() {
    for (int i = 0; i < kRounds; ++i) {
      // Enter wait, notify producer we are registered or racing entry, and
      // block until Pulse/Set delivers our wake.
      ev.WaitBegin(1);
      waiter_entered.store(true, std::memory_order_release);
      std::unique_lock<std::mutex> gl(ev.global_lock);
      const bool ok = ev.cv.wait_for(gl, std::chrono::seconds(2), [&]() {
        if (!ev.MayAcquire(1) || !ev.state.host_signaled) {
          return false;
        }
        const auto action = ev.state.OnAutoResetConsumed(ev.WaiterCount(), true);
        if (action.clear_guest_signal) {
          ev.guest_signal_state = 0u;
        }
        return true;
      });
      gl.unlock();
      WAVE_C_CHECK(ok);
      waiter_entered.store(false, std::memory_order_release);
      ev.WaitEnd(1);
      consumed.fetch_add(1, std::memory_order_release);
    }
  });

  std::thread producer([&]() {
    for (int i = 0; i < kRounds; ++i) {
      while (!waiter_entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      if ((i & 1) == 0) {
        ev.Pulse();
      } else {
        ev.Set();
        // Immediate concurrent Reset() racing the waking waiter must never
        // drop the delivered auto-reset wake!
        ev.Reset();
      }
      while (consumed.load(std::memory_order_acquire) <= i) {
        std::this_thread::yield();
      }
    }
  });

  producer.join();
  consumer.join();
  WAVE_C_CHECK(consumed.load() == kRounds);
}

// 5. Source contracts for BUG-18.
void TestWaveCBug18SourceContracts(const fs::path& cpp_dir) {
  const fs::path xenia = cpp_dir / "xenia/src/xenia";

  // xevent.cc: Pulse checks waiters_.Count() INSIDE global_critical_region_.
  const std::string xevent_cc = ReadSourceText(xenia / "kernel/xevent.cc");
  const std::string pulse_body =
      ExtractFunctionBody(xevent_cc, "int32_t XEvent::Pulse(");
  const size_t lock_pos = pulse_body.find("global_critical_region_.Acquire()");
  const size_t waiters_pos = pulse_body.find("waiters_.Count()");
  WAVE_C_CHECK(lock_pos != std::string::npos);
  WAVE_C_CHECK(waiters_pos != std::string::npos);
  WAVE_C_CHECK(lock_pos < waiters_pos);
  WAVE_C_CHECK(pulse_body.find("waiters_.HasWaiters()") == std::string::npos);

  const std::string reset_body =
      ExtractFunctionBody(xevent_cc, "int32_t XEvent::Reset(");
  WAVE_C_CHECK(reset_body.find("coop_state_.OnReset(") != std::string::npos);

  // guest_scheduler.cc: direct-ready WakeForSignal, skip Wait(0ms), adaptive
  // pre-futex spin, WakeCpu else-if routing, IdleWaitOnFiber exit recheck.
  const std::string sched_cc =
      ReadSourceText(xenia / "kernel/guest_scheduler.cc");
  const std::string wake_sig_body =
      ExtractFunctionBody(sched_cc, "void GuestScheduler::WakeForSignal(");
  WAVE_C_CHECK(wake_sig_body.find("SelectDirectReadyTargets(") !=
               std::string::npos);
  WAVE_C_CHECK(wake_sig_body.find("UnlinkLocked(src.blocked_head") !=
               std::string::npos);
  WAVE_C_CHECK(wake_sig_body.find("LinkReadyLocked(cpus_[target]") !=
               std::string::npos);

  const std::string wake_cpu_body =
      ExtractFunctionBody(sched_cc, "void GuestScheduler::WakeCpu(");
  WAVE_C_CHECK(wake_cpu_body.find("ChooseWakeCpuAction(") != std::string::npos);

  const std::string idle_wait_body =
      ExtractFunctionBody(sched_cc, "bool GuestScheduler::IdleWaitOnFiber(");
  WAVE_C_CHECK(idle_wait_body.find("IdleWaitExitShouldYield(") !=
               std::string::npos);

  const std::string run_loop_body =
      ExtractFunctionBody(sched_cc, "void GuestScheduler::RunLoop(");
  WAVE_C_CHECK(run_loop_body.find("ShouldSkipZeroTimeoutIdleWait(sleep_ms)") !=
               std::string::npos);
  WAVE_C_CHECK(run_loop_body.find("AdaptivePreFutexSpinState") !=
               std::string::npos);
}

// 6. XEvent syscall elision & on-demand host-waiter sync + TSan stress (BUG-17).
void TestXEventSyscallElisionAndTsanStress() {
  // (a) Deterministic elision & on-demand sync rules.
  WAVE_C_CHECK(XEventCooperativeState::ShouldElideHostEventSyscall(true, 0));
  WAVE_C_CHECK(!XEventCooperativeState::ShouldElideHostEventSyscall(true, 1));
  WAVE_C_CHECK(!XEventCooperativeState::ShouldElideHostEventSyscall(false, 0));

  {
    XEventCooperativeState st;
    st.ResetTo(/*is_manual_reset=*/false, /*initial_signaled=*/false);
    WAVE_C_CHECK(st.host_event_synced);
    WAVE_C_CHECK(st.OnSyncHostEventForWaiter() ==
                 XEventCooperativeState::HostEventSyncOp::kNone);

    // Cooperative Set() with 0 host waiters skips syscall and marks unsynced.
    st.OnSet(0);
    st.host_event_synced = false;
    // Cooperative poll consumes without syscall when host_waiter_count == 0.
    auto poll1 = st.TryCooperativePollLocked(true, 0, 0, false);
    WAVE_C_CHECK(poll1.outcome ==
                 XEventCooperativeState::CooperativePollOutcome::kAcquired);
    WAVE_C_CHECK(poll1.clear_guest_signal && !st.host_signaled &&
                 !st.host_event_synced);

    // Second poll sees unsignaled without syscall.
    auto poll2 = st.TryCooperativePollLocked(true, 0, 0, false);
    WAVE_C_CHECK(poll2.outcome ==
                 XEventCooperativeState::CooperativePollOutcome::kNotSignaled);

    // Set() while elided, then a host waiter arrives -> OnSync returns kSet!
    st.OnSet(0);
    st.host_event_synced = false;
    WAVE_C_CHECK(st.OnSyncHostEventForWaiter() ==
                 XEventCooperativeState::HostEventSyncOp::kSet);
    WAVE_C_CHECK(st.host_event_synced);

    // With host_waiter_count > 0, TryCooperativePollLocked delegates to host
    // event so cooperative and host waiters cannot double-acquire auto-reset.
    auto poll3 = st.TryCooperativePollLocked(true, 1, 0, false);
    WAVE_C_CHECK(poll3.outcome ==
                 XEventCooperativeState::CooperativePollOutcome::kUseHostWait);

    // Elided Reset() followed by host waiter -> OnSync returns kReset!
    st.OnReset(0);
    st.host_event_synced = false;
    WAVE_C_CHECK(st.OnSyncHostEventForWaiter() ==
                 XEventCooperativeState::HostEventSyncOp::kReset);
    WAVE_C_CHECK(st.host_event_synced);
  }

  // (b) Manual-reset cooperative poll stays signaled on repeated acquires.
  {
    XEventCooperativeState st;
    st.ResetTo(/*is_manual_reset=*/true, /*initial_signaled=*/false);
    st.OnSet(0);
    st.host_event_synced = false;
    auto p1 = st.TryCooperativePollLocked(true, 0, 0, false);
    auto p2 = st.TryCooperativePollLocked(true, 0, 0, false);
    WAVE_C_CHECK(p1.outcome ==
                 XEventCooperativeState::CooperativePollOutcome::kAcquired);
    WAVE_C_CHECK(p2.outcome ==
                 XEventCooperativeState::CooperativePollOutcome::kAcquired);
    WAVE_C_CHECK(!p1.clear_guest_signal && st.host_signaled);
  }

  // (c) Multi-threaded TSan stress: producer + cooperative fiber consumer +
  //     intermittent host waiter racing on an auto-reset event.
  struct MockElidedAutoEvent {
    std::mutex global_lock;
    XEventCooperativeState state;
    std::atomic<uint32_t> host_waiter_count{0};

    // Simulated OS auto-reset event (separate mutex to verify lock order).
    std::mutex os_event_mutex;
    std::condition_variable os_event_cv;
    bool os_event_signaled = false;
    std::atomic<uint64_t> os_syscalls{0};

    // Cooperative wakeup cv.
    std::condition_variable coop_cv;

    MockElidedAutoEvent() { state.ResetTo(false, false); }

    void OsSet() {
      os_syscalls.fetch_add(1, std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> lk(os_event_mutex);
        os_event_signaled = true;
      }
      os_event_cv.notify_one();
    }

    void OsReset() {
      os_syscalls.fetch_add(1, std::memory_order_relaxed);
      std::lock_guard<std::mutex> lk(os_event_mutex);
      os_event_signaled = false;
    }

    bool OsWaitMs(uint32_t ms) {
      std::unique_lock<std::mutex> lk(os_event_mutex);
      const bool ok = os_event_cv.wait_for(
          lk, std::chrono::milliseconds(ms),
          [this]() { return os_event_signaled; });
      if (ok) {
        os_event_signaled = false;  // auto-reset
      }
      return ok;
    }

    void SyncHostEventLocked() {
      switch (state.OnSyncHostEventForWaiter()) {
        case XEventCooperativeState::HostEventSyncOp::kSet:
          OsSet();
          break;
        case XEventCooperativeState::HostEventSyncOp::kReset:
          OsReset();
          break;
        case XEventCooperativeState::HostEventSyncOp::kNone:
          break;
      }
    }

    bool OsQuery() {
      std::lock_guard<std::mutex> lk(os_event_mutex);
      return os_event_signaled;
    }

    void BeginHostWait() {
      host_waiter_count.fetch_add(1, std::memory_order_acq_rel);
      std::lock_guard<std::mutex> gl(global_lock);
      SyncHostEventLocked();
    }

    void EndHostWait() {
      host_waiter_count.fetch_sub(1, std::memory_order_acq_rel);
    }

    void WaitCallback() {
      std::lock_guard<std::mutex> gl(global_lock);
      const auto action =
          state.OnHostAutoResetConsumed(0, false, OsQuery());
      if (action.resync_host_event_set) {
        if (XEventCooperativeState::ShouldElideHostEventSyscall(
                true, host_waiter_count.load(std::memory_order_acquire))) {
          state.host_event_synced = false;
        } else {
          OsSet();
          state.host_event_synced = true;
        }
      }
    }

    void Reset() {
      std::lock_guard<std::mutex> gl(global_lock);
      const auto action = state.OnReset(0);
      if (action.reset_host_event) {
        if (XEventCooperativeState::ShouldElideHostEventSyscall(
                true, host_waiter_count.load(std::memory_order_acquire))) {
          state.host_event_synced = false;
        } else {
          OsReset();
          state.host_event_synced = true;
        }
      }
    }

    void Set() {
      {
        std::lock_guard<std::mutex> gl(global_lock);
        state.OnSet(0);
        if (XEventCooperativeState::ShouldElideHostEventSyscall(
                true, host_waiter_count.load(std::memory_order_acquire))) {
          state.host_event_synced = false;
        } else {
          OsSet();
          state.host_event_synced = true;
        }
      }
      coop_cv.notify_one();
    }

    XEventCooperativeState::CooperativePollOutcome TryCooperativePollStep() {
      std::lock_guard<std::mutex> gl(global_lock);
      auto act = state.TryCooperativePollLocked(
          true, host_waiter_count.load(std::memory_order_acquire), 0, false);
      if (act.outcome ==
          XEventCooperativeState::CooperativePollOutcome::kUseHostWait) {
        SyncHostEventLocked();
      }
      return act.outcome;
    }

    bool TryCooperativeConsume() {
      const auto outcome = TryCooperativePollStep();
      if (outcome ==
          XEventCooperativeState::CooperativePollOutcome::kAcquired) {
        return true;
      }
      if (outcome ==
          XEventCooperativeState::CooperativePollOutcome::kNotSignaled) {
        return false;
      }
      // P0-1 fix: wrap kUseHostWait fallback Wait(0ms) + WaitCallback in
      // BeginHostWait/EndHostWait so host_waiter_count_ stays > 0 and
      // SyncHostEventLocked() runs before polling OS event_.
      BeginHostWait();
      const bool ok = OsWaitMs(0);
      if (ok) {
        WaitCallback();
      }
      EndHostWait();
      return ok;
    }

    bool HostWaitConsumeMs(uint32_t ms) {
      BeginHostWait();
      const bool ok = OsWaitMs(ms);
      if (ok) {
        WaitCallback();
      }
      EndHostWait();
      return ok;
    }
  };

  // Phase 1: pure cooperative Set/Consume -> ZERO OS syscalls!
  {
    MockElidedAutoEvent ev;
    for (int i = 0; i < 200; ++i) {
      ev.Set();
      WAVE_C_CHECK(ev.TryCooperativeConsume());
      WAVE_C_CHECK(!ev.TryCooperativeConsume());
    }
    WAVE_C_CHECK(ev.os_syscalls.load() == 0);
    // Now a host waiter arrives AFTER an elided Set() -> on-demand sync!
    ev.Set();
    WAVE_C_CHECK(ev.os_syscalls.load() == 0);
    WAVE_C_CHECK(ev.HostWaitConsumeMs(500));
    WAVE_C_CHECK(ev.os_syscalls.load() == 1);
    // P1-1: After HostWaitConsumeMs, host_event_synced must be true (not
    // false!), so a subsequent BeginHostWait performs 0 redundant Reset calls.
    ev.BeginHostWait();
    ev.EndHostWait();
    WAVE_C_CHECK(ev.os_syscalls.load() == 1);
  }

  // Phase 2 (P0-1 regression — Variant A & Variant B deterministic interleavings):
  {
    // Variant A1: F1 observes kUseHostWait while host waiter is present; host
    // waiter exits (1->0); F2 acquires via elided fast path; F1 proceeds to
    // ScopedHostWait + Wait(0ms) -> BeginHostWait syncs OS event to 0, so F1
    // MUST NOT double-acquire!
    MockElidedAutoEvent ev;
    ev.BeginHostWait();  // Host waiter H enters (host_waiter_count == 1).
    ev.Set();            // Sets both host_signaled=true and OS event_=1.
    WAVE_C_CHECK(ev.TryCooperativePollStep() ==
                 XEventCooperativeState::CooperativePollOutcome::kUseHostWait);
    ev.EndHostWait();    // H exits (1 -> 0).
    WAVE_C_CHECK(ev.TryCooperativeConsume());  // F2 takes the sole signal.
    // Now F1 runs its ScopedHostWait fallback:
    ev.BeginHostWait();
    WAVE_C_CHECK(!ev.OsWaitMs(0));  // Synced to 0 -> NO double-acquire!
    ev.EndHostWait();

    // Variant A2: Same interleaving, but producer calls Reset() instead of F2.
    ev.BeginHostWait();
    ev.Set();
    WAVE_C_CHECK(ev.TryCooperativePollStep() ==
                 XEventCooperativeState::CooperativePollOutcome::kUseHostWait);
    ev.EndHostWait();
    ev.Reset();  // Elides OsReset() because host_waiter_count == 0.
    ev.BeginHostWait();
    WAVE_C_CHECK(!ev.OsWaitMs(0));  // Synced to 0 -> NO spurious post-Reset acquire!
    ev.EndHostWait();

    // Variant B: F1 holds ScopedHostWait, consumes OS event_ (1->0), stalls
    // BEFORE WaitCallback(); F2 calls TryCooperativePoll -> sees
    // host_waiter_count > 0, falls back to ScopedHostWait + OS event_ (0) ->
    // MUST NOT double-acquire!
    ev.Set();
    ev.BeginHostWait();             // F1 enters ScopedHostWait (count == 1).
    WAVE_C_CHECK(ev.OsWaitMs(0));   // F1 consumes OS event_ (1 -> 0).
    // F1 stalled before WaitCallback(); F2 attempts cooperative acquire:
    WAVE_C_CHECK(!ev.TryCooperativeConsume());  // NO double-acquire!
    ev.WaitCallback();
    ev.EndHostWait();
  }

  // Phase 3 (P1-1 regression — OnHostAutoResetConsumed unit tests + concurrent
  // Set() #2 arriving between Wait(kSuccess) and WaitCallback()):
  {
    // Unit checks on XEventCooperativeState::OnHostAutoResetConsumed:
    XEventCooperativeState st;
    st.ResetTo(false, true);
    st.host_event_synced = false;
    auto a_clear = st.OnHostAutoResetConsumed(0, false, false);
    WAVE_C_CHECK(a_clear.clear_guest_signal);
    WAVE_C_CHECK(!a_clear.set_guest_signal);
    WAVE_C_CHECK(!st.host_signaled);
    WAVE_C_CHECK(st.host_event_synced);  // P1-1: synced, not false!

    // Concurrent Set() #2 with 0 waiters:
    st.ResetTo(false, true);
    auto a_live0 = st.OnHostAutoResetConsumed(0, false, true);
    WAVE_C_CHECK(!a_live0.clear_guest_signal);
    WAVE_C_CHECK(a_live0.set_guest_signal);
    WAVE_C_CHECK(!a_live0.wake_next_waiter);
    WAVE_C_CHECK(st.host_signaled);
    WAVE_C_CHECK(st.host_event_synced);
    WAVE_C_CHECK(st.OnSyncHostEventForWaiter() ==
                 XEventCooperativeState::HostEventSyncOp::kNone);

    // Concurrent Set() #2 with 1 parked waiter (capped pending == 1):
    st.ResetTo(false, false);
    st.OnSet(1);  // pending = 1
    st.OnSet(1);  // still capped at 1
    auto a_live1 = st.OnHostAutoResetConsumed(1, false, true);
    WAVE_C_CHECK(a_live1.set_guest_signal);
    WAVE_C_CHECK(a_live1.wake_next_waiter);
    WAVE_C_CHECK(st.host_signaled);
    WAVE_C_CHECK(st.host_event_synced);
    WAVE_C_CHECK(st.pending_cooperative_wakes == 1);

    // Concurrent Set() #2 with 2 parked waiters (pending == 2 -> 1, not 2!):
    st.ResetTo(false, false);
    st.OnSet(2);  // pending = 1
    st.OnSet(2);  // pending = 2
    auto a_live2 = st.OnHostAutoResetConsumed(2, false, true);
    WAVE_C_CHECK(a_live2.set_guest_signal);
    WAVE_C_CHECK(a_live2.wake_next_waiter);
    WAVE_C_CHECK(st.pending_cooperative_wakes == 1);
    // Consuming Set() #2 must clear the event (not fabricate a 3rd signal!).
    auto a_second = st.OnHostAutoResetConsumed(2, true, false);
    WAVE_C_CHECK(a_second.clear_guest_signal);
    WAVE_C_CHECK(!a_second.resync_host_event_set);
    WAVE_C_CHECK(!st.host_signaled);
    WAVE_C_CHECK(st.host_event_synced);

    // Interleaved live test: Host thread H consumes Set() #1, producer fires
    // Set() #2 before H runs WaitCallback(), then next waiter (both host and
    // cooperative) must still observe Set() #2!
    MockElidedAutoEvent ev;
    ev.BeginHostWait();
    ev.Set();                       // Set() #1
    WAVE_C_CHECK(ev.OsWaitMs(0));   // H consumes #1 (OS event_ 1 -> 0).
    ev.Set();                       // Set() #2 before H's WaitCallback()!
    ev.WaitCallback();              // Must preserve Set() #2!
    ev.EndHostWait();
    // Next BeginHostWait() must NOT wipe OS event_ via SyncHostEventLocked():
    ev.BeginHostWait();
    WAVE_C_CHECK(ev.OsQuery());
    ev.EndHostWait();
    // Next cooperative consumer acquires Set() #2 cleanly:
    WAVE_C_CHECK(ev.TryCooperativeConsume());
    WAVE_C_CHECK(!ev.TryCooperativeConsume());
  }

  // Phase 4 (P1-2 regression — WaitMultiple(WaitAny) strict NT lowest-index
  // precedence across mixed [host-wait, elided-XEvent] arrays):
  {
    struct MixedWaitObject {
      bool is_elided_event = false;
      MockElidedAutoEvent* event = nullptr;
      bool host_signaled = false;
    };
    auto poll_wait_any_nt_order = [](MixedWaitObject* objs,
                                     uint32_t count) -> int {
      for (uint32_t i = 0; i < count; ++i) {
        if (objs[i].is_elided_event) {
          const auto out = objs[i].event->TryCooperativePollStep();
          if (out ==
              XEventCooperativeState::CooperativePollOutcome::kAcquired) {
            return static_cast<int>(i);
          }
          if (out ==
              XEventCooperativeState::CooperativePollOutcome::kNotSignaled) {
            continue;
          }
          objs[i].event->BeginHostWait();
          const bool ok = objs[i].event->OsWaitMs(0);
          if (ok) {
            objs[i].event->WaitCallback();
          }
          objs[i].event->EndHostWait();
          if (ok) {
            return static_cast<int>(i);
          }
        } else {
          // Non-event host primitive (e.g., XSemaphore/XMutant): poll
          // immediately before checking i+1!
          if (objs[i].host_signaled) {
            objs[i].host_signaled = false;
            return static_cast<int>(i);
          }
        }
      }
      return -1;
    };

    // Case 1: Both index 0 (host semaphore) and index 1 (elided XEvent) are
    // signaled -> MUST return WAIT_0 + 0 and leave index 1 signaled!
    MockElidedAutoEvent ev1;
    ev1.Set();
    MixedWaitObject arr1[2] = {
        {false, nullptr, true},
        {true, &ev1, false},
    };
    WAVE_C_CHECK(poll_wait_any_nt_order(arr1, 2) == 0);
    WAVE_C_CHECK(!arr1[0].host_signaled);
    WAVE_C_CHECK(ev1.TryCooperativeConsume());  // Index 1 was NOT consumed!

    // Case 2: Index 0 unsignaled, index 1 (elided XEvent) signaled -> WAIT_0+1.
    ev1.Set();
    MixedWaitObject arr2[2] = {
        {false, nullptr, false},
        {true, &ev1, false},
    };
    WAVE_C_CHECK(poll_wait_any_nt_order(arr2, 2) == 1);
    WAVE_C_CHECK(!ev1.TryCooperativeConsume());

    // Case 3: Pure elided XEvents -> 0 OS syscalls.
    MockElidedAutoEvent ev_a;
    MockElidedAutoEvent ev_b;
    ev_b.Set();
    MixedWaitObject arr3[2] = {
        {true, &ev_a, false},
        {true, &ev_b, false},
    };
    WAVE_C_CHECK(poll_wait_any_nt_order(arr3, 2) == 1);
    WAVE_C_CHECK(ev_a.os_syscalls.load() == 0);
    WAVE_C_CHECK(ev_b.os_syscalls.load() == 0);
  }

  // Phase 5: concurrent TSan stress (producer + 2 cooperative consumers +
  // intermittent host waiter) verifying exact 1-to-1 signal conservation (zero
  // double-acquire under P0-1/P1-1, zero lost wakeup, zero data races).
  {
    MockElidedAutoEvent ev;
    constexpr int kTotalSignals = 800;
    std::atomic<int> consumed{0};
    std::atomic<bool> done{false};

    auto coop_worker = [&]() {
      while (!done.load(std::memory_order_acquire)) {
        if (ev.TryCooperativeConsume()) {
          consumed.fetch_add(1, std::memory_order_acq_rel);
        } else {
          std::unique_lock<std::mutex> gl(ev.global_lock);
          ev.coop_cv.wait_for(gl, std::chrono::microseconds(100));
        }
      }
    };
    std::thread coop_consumer_1(coop_worker);
    std::thread coop_consumer_2(coop_worker);

    std::thread host_waiter([&]() {
      while (!done.load(std::memory_order_acquire)) {
        if (ev.HostWaitConsumeMs(1)) {
          consumed.fetch_add(1, std::memory_order_acq_rel);
        } else {
          std::this_thread::yield();
        }
      }
    });

    for (int i = 0; i < kTotalSignals; ++i) {
      ev.Set();
      while (consumed.load(std::memory_order_acquire) <= i) {
        std::this_thread::yield();
      }
      // Must never exceed the number of Sets emitted so far (no double-acquire).
      WAVE_C_CHECK(consumed.load(std::memory_order_acquire) == i + 1);
    }
    done.store(true, std::memory_order_release);
    ev.coop_cv.notify_all();
    coop_consumer_1.join();
    coop_consumer_2.join();
    host_waiter.join();
    WAVE_C_CHECK(consumed.load() == kTotalSignals);
  }
}

// 7. RtlEnterCriticalSection same-CPU zero-spin (BUG-17).
void TestCriticalSectionSameCpuZeroSpin() {
  using xe::kernel::xboxkrnl::ShouldZeroCriticalSectionSpinForCoresidentOwner;
  for (int cpu = 0; cpu < 6; ++cpu) {
    WAVE_C_CHECK(
        ShouldZeroCriticalSectionSpinForCoresidentOwner(true, true, cpu, cpu));
    WAVE_C_CHECK(!ShouldZeroCriticalSectionSpinForCoresidentOwner(
        true, true, cpu, (cpu + 1) % 6));
  }
  WAVE_C_CHECK(
      !ShouldZeroCriticalSectionSpinForCoresidentOwner(false, true, 0, 0));
  WAVE_C_CHECK(
      !ShouldZeroCriticalSectionSpinForCoresidentOwner(true, false, 0, 0));
  WAVE_C_CHECK(
      !ShouldZeroCriticalSectionSpinForCoresidentOwner(true, true, -1, -1));
}

// 8. KeSetCurrentStackPointers 64 KB stack-depth threshold (BUG-17).
void TestFiberReentryStackThreshold() {
  static_assert(kFiberReentryStackThresholdBytes == 64u * 1024u);
  constexpr uintptr_t kTop = 0x7000100000ULL;

  // Uninitialized stack_top or bogus sp -> safe fallback to Reenter().
  WAVE_C_CHECK(ShouldReenterForFiberStackSwitch(0, kTop - 4096));
  WAVE_C_CHECK(ShouldReenterForFiberStackSwitch(kTop, 0));
  WAVE_C_CHECK(ShouldReenterForFiberStackSwitch(kTop, kTop));
  WAVE_C_CHECK(ShouldReenterForFiberStackSwitch(kTop, kTop + 64));

  // Shallow depths (< 64 KB) skip Reenter().
  WAVE_C_CHECK(!ShouldReenterForFiberStackSwitch(kTop, kTop - 512));
  WAVE_C_CHECK(!ShouldReenterForFiberStackSwitch(kTop, kTop - 4096));
  WAVE_C_CHECK(!ShouldReenterForFiberStackSwitch(
      kTop, kTop - (kFiberReentryStackThresholdBytes - 1)));

  // At or above 64 KB -> trigger Reenter() to prevent host stack overflow.
  WAVE_C_CHECK(ShouldReenterForFiberStackSwitch(
      kTop, kTop - kFiberReentryStackThresholdBytes));
  WAVE_C_CHECK(ShouldReenterForFiberStackSwitch(kTop, kTop - 131072));
}

// 9. NtYieldExecution fast-path predicate & A64 inline layout (BUG-17).
void TestNtYieldExecutionFastPathAndA64Layout() {
  // All guards clear -> fast no-yield returns true.
  WAVE_C_CHECK(CanFastNoYieldExecution(true, true, 0, false, false, false, 0, 0,
                                       0, false, false));
  // Every single guard condition must disable the fast path when tripped.
  WAVE_C_CHECK(!CanFastNoYieldExecution(false, true, 0, false, false, false, 0,
                                        0, 0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, false, 0, false, false, false, 0,
                                        0, 0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 50, false, false, false, 0,
                                        0, 0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, true, false, false, 0, 0,
                                        0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, true, false, 0, 0,
                                        0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, false, true, 0, 0,
                                        0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, false, false, 1,
                                        0, 0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, false, false, 0,
                                        1, 0, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, false, false, 0,
                                        0, 1u, false, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, false, false, 0,
                                        0, 0, true, false));
  WAVE_C_CHECK(!CanFastNoYieldExecution(true, true, 0, false, false, false, 0,
                                        0, 0, false, true));

  // A64 inline HLE sync classification and layout constants.
  namespace a64sync = xe::cpu::backend::a64;
  using K = a64sync::InlineHleSyncKind;
  WAVE_C_CHECK(a64sync::ClassifyInlineHleSync("NtYieldExecution") ==
               K::kNtYieldExecution);
  WAVE_C_CHECK(a64sync::ClassifyInlineHleSync("RtlEnterCriticalSection") ==
               K::kRtlEnterCriticalSection);
  WAVE_C_CHECK(a64sync::ClassifyInlineHleSync("RtlLeaveCriticalSection") ==
               K::kRtlLeaveCriticalSection);
  WAVE_C_CHECK(a64sync::ShouldEmitInlineHleSync(true, false, false, false,
                                                K::kNtYieldExecution));
  WAVE_C_CHECK(!a64sync::ShouldEmitInlineHleSync(false, false, false, false,
                                                 K::kNtYieldExecution));
  WAVE_C_CHECK(!a64sync::ShouldEmitInlineHleSync(true, true, false, false,
                                                 K::kNtYieldExecution));
  WAVE_C_CHECK(!a64sync::ShouldEmitInlineHleSync(true, false, true, false,
                                                 K::kNtYieldExecution));
  static_assert(a64sync::kKthreadKernelApcListOffset == 0x74);
  static_assert(a64sync::kKthreadSuspendCountOffset == 0xBC);
  static_assert(a64sync::kYieldFastReadySummaryOffset == 0x0);
  static_assert(a64sync::kYieldFastRepollNowOffset == 0x4);
  static_assert(a64sync::kStatusNoYieldPerformed == 0x40000024u);
}

// 10. Source contracts for BUG-17 (including ARMv8.0-A baseline check!).
void TestWaveCBug17SourceContracts(const fs::path& cpp_dir) {
  const fs::path xenia = cpp_dir / "xenia/src/xenia";

  // XEvent syscall elision & on-demand sync.
  const std::string xevent_h = ReadSourceText(xenia / "kernel/xevent.h");
  const std::string xevent_cc = ReadSourceText(xenia / "kernel/xevent.cc");
  WAVE_C_CHECK(xevent_h.find("std::atomic<uint32_t> host_waiter_count_{0};") !=
               std::string::npos);
  WAVE_C_CHECK(xevent_cc.find("ShouldElideHostEventSyscall(") !=
               std::string::npos);
  WAVE_C_CHECK(xevent_cc.find("void XEvent::BeginHostWait()") !=
               std::string::npos);
  WAVE_C_CHECK(xevent_cc.find("void XEvent::EndHostWait()") !=
               std::string::npos);
  WAVE_C_CHECK(xevent_cc.find("XEvent::TryCooperativePoll()") !=
               std::string::npos);
  WAVE_C_CHECK(xevent_cc.find("SyncHostEventLocked()") != std::string::npos);
  // P1-1: WaitCallback checks OS event_->Query().state != 0, calls
  // OnHostAutoResetConsumed, and guards guest_object() before dereferencing.
  const std::string wait_cb_body =
      ExtractFunctionBody(xevent_cc, "void XEvent::WaitCallback()");
  WAVE_C_CHECK(wait_cb_body.find("event_->Query().state != 0") !=
               std::string::npos);
  WAVE_C_CHECK(wait_cb_body.find("OnHostAutoResetConsumed(") !=
               std::string::npos);
  WAVE_C_CHECK(wait_cb_body.find("if (guest_object())") != std::string::npos);

  const std::string xobj_cc = ReadSourceText(xenia / "kernel/xobject.cc");
  WAVE_C_CHECK(xobj_cc.find("TryCooperativePoll()") != std::string::npos);
  WAVE_C_CHECK(xobj_cc.find("BeginHostWait()") != std::string::npos);
  WAVE_C_CHECK(xobj_cc.find("EndHostWait()") != std::string::npos);
  // P0-1 & P1-2: every cooperative kUseHostWait fallback wraps Wait(0ms) +
  // WaitCallback in ScopedHostWait, and WaitMultiple(WaitAny) polls strictly in
  // index order without deferring host_orig_idx past TryCooperativePoll.
  const std::string wait_rem_body =
      ExtractFunctionBody(xobj_cc, "X_STATUS XObject::WaitWithRemainingMs(");
  const std::string sig_wait_body =
      ExtractFunctionBody(xobj_cc, "X_STATUS XObject::SignalAndWait(");
  const std::string wait_multi_body = ExtractFunctionBody(
      xobj_cc, "X_STATUS XObject::WaitMultipleWithRemainingMs(");
  WAVE_C_CHECK(wait_rem_body.find("ScopedHostWait host_wait_guard(this);") !=
               std::string::npos);
  WAVE_C_CHECK(
      sig_wait_body.find("ScopedHostWait host_wait_guard(wait_object);") !=
      std::string::npos);
  WAVE_C_CHECK(
      wait_multi_body.find("ScopedHostWait host_wait_guard(objects[i]);") !=
      std::string::npos);
  WAVE_C_CHECK(wait_multi_body.find("host_orig_idx") == std::string::npos);

  // RtlEnterCriticalSection same-CPU zero-spin.
  const std::string rtl_cc =
      ReadSourceText(xenia / "kernel/xboxkrnl/xboxkrnl_rtl.cc");
  const std::string enter_cs =
      ExtractFunctionBody(rtl_cc, "void RtlEnterCriticalSection_entry(");
  WAVE_C_CHECK(
      enter_cs.find("ShouldZeroCriticalSectionSpinForCoresidentOwner(") !=
      std::string::npos);
  WAVE_C_CHECK(enter_cs.find("spin_count = 0;") != std::string::npos);

  // KeSetCurrentStackPointers 64 KB stack threshold & NtYieldExecution fast
  // path before ScopedCheckpointYield.
  const std::string thr_cc =
      ReadSourceText(xenia / "kernel/xboxkrnl/xboxkrnl_threading.cc");
  const std::string stack_body =
      ExtractFunctionBody(thr_cc, "void KeSetCurrentStackPointers_entry(");
  WAVE_C_CHECK(stack_body.find("ShouldReenterForFiberStackSwitch(") !=
               std::string::npos);
  WAVE_C_CHECK(stack_body.find("reentry_host_stack_top()") !=
               std::string::npos);

  const std::string yield_body =
      ExtractFunctionBody(thr_cc, "dword_result_t NtYieldExecution_entry(");
  const size_t fast_pos = yield_body.find("TryFastNoYieldExecution(");
  const size_t scope_pos =
      yield_body.find("XThread::ScopedCheckpointYield yield_scope(");
  WAVE_C_CHECK(fast_pos != std::string::npos);
  WAVE_C_CHECK(scope_pos != std::string::npos);
  WAVE_C_CHECK(fast_pos < scope_pos);

  const std::string xthread_cc = ReadSourceText(xenia / "kernel/xthread.cc");
  const std::string exec_body =
      ExtractFunctionBody(xthread_cc, "void XThread::Execute()");
  const std::string exec_restored_body =
      ExtractFunctionBody(xthread_cc, "void XThread::ExecuteRestored()");
  WAVE_C_CHECK(exec_body.find("reentry_host_stack_top_ =") !=
               std::string::npos);
  WAVE_C_CHECK(exec_restored_body.find("reentry_host_stack_top_ =") !=
               std::string::npos);

  // GuestScheduler SwitchTo publishes and clears yield_fast_state.
  const std::string sched_cc =
      ReadSourceText(xenia / "kernel/guest_scheduler.cc");
  const std::string switch_body =
      ExtractFunctionBody(sched_cc, "void GuestScheduler::SwitchTo(");
  WAVE_C_CHECK(switch_body.find("ctx->yield_fast_state =") !=
               std::string::npos);
  WAVE_C_CHECK(switch_body.find("ctx->yield_fast_state = nullptr;") !=
               std::string::npos);

  // A64Emitter: inline kRtlEnterCriticalSection, kRtlLeaveCriticalSection,
  // kNtYieldExecution using ARMv8.0-A baseline instructions only (no LSE!).
  const std::string a64_cc =
      ReadSourceText(xenia / "cpu/backend/a64/a64_emitter.cc");
  const std::string inline_body =
      ExtractFunctionBody(a64_cc, "bool A64Emitter::TryEmitInlineHleSync(");
  WAVE_C_CHECK(inline_body.find("case InlineHleSyncKind::kRtlEnterCriticalSection:") !=
               std::string::npos);
  WAVE_C_CHECK(inline_body.find("case InlineHleSyncKind::kRtlLeaveCriticalSection:") !=
               std::string::npos);
  WAVE_C_CHECK(inline_body.find("case InlineHleSyncKind::kNtYieldExecution:") !=
               std::string::npos);
  WAVE_C_CHECK(inline_body.find("ldaxr(") != std::string::npos);
  WAVE_C_CHECK(inline_body.find("stlxr(") != std::string::npos);
  WAVE_C_CHECK(inline_body.find("clrex(") != std::string::npos);
  WAVE_C_CHECK(inline_body.find("kKthreadKernelApcListOffset") !=
               std::string::npos);
  WAVE_C_CHECK(inline_body.find("kKthreadSuspendCountOffset") !=
               std::string::npos);
  WAVE_C_CHECK(inline_body.find("kStatusNoYieldPerformed") !=
               std::string::npos);
  // Strict ARMv8.0-A baseline check: no unconditional LSE atomics.
  WAVE_C_CHECK(inline_body.find("casal(") == std::string::npos);
  WAVE_C_CHECK(inline_body.find("ldadd") == std::string::npos);
  WAVE_C_CHECK(inline_body.find("swpal") == std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestDirectReadySelection();
  TestZeroTimeoutSkipAndAdaptiveSpin();
  TestWakeCpuNoPhantomLatchAndTsanStress();
  TestXEventCooperativeStateAndTsanStress();
  TestXEventSyscallElisionAndTsanStress();
  TestCriticalSectionSameCpuZeroSpin();
  TestFiberReentryStackThreshold();
  TestNtYieldExecutionFastPathAndA64Layout();
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    const fs::path cpp_dir(argv[1]);
    TestWaveCBug18SourceContracts(cpp_dir);
    TestWaveCBug17SourceContracts(cpp_dir);
  }
  std::puts("v051_wave_c_cpu_test: PASS");
  return 0;
}
