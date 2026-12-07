// Unit, concurrency (TSan), and source-contract tests for BUG-19:
// strict ZPD occlusion-query on-demand physical read-watch retirement.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "xenia/gpu/zpd_strict_watch_logic.h"

namespace {

using xe::gpu::ComputeStrictZpdWatchRange;
using xe::gpu::kDefaultStrictZpdIdleTimeoutNs;
using xe::gpu::kStrictZpdPageSize;
using xe::gpu::StrictZpdArmPlan;
using xe::gpu::StrictZpdRetireReason;
using xe::gpu::StrictZpdWatchRange;
using xe::gpu::ZpdStrictReadWatchState;

int g_failures = 0;

void CheckImpl(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define CHECK(expr) CheckImpl(static_cast<bool>(expr), #expr, __LINE__)

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "FAIL: could not open %s\n", path.c_str());
    ++g_failures;
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string ExtractFunctionBody(const std::string& src,
                                const std::string& signature) {
  const size_t pos = src.find(signature);
  if (pos == std::string::npos) {
    return {};
  }
  const size_t brace_open = src.find('{', pos + signature.size());
  if (brace_open == std::string::npos) {
    return {};
  }
  int depth = 1;
  for (size_t i = brace_open + 1; i < src.size(); ++i) {
    if (src[i] == '{') {
      ++depth;
    } else if (src[i] == '}') {
      --depth;
      if (depth == 0) {
        return src.substr(brace_open, i - brace_open + 1);
      }
    }
  }
  return {};
}

void TestWatchRangeAlignmentAndClamping() {
  // Single-page aligned record.
  const StrictZpdWatchRange r0 = ComputeStrictZpdWatchRange(0x10001040u, 64u);
  CHECK(r0.valid);
  CHECK(r0.page_base == 0x10001000u);
  CHECK(r0.page_length == kStrictZpdPageSize);
  CHECK(r0.page_first == 0x10001u);
  CHECK(r0.page_last == 0x10001u);

  // Record straddling a 4 KiB page boundary.
  const StrictZpdWatchRange r_cross =
      ComputeStrictZpdWatchRange(0x10000FE0u, 64u);
  CHECK(r_cross.valid);
  CHECK(r_cross.page_base == 0x10000000u);
  CHECK(r_cross.page_length == 2u * kStrictZpdPageSize);
  CHECK(r_cross.page_first == 0x10000u);
  CHECK(r_cross.page_last == 0x10001u);

  // High alias bits masked to 512 MiB physical space (29 bits).
  const StrictZpdWatchRange r_alias =
      ComputeStrictZpdWatchRange(0xA0123400u, 16u);
  CHECK(r_alias.valid);
  CHECK(r_alias.page_base == 0x00123000u);
  CHECK(r_alias.page_length == kStrictZpdPageSize);
  CHECK(r_alias.page_first == 0x00123u);
  CHECK(r_alias.page_last == 0x00123u);

  // End clamped to 0x1FFFFFFF (top of 512 MiB physical memory).
  const StrictZpdWatchRange r_top =
      ComputeStrictZpdWatchRange(0x1FFFFFF0u, 64u);
  CHECK(r_top.valid);
  CHECK(r_top.page_base == 0x1FFFF000u);
  CHECK(r_top.page_length == kStrictZpdPageSize);
  CHECK(r_top.page_first == 0x1FFFFu);
  CHECK(r_top.page_last == 0x1FFFFu);

  // Invalid zero address, masked-zero address, and zero length.
  CHECK(!ComputeStrictZpdWatchRange(0u, 64u).valid);
  CHECK(!ComputeStrictZpdWatchRange(0xA0000000u, 64u).valid);
  CHECK(!ComputeStrictZpdWatchRange(0x10001000u, 0u).valid);
}

void TestGenerationWraparound() {
  using S = ZpdStrictReadWatchState;
  CHECK(!S::IsGenerationNewer(0u, 0u));
  CHECK(!S::IsGenerationNewer(0u, 5u));
  CHECK(S::IsGenerationNewer(1u, 0u));
  CHECK(S::IsGenerationNewer(2u, 1u));
  CHECK(!S::IsGenerationNewer(1u, 2u));
  CHECK(!S::IsGenerationNewer(42u, 42u));
  // Wraparound across 29-bit max (0x1FFFFFFF -> 1, skipping 0).
  CHECK(S::IsGenerationNewer(1u, S::kGenMask32));
  CHECK(!S::IsGenerationNewer(S::kGenMask32, 1u));
  CHECK(S::IsGenerationNewer(5u, S::kGenMask32 - 3u));
  CHECK(!S::IsGenerationNewer(S::kGenMask32 - 3u, 5u));
}

void TestWatchArmFailureFallback() {
  ZpdStrictReadWatchState st;

  // Callback registration failure -> must fall back to immediate retire.
  const StrictZpdArmPlan p_nocb = st.PrepareArm(0x12345000u, 64u, false);
  CHECK(!p_nocb.should_enable_watch);
  CHECK(!p_nocb.disarm_previous.valid);
  CHECK(st.watch_arm_failed());
  CHECK(!st.is_armed());
  CHECK(st.EvaluateActiveRetire(true) == StrictZpdRetireReason::kWatchArmFailed);
  CHECK(st.EvaluateIdleRetire(true, 1000u, false) ==
        StrictZpdRetireReason::kWatchArmFailed);
  CHECK(st.EvaluateIdleRetire(false, 1000u, false) ==
        StrictZpdRetireReason::kDefer);

  // Arm valid page first, then fail on zero record address -> returns old page
  // range to disarm so no page watch leaks.
  const StrictZpdArmPlan p_ok = st.PrepareArm(0x12345000u, 64u, true);
  CHECK(p_ok.should_enable_watch);
  CHECK(st.is_armed());
  CHECK(!st.watch_arm_failed());

  const StrictZpdArmPlan p_zero = st.PrepareArm(0u, 64u, true);
  CHECK(!p_zero.should_enable_watch);
  CHECK(p_zero.disarm_previous.valid);
  CHECK(p_zero.disarm_previous.page_base == 0x12345000u);
  CHECK(st.watch_arm_failed());
  CHECK(st.EvaluateIdleRetire(true, 2000u, false) ==
        StrictZpdRetireReason::kWatchArmFailed);

  // Zero record length also triggers fallback.
  const StrictZpdArmPlan p_len0 = st.PrepareArm(0x12345000u, 0u, true);
  CHECK(!p_len0.should_enable_watch);
  CHECK(st.watch_arm_failed());
}

void TestMomentaryRingDrainAndContinuousIdleTimeout() {
  ZpdStrictReadWatchState st;
  const StrictZpdArmPlan p = st.PrepareArm(0x08004100u, 64u, true);
  CHECK(p.should_enable_watch);
  CHECK(st.EvaluateActiveRetire(true) == StrictZpdRetireReason::kDefer);

  // AC1 pattern: 3 momentary ring drains per frame, each 1.5 ms (< 2 ms).
  uint64_t t = 10'000'000ull;
  for (int burst = 0; burst < 6; ++burst) {
    CHECK(st.EvaluateIdleRetire(true, t, false) ==
          StrictZpdRetireReason::kDefer);
    CHECK(st.EvaluateIdleRetire(true, t + 1'500'000ull, false) ==
          StrictZpdRetireReason::kDefer);
    // Worker resumes executing PM4 commands -> continuous idle resets.
    st.ResetIdleTimer();
    t += 5'000'000ull;
  }

  // WAIT_REG_MEM backoff pattern: repeated PrepareForWait without resetting
  // the idle timer MUST retire once continuous idle hits >= 2 ms.
  const uint64_t wait_start = t;
  CHECK(st.EvaluateIdleRetire(true, wait_start, false) ==
        StrictZpdRetireReason::kDefer);
  CHECK(st.EvaluateIdleRetire(true, wait_start + 500'000ull, false) ==
        StrictZpdRetireReason::kDefer);
  CHECK(st.EvaluateIdleRetire(true,
                              wait_start + kDefaultStrictZpdIdleTimeoutNs - 1u,
                              false) == StrictZpdRetireReason::kDefer);
  CHECK(st.EvaluateIdleRetire(true, wait_start + kDefaultStrictZpdIdleTimeoutNs,
                              false) == StrictZpdRetireReason::kIdleTimeout);

  // Non-monotonic timestamp safeguard (never underflows uint64_t).
  st.ResetIdleTimer();
  CHECK(st.EvaluateIdleRetire(true, 50'000'000ull, false) ==
        StrictZpdRetireReason::kDefer);
  CHECK(st.EvaluateIdleRetire(true, 49'000'000ull, false) ==
        StrictZpdRetireReason::kDefer);
}

void TestCpuReadHitDisjointAndRearmTransitions() {
  ZpdStrictReadWatchState st;
  const StrictZpdArmPlan p1 = st.PrepareArm(0x10000FE0u, 64u, true);
  CHECK(p1.should_enable_watch);
  CHECK(!p1.disarm_previous.valid);
  CHECK(!p1.same_page_as_previous);
  CHECK(!p1.previous_read_observed);
  CHECK(p1.arm.page_base == 0x10000000u);
  CHECK(p1.arm.page_length == 0x2000u);

  // Disjoint pages and zero-length faults must be ignored.
  CHECK(!st.OnPhysicalMemoryRead(0x0FFFF000u, 0x1000u));
  CHECK(!st.OnPhysicalMemoryRead(0x10002000u, 0x1000u));
  CHECK(!st.OnPhysicalMemoryRead(0x10000000u, 0u));
  CHECK(!st.HasObservedCpuRead());
  CHECK(st.EvaluateActiveRetire(true) == StrictZpdRetireReason::kDefer);
  CHECK(st.EvaluateIdleRetire(true, 100u, false) ==
        StrictZpdRetireReason::kDefer);

  // Multi-page fault overlapping second page (0x10001000) hits!
  CHECK(st.OnPhysicalMemoryRead(0x10001000u, 0x2000u));
  CHECK(st.HasObservedCpuRead());
  CHECK(st.EvaluateActiveRetire(true) ==
        StrictZpdRetireReason::kCpuReadObserved);
  CHECK(st.EvaluateIdleRetire(true, 101u, false) ==
        StrictZpdRetireReason::kCpuReadObserved);

  // Same-slot reuse takes priority over everything when pending.
  CHECK(st.EvaluateIdleRetire(true, 101u, true) ==
        StrictZpdRetireReason::kSameSlotReuse);

  // Re-arming the exact same page range after a read hit reports
  // same_page_as_previous=true, previous_read_observed=true (so caller re-arms
  // the downgraded page), no disarm_previous, and clears HasObservedCpuRead for
  // the new generation.
  const StrictZpdArmPlan p2 = st.PrepareArm(0x10000FF0u, 32u, true);
  CHECK(p2.should_enable_watch);
  CHECK(p2.same_page_as_previous);
  CHECK(p2.previous_read_observed);
  CHECK(!p2.disarm_previous.valid);
  CHECK(!st.HasObservedCpuRead());
  CHECK(st.EvaluateIdleRetire(true, 200u, false) ==
        StrictZpdRetireReason::kDefer);

  // Re-arming a same page with NO intervening read hit keeps
  // previous_read_observed=false (avoids redundant mprotect).
  const StrictZpdArmPlan p3 = st.PrepareArm(0x10000FE8u, 48u, true);
  CHECK(p3.same_page_as_previous);
  CHECK(!p3.previous_read_observed);
  CHECK(!p3.disarm_previous.valid);

  // Partially overlapping page transition (2 pages -> 1 page) returns the old
  // 2-page range in disarm_previous so caller disarms first then re-arms 1 page.
  const StrictZpdArmPlan p4 = st.PrepareArm(0x10001020u, 64u, true);
  CHECK(p4.should_enable_watch);
  CHECK(!p4.same_page_as_previous);
  CHECK(p4.disarm_previous.valid);
  CHECK(p4.disarm_previous.page_base == 0x10000000u);
  CHECK(p4.disarm_previous.page_length == 0x2000u);
  CHECK(p4.arm.page_base == 0x10001000u);
  CHECK(p4.arm.page_length == 0x1000u);

  // Fault on former first page (0x10000000) is now ignored.
  CHECK(!st.OnPhysicalMemoryRead(0x10000000u, 0x1000u));
  CHECK(!st.HasObservedCpuRead());

  // Disarm returns previous range and suppresses subsequent faults.
  const StrictZpdWatchRange disarmed = st.Disarm();
  CHECK(disarmed.valid);
  CHECK(disarmed.page_base == 0x10001000u);
  CHECK(disarmed.page_length == 0x1000u);
  CHECK(!st.is_armed());
  CHECK(!st.OnPhysicalMemoryRead(0x10001000u, 0x1000u));
  CHECK(!st.HasObservedCpuRead());
  // Second Disarm is an idempotent no-op.
  CHECK(!st.Disarm().valid);
}

void TestConcurrentFaultHandlerStress() {
  ZpdStrictReadWatchState st;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> fault_hits{0};
  std::atomic<uint64_t> fault_misses{0};

  constexpr uint32_t kAddresses[4] = {
      0x11000040u,
      0x11000FE0u,  // straddles 0x11000 / 0x11001
      0x11002080u,
      0x11005000u,
  };

  // 4 simulated guest CPU fault-handler threads calling OnPhysicalMemoryRead
  // concurrently while the GPU CP thread cycles PrepareArm/Evaluate/Disarm.
  std::vector<std::thread> readers;
  readers.reserve(4);
  for (int tid = 0; tid < 4; ++tid) {
    readers.emplace_back([&, tid]() {
      uint32_t step = static_cast<uint32_t>(tid) * 17u;
      while (!stop.load(std::memory_order_acquire)) {
        const uint32_t addr = (step & 3u) == 3u
                                  ? 0x18000000u + ((step & 15u) << 12)
                                  : (kAddresses[step & 3u] & ~0xFFFu);
        const uint32_t len = (step & 7u) == 0u ? 0x2000u : 0x1000u;
        if (st.OnPhysicalMemoryRead(addr, len)) {
          fault_hits.fetch_add(1u, std::memory_order_relaxed);
        } else {
          fault_misses.fetch_add(1u, std::memory_order_relaxed);
        }
        ++step;
      }
    });
  }

  uint64_t observed_retires = 0;
  uint64_t deferred_polls = 0;
  uint64_t now_ns = 1'000'000ull;
  for (uint32_t iter = 0; iter < 8000u; ++iter) {
    const uint32_t target = kAddresses[iter & 3u];
    const StrictZpdArmPlan plan = st.PrepareArm(target, 64u, true);
    CHECK(plan.should_enable_watch);
    for (int poll = 0; poll < 4; ++poll) {
      now_ns += 100'000ull;
      const StrictZpdRetireReason r = st.EvaluateIdleRetire(true, now_ns, false);
      if (r == StrictZpdRetireReason::kCpuReadObserved) {
        ++observed_retires;
        break;
      }
      if (r == StrictZpdRetireReason::kDefer) {
        ++deferred_polls;
      }
    }
    if ((iter & 3u) == 3u) {
      (void)st.Disarm();
    }
    if ((iter & 15u) == 0u) {
      std::this_thread::yield();
    }
  }

  stop.store(true, std::memory_order_release);
  for (auto& t : readers) {
    t.join();
  }
  (void)st.Disarm();

  CHECK(fault_hits.load(std::memory_order_relaxed) +
            fault_misses.load(std::memory_order_relaxed) >
        0u);
  CHECK(observed_retires + deferred_polls > 0u);
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string gpu_dir = cpp_root + "/xenia/src/xenia/gpu";
  const std::string hdr = ReadFile(gpu_dir + "/zpd_strict_watch_logic.h");
  const std::string cp_h = ReadFile(gpu_dir + "/command_processor.h");
  const std::string cp_cc = ReadFile(gpu_dir + "/command_processor.cc");
  const std::string pm4_h =
      ReadFile(gpu_dir + "/pm4_command_processor_implement.h");
  const std::string vcp_cc =
      ReadFile(gpu_dir + "/vulkan/vulkan_command_processor.cc");

  // Signal-safety: pure header must not pull in mutexes or heap allocations.
  CHECK(hdr.find("<mutex>") == std::string::npos);
  CHECK(hdr.find("std::mutex") == std::string::npos);
  CHECK(hdr.find("malloc(") == std::string::npos);
  CHECK(hdr.find("calloc(") == std::string::npos);
  CHECK(hdr.find("realloc(") == std::string::npos);
  CHECK(hdr.find("operator new") == std::string::npos);
  CHECK(hdr.find("make_unique") == std::string::npos);
  CHECK(hdr.find("make_shared") == std::string::npos);
  CHECK(hdr.find("<vector>") == std::string::npos);
  CHECK(hdr.find("<memory>") == std::string::npos);
  CHECK(hdr.find("is_always_lock_free") != std::string::npos);

  // CommandProcessor header declarations & ResetZPDState cleanup.
  CHECK(cp_h.find("zpd_strict_watch_logic.h") != std::string::npos);
  CHECK(cp_h.find("ZpdStrictReadCallbackThunk") != std::string::npos);
  CHECK(cp_h.find("ArmStrictZpdPendingRetire") != std::string::npos);
  CHECK(cp_h.find("ClearStrictZpdPendingRetire") != std::string::npos);
  CHECK(cp_h.find("ShutdownStrictZpdReadWatch") != std::string::npos);
  CHECK(cp_h.find("PollStrictZpdPendingRetireOnWait") != std::string::npos);
  CHECK(cp_h.find("PumpPendingRetireIfDemanded") != std::string::npos);
  const std::string reset_body = ExtractFunctionBody(cp_h, "void ResetZPDState()");
  CHECK(!reset_body.empty());
  CHECK(reset_body.find("ClearStrictZpdPendingRetire();") != std::string::npos);

  // CommandProcessor lifecycle: Shutdown, ShutdownContext, Restore (-> ResetZPDState).
  const std::string shutdown_body =
      ExtractFunctionBody(cp_cc, "void CommandProcessor::Shutdown()");
  CHECK(shutdown_body.find("ShutdownStrictZpdReadWatch();") !=
        std::string::npos);
  const std::string shutdown_ctx_body =
      ExtractFunctionBody(cp_cc, "void CommandProcessor::ShutdownContext()");
  CHECK(shutdown_ctx_body.find("ShutdownStrictZpdReadWatch();") !=
        std::string::npos);
  const std::string restore_body =
      ExtractFunctionBody(cp_cc, "bool CommandProcessor::Restore(");
  CHECK(restore_body.find("ResetZPDState();") != std::string::npos);

  // EndZPDReport arms read-watch instead of blindly setting handle only.
  const std::string end_zpd_body =
      ExtractFunctionBody(cp_cc, "bool CommandProcessor::EndZPDReport(");
  CHECK(end_zpd_body.find(
            "ArmStrictZpdPendingRetire(report_handle, report_record_base);") !=
        std::string::npos);

  // PrepareForWait routes through PollStrictZpdPendingRetireOnWait (no raw
  // unconditional PumpPendingRetire()).
  const std::string pfw_body =
      ExtractFunctionBody(cp_cc, "void CommandProcessor::PrepareForWait()");
  CHECK(pfw_body.find("PollStrictZpdPendingRetireOnWait(") !=
        std::string::npos);
  CHECK(pfw_body.find("PumpPendingRetire();") == std::string::npos);

  // PollStrictZpdPendingRetireOnWait always performs non-blocking
  // PollCompletedSubmission() + PumpQueryResolves() before blocking retire.
  const std::string poll_body = ExtractFunctionBody(
      cp_cc, "void CommandProcessor::PollStrictZpdPendingRetireOnWait(");
  const size_t pos_poll_sub = poll_body.rfind("PollCompletedSubmission();");
  const size_t pos_pump_res = poll_body.find("PumpQueryResolves();");
  const size_t pos_pump_ret = poll_body.find("PumpPendingRetire();");
  CHECK(pos_poll_sub != std::string::npos);
  CHECK(pos_pump_res != std::string::npos);
  CHECK(pos_pump_ret != std::string::npos);
  CHECK(pos_poll_sub < pos_pump_res);
  CHECK(pos_pump_res < pos_pump_ret);

  // WorkerThreadMain polls inside the idle loop and resets timer on resume.
  const std::string worker_body =
      ExtractFunctionBody(cp_cc, "void CommandProcessor::WorkerThreadMain()");
  CHECK(worker_body.find("PollStrictZpdPendingRetireOnWait(") !=
        std::string::npos);
  CHECK(worker_body.find("ResetStrictZpdIdleTimer();") != std::string::npos);

  // WAIT_REG_MEM resets idle timer only when exiting the wait loop, not inside
  // ReturnFromWait().
  CHECK(pm4_h.find("COMMAND_PROCESSOR::ResetStrictZpdIdleTimer();") !=
        std::string::npos);

  // Resolution handlers disarm watch immediately when pending handle resolves.
  const std::string on_res_body =
      ExtractFunctionBody(cp_cc, "void CommandProcessor::OnZPDQueryResolved(");
  CHECK(on_res_body.find("ClearStrictZpdPendingRetire();") !=
        std::string::npos);
  const std::string on_cnt_body = ExtractFunctionBody(
      cp_cc, "void CommandProcessor::OnZPDQueryCountsResolved(");
  CHECK(on_cnt_body.find("ClearStrictZpdPendingRetire();") !=
        std::string::npos);

  // ArmStrictZpdPendingRetire disarms previous range BEFORE enabling new range.
  const std::string arm_body = ExtractFunctionBody(
      cp_cc, "void CommandProcessor::ArmStrictZpdPendingRetire(");
  const size_t pos_prep = arm_body.find("zpd_strict_watch_.PrepareArm(");
  const size_t pos_disarm = arm_body.find("DisarmPhysicalReadWatches(");
  const size_t pos_enable =
      arm_body.find("EnablePhysicalMemoryAccessCallbacks(");
  CHECK(pos_prep != std::string::npos);
  CHECK(pos_disarm != std::string::npos);
  CHECK(pos_enable != std::string::npos);
  CHECK(pos_prep < pos_disarm);
  CHECK(pos_disarm < pos_enable);

  // VulkanCommandProcessor active boundaries must not call unconditional
  // blocking PumpPendingRetire().
  CHECK(vcp_cc.find("PumpPendingRetire();") == std::string::npos);
  size_t demanded_count = 0;
  size_t search_pos = 0;
  while ((search_pos = vcp_cc.find("PumpPendingRetireIfDemanded();",
                                   search_pos)) != std::string::npos) {
    ++demanded_count;
    search_pos += 1;
  }
  CHECK(demanded_count == 3u);
}

}  // namespace

int main(int argc, char** argv) {
  TestWatchRangeAlignmentAndClamping();
  TestGenerationWraparound();
  TestWatchArmFailureFallback();
  TestMomentaryRingDrainAndContinuousIdleTimeout();
  TestCpuReadHitDisjointAndRearmTransitions();
  TestConcurrentFaultHandlerStress();
  if (argc >= 2) {
    TestSourceContracts(argv[1]);
  }
  if (g_failures != 0) {
    std::fprintf(stderr, "zpd_strict_watch_logic_test: %d failure(s)\n",
                 g_failures);
    return 1;
  }
  std::printf("zpd_strict_watch_logic_test: PASS\n");
  return 0;
}
