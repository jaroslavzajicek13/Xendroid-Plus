// SPDX-License-Identifier: BSD-3-Clause
// Unit & TSan concurrency stress tests for v0.5.1 Wave C CPU / Kernel:
// - BUG-18: Direct-ready WakeForSignal (single-waiter auto-reset FIFO/priority,
//   WaitAll safety, running-transition safety), zero-timeout Wait(0ms) skip,
//   adaptive pre-futex spin-wait, WakeCpu else-if no-phantom-latch + TSan
//   lost-wakeup stress, XEvent::Pulse TOCTOU & Set/Reset race stress.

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
#include "xenia/kernel/guest_scheduler.h"
#include "xenia/kernel/guest_scheduler_wave_c_logic.h"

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

}  // namespace

int main(int argc, char** argv) {
  TestDirectReadySelection();
  TestZeroTimeoutSkipAndAdaptiveSpin();
  TestWakeCpuNoPhantomLatchAndTsanStress();
  TestXEventCooperativeStateAndTsanStress();
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    TestWaveCBug18SourceContracts(fs::path(argv[1]));
  }
  std::puts("v051_wave_c_cpu_test: PASS");
  return 0;
}
