// Native unit + TSan + source-contract test for #187:
// 1. ScopedHostCpuPin / host_cpu_pin_depth pins a fiber to its current host
//    dispatch CPU across RunBlockingIo / BlockCurrentThread while > 0, keeps
//    pre-first-run (!has_run) fibers free to migrate, never leaks > 0 on early
//    returns, and applies pending affinity migration once pin depth hits 0.
// 2. Multi-threaded stress test on xe::xe_global_mutex /
//    xe::global_critical_region (lock, try_lock, recursive lock, unlock,
//    is_held_by_current_thread) clean under ThreadSanitizer.
// 3. Source-contract checks for XE_NOINLINE on TLS getters / fast Linux mutex
//    methods and host_cpu_pin_depth wiring across kernel_state/guest_scheduler.

#define XENIA_KERNEL_GUEST_SCHEDULER_PURE_LOGIC_ONLY 1
#include "xenia/base/mutex.h"
#include "xenia/kernel/guest_scheduler.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "fiber_tls_migration_test FAILED: %s\n", msg);
    ++g_failures;
  }
}

struct MockFiberState {
  int cpu = 0;
  int affinity_cpu = 0;
  bool has_run = false;
  bool queued = true;
  bool running = false;
  uint32_t host_cpu_pin_depth = 0;
  bool preempt_requested = false;
};

void MockMigrateForAffinity(MockFiberState& s) {
  if (!s.queued || s.running || s.cpu < 0 ||
      xe::kernel::ShouldDeferCpuMigration(s.host_cpu_pin_depth)) {
    return;
  }
  if (s.affinity_cpu != s.cpu) {
    s.cpu = s.affinity_cpu;
  }
}

int MockWakeOrReready(MockFiberState& s) {
  s.cpu = xe::kernel::SelectPinnedTargetCpu(s.host_cpu_pin_depth, s.cpu,
                                            s.affinity_cpu);
  return s.cpu;
}

class MockScopedHostCpuPin {
 public:
  explicit MockScopedHostCpuPin(MockFiberState& state) : state_(state) {
    ++state_.host_cpu_pin_depth;
  }
  ~MockScopedHostCpuPin() {
    assert(state_.host_cpu_pin_depth > 0);
    --state_.host_cpu_pin_depth;
    if (!xe::kernel::ShouldDeferCpuMigration(state_.host_cpu_pin_depth) &&
        state_.affinity_cpu != state_.cpu) {
      if (state_.queued && !state_.running) {
        MockMigrateForAffinity(state_);
      } else if (state_.running) {
        state_.preempt_requested = true;
      }
    }
  }
  MockScopedHostCpuPin(const MockScopedHostCpuPin&) = delete;
  MockScopedHostCpuPin& operator=(const MockScopedHostCpuPin&) = delete;

 private:
  MockFiberState& state_;
};

void TestScopedHostCpuPinLogic() {
  // Pure helpers.
  Check(!xe::kernel::ShouldDeferCpuMigration(0),
        "ShouldDeferCpuMigration(0) is false");
  Check(xe::kernel::ShouldDeferCpuMigration(1),
        "ShouldDeferCpuMigration(1) is true");
  Check(xe::kernel::ShouldDeferCpuMigration(2),
        "ShouldDeferCpuMigration(2) is true");

  Check(xe::kernel::SelectPinnedTargetCpu(0, 1, 4) == 4,
        "SelectPinnedTargetCpu unpinned uses affinity_cpu");
  Check(xe::kernel::SelectPinnedTargetCpu(1, 1, 4) == 1,
        "SelectPinnedTargetCpu pinned keeps current_cpu");
  Check(xe::kernel::SelectPinnedTargetCpu(2, 0, 5) == 0,
        "SelectPinnedTargetCpu nested pin keeps current_cpu 0");
  Check(xe::kernel::SelectPinnedTargetCpu(1, -1, 3) == 3,
        "SelectPinnedTargetCpu with invalid current_cpu falls back");

  // Pre-first-run (!has_run) fiber is free to migrate before running.
  MockFiberState state;
  state.cpu = 0;
  state.affinity_cpu = 4;
  MockMigrateForAffinity(state);
  Check(!state.has_run && state.cpu == 4,
        "pre-first-run fiber migrates freely to affinity CPU");

  // Once running, nested ScopedHostCpuPin blocks MigrateForAffinity and
  // Wake/Reready target changes until the outer guard exits.
  state.has_run = true;
  state.running = true;
  state.queued = false;
  {
    MockScopedHostCpuPin outer_run_blocking_io(state);
    Check(state.host_cpu_pin_depth == 1, "outer pin depth == 1");
    {
      MockScopedHostCpuPin inner_block_current_thread(state);
      Check(state.host_cpu_pin_depth == 2, "inner pin depth == 2");
      // Simulate fiber parked on blocked list while another thread changes
      // KTHREAD::current_cpu to CPU 2.
      state.running = false;
      state.affinity_cpu = 2;
      Check(MockWakeOrReready(state) == 4,
            "Wake/Reready keeps pinned fiber on CPU 4 while pin_depth == 2");
      state.queued = true;
      MockMigrateForAffinity(state);
      Check(state.cpu == 4,
            "MigrateForAffinity keeps pinned fiber on CPU 4 while pin_depth == 2");
    }
    // Inner BlockCurrentThread exited: still inside outer RunBlockingIo.
    Check(state.host_cpu_pin_depth == 1, "pin depth drops back to 1");
    Check(state.cpu == 4, "still on CPU 4 while outer pin active");
    MockMigrateForAffinity(state);
    Check(state.cpu == 4,
          "MigrateForAffinity still blocked at pin_depth == 1");
    state.queued = false;
    state.running = true;
  }
  // Outer RunBlockingIo exited while running: pin depth == 0 and
  // preempt_requested is raised so next safepoint -> RunLoop migrates to 2.
  Check(state.host_cpu_pin_depth == 0, "pin depth returns to 0 on guard exit");
  Check(state.preempt_requested,
        "running fiber requests safepoint preempt to apply deferred migration");
  state.running = false;
  state.queued = true;
  MockMigrateForAffinity(state);
  Check(state.cpu == 2,
        "fiber migrates to CPU 2 once pin_depth == 0 and off-CPU");

  // Early-return RAII check: host_cpu_pin_depth never leaks > 0.
  state.cpu = 1;
  state.affinity_cpu = 3;
  state.queued = true;
  state.running = false;
  auto early_return_fn = [&](bool bail) {
    MockScopedHostCpuPin pin(state);
    Check(state.host_cpu_pin_depth == 1, "pin active before early return");
    if (bail) {
      return;
    }
  };
  early_return_fn(true);
  Check(state.host_cpu_pin_depth == 0 && state.cpu == 3,
        "early return releases RAII pin and allows pending migration");
}

void TestGlobalMutexMultiThreadTsan() {
  xe::xe_global_mutex mtx;
  Check(!mtx.is_held_by_current_thread(),
        "unlocked xe_global_mutex is not held by current thread");

  // Verify basic recursive lock / try_lock / is_held_by_current_thread and
  // cross-thread contention on try_lock().
  mtx.lock();
  Check(mtx.is_held_by_current_thread(),
        "locked xe_global_mutex is held by current thread");
  Check(mtx.try_lock(), "recursive try_lock succeeds on owner thread");
  {
    std::atomic<bool> other_try_ok{true};
    std::atomic<bool> other_held{true};
    std::thread probe([&]() {
      other_held.store(mtx.is_held_by_current_thread());
      other_try_ok.store(mtx.try_lock());
      if (other_try_ok.load()) {
        mtx.unlock();
      }
    });
    probe.join();
    Check(!other_held.load(),
          "is_held_by_current_thread is false on non-owner thread");
    Check(!other_try_ok.load(),
          "try_lock fails on non-owner thread while locked");
  }
  mtx.unlock();
  Check(mtx.is_held_by_current_thread(),
        "still held after popping inner recursive lock");
  mtx.unlock();
  Check(!mtx.is_held_by_current_thread(),
        "released after popping outer recursive lock");

  // Multi-thread TSan stress test (both dedicated mtx and
  // global_critical_region::mutex()).
  constexpr int kThreads = 8;
  constexpr int kIters = 4000;
  uint64_t counter_a = 0;
  uint64_t counter_b = 0;
  std::atomic<int> mismatch_count{0};

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < kIters; ++i) {
        if ((i & 3) == 0 && mtx.try_lock()) {
          Check(mtx.is_held_by_current_thread(),
                "try_lock owner check in stress loop");
          mtx.lock();  // recursive
          if (counter_a != counter_b) {
            mismatch_count.fetch_add(1, std::memory_order_relaxed);
          }
          counter_a += 1;
          counter_b += 1;
          mtx.unlock();
          mtx.unlock();
        } else {
          mtx.lock();
          if ((i & 1) == (t & 1)) {
            mtx.lock();  // recursive depth 2
            ++counter_a;
            ++counter_b;
            mtx.unlock();
          } else {
            ++counter_a;
            ++counter_b;
          }
          mtx.unlock();
        }
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  Check(mismatch_count.load() == 0,
        "xe_global_mutex preserved mutual exclusion under contention");
  Check(counter_a == uint64_t(kThreads) * uint64_t(kIters) &&
            counter_b == counter_a,
        "xe_global_mutex stress counter totals match");

  // Exercise xe::global_critical_region::Acquire() and
  // is_held_by_current_thread() across multiple threads.
  uint64_t gcr_counter = 0;
  std::vector<std::thread> gcr_workers;
  for (int t = 0; t < 4; ++t) {
    gcr_workers.emplace_back([&]() {
      for (int i = 0; i < 2000; ++i) {
        auto lock = xe::global_critical_region::Acquire();
        if (!xe::global_critical_region::is_held_by_current_thread()) {
          mismatch_count.fetch_add(1, std::memory_order_relaxed);
        }
        ++gcr_counter;
      }
    });
  }
  for (auto& w : gcr_workers) {
    w.join();
  }
  Check(mismatch_count.load() == 0 && gcr_counter == 8000,
        "global_critical_region multi-thread Acquire/is_held check");
}

std::string ReadFileText(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  Check(ifs.is_open(), "open source file for contract test");
  if (!ifs.is_open()) {
    return {};
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  std::string out = oss.str();
  out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
  return out;
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string xenia_src = cpp_root + "/xenia/src/xenia";

  const std::string mutex_h = ReadFileText(xenia_src + "/base/mutex.h");
  Check(mutex_h.find("XE_NOINLINE void lock_slow();") != std::string::npos,
        "mutex.h marks lock_slow XE_NOINLINE");
  Check(mutex_h.find("XE_NOINLINE void lock();") != std::string::npos,
        "mutex.h marks lock XE_NOINLINE");
  Check(mutex_h.find("XE_NOINLINE bool try_lock();") != std::string::npos,
        "mutex.h marks try_lock XE_NOINLINE");
  Check(mutex_h.find("XE_NOINLINE bool is_held_by_current_thread() const;") !=
            std::string::npos,
        "mutex.h marks is_held_by_current_thread XE_NOINLINE");

  const std::string mutex_cc = ReadFileText(xenia_src + "/base/mutex.cc");
  Check(mutex_cc.find("XE_NOINLINE pid_t gettid()") != std::string::npos,
        "mutex.cc marks gettid XE_NOINLINE");

  const std::string xthread_h = ReadFileText(xenia_src + "/kernel/xthread.h");
  Check(xthread_h.find("XE_NOINLINE static XThread* GetCurrentThread();") !=
            std::string::npos,
        "xthread.h marks GetCurrentThread XE_NOINLINE");
  Check(
      xthread_h.find("XE_NOINLINE static XThread* GetCurrentFiberThread();") !=
          std::string::npos,
      "xthread.h marks GetCurrentFiberThread XE_NOINLINE");
  Check(xthread_h.find("uint32_t host_cpu_pin_depth = 0;") != std::string::npos,
        "xthread.h defines host_cpu_pin_depth = 0");
  Check(xthread_h.find("class ScopedHostCpuPin") != std::string::npos,
        "xthread.h defines ScopedHostCpuPin");

  const std::string thread_state_h =
      ReadFileText(xenia_src + "/cpu/thread_state.h");
  Check(thread_state_h.find("XE_NOINLINE static ThreadState* Get();") !=
            std::string::npos,
        "thread_state.h marks ThreadState::Get XE_NOINLINE");

  const std::string gs_h =
      ReadFileText(xenia_src + "/kernel/guest_scheduler.h");
  Check(gs_h.find(
            "XE_NOINLINE static bool CurrentThreadIsBlockingCallWorker();") !=
            std::string::npos,
        "guest_scheduler.h marks CurrentThreadIsBlockingCallWorker XE_NOINLINE");
  const size_t first_select = gs_h.find("SelectPinnedTargetCpu(");
  Check(first_select != std::string::npos &&
            gs_h.find("SelectPinnedTargetCpu(", first_select + 1) ==
                std::string::npos,
        "guest_scheduler.h defines SelectPinnedTargetCpu exactly once");

  const std::string gs_cc =
      ReadFileText(xenia_src + "/kernel/guest_scheduler.cc");
  Check(gs_cc.find("XE_NOINLINE int CurrentDispatchCpu()") != std::string::npos,
        "guest_scheduler.cc reads t_current_cpu via XE_NOINLINE helper");
  Check(gs_cc.find("ShouldDeferCpuMigration(links.host_cpu_pin_depth)") !=
            std::string::npos,
        "guest_scheduler.cc checks ShouldDeferCpuMigration");
  Check(gs_cc.find("SelectPinnedTargetCpu(links.host_cpu_pin_depth") !=
            std::string::npos,
        "guest_scheduler.cc uses SelectPinnedTargetCpu in Wake/Reready");
  Check(gs_cc.find("XThread::ScopedHostCpuPin cpu_pin(self);") !=
            std::string::npos,
        "guest_scheduler.cc pins BlockCurrentThread with ScopedHostCpuPin");
  Check(gs_cc.find("links.host_cpu_pin_depth = 0;") != std::string::npos,
        "guest_scheduler.cc clears host_cpu_pin_depth on restore");

  const std::string ks_cc = ReadFileText(xenia_src + "/kernel/kernel_state.cc");
  Check(ks_cc.find("XThread::ScopedHostCpuPin cpu_pin(") != std::string::npos,
        "kernel_state.cc pins RunBlockingIo with ScopedHostCpuPin");
}

}  // namespace

int main(int argc, char** argv) {
  TestScopedHostCpuPinLogic();
  TestGlobalMutexMultiThreadTsan();
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    TestSourceContracts(argv[1]);
  }
  if (g_failures == 0) {
    std::printf("fiber_tls_migration_test: ALL PASSED\n");
  }
  return g_failures == 0 ? 0 : 1;
}
