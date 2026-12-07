// Xenolith A6 (0085d3b71): AAudio DrainWhileDisconnectedLocked bounded-semaphore
// deadlock fix and exclusive-stream stall watchdog + silent real-time pacer.
//
// Compile (Windows / WSL2 / TSan):
//   g++ -std=c++20 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -pthread
//       -I emulator-core/src/main/cpp
//       emulator-core/src/test/cpp/xenolith_aaudio_watchdog_test.cc
//       -o xenolith_aaudio_watchdog_test
//   ./xenolith_aaudio_watchdog_test <emulator-core/src/main/cpp>

#include "xe_aaudio_stall_watchdog.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using xe::apu::aaudio::AAudioStallWatchdog;
using xe::apu::aaudio::DrainRingAndGrantCredits;
using xe::apu::aaudio::SilentDrainResult;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__,      \
                   __LINE__, #cond);                                         \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                      \
  do {                                                                       \
    const auto _va = (a);                                                    \
    const auto _vb = (b);                                                    \
    if (!(_va == _vb)) {                                                     \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__,    \
                   __LINE__, #a, #b);                                        \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

// Exact bounded-semaphore contract matching xe::threading::Semaphore:
// Release(n) fails atomically and grants 0 credits if count + n > max_count.
class BoundedSemaphore {
 public:
  BoundedSemaphore(int initial, int maximum)
      : count_(initial), max_(maximum) {}

  bool Release(int n) {
    std::lock_guard<std::mutex> lk(mu_);
    if (n <= 0 || count_ + n > max_) {
      return false;
    }
    count_ += n;
    cv_.notify_all();
    return true;
  }

  bool WaitFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!cv_.wait_for(lk, timeout, [&] { return count_ > 0; })) {
      return false;
    }
    --count_;
    return true;
  }

  int count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return count_;
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  int count_;
  const int max_;
};

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void TestBoundedSemaphoreDeadlockFix() {
  // Simulate top-ups leaving 6 queued blocks while semaphore max_count is 4
  // and current count is 0.
  BoundedSemaphore sem(/*initial=*/0, /*maximum=*/4);
  std::atomic<uint32_t> ring_read{0};
  std::atomic<uint32_t> ring_write{6};

  // Demonstrate the old bug: a single Release(6) fails as a whole -> 0 credits!
  EXPECT_FALSE(sem.Release(6));
  EXPECT_EQ(sem.count(), 0);

  // New per-period Release(1) loop drains all 6 ring slots and saturates the
  // semaphore at 4 credits instead of granting 0.
  const SilentDrainResult res = DrainRingAndGrantCredits(
      ring_read, ring_write, 6, [&]() { return sem.Release(1); });
  EXPECT_EQ(res.played, 6u);
  EXPECT_EQ(res.gaps, 0u);
  EXPECT_EQ(res.granted, 4u);
  EXPECT_EQ(ring_read.load(), 6u);
  EXPECT_EQ(sem.count(), 4);

  // Gap pacing: when ring is empty (or partially filled), still grant 1 credit
  // per period so audio-paced guest threads never freeze.
  BoundedSemaphore gap_sem(/*initial=*/0, /*maximum=*/8);
  std::atomic<uint32_t> r2{10};
  std::atomic<uint32_t> w2{12};
  const SilentDrainResult res2 = DrainRingAndGrantCredits(
      r2, w2, 5, [&]() { return gap_sem.Release(1); });
  EXPECT_EQ(res2.played, 2u);
  EXPECT_EQ(res2.gaps, 3u);
  EXPECT_EQ(res2.granted, 5u);
  EXPECT_EQ(r2.load(), 12u);
  EXPECT_EQ(gap_sem.count(), 5);
}

void TestStallWatchdogLifecycleAndBackoff() {
  // 48 kHz, 256 samples/block -> 5333 us per block.
  uint64_t t = 1'000'000;  // 1 s
  AAudioStallWatchdog wd(48000, 256, /*initial_seq=*/10, t);
  EXPECT_EQ(wd.block_us(), 5333ULL);
  EXPECT_FALSE(wd.disconnected());
  EXPECT_FALSE(wd.prefer_shared());
  EXPECT_EQ(wd.WaitIntervalMs(), 50u);

  // Normal callbacks keep stream healthy.
  for (int i = 1; i <= 10; ++i) {
    t += 50'000;
    auto d = wd.CheckConnectedStream(10 + static_cast<uint64_t>(i),
                                     /*paused=*/false,
                                     /*was_exclusive=*/true, t);
    EXPECT_FALSE(d.stalled);
    EXPECT_FALSE(wd.disconnected());
  }

  // Paused stream with frozen callback_seq for 2 seconds must NOT stall.
  const uint64_t paused_seq = 20;
  for (int i = 0; i < 40; ++i) {
    t += 50'000;
    auto d = wd.CheckConnectedStream(paused_seq, /*paused=*/true,
                                     /*was_exclusive=*/true, t);
    EXPECT_FALSE(d.stalled);
    EXPECT_FALSE(wd.disconnected());
  }

  // Resume: 450 ms without callback -> not stalled yet.
  t += 450'000;
  {
    auto d = wd.CheckConnectedStream(paused_seq, /*paused=*/false,
                                     /*was_exclusive=*/true, t);
    EXPECT_FALSE(d.stalled);
    EXPECT_FALSE(wd.disconnected());
  }

  // +50 ms (total 500 ms since last callback/unpause) -> STALL!
  t += 50'000;
  {
    auto d = wd.CheckConnectedStream(paused_seq, /*paused=*/false,
                                     /*was_exclusive=*/true, t);
    EXPECT_TRUE(d.stalled);
    EXPECT_EQ(d.elapsed_ms, 500ULL);
    EXPECT_EQ(d.consecutive_stalls, 1u);
    EXPECT_EQ(d.retry_delay_ms, 1000ULL);
    EXPECT_TRUE(wd.disconnected());
    EXPECT_TRUE(wd.prefer_shared());
    EXPECT_EQ(wd.WaitIntervalMs(), 10u);
    EXPECT_EQ(wd.next_rebuild_us(), t + 1'000'000ULL);
    EXPECT_EQ(wd.stall_retry_us(), 2'000'000ULL);
  }

  // Immediately after stall, the 500 ms since seq_moved are owed in silence!
  // 500'000 / 5333 = 93 blocks owed.
  const uint32_t owed_after_stall = wd.ConsumeSilentDrainPeriods(
      t, /*stream_initialized=*/false, /*paused=*/false, 128);
  EXPECT_EQ(owed_after_stall, 93u);

  // Subsequent 10 ms ticks drain 1-2 blocks each (~187.5 blocks/sec).
  uint32_t drained_in_100ms = 0;
  for (int i = 0; i < 10; ++i) {
    t += 10'000;
    EXPECT_FALSE(wd.ShouldAttemptRebuild(t, /*paused=*/false));
    drained_in_100ms +=
        wd.ConsumeSilentDrainPeriods(t, false, /*paused=*/false, 128);
  }
  EXPECT_TRUE(drained_in_100ms >= 18u && drained_in_100ms <= 20u);

  // Pausing while disconnected stops draining and does not build a burst.
  t += 500'000;
  EXPECT_EQ(wd.ConsumeSilentDrainPeriods(t, false, /*paused=*/true, 128), 0u);
  t += 10'000;
  const uint32_t after_resume =
      wd.ConsumeSilentDrainPeriods(t, false, /*paused=*/false, 128);
  EXPECT_TRUE(after_resume >= 1u && after_resume <= 2u);

  // Advance to rebuild time (1s after stall) and verify exponential backoff:
  // 1s -> 2s -> 4s -> 8s -> 16s -> 30s -> 30s.
  const std::vector<uint64_t> expected_delays_ms = {2000, 4000, 8000, 16000,
                                                    30000, 30000};
  for (uint64_t expected_ms : expected_delays_ms) {
    t = wd.next_rebuild_us();
    EXPECT_TRUE(wd.ShouldAttemptRebuild(t, /*paused=*/false));
    wd.OnDisconnectedRebuildAttempted(/*opened=*/true, paused_seq, t);
    EXPECT_FALSE(wd.disconnected());
    t += 500'000;
    auto d = wd.CheckConnectedStream(paused_seq, /*paused=*/false,
                                     /*was_exclusive=*/false, t);
    EXPECT_TRUE(d.stalled);
    EXPECT_EQ(d.retry_delay_ms, expected_ms);
  }

  // Reopen and run healthy for 5 seconds -> stall counter and backoff forgiven,
  // while prefer_shared remains true for the session.
  t = wd.next_rebuild_us();
  wd.OnDisconnectedRebuildAttempted(/*opened=*/true, 100, t);
  t += 4'950'000;
  {
    auto d = wd.CheckConnectedStream(200, false, false, t);
    EXPECT_FALSE(d.forgiven);
    EXPECT_TRUE(wd.consecutive_stalls() > 0u);
  }
  t += 50'000;
  {
    auto d = wd.CheckConnectedStream(201, false, false, t);
    EXPECT_TRUE(d.forgiven);
    EXPECT_EQ(wd.consecutive_stalls(), 0u);
    EXPECT_EQ(wd.stall_retry_us(), 1'000'000ULL);
    EXPECT_TRUE(wd.prefer_shared());
  }
}

void TestConcurrentProducerAndSilentDrainTSan() {
  // Stress producer (guest submitting audio blocks + occasional top-ups) vs
  // recovery-thread silent pacer under TSan: verifies zero deadlock & 0 races.
  constexpr int kMaxCredits = 4;
  constexpr uint32_t kTotalBlocks = 400;
  BoundedSemaphore sem(/*initial=*/kMaxCredits, /*maximum=*/kMaxCredits);
  std::atomic<uint32_t> ring_write{0};
  std::atomic<uint32_t> ring_read{0};
  std::atomic<bool> producer_done{false};
  std::atomic<uint32_t> total_drained{0};

  // Seed extra top-up blocks exceeding max_count to exercise saturation!
  ring_write.store(6, std::memory_order_release);

  std::thread producer([&]() {
    for (uint32_t i = 0; i < kTotalBlocks; ++i) {
      const bool ok = sem.WaitFor(std::chrono::milliseconds(2000));
      EXPECT_TRUE(ok);
      if (!ok) {
        break;
      }
      const uint32_t w = ring_write.load(std::memory_order_relaxed);
      ring_write.store(w + 1, std::memory_order_release);
    }
    producer_done.store(true, std::memory_order_release);
  });

  std::thread pacer([&]() {
    while (!producer_done.load(std::memory_order_acquire) ||
           ring_read.load(std::memory_order_relaxed) !=
               ring_write.load(std::memory_order_acquire)) {
      const SilentDrainResult r = DrainRingAndGrantCredits(
          ring_read, ring_write, 6, [&]() { return sem.Release(1); });
      total_drained.fetch_add(r.played, std::memory_order_relaxed);
      std::this_thread::yield();
    }
  });

  producer.join();
  pacer.join();

  EXPECT_EQ(ring_write.load(), kTotalBlocks + 6u);
  EXPECT_EQ(ring_read.load(), kTotalBlocks + 6u);
  EXPECT_EQ(total_drained.load(), kTotalBlocks + 6u);
}

void TestSourceContracts(const std::filesystem::path& cpp_root) {
  const std::string hdr = ReadFile(cpp_root / "xe_aaudio_audio_driver.h");
  const std::string src = ReadFile(cpp_root / "xe_aaudio_audio_driver.cpp");

  EXPECT_TRUE(hdr.find("CloseStreamLocked()") != std::string::npos);
  EXPECT_TRUE(hdr.find("prefer_shared_") != std::string::npos);
  EXPECT_TRUE(hdr.find("callback_seq_") != std::string::npos);
  EXPECT_TRUE(hdr.find("paused_") != std::string::npos);
  EXPECT_TRUE(hdr.find("inject_stall_") != std::string::npos);

  EXPECT_TRUE(src.find("xe_aaudio_stall_watchdog.h") != std::string::npos);
  EXPECT_TRUE(src.find("DrainRingAndGrantCredits(") != std::string::npos);
  EXPECT_TRUE(src.find("semaphore_->Release(1, nullptr)") != std::string::npos);
  EXPECT_TRUE(src.find("AAudioStallWatchdog") != std::string::npos);
  EXPECT_TRUE(src.find("debug.xendroid.aaudio_stall") != std::string::npos);
  EXPECT_TRUE(src.find("prefer_shared_ = true;") != std::string::npos);
  // Existing Xendroid+ contracts preserved:
  EXPECT_TRUE(src.find("ComputeAAudioHighDrainDepth(") != std::string::npos);
  EXPECT_TRUE(src.find("AudioSanity:") != std::string::npos);
  EXPECT_TRUE(
      src.find("semaphore_->Release(static_cast<int>(releases), nullptr)") !=
      std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestBoundedSemaphoreDeadlockFix();
  TestStallWatchdogLifecycleAndBackoff();
  TestConcurrentProducerAndSilentDrainTSan();
  if (argc > 1) {
    TestSourceContracts(std::filesystem::path(argv[1]));
  }
  if (g_failures != 0) {
    std::fprintf(stderr, "xenolith_aaudio_watchdog_test: %d FAILURE(S)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_aaudio_watchdog_test: ALL TESTS PASSED\n");
  return 0;
}
