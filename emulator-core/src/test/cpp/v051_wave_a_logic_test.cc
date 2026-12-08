// SPDX-License-Identifier: BSD-3-Clause
// Deterministic unit, TSan concurrency, and source-contract tests for v0.5.1
// Wave A forensic fixes:
// - BUG-09: UMA read-watch probe eligibility for [64 KB, 256 KB) targets
//           (demoting stale targets without breaking R22 @ 0x1A385000 or
//           lowering the >= 256 KB unread-skip threshold).
// - BUG-10: AwaitAllQueueOperationsCompletion(prime_drained_submissions=false)
//           on recurring UMA/resolve drains + 2-submission kickstart window
//           with per-frame cooldown (DrainedSubmissionPrimeState).
// - BUG-16: ADPF real frame-cap deadline (<= 33.33 ms, never observed avg),
//           smooth thermal headroom step-down, active-thread filter
//           (load >= 35%) + pinned GPU Commands, /proc stat parsing, and
//           multi-threaded TSan safety.
// - BUG-20: 2-bit abstract domain (kBounded / kFiniteUnbounded /
//           kMayBeNonFinite) for spirv_nonfinite_analysis.{h,cc} fixing
//           vfetch/tfetch taint, PS r0..r15 inputs, ALU overflow, NaN/Inf
//           float constants, and _sat NClamp clear; plus regional Resonance of
//           Fate Title IDs (0x53450832, 0x5345883C) keeping 0x53450839 intact.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define XENIA_GPU_DRAW_CUTS_PURE_LOGIC_ONLY
#include "xenia/gpu/vulkan/vulkan_command_processor.h"

#include "xenia/gpu/spirv_nonfinite_analysis.h"
#include "xenia/kernel/adpf_tid_registry.h"

namespace {

namespace fs = std::filesystem;

#define WAVEA_CHECK(cond)                                                     \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::fprintf(stderr, "v051_wave_a_logic_test FAILED (%s:%d): %s\n",     \
                   __FILE__, __LINE__, #cond);                                \
      std::abort();                                                           \
    }                                                                         \
  } while (false)

std::string NormalizeNewlines(std::string s) {
  s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
  return s;
}

std::string ReadSourceText(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  WAVEA_CHECK(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  return NormalizeNewlines(ss.str());
}

fs::path ResolveRepoRoot(int argc, char** argv) {
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    const fs::path arg(argv[1]);
    if (fs::exists(arg / "emulator-core" / "src" / "main" / "cpp" / "xenia")) {
      return arg;
    }
    if (fs::exists(arg / "xenia" / "src" / "xenia")) {
      return arg.parent_path().parent_path().parent_path().parent_path();
    }
  }
  const fs::path by_file = fs::path(__FILE__)
                               .parent_path()
                               .parent_path()
                               .parent_path()
                               .parent_path()
                               .parent_path();
  if (fs::exists(by_file / "emulator-core" / "src" / "main" / "cpp" / "xenia")) {
    return by_file;
  }
  return fs::current_path();
}

// ============================================================================
// 1. BUG-09: UMA Read-Watch probe eligibility for [64 KB, 256 KB) targets
// ============================================================================
void TestBug09UmaReadWatchSmallTargetProbe(const fs::path& repo_root) {
  namespace dc = xe::gpu::draw_cuts;

  WAVEA_CHECK(dc::kUmaReadbackStaleFrameGap == 64u);
  WAVEA_CHECK(dc::kUmaCpuReadProbeIntervalFrames == 120u);
  WAVEA_CHECK(dc::kUmaCpuReadProbeGraceFrames == 32u);

  // P1-4: ComputeUmaReadWatchMinBytes uses uint64_t arithmetic clamped to
  // [0, UINT32_MAX] and never silently clamps values > 64 KiB back to 64 KiB.
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(-1) == 0u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(INT32_MIN) == 0u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(0) == 0u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(64) == 64u * 1024u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(256) == 256u * 1024u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(512) == 512u * 1024u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(4194303) == 4194303u * 1024u);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(4194304) == UINT32_MAX);
  WAVEA_CHECK(dc::ComputeUmaReadWatchMinBytes(INT32_MAX) == UINT32_MAX);

  constexpr uint32_t kArmMin64 = dc::ComputeUmaReadWatchMinBytes(64);
  WAVEA_CHECK(kArmMin64 == 64u * 1024u);
  // Raising min_kb above 64 (e.g. 256) MUST disable unread-skip & force_reseed
  // tracking for [64, 256) KB targets instead of being silently clamped to 64.
  constexpr uint32_t kArmMin256 = dc::ComputeUmaReadWatchMinBytes(256);
  WAVEA_CHECK(kArmMin256 == 256u * 1024u);
  WAVEA_CHECK(!dc::IsUmaReadWatchProbeEligible(128u * 1024u, kArmMin256));
  WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
      216u * 1024u, kArmMin256, false, false, false, true, false));
  WAVEA_CHECK(dc::ShouldSkipUnreadUmaResolve(
      256u * 1024u, kArmMin256, false, false, false, true, false));
  // Overflow boundary (4194304 KiB -> UINT32_MAX) MUST never wrap to 0 and
  // skip 16 KB Forza tiles.
  constexpr uint32_t kArmMinMax = dc::ComputeUmaReadWatchMinBytes(4194304);
  WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
      16u * 1024u, kArmMinMax, false, false, false, true, false));

  // Probe eligibility tracks uma_arm_min_bytes (64 KB), NOT 256 KB.
  WAVEA_CHECK(!dc::IsUmaReadWatchProbeEligible(32u * 1024u, kArmMin64));
  WAVEA_CHECK(!dc::IsUmaReadWatchProbeEligible(64u * 1024u - 1u, kArmMin64));
  WAVEA_CHECK(dc::IsUmaReadWatchProbeEligible(64u * 1024u, kArmMin64));
  WAVEA_CHECK(dc::IsUmaReadWatchProbeEligible(128u * 1024u, kArmMin64));
  WAVEA_CHECK(dc::IsUmaReadWatchProbeEligible(216u * 1024u, kArmMin64));
  WAVEA_CHECK(dc::IsUmaReadWatchProbeEligible(256u * 1024u, kArmMin64));
  WAVEA_CHECK(dc::IsUmaReadWatchProbeEligible(4u * 1024u * 1024u, kArmMin64));
  // If min_kb = 0, arm_min is 0 and even 4 KB targets are probe-eligible.
  WAVEA_CHECK(dc::IsUmaReadWatchProbeEligible(4u * 1024u, 0u));

  // Case A: 11 Fable II [64, 256) KB targets (R0 = 128 KB + 10x 216 KB) read
  // once during loading at frame 10, then never read again in gameplay.
  // All 11 MUST demote at frame 10 + 120 + 32 = 162, and once demoted and
  // proven unread they MUST unread-skip via ShouldSkipUnreadUmaResolve under
  // the default 256 KB CVar (uma_arm_min_bytes = 64 KB), cutting ~1,336 KB/fr
  // of redundant async UMA readback copies while preserving < 64 KB targets.
  const std::array<uint32_t, 11> stale_sizes = {
      128u * 1024u, 216u * 1024u, 216u * 1024u, 216u * 1024u,
      216u * 1024u, 216u * 1024u, 216u * 1024u, 216u * 1024u,
      216u * 1024u, 216u * 1024u, 216u * 1024u,
  };
  for (uint32_t len : stale_sizes) {
    dc::UmaReadWatchState rw{};
    rw.last_copied_aspect = 0u;
    bool raw_page_read = true;
    const bool eligible = dc::IsUmaReadWatchProbeEligible(len, kArmMin64);
    WAVEA_CHECK(eligible);
    WAVEA_CHECK(dc::ShouldTrackUmaForceReseed(false, len, kArmMin64));

    auto dec = dc::EvaluateUmaReadWatch(rw, 0u, raw_page_read, 10u, eligible);
    WAVEA_CHECK(dec.cpu_read_observed && !dec.clear_and_rearm);
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        len, kArmMin64, /*first_watched=*/false, /*rearmed=*/false,
        /*force_reseed=*/false, /*prev_write=*/true, dec.cpu_read_observed));

    for (uint64_t f = 11u; f <= 129u; ++f) {
      dec = dc::EvaluateUmaReadWatch(rw, 0u, raw_page_read, f, eligible);
      WAVEA_CHECK(dec.cpu_read_observed && !dec.clear_and_rearm);
    }
    // Frame 130 (10 + 120): arms periodic probe and stays synced during grace.
    dec = dc::EvaluateUmaReadWatch(rw, 0u, raw_page_read, 130u, eligible);
    WAVEA_CHECK(dec.cpu_read_observed && dec.clear_and_rearm);
    raw_page_read = false;

    for (uint64_t f = 131u; f <= 161u; ++f) {
      dec = dc::EvaluateUmaReadWatch(rw, 0u, raw_page_read, f, eligible);
      WAVEA_CHECK(dec.cpu_read_observed && !dec.clear_and_rearm);
    }
    // Frame 162 (130 + 32): demotes cleanly and becomes unread-skip eligible!
    dec = dc::EvaluateUmaReadWatch(rw, 0u, raw_page_read, 162u, eligible);
    WAVEA_CHECK(!dec.cpu_read_observed && !dec.clear_and_rearm);
    WAVEA_CHECK(!dc::ShouldSyncUmaResolve(false, false, true, false, true,
                                          dec.cpu_read_observed));
    WAVEA_CHECK(dc::ShouldSkipUnreadUmaResolve(
        len, kArmMin64, /*first_watched=*/false, /*rearmed=*/false,
        /*force_reseed=*/false, /*prev_write=*/true, dec.cpu_read_observed));
    // Guard rails: first_watched, rearmed, force_reseed, or !prev_write MUST
    // block unread-skip even for demoted [64, 256) KB targets.
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        len, kArmMin64, /*first_watched=*/true, false, false, true, false));
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        len, kArmMin64, false, /*rearmed=*/true, false, true, false));
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        len, kArmMin64, false, false, /*force_reseed=*/true, true, false));
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        len, kArmMin64, false, false, false, /*prev_write=*/false, false));
  }

  // Case B: Fable II R22 @ 0x1A385000 (216 KB) genuinely read by the CPU
  // every frame AND every 20 frames (< 32-frame grace) -> MUST stay 100%
  // coherent (cpu_read_observed == true, never unread-skipped, always synced!).
  for (uint64_t period : {uint64_t(1u), uint64_t(20u)}) {
    dc::UmaReadWatchState rw{};
    rw.last_copied_aspect = 0u;
    bool watch_armed = true;
    bool raw_page_read = false;
    uint32_t probe_count = 0u;
    constexpr uint32_t kR22Len = 216u * 1024u;
    const bool eligible = dc::IsUmaReadWatchProbeEligible(kR22Len, kArmMin64);

    for (uint64_t f = 1u; f <= 600u; ++f) {
      if (f == 1u || (f % period) == 0u) {
        if (watch_armed) {
          watch_armed = false;
          raw_page_read = true;
        }
      }
      const auto dec =
          dc::EvaluateUmaReadWatch(rw, 0u, raw_page_read, f, eligible);
      WAVEA_CHECK(dec.cpu_read_observed);
      WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
          kR22Len, kArmMin64, false, false, false, true,
          dec.cpu_read_observed));
      WAVEA_CHECK(dc::ShouldSyncUmaResolve(false, false, true, false, true,
                                           dec.cpu_read_observed));
      if (dec.clear_and_rearm) {
        raw_page_read = false;
        watch_armed = true;
        ++probe_count;
      }
    }
    WAVEA_CHECK(probe_count >= 3u);
  }

  // Case C: < 64 KB targets (Forza Horizon 16 KB decal tiles, NFS:MW 4 KB
  // auto-exposure, and boundary 64 KB - 1) MUST NEVER track force_reseed in
  // UMA mode and MUST NEVER unread-skip.
  for (uint32_t small_len :
       {uint32_t(4u * 1024u), uint32_t(16u * 1024u), uint32_t(32u * 1024u),
        uint32_t(64u * 1024u - 1u)}) {
    WAVEA_CHECK(!dc::ShouldTrackUmaForceReseed(/*mapped_sync_readback=*/false,
                                               small_len, kArmMin64));
    WAVEA_CHECK(dc::ShouldTrackUmaForceReseed(/*mapped_sync_readback=*/true,
                                              small_len, kArmMin64));
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        small_len, kArmMin64, /*first_watched=*/false, /*rearmed=*/false,
        /*force_reseed=*/false, /*prev_write=*/true,
        /*cpu_read_observed=*/false));
  }

  // Case D: [64, 256) KB scratch reuse across aspects/formats (e.g. FIFA 19
  // #163 128x128 DXT4_5 64 KB lightmap or 128 KB scratch buffer):
  // ShouldTrackUmaForceReseed == true -> format/aspect transition triggers
  // force_reseed, blocking unread-skip and forcing a coherent synchronous
  // reseed; steady-state same-sig frames skip cleanly once proven unread.
  {
    constexpr uint32_t kFifa64Len = 64u * 1024u;
    const uint32_t sig_color_a = dc::MakeResolveSignature(0u, 0x00000302u);
    const uint32_t sig_color_b = dc::MakeResolveSignature(0u, 0x00000402u);
    const uint32_t sig_depth = dc::MakeResolveSignature(4u, 0x00000302u);
    dc::RecentResolveSigSet recent{};

    WAVEA_CHECK(dc::ShouldTrackUmaForceReseed(false, kFifa64Len, kArmMin64));
    // Initial seed: first sig does not force_reseed (prev_write=false handles
    // initial seed).
    WAVEA_CHECK(!recent.RecordAndShouldReseed(sig_color_a, 10u));
    // Next frame with same sig, proven unread -> unread-skip allowed!
    WAVEA_CHECK(!recent.RecordAndShouldReseed(sig_color_a, 11u));
    WAVEA_CHECK(dc::ShouldSkipUnreadUmaResolve(
        kFifa64Len, kArmMin64, false, false, /*force_reseed=*/false,
        /*prev_write=*/true, /*cpu_read_observed=*/false));
    // Format switch (color A -> color B): MUST force_reseed and block skip!
    const bool reseed_fmt = recent.RecordAndShouldReseed(sig_color_b, 12u);
    WAVEA_CHECK(reseed_fmt);
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        kFifa64Len, kArmMin64, false, false, reseed_fmt, true, false));
    WAVEA_CHECK(
        dc::ShouldSyncUmaResolve(false, false, true, reseed_fmt, true, false));
    // Aspect switch (color -> depth): MUST force_reseed and block skip!
    const bool reseed_aspect = recent.RecordAndShouldReseed(sig_depth, 13u);
    WAVEA_CHECK(reseed_aspect);
    WAVEA_CHECK(!dc::ShouldSkipUnreadUmaResolve(
        kFifa64Len, kArmMin64, false, false, reseed_aspect, true, false));
    WAVEA_CHECK(dc::ShouldSyncUmaResolve(false, false, true, reseed_aspect,
                                         true, false));
  }

  // Source contract check.
  const fs::path cp_cc_path =
      repo_root /
      "emulator-core/src/main/cpp/xenia/src/xenia/gpu/command_processor.cc";
  const std::string cp_cc = ReadSourceText(cp_cc_path);
  WAVEA_CHECK(cp_cc.find("readback_resolve_uma_read_watch_min_kb, 64,") !=
              std::string::npos);
  const fs::path vk_cp_cc_path =
      repo_root /
      "emulator-core/src/main/cpp/xenia/src/xenia/gpu/vulkan/"
      "vulkan_command_processor.cc";
  const std::string vk_cp_cc = ReadSourceText(vk_cp_cc_path);
  WAVEA_CHECK(vk_cp_cc.find("draw_cuts::ComputeUmaReadWatchMinBytes(") !=
              std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("std::min(uma_unread_min_bytes,") ==
              std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("draw_cuts::ShouldTrackUmaForceReseed(") !=
              std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("draw_cuts::IsUmaReadWatchProbeEligible("
                            "written_length,\n"
                            "                                                  "
                            "     uma_arm_min_bytes)") != std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("draw_cuts::ShouldSkipUnreadUmaResolve(") !=
              std::string::npos);
}

// ============================================================================
// 2. BUG-10: DrainedSubmissionPrimeState & prime_drained_submissions=false
// ============================================================================
void TestBug10DrainedSubmissionPrime(const fs::path& repo_root) {
  namespace dc = xe::gpu::draw_cuts;

  WAVEA_CHECK(dc::kDrainedSubmissionPrimeWindow == 2u);

  dc::DrainedSubmissionPrimeState st{};
  WAVEA_CHECK(!st.active);
  WAVEA_CHECK(!st.IsInKickstartWindow(0u));
  WAVEA_CHECK(!st.IsInKickstartWindow(1u));
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(1u, 0, 100) == 0u);
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(1u, 500, 100) == 500u);

  // Recurring UMA drain (prime=false) MUST NOT arm the kickstart window.
  for (uint64_t f = 0u; f < 10u; ++f) {
    WAVEA_CHECK(!st.OnQueueDrained(/*prime_drained_submissions=*/false,
                                   10u + f * 5u, f));
    WAVEA_CHECK(!st.active);
    WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(10u + f * 5u, 0, 100) == 0u);
  }

  // Infrequent full drain (prime=true) on frame 0 MUST arm (no frame-0
  // sentinel bug!) for exactly kDrainedSubmissionPrimeWindow (2) submissions.
  WAVEA_CHECK(st.OnQueueDrained(/*prime_drained_submissions=*/true, 100u, 0u));
  WAVEA_CHECK(st.active);
  WAVEA_CHECK(!st.IsInKickstartWindow(99u));
  WAVEA_CHECK(st.IsInKickstartWindow(100u));
  WAVEA_CHECK(st.IsInKickstartWindow(101u));
  WAVEA_CHECK(!st.IsInKickstartWindow(102u));
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(100u, 0, 100) == 100u);
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(101u, 500, 100) == 100u);
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(101u, 60, 100) == 60u);
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(101u, 0, 0) == 0u);
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(102u, 500, 100) == 500u);
  WAVEA_CHECK(st.EffectiveSubmissionDrawLimit(102u, 0, 100) == 0u);

  // Per-frame cooldown: second prime=true on the same frame 0 is rejected.
  WAVEA_CHECK(!st.OnQueueDrained(/*prime_drained_submissions=*/true, 105u, 0u));
  WAVEA_CHECK(!st.IsInKickstartWindow(105u));

  // Next frame (frame 1): prime=true succeeds again, then expires after 2 subs.
  WAVEA_CHECK(st.OnQueueDrained(/*prime_drained_submissions=*/true, 105u, 1u));
  WAVEA_CHECK(st.IsInKickstartWindow(105u));
  WAVEA_CHECK(st.IsInKickstartWindow(106u));
  WAVEA_CHECK(!st.IsInKickstartWindow(107u));

  // Simulate Fable II steady-state frame (2,953 draws, 1 sync UMA drain/fr
  // with prime=false): 0 micro-submission splits!
  uint32_t splits = 0u;
  uint64_t sub = 200u;
  uint32_t draws_in_sub = 0u;
  for (uint32_t d = 0u; d < 2953u; ++d) {
    if (d == 2557u) {
      // R22 @ 0x1A385000 sync UMA drain ends open sub and awaits with
      // prime_drained_submissions = false.
      ++sub;
      draws_in_sub = 0u;
      st.OnQueueDrained(false, sub, 50u);
    }
    ++draws_in_sub;
    const uint32_t lim = st.EffectiveSubmissionDrawLimit(sub, 0, 100);
    if (lim && draws_in_sub >= lim) {
      ++splits;
      ++sub;
      draws_in_sub = 0u;
    }
  }
  WAVEA_CHECK(splits == 0u);

  // Overflow safety near UINT64_MAX.
  WAVEA_CHECK(st.OnQueueDrained(true, UINT64_MAX - 1u, 99u));
  WAVEA_CHECK(st.IsInKickstartWindow(UINT64_MAX - 1u));
  WAVEA_CHECK(st.IsInKickstartWindow(UINT64_MAX));

  // Reset restores clean initial state.
  st.Reset();
  WAVEA_CHECK(!st.active);
  WAVEA_CHECK(st.last_prime_frame == UINT64_MAX);
  WAVEA_CHECK(st.OnQueueDrained(true, 1u, 99u));

  // Source contract checks.
  const fs::path xe_vk =
      repo_root / "emulator-core/src/main/cpp/xenia/src/xenia/gpu/vulkan";
  const std::string vk_cp_h =
      ReadSourceText(xe_vk / "vulkan_command_processor.h");
  const std::string vk_cp_cc =
      ReadSourceText(xe_vk / "vulkan_command_processor.cc");
  WAVEA_CHECK(vk_cp_h.find("bool prime_drained_submissions = true") !=
              std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("drained_submission_prime_.EffectiveSubmissionDrawLimit(") !=
              std::string::npos);
  // All 3 recurring IssueCopy readback drain sites pass false.
  const std::string false_pat =
      "AwaitAllQueueOperationsCompletion(\n                "
      "/*prime_drained_submissions=*/false)";
  const std::string false_pat_scaled =
      "AwaitAllQueueOperationsCompletion(\n              "
      "/*prime_drained_submissions=*/false)";
  const auto p1 = vk_cp_cc.find(false_pat);
  WAVEA_CHECK(p1 != std::string::npos);
  const auto p2 = vk_cp_cc.find(false_pat, p1 + 1u);
  WAVEA_CHECK(p2 != std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find(false_pat_scaled) != std::string::npos);
}

// ============================================================================
// 3. BUG-16: ADPF real frame-cap deadline, load >= 35%, pinned GPU Commands,
//            /proc stat parsing, and multi-threaded TSan safety
// ============================================================================
struct FakeAdpfBackend {
  std::mutex mu;
  uint64_t fake_now_ms = 1000u;
  float fake_thermal_headroom = -1.0f;
  uint32_t create_calls = 0u;
  uint32_t set_threads_calls = 0u;
  uint32_t report_actual_calls = 0u;
  uint32_t update_target_calls = 0u;
  uint32_t close_calls = 0u;
  int64_t last_created_target_ns = 0;
  int64_t last_updated_target_ns = 0;
  int64_t last_actual_ns = 0;
  std::vector<int32_t> last_tids;
  std::unordered_map<int32_t, bool> alive;
  std::unordered_map<int32_t, uint64_t> ticks;
  bool fail_create_once_with_dead_tid = false;
  int32_t dead_tid_on_create = 0;
  int dummy_session_token = 1;

  xe::kernel::CpuPerformanceHintSession::Ops MakeOps() {
    xe::kernel::CpuPerformanceHintSession::Ops ops;
    ops.user = this;
    ops.clock_ticks_per_sec = 100u;
    ops.min_load_percent = xe::kernel::kAdpfActiveThreadLoadMinPercent;
    ops.create_session = [](void* u, const int32_t* tids, size_t count,
                            int64_t target_ns) -> void* {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      ++self->create_calls;
      if (self->fail_create_once_with_dead_tid) {
        self->fail_create_once_with_dead_tid = false;
        self->alive[self->dead_tid_on_create] = false;
        return nullptr;
      }
      self->last_created_target_ns = target_ns;
      self->last_tids.assign(tids, tids + count);
      return &self->dummy_session_token;
    };
    ops.set_threads = [](void* u, void*, const int32_t* tids,
                         size_t count) -> int {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      ++self->set_threads_calls;
      self->last_tids.assign(tids, tids + count);
      return 0;
    };
    ops.report_actual_work = [](void* u, void*, int64_t actual_ns) -> int {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      ++self->report_actual_calls;
      self->last_actual_ns = actual_ns;
      return 0;
    };
    ops.update_target_work = [](void* u, void*, int64_t target_ns) -> int {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      ++self->update_target_calls;
      self->last_updated_target_ns = target_ns;
      return 0;
    };
    ops.close_session = [](void* u, void*) {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      ++self->close_calls;
    };
    ops.is_tid_alive = [](void* u, int32_t tid) -> bool {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      const auto it = self->alive.find(tid);
      return it == self->alive.end() ? true : it->second;
    };
    ops.read_tid_cpu_ticks = [](void* u, int32_t tid,
                                uint64_t& ticks_out) -> bool {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      const auto it = self->ticks.find(tid);
      if (it == self->ticks.end()) {
        return false;
      }
      ticks_out = it->second;
      return true;
    };
    ops.read_thermal_headroom = [](void* u) -> float {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      return self->fake_thermal_headroom;
    };
    ops.now_ms = [](void* u) -> uint64_t {
      auto* self = static_cast<FakeAdpfBackend*>(u);
      std::lock_guard<std::mutex> lock(self->mu);
      return self->fake_now_ms;
    };
    return ops;
  }
};

void TestBug16AdpfRealDeadlineAndActiveThreads(const fs::path& repo_root) {
  using namespace xe::kernel;

  // Effective target FPS resolution.
  WAVEA_CHECK(ComputeEffectiveAdpfTargetFps(60u, 0u, 60u, true) == 60u);
  WAVEA_CHECK(ComputeEffectiveAdpfTargetFps(30u, 0u, 60u, true) == 30u);
  WAVEA_CHECK(ComputeEffectiveAdpfTargetFps(60u, 30u, 60u, true) == 30u);
  WAVEA_CHECK(ComputeEffectiveAdpfTargetFps(0u, 40u, 60u, true) == 40u);
  WAVEA_CHECK(ComputeEffectiveAdpfTargetFps(0u, 0u, 50u, true) == 50u);
  WAVEA_CHECK(ComputeEffectiveAdpfTargetFps(0u, 0u, 50u, false) == 60u);

  // Real deadline calculation (NEVER > 33.33 ms!).
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(0u) == 16'666'667);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(60u) == 16'666'667);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(50u) == 20'000'000);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(30u) == 33'333'333);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(20u) == 33'333'333);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(10u) == 33'333'333);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(120u) == 8'333'333);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(2000u) == 1'000'000);

  // Smooth thermal step-down: cool/NaN leaves target intact; [0.85, 1.00]
  // steps toward 33.33 ms and NEVER exceeds 33'333'333 ns.
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(60u, -1.0f) == 16'666'667);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(
                  60u, std::numeric_limits<float>::quiet_NaN()) == 16'666'667);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(60u, 0.70f) == 16'666'667);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(60u, 0.85f) == 16'666'667);
  const int64_t mid_thermal = ComputeAdpfFrameTargetNs(60u, 0.925f);
  WAVEA_CHECK(mid_thermal > 24'000'000 && mid_thermal < 26'000'000);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(60u, 1.00f) == 33'333'333);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(60u, 1.50f) == 33'333'333);
  WAVEA_CHECK(ComputeAdpfFrameTargetNs(30u, 1.00f) == 33'333'333);

  // Portable /proc/self/task/<tid>/stat parser (spaces & nested parens).
  uint64_t ticks = 0;
  const char* stat_gpu =
      "21980 (GPU Commands) S 1 2 3 4 5 6 7 8 9 10 420 80 0 0 20 0 8 0 123";
  WAVEA_CHECK(ParseProcTaskStatCpuTicks(stat_gpu, ticks) && ticks == 500u);
  const char* stat_parens =
      "21981 (Guest (CPU 0)) R 1 2 3 4 5 6 7 8 9 10 1000 250 0 0";
  WAVEA_CHECK(ParseProcTaskStatCpuTicks(stat_parens, ticks) && ticks == 1250u);
  WAVEA_CHECK(!ParseProcTaskStatCpuTicks(nullptr, ticks));
  WAVEA_CHECK(!ParseProcTaskStatCpuTicks("1234 (short) S 1 2", ticks));
  WAVEA_CHECK(!ParseProcTaskStatCpuTicks("1234 no_paren 1 2", ticks));
  WAVEA_CHECK(!ParseProcTaskStatCpuTicks(
      "1234 (bad) S 1 2 3 4 5 6 7 8 9 10 abc 80", ticks));

  // Load percent helper.
  WAVEA_CHECK(ComputeThreadLoadPercent(100u, 176u, 100u, 1000u) == 76u);
  WAVEA_CHECK(ComputeThreadLoadPercent(100u, 135u, 100u, 1000u) == 35u);
  WAVEA_CHECK(ComputeThreadLoadPercent(100u, 134u, 100u, 1000u) == 34u);
  WAVEA_CHECK(ComputeThreadLoadPercent(100u, 100u, 100u, 1000u) == 0u);
  WAVEA_CHECK(ComputeThreadLoadPercent(200u, 100u, 100u, 1000u) == 0u);
  WAVEA_CHECK(ComputeThreadLoadPercent(0u, 500u, 100u, 1000u) == 100u);
  WAVEA_CHECK(ComputeThreadLoadPercent(0u, 50u, 0u, 1000u) == 0u);

  // Full session simulation: RoF @ 13.79 FPS (72.5 ms/fr) with 6 guest CPUs +
  // pinned GPU Commands thread.
  {
    GuestCpuTidRegistry reg;
    constexpr int32_t kCpu0 = 1000;
    constexpr int32_t kCpu1 = 1001;
    constexpr int32_t kCpu2 = 1002;
    constexpr int32_t kCpu3 = 1003;
    constexpr int32_t kCpu4 = 1004;
    constexpr int32_t kCpu5 = 1005;
    constexpr int32_t kGpuCmd = 2000;
    for (int32_t t : {kCpu0, kCpu1, kCpu2, kCpu3, kCpu4, kCpu5}) {
      reg.RegisterTid(t);
    }
    reg.RegisterPinnedTid(kGpuCmd);
    // Re-registering already-pinned TID must not bump generation.
    const uint64_t gen_before = reg.generation();
    reg.RegisterPinnedTid(kGpuCmd);
    WAVEA_CHECK(reg.generation() == gen_before);

    FakeAdpfBackend fb;
    for (int32_t t : {kCpu0, kCpu1, kCpu2, kCpu3, kCpu4, kCpu5, kGpuCmd}) {
      fb.ticks[t] = 100u;
    }
    CpuPerformanceHintSession session(fb.MakeOps());
    constexpr uint64_t kRofSlowFrameNs = 72'500'000ull;  // 13.79 FPS

    // Warmup frames 1..4 do not create yet; frame 5 creates with REAL 16.67 ms
    // deadline (NOT 72.5 ms observed average!).
    for (uint32_t i = 0u; i < CpuPerformanceHintSession::kWarmupFrames - 1u;
         ++i) {
      session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
      WAVEA_CHECK(!session.active());
    }
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(session.active());
    WAVEA_CHECK(fb.create_calls == 1u);
    WAVEA_CHECK(fb.last_created_target_ns == 16'666'667);
    WAVEA_CHECK(session.target_ns() == 16'666'667);
    WAVEA_CHECK(fb.last_actual_ns == static_cast<int64_t>(kRofSlowFrameNs));
    // Initial sample establishes baseline ticks; all 7 alive TIDs included.
    WAVEA_CHECK(fb.last_tids.size() == 7u);

    // 200 more slow frames (72.5 ms) -> target MUST NEVER drift to 72.5 ms!
    for (uint32_t i = 0u; i < 200u; ++i) {
      session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    }
    WAVEA_CHECK(session.target_ns() == 16'666'667);
    WAVEA_CHECK(fb.update_target_calls == 0u);

    // Advance 1000 ms with RoF-like CPU loads:
    // cpu0=76%, cpu1=19%, cpu2=4%, cpu3=35% (boundary), cpu4=34% (below),
    // cpu5=0%, GPU Commands=31% (pinned -> MUST stay included!).
    fb.fake_now_ms += 1000u;
    fb.ticks[kCpu0] += 76u;
    fb.ticks[kCpu1] += 19u;
    fb.ticks[kCpu2] += 4u;
    fb.ticks[kCpu3] += 35u;
    fb.ticks[kCpu4] += 34u;
    fb.ticks[kCpu5] += 0u;
    fb.ticks[kGpuCmd] += 31u;
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(fb.set_threads_calls == 1u);
    const std::vector<int32_t> expected_w1 = {kCpu0, kCpu3, kGpuCmd};
    WAVEA_CHECK(fb.last_tids == expected_w1);
    WAVEA_CHECK(session.active_tids() == expected_w1);

    // Advance another 1000 ms: cpu4 spikes to 60%, cpu3 drops to 10%.
    fb.fake_now_ms += 1000u;
    fb.ticks[kCpu0] += 72u;
    fb.ticks[kCpu1] += 10u;
    fb.ticks[kCpu2] += 2u;
    fb.ticks[kCpu3] += 10u;
    fb.ticks[kCpu4] += 60u;
    fb.ticks[kCpu5] += 1u;
    fb.ticks[kGpuCmd] += 28u;
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(fb.set_threads_calls == 2u);
    const std::vector<int32_t> expected_w2 = {kCpu0, kCpu4, kGpuCmd};
    WAVEA_CHECK(fb.last_tids == expected_w2);

    // Dynamic frame-cap change 60 -> 30 -> 60 updates target work duration.
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 30u);
    WAVEA_CHECK(fb.update_target_calls == 1u);
    WAVEA_CHECK(fb.last_updated_target_ns == 33'333'333);
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 30u);
    WAVEA_CHECK(fb.update_target_calls == 1u);  // no redundant IPC
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(fb.update_target_calls == 2u);
    WAVEA_CHECK(fb.last_updated_target_ns == 16'666'667);

    // Thermal headroom pressure (0.95 -> step-down <= 33.33 ms) after 2000 ms.
    fb.fake_now_ms += 2000u;
    fb.fake_thermal_headroom = 0.95f;
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(session.target_ns() > 16'666'667 &&
                session.target_ns() <= 33'333'333);

    // Cooldown restores 16.67 ms target.
    fb.fake_now_ms += 2000u;
    fb.fake_thermal_headroom = 0.50f;
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(session.target_ns() == 16'666'667);

    // Unregistering GPU Commands and dropping all CPUs < 35% closes session.
    reg.UnregisterTid(kGpuCmd);
    fb.fake_now_ms += 1000u;
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(!session.active());
    WAVEA_CHECK(fb.close_calls == 1u);

    // Explicit UpdateTidLoad >= 35% immediately re-activates session.
    reg.UpdateTidLoad(kCpu0, 80u);
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    WAVEA_CHECK(session.active());
    const std::vector<int32_t> expected_w3 = {kCpu0};
    WAVEA_CHECK(session.active_tids() == expected_w3);

    // Upgrading an already-registered non-pinned thread to pinned bumps gen.
    const uint64_t g_pre = reg.generation();
    reg.UpdateTidLoad(kCpu5, 5u);
    WAVEA_CHECK(reg.generation() > g_pre);  // unsampled -> inactive
    const uint64_t g_low = reg.generation();
    reg.UpdateTidLoad(kCpu5, 10u);
    WAVEA_CHECK(reg.generation() == g_low);  // still inactive
    reg.RegisterPinnedTid(kCpu5);
    WAVEA_CHECK(reg.generation() > g_low);  // promoted to pinned!
    session.OnFrameTick(true, kRofSlowFrameNs, reg, 60u);
    const std::vector<int32_t> expected_w4 = {kCpu0, kCpu5};
    WAVEA_CHECK(session.active_tids() == expected_w4);

    // Disabling shuts down cleanly.
    session.OnFrameTick(false, 0u, reg, 60u);
    WAVEA_CHECK(!session.active());
  }

  // Retry create_session when a TID dies mid-call.
  {
    GuestCpuTidRegistry reg;
    reg.RegisterTid(3001);
    reg.RegisterTid(3002);
    FakeAdpfBackend fb;
    fb.fail_create_once_with_dead_tid = true;
    fb.dead_tid_on_create = 3001;
    CpuPerformanceHintSession session(fb.MakeOps());
    for (uint32_t i = 0u; i < CpuPerformanceHintSession::kWarmupFrames; ++i) {
      session.OnFrameTick(true, 40'000'000ull, reg, 60u);
    }
    WAVEA_CHECK(session.active());
    WAVEA_CHECK(fb.create_calls == 2u);
    const std::vector<int32_t> only_3002 = {3002};
    WAVEA_CHECK(session.active_tids() == only_3002);
  }

  // Multi-threaded TSan concurrency stress test (register/unregister/load
  // update/snapshot vs concurrent OnFrameTick & Shutdown).
  {
    GuestCpuTidRegistry reg;
    FakeAdpfBackend fb;
    CpuPerformanceHintSession session(fb.MakeOps());
    std::atomic<bool> stop{false};

    std::vector<std::thread> workers;
    for (int w = 0; w < 4; ++w) {
      workers.emplace_back([&, w]() {
        const int32_t base_tid = 5000 + w * 16;
        for (int iter = 0; iter < 1200; ++iter) {
          const int32_t tid = base_tid + (iter & 7);
          if ((iter % 3) == 0) {
            reg.RegisterTid(tid);
          } else if ((iter % 3) == 1) {
            reg.UpdateTidLoad(tid, static_cast<uint32_t>((iter * 17) % 101));
          } else {
            reg.UnregisterTid(tid);
          }
          if ((iter & 31) == 0) {
            reg.RegisterPinnedTid(9000 + w);
            (void)reg.SnapshotActiveTids([](int32_t) { return true; });
          }
        }
      });
    }
    std::thread ticker([&]() {
      uint32_t step = 0u;
      while (!stop.load(std::memory_order_acquire)) {
        {
          std::lock_guard<std::mutex> lock(fb.mu);
          fb.fake_now_ms += 250u;
          fb.fake_thermal_headroom = (step & 16u) ? 0.92f : 0.40f;
          fb.ticks[5000 + static_cast<int32_t>(step & 7u)] += 20u;
        }
        const uint32_t fps = (step & 8u) ? 30u : 60u;
        session.OnFrameTick((step % 97u) != 0u, 33'000'000ull, reg, fps);
        if ((step % 131u) == 0u) {
          (void)session.target_ns();
          (void)session.active_tids();
        }
        ++step;
      }
    });
    for (auto& t : workers) {
      t.join();
    }
    stop.store(true, std::memory_order_release);
    ticker.join();
    session.Shutdown();
    WAVEA_CHECK(!session.active());
  }

  // Source contracts for CVar default, UPDATE_from_bool, parity, and wiring.
  const std::string cpu_flags_cc = ReadSourceText(
      repo_root / "emulator-core/src/main/cpp/xenia/src/xenia/cpu/cpu_flags.cc");
  const std::string cvar_h = ReadSourceText(
      repo_root / "emulator-core/src/main/cpp/xenia/src/xenia/base/cvar.h");
  const std::string schema_kt = ReadSourceText(
      repo_root /
      "app/src/main/java/xendroid/compose/settings/SettingsSchema.kt");
  const std::string default_toml = ReadSourceText(
      repo_root / "emulator-core/src/main/assets/config/default_config.toml");
  const std::string vk_cp_cc = ReadSourceText(
      repo_root /
      "emulator-core/src/main/cpp/xenia/src/xenia/gpu/vulkan/"
      "vulkan_command_processor.cc");
  WAVEA_CHECK(
      cpu_flags_cc.find("DEFINE_bool(\n    adpf_cpu_performance_hint, true,") !=
      std::string::npos);
  WAVEA_CHECK(
      cpu_flags_cc.find(
          "UPDATE_from_bool(adpf_cpu_performance_hint, 2026, 12, 6, 12, false);") !=
      std::string::npos);
  WAVEA_CHECK(cvar_h.find("MakeConfigVarUpdateDate(2026, 12, 6, 12)") !=
              std::string::npos);
  WAVEA_CHECK(
      schema_kt.find("b(\"CPU\", \"adpf_cpu_performance_hint\", "
                     "\"Guest CPU performance hint (ADPF)\", true)") !=
      std::string::npos);
  // Ensure apu_performance_hint stays untouched (separate CVar).
  WAVEA_CHECK(default_toml.find("apu_performance_hint = false") !=
              std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("RegisterPinnedTid(") != std::string::npos);
  WAVEA_CHECK(vk_cp_cc.find("SetAdpfTargetFps(") != std::string::npos);
}

// ============================================================================
// 4. BUG-20: 2-bit spirv_nonfinite_analysis soundness + RoF regional Title IDs
// ============================================================================
void TestBug20SpirvNonFiniteDomainAndQuirks(const fs::path& repo_root) {
  using xe::gpu::NonFiniteClass;
  namespace nf = xe::gpu::nonfinite;

  constexpr uint8_t kSwizXYZW[4] = {0u, 1u, 2u, 3u};
  constexpr uint8_t kSwiz0000[4] = {4u, 4u, 4u, 4u};
  constexpr uint8_t kSwiz1111[4] = {5u, 5u, 5u, 5u};
  constexpr uint8_t kSwizXYZ0[4] = {0u, 1u, 2u, 4u};

  // (a) PS entry initializes interpolants r0..r15 to kMayBeNonFinite; r16..63
  //     start kBounded. VS / tessellation domain entry initializes r0..r1
  //     (vertex index r0.x + control-point/patch indices r0.xyz, r1.xyz) to
  //     kFiniteUnbounded and r2..63 to kBounded.
  {
    nf::DomainState ps{};
    ps.InitializeForEntry(/*is_pixel_shader=*/true);
    for (uint32_t r = 0u; r < 16u; ++r) {
      for (uint32_t c = 0u; c < 4u; ++c) {
        WAVEA_CHECK(ps.GetTempComp(r, c) == NonFiniteClass::kMayBeNonFinite);
      }
    }
    WAVEA_CHECK(ps.GetTempComp(16u, 0u) == NonFiniteClass::kBounded);
    // Multiplying PS input r0 by literal 0 MUST report r0 may be non-finite!
    WAVEA_CHECK(nf::MayBeNonFinite(
        ps.ReadOperand(true, false, 0u, true, kSwizXYZW, 0b1111u)));
    WAVEA_CHECK(!nf::MayBeNonFinite(
        ps.ReadOperand(true, false, 0u, true, kSwiz0000, 0b1111u)));

    nf::DomainState vs{};
    vs.InitializeForEntry(/*is_pixel_shader=*/false);
    for (uint32_t c = 0u; c < 4u; ++c) {
      WAVEA_CHECK(vs.GetTempComp(0u, c) == NonFiniteClass::kFiniteUnbounded);
      WAVEA_CHECK(vs.GetTempComp(1u, c) == NonFiniteClass::kFiniteUnbounded);
      WAVEA_CHECK(vs.GetTempComp(2u, c) == NonFiniteClass::kBounded);
    }
    WAVEA_CHECK(!nf::MayBeNonFinite(
        vs.ReadOperand(true, false, 0u, true, kSwizXYZW, 0b1111u)));
    WAVEA_CHECK(!nf::MayBeNonFinite(
        vs.ReadOperand(true, false, 1u, true, kSwizXYZW, 0b1111u)));
    // r0.x * r0.x and domain-shader r0.z * r1.x overflow to kMayBeNonFinite!
    WAVEA_CHECK(nf::EvalMul(vs.GetTempComp(0u, 0u), vs.GetTempComp(0u, 0u)) ==
                NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(nf::EvalMul(vs.GetTempComp(0u, 2u), vs.GetTempComp(1u, 0u)) ==
                NonFiniteClass::kMayBeNonFinite);
  }

  // (b) tfetch / vfetch taints non-constant destination components, keeps
  //     literal .0/.1 components kBounded, and respects conditional union_only.
  {
    nf::DomainState st{};
    st.InitializeForEntry(/*is_pixel_shader=*/false);
    const std::array<NonFiniteClass, 4> fetched = {
        nf::EvalFetch(), nf::EvalFetch(), nf::EvalFetch(), nf::EvalFetch()};
    st.WriteComponents(4u, true, 0b1111u, /*is_clamped=*/false, kSwizXYZ0,
                       fetched, /*union_only=*/false);
    WAVEA_CHECK(st.GetTempComp(4u, 0u) == NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.GetTempComp(4u, 1u) == NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.GetTempComp(4u, 2u) == NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.GetTempComp(4u, 3u) == NonFiniteClass::kBounded);

    // Unconditional _sat (GLSLstd450NClamp [0,1]) clears taint to kBounded!
    st.WriteComponents(4u, true, 0b0111u, /*is_clamped=*/true, kSwizXYZW,
                       fetched, /*union_only=*/false);
    for (uint32_t c = 0u; c < 4u; ++c) {
      WAVEA_CHECK(st.GetTempComp(4u, c) == NonFiniteClass::kBounded);
    }

    // Conditional/predicated _sat (union_only=true) MUST NOT clear prior taint!
    st.SetTempComp(5u, 0u, NonFiniteClass::kMayBeNonFinite);
    st.WriteComponents(5u, true, 0b0001u, /*is_clamped=*/true, kSwizXYZW,
                       fetched, /*union_only=*/true);
    WAVEA_CHECK(st.GetTempComp(5u, 0u) == NonFiniteClass::kMayBeNonFinite);
  }

  // (c) Overflow lattice rules (mul, add/sub, mad, dp*, cube, exp, frc/trig).
  WAVEA_CHECK(nf::EvalMul(NonFiniteClass::kBounded, NonFiniteClass::kBounded) ==
              NonFiniteClass::kBounded);
  WAVEA_CHECK(nf::EvalMul(NonFiniteClass::kBounded,
                          NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalMul(NonFiniteClass::kFiniteUnbounded,
                          NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalAddOrSub(NonFiniteClass::kBounded,
                               NonFiniteClass::kBounded) ==
              NonFiniteClass::kFiniteUnbounded);
  // Chained add (e.g. loop r = r + r): finite_unbounded + finite_unbounded ->
  // kMayBeNonFinite (sound against overflow to +-Inf!).
  WAVEA_CHECK(nf::EvalAddOrSub(NonFiniteClass::kFiniteUnbounded,
                               NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalAddOrSub(NonFiniteClass::kBounded,
                               NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalMad(NonFiniteClass::kBounded, NonFiniteClass::kBounded,
                          NonFiniteClass::kBounded) ==
              NonFiniteClass::kFiniteUnbounded);
  WAVEA_CHECK(nf::EvalMad(NonFiniteClass::kBounded, NonFiniteClass::kBounded,
                          NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalDot(NonFiniteClass::kBounded) ==
              NonFiniteClass::kFiniteUnbounded);
  WAVEA_CHECK(nf::EvalDot(NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalCube(NonFiniteClass::kBounded,
                           NonFiniteClass::kBounded) ==
              NonFiniteClass::kFiniteUnbounded);
  WAVEA_CHECK(nf::EvalCube(NonFiniteClass::kFiniteUnbounded,
                           NonFiniteClass::kBounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalExp(NonFiniteClass::kBounded) ==
              NonFiniteClass::kFiniteUnbounded);
  WAVEA_CHECK(nf::EvalExp(NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  // frc(+-Inf) = NaN; finite inputs map into [0, 1) (kBounded).
  WAVEA_CHECK(nf::EvalFrc(NonFiniteClass::kBounded) ==
              NonFiniteClass::kBounded);
  WAVEA_CHECK(nf::EvalFrc(NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kBounded);
  WAVEA_CHECK(nf::EvalFrc(NonFiniteClass::kMayBeNonFinite) ==
              NonFiniteClass::kMayBeNonFinite);
  // sin/cos only preserve kBounded on bounded inputs (unbounded |x|~FLT_MAX
  // can produce NaN on mobile SFU range reduction -> kMayBeNonFinite).
  WAVEA_CHECK(nf::EvalTrig(NonFiniteClass::kBounded) ==
              NonFiniteClass::kBounded);
  WAVEA_CHECK(nf::EvalTrig(NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalTrig(NonFiniteClass::kMayBeNonFinite) ==
              NonFiniteClass::kMayBeNonFinite);
  WAVEA_CHECK(nf::EvalFloorOrTrunc(NonFiniteClass::kFiniteUnbounded) ==
              NonFiniteClass::kFiniteUnbounded);

  // (d) Float constants cN: default guards against NaN/Inf guest constants;
  //     literal swizzles .0/.1 remain kBounded; assume_constants_finite=true
  //     returns kFiniteUnbounded (so c0 * c1 still overflows!).
  {
    nf::DomainState st{};
    WAVEA_CHECK(st.ReadOperand(false, true, 0u, true, kSwizXYZW, 0b0001u,
                               /*assume_constants_finite=*/false) ==
                NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.ReadOperand(false, true, 0u, true, kSwiz0000, 0b1111u,
                               /*assume_constants_finite=*/false) ==
                NonFiniteClass::kBounded);
    WAVEA_CHECK(st.ReadOperand(false, true, 0u, true, kSwiz1111, 0b1111u,
                               /*assume_constants_finite=*/false) ==
                NonFiniteClass::kBounded);
    const NonFiniteClass fin_c =
        st.ReadOperand(false, true, 0u, true, kSwizXYZW, 0b0001u,
                       /*assume_constants_finite=*/true);
    WAVEA_CHECK(fin_c == NonFiniteClass::kFiniteUnbounded);
    WAVEA_CHECK(nf::EvalMul(fin_c, fin_c) == NonFiniteClass::kMayBeNonFinite);
  }

  // (e) Relative register write taints matching component across all temps and
  //     relative reads join conservatively across all registers.
  {
    nf::DomainState st{};
    const std::array<NonFiniteClass, 4> vals = {
        NonFiniteClass::kFiniteUnbounded, NonFiniteClass::kMayBeNonFinite,
        NonFiniteClass::kBounded, NonFiniteClass::kBounded};
    st.WriteComponents(0u, /*is_absolute=*/false, 0b0011u, false, kSwizXYZW,
                       vals, false);
    WAVEA_CHECK(st.relative == NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.GetTempComp(31u, 0u) == NonFiniteClass::kFiniteUnbounded);
    WAVEA_CHECK(st.GetTempComp(31u, 1u) == NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.GetTempComp(31u, 2u) == NonFiniteClass::kBounded);
    WAVEA_CHECK(st.ReadOperand(true, false, 0u, /*is_absolute=*/false,
                               kSwizXYZW, 0b0100u) ==
                NonFiniteClass::kMayBeNonFinite);
    WAVEA_CHECK(st.ReadOperand(true, false, 0u, /*is_absolute=*/false,
                               kSwiz0000, 0b1111u) == NonFiniteClass::kBounded);
  }

  // (f) Source contracts on spirv_nonfinite_analysis.cc and game_quirks.cc.
  const std::string nf_cc = ReadSourceText(
      repo_root /
      "emulator-core/src/main/cpp/xenia/src/xenia/gpu/"
      "spirv_nonfinite_analysis.cc");
  WAVEA_CHECK(nf_cc.find("ParseVertexFetchInstruction(") != std::string::npos);
  WAVEA_CHECK(nf_cc.find("ParseTextureFetchInstruction(") != std::string::npos);
  WAVEA_CHECK(nf_cc.find("InitializeForEntry(is_pixel_shader,") !=
              std::string::npos);
  WAVEA_CHECK(nf_cc.find("case AluScalarOpcode::kRcpf:") != std::string::npos);
  WAVEA_CHECK(nf_cc.find("nonfinite::EvalFrc(") != std::string::npos);
  WAVEA_CHECK(nf_cc.find("nonfinite::EvalTrig(") != std::string::npos);
  WAVEA_CHECK(nf_cc.find("if ((sequence & 1) || address >= address_count)") ==
              std::string::npos);

  const std::string quirks_cc = ReadSourceText(
      repo_root / "emulator-core/src/main/cpp/xenia/src/xenia/game_quirks.cc");
  for (const char* tid : {"0x53450839", "0x53450832", "0x5345883C"}) {
    const std::string rtz =
        std::string("{") + tid + ", \"alu_round_toward_zero\", false,";
    const std::string fmul =
        std::string("{") + tid + ", \"spirv_nonfinite_safe_fmul\", false,";
    WAVEA_CHECK(quirks_cc.find(rtz) != std::string::npos);
    WAVEA_CHECK(quirks_cc.find(fmul) != std::string::npos);
  }
}

}  // namespace

int main(int argc, char** argv) {
  const fs::path repo_root = ResolveRepoRoot(argc, argv);
  TestBug09UmaReadWatchSmallTargetProbe(repo_root);
  TestBug10DrainedSubmissionPrime(repo_root);
  TestBug16AdpfRealDeadlineAndActiveThreads(repo_root);
  TestBug20SpirvNonFiniteDomainAndQuirks(repo_root);
  std::printf("v051_wave_a_logic_test: PASS (BUG-09, BUG-10, BUG-16, BUG-20)\n");
  return 0;
}
