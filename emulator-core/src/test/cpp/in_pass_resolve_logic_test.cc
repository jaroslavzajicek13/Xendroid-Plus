// Pure C++20 unit & source-contract tests for v0.5.1 Wave B fixes:
// - BUG-01: Turnip TU_DEBUG=sysmem exact token parsing, ROAA guest-pipeline
//           gate, and mandatory BY_REGION local-read barriers on 1x MSAA.
// - BUG-02: Per-texture WAR/WAW hazard state machine for in-pass imageStore
//           into kResolveDestStorage (needs_pre_store_barrier,
//           last_bound_pass_id, EndRenderPass flush, pre-draw pass-break
//           retention, intra-pass refusal).
// - BUG-03: Chronological ResolveDestsCoverSurface invalidation on later
//           same-frame wrote_texture == 0 / mismatched / strip / byte-overlap
//           overwrites, plus Begin/EndResolveStoreRangeWrite around
//           MarkRangeAsResolved in TryInPassResolveCopy.
// - BUG-04: Strict pitch / base-format / endian candidate filtering and
//           validation in GetResolveDestStorageView & TryInPassResolveCopy.
// - BUG-12: Pipeline & shader-object rasterizationSamples / pSampleMask /
//           sampleShadingEnable alignment under msaa_single_sample_storage.

#define XENIA_GPU_VULKAN_RESOLVE_OPTS_PURE_LOGIC_ONLY
#include "xenia/gpu/vulkan/vulkan_render_target_cache.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace {

using namespace xe::gpu::vulkan::resolve_opts;

std::string ReadFileText(const std::string& path) {
  std::ifstream ifs(path);
  assert(ifs.is_open() && "Failed to open source file for contract test");
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

void TestBug01TurnipTokenParsingAndRoaaGate() {
  // Null / empty / missing cases.
  assert(!ContainsTurnipDebugToken(nullptr, "sysmem"));
  assert(!ContainsTurnipDebugToken("", "sysmem"));
  assert(!ContainsTurnipDebugToken("sysmem", nullptr));
  assert(!ContainsTurnipDebugToken("sysmem", ""));
  assert(!ContainsTurnipDebugToken("   ,,,:::;;;  ", "sysmem"));

  // Exact positive token matches across Mesa delimiters.
  assert(ContainsTurnipDebugToken("sysmem", "sysmem"));
  assert(ContainsTurnipDebugToken("sysmem,flushall", "sysmem"));
  assert(ContainsTurnipDebugToken("flushall,sysmem", "sysmem"));
  assert(ContainsTurnipDebugToken("nobin,sysmem,push_consts_per_stage",
                                  "sysmem"));
  assert(ContainsTurnipDebugToken("flushall, sysmem , nobin", "sysmem"));
  assert(ContainsTurnipDebugToken("flushall:sysmem;nobin", "sysmem"));
  assert(ContainsTurnipDebugToken("\t sysmem \r\n", "sysmem"));
  assert(ContainsTurnipDebugToken(",,sysmem,,", "sysmem"));

  // Substring false-positive prevention.
  assert(!ContainsTurnipDebugToken("nosysmem", "sysmem"));
  assert(!ContainsTurnipDebugToken("no_sysmem", "sysmem"));
  assert(!ContainsTurnipDebugToken("sysmem2", "sysmem"));
  assert(!ContainsTurnipDebugToken("sysmem_fast", "sysmem"));
  assert(!ContainsTurnipDebugToken("my_sysmem", "sysmem"));
  assert(!ContainsTurnipDebugToken("flushall,nosysmem,gmem", "sysmem"));
  assert(!ContainsTurnipDebugToken("SYSMEM", "sysmem"));

  // Mesa leading '-' negation override semantics (left-to-right).
  assert(!ContainsTurnipDebugToken("-sysmem", "sysmem"));
  assert(!ContainsTurnipDebugToken("sysmem,-sysmem", "sysmem"));
  assert(ContainsTurnipDebugToken("-sysmem,sysmem", "sysmem"));
  assert(!ContainsTurnipDebugToken("flushall,sysmem,nobin,-sysmem", "sysmem"));

  // Driver-gated sysmem check.
  assert(!IsTurnipSysmemActive(/*is_turnip=*/false, "sysmem", "sysmem"));
  assert(IsTurnipSysmemActive(/*is_turnip=*/true, "sysmem,flushall", ""));
  assert(IsTurnipSysmemActive(/*is_turnip=*/true, nullptr, "sysmem"));
  assert(IsTurnipSysmemActive(/*is_turnip=*/true, "nosysmem", "gmem,sysmem"));
  assert(!IsTurnipSysmemActive(/*is_turnip=*/true, "nosysmem", "gmem"));
  assert(!IsTurnipSysmemActive(/*is_turnip=*/true, nullptr, nullptr));

  // ROAA master gate: requires cvar, device support, guest pipeline flag, AND
  // non-sysmem Turnip.
  assert(!ShouldEnableRasterizationOrderColorAccess(
      /*cvar=*/true, /*dev=*/true, /*guest_roaa=*/false,
      /*turnip_sysmem=*/false));
  assert(!ShouldEnableRasterizationOrderColorAccess(
      /*cvar=*/true, /*dev=*/true, /*guest_roaa=*/true,
      /*turnip_sysmem=*/true));
  assert(!ShouldEnableRasterizationOrderColorAccess(
      /*cvar=*/false, /*dev=*/true, /*guest_roaa=*/true,
      /*turnip_sysmem=*/false));
  assert(!ShouldEnableRasterizationOrderColorAccess(
      /*cvar=*/true, /*dev=*/false, /*guest_roaa=*/true,
      /*turnip_sysmem=*/false));
  assert(ShouldEnableRasterizationOrderColorAccess(
      /*cvar=*/true, /*dev=*/true, /*guest_roaa=*/true,
      /*turnip_sysmem=*/false));

  // End-to-end with ShouldEmitInPassLocalReadBarrier & pipeline ROAA flag:
  // when ROAA is disabled (no guest flag or Turnip sysmem), 1x MSAA MUST emit
  // BY_REGION barriers and omit the ROAA blend-state bit.
  const bool roaa_turnip_sysmem = ShouldEnableRasterizationOrderColorAccess(
      true, true, false, IsTurnipSysmemActive(true, "sysmem", "sysmem"));
  assert(!roaa_turnip_sysmem);
  assert(ShouldEmitInPassLocalReadBarrier(roaa_turnip_sysmem,
                                          /*source_is_multisampled=*/false));
  assert(!ShouldEnableInPassRoaaPipelineFlag(roaa_turnip_sysmem,
                                             /*source_is_multisampled=*/false));
  assert(ShouldEmitInPassLocalReadBarrier(roaa_turnip_sysmem,
                                          /*source_is_multisampled=*/true));
  assert(!ShouldEnableInPassRoaaPipelineFlag(roaa_turnip_sysmem,
                                             /*source_is_multisampled=*/true));
}

void TestBug02WarWawHazardStateMachine() {
  // AdvanceRenderPassId never returns 0 (reserved sentinel for "never bound").
  assert(AdvanceRenderPassId(1) == 2);
  assert(AdvanceRenderPassId(UINT64_MAX) == 1);

  uint64_t pass_id = 1;
  ResolveDestStoreHazardState st{};
  // Fresh promoted texture (never sampled/stored yet) may store in pass 1.
  assert(!st.needs_pre_store_barrier());
  assert(st.last_bound_pass_id == 0);
  assert(st.CanInPassStore(pass_id));

  // Scenario 1: Same-pass guest draw samples texture -> intra-pass WAR refused.
  st.OnGuestShaderSampleRequested(pass_id, /*submission=*/10);
  assert(st.needs_pre_store_barrier());
  assert(!st.CanInPassStore(pass_id));
  st.OnGuestDrawCommitted(pass_id);
  assert(st.needs_pre_store_barrier());
  assert(st.last_bound_pass_id == 1);
  assert(st.last_access_submission == 10);
  assert(!st.CanInPassStore(pass_id));

  // EndRenderPass flushes WAR barrier and clears needs_pre_store_barrier.
  pass_id = AdvanceRenderPassId(pass_id);  // 2
  assert(st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/true));
  assert(!st.needs_pre_store_barrier());
  // Even if hypothetically queried against the old pass_id=1, refused!
  assert(!st.CanInPassStore(1));
  // In the new pass (pass_id=2), in-pass store is now allowed!
  assert(st.CanInPassStore(pass_id));

  // Scenario 2: In-pass store -> second store in SAME pass refused (WAW).
  st.OnInPassStore(pass_id, /*submission=*/10);
  assert(st.needs_pre_store_barrier());
  assert(st.last_bound_pass_id == 2);
  assert(!st.CanInPassStore(pass_id));

  // EndRenderPass flushes WAW barrier -> band 1 in pass 3 allowed (GTA IV MRT).
  pass_id = AdvanceRenderPassId(pass_id);  // 3
  assert(st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/true));
  assert(!st.needs_pre_store_barrier());
  assert(st.CanInPassStore(pass_id));
  // Calling EndRenderPass again with no new access emits NO redundant barrier.
  pass_id = AdvanceRenderPassId(pass_id);  // 4
  assert(!st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/true));
  assert(st.CanInPassStore(pass_id));

  // Scenario 3: RequestTextures runs in pass 4, BEFORE SubmitBarriers breaks
  // pass 4 to open pass 5 for that draw! EndRenderPass MUST NOT clear the
  // pending read for the upcoming draw, and MUST re-tag it to pass 5.
  st.OnInPassStore(pass_id, /*submission=*/11);  // prior committed write in p4
  st.OnGuestShaderSampleRequested(pass_id, /*submission=*/11);  // draw -> p5
  pass_id = AdvanceRenderPassId(pass_id);                       // 5
  // Emits barrier for pass 4's committed write, keeps sample_draw_pending!
  assert(st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/true));
  assert(st.needs_pre_store_barrier());
  assert(st.sample_draw_pending);
  assert(st.last_bound_pass_id == 5);
  assert(!st.CanInPassStore(pass_id));
  // A second pre-draw pass break (e.g. tiling_band_replicate_) emits no extra
  // barrier yet still preserves sample_draw_pending and re-tags to pass 6.
  pass_id = AdvanceRenderPassId(pass_id);  // 6
  assert(!st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/true));
  assert(st.needs_pre_store_barrier());
  assert(st.last_bound_pass_id == 6);
  // Draw commits into pass 6 -> cannot store in pass 6.
  st.OnGuestDrawCommitted(pass_id);
  assert(!st.sample_draw_pending);
  assert(st.committed_needs_pre_store_barrier);
  assert(!st.CanInPassStore(pass_id));
  // Pass 6 ends -> emits WAR barrier -> pass 7 can store!
  pass_id = AdvanceRenderPassId(pass_id);  // 7
  assert(st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/true));
  assert(!st.needs_pre_store_barrier());
  assert(st.CanInPassStore(pass_id));

  // Scenario 4: Leaving kResolveDestStorage (e.g. to compute/transfer usage)
  // emits its own layout/usage barrier and clears pending flags.
  st.OnInPassStore(pass_id, /*submission=*/12);
  st.OnLeftResolveDestStorage();
  assert(!st.needs_pre_store_barrier());
  pass_id = AdvanceRenderPassId(pass_id);  // 8
  assert(!st.OnRenderPassEnded(pass_id, /*is_resolve_dest_storage=*/false));
  assert(st.CanInPassStore(pass_id));

  // Scenario 5: Post-compute external transition into kResolveDestStorage
  // clears committed barrier without losing a pending draw sample.
  st.OnInPassStore(pass_id, /*submission=*/12);
  st.OnExternalBarrierToResolveDestStorage();
  assert(!st.committed_needs_pre_store_barrier);
  // Still refused within the SAME pass_id (8) because last_bound_pass_id == 8!
  assert(!st.CanInPassStore(8));
  assert(st.CanInPassStore(9));

  // Scenario 6: OnRenderPassEnded when texture is no longer in storage usage
  // does not emit a GENERAL->GENERAL barrier and drops stale pending flags.
  st.OnGuestShaderSampleRequested(9, 13);
  assert(!st.OnRenderPassEnded(10, /*is_resolve_dest_storage=*/false));
  assert(!st.needs_pre_store_barrier());
}

void TestBug03ResolveDestsCoverSurface() {
  static constexpr size_t kHist = 16;
  static constexpr uint32_t kBase = 0x10000000u;
  static constexpr uint32_t kSize = 1280u * 720u * 4u;
  static constexpr uint32_t kPitch = 40u;  // 1280 / 32
  static constexpr uint32_t kW = 1280u;
  static constexpr uint32_t kH = 720u;
  static constexpr uint32_t kFmt8888 = 6u;
  static constexpr uint32_t kFmt1616 = 25u;
  static constexpr uint32_t kEndian = 2u;
  static constexpr uint64_t kFrame = 42u;

  auto make_entry = [](uint32_t base, uint32_t x0, uint32_t y0, uint32_t w,
                       uint32_t h, uint32_t wrote, uint64_t frame = 42u,
                       uint32_t fmt = 6u, uint32_t pitch = 40u,
                       uint32_t endian = 2u, uint32_t ext_start = 0,
                       uint32_t ext_len = 0, uint32_t is_array = 0) {
    ResolveDestCoverageEntry e{};
    e.base = base;
    e.extent_start = ext_start;
    e.extent_length = ext_len;
    e.pitch_div_32 = pitch;
    e.x0 = x0;
    e.y0 = y0;
    e.width = w;
    e.height = h;
    e.base_format = fmt;
    e.endian = endian;
    e.is_array = is_array;
    e.wrote_texture = wrote;
    e.frame = frame;
    return e;
  };

  auto check = [](const std::array<ResolveDestCoverageEntry, kHist>& ring,
                  size_t next, uint64_t frame = 42u) {
    return EvaluateResolveDestsCoverSurface<kHist>(
        next, kBase, kSize, kPitch, kW, kH, kFmt8888, kEndian, frame,
        [&](size_t idx) { return ring[idx]; });
  };

  // Case 1 (AC1 whitewash root cause): Frame F in-pass store(0..720, wrote=1)
  // followed by compute/refused resolve(0..720, wrote=0) -> MUST return false!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1);
    assert(check(ring, next));
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 0);
    assert(!check(ring, next));
  }

  // Case 2: Partial overwrite (top rows 0..256 wrote=0) leaves gap -> false;
  // subsequent re-store of 0..256 wrote=1 restores full coverage -> true!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1);
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, 256, 0);
    assert(!check(ring, next));
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, 256, 1);
    assert(check(ring, next));
  }

  // Case 3: Middle-band overwrite splits [0,720) -> [0,200) U [300,720) ->
  // false; re-covering [200,300) merges back to [0,720) -> true!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1);
    ring[next++ % kHist] = make_entry(kBase, 100, 200, 64, 100, 0);
    assert(!check(ring, next));
    ring[next++ % kHist] = make_entry(kBase, 0, 200, kW, 100, 1);
    assert(check(ring, next));
  }

  // Case 4: Refused strip overwrite (d.base > kBase, wrote=0, where
  // dest_delta_y wasn't computed so y0 == 0!) clears ALL spans -> false!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    const uint32_t strip_base = kBase + 1280u * 384u * 4u;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, 384, 1);
    ring[next++ % kHist] = make_entry(strip_base, 0, 384, kW, 336, 1);
    assert(check(ring, next));
    // Refused strip resolve for band 1 has y0=0 in descriptor!
    ring[next++ % kHist] = make_entry(strip_base, 0, 0, kW, 336, 0);
    assert(!check(ring, next));
    // Re-writing ONLY band 0 must still be false because band 1 was wiped!
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, 384, 1);
    assert(!check(ring, next));
    // Re-writing band 1 restores full coverage -> true!
    ring[next++ % kHist] = make_entry(strip_base, 0, 384, kW, 336, 1);
    assert(check(ring, next));
  }

  // Case 5: Mismatched format / pitch / endian / array overwrite at same base
  // invalidates full coverage -> false!
  for (int mode = 0; mode < 4; ++mode) {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1);
    assert(check(ring, next));
    ring[next++ % kHist] = make_entry(
        kBase, 0, 0, kW, 128, /*wrote=*/1, kFrame,
        /*fmt=*/mode == 0 ? kFmt1616 : kFmt8888,
        /*pitch=*/mode == 1 ? 20u : kPitch,
        /*endian=*/mode == 2 ? 0u : kEndian, 0, 0,
        /*is_array=*/mode == 3 ? 1u : 0u);
    assert(!check(ring, next));
  }

  // Case 6: Earlier wrote=0 followed by later full wrote=1 IS valid -> true!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 0);
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, 384, 1);
    ring[next++ % kHist] =
        make_entry(kBase + 1280u * 384u * 4u, 0, 384, kW, 336, 1);
    assert(check(ring, next));
  }

  // Case 7: Ring-buffer wrap-around preserves exact chronological order!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    // Fill 15 entries from older frame so next == 15 (last slot before wrap).
    for (int i = 0; i < 15; ++i) {
      ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1, kFrame - 1);
    }
    // Slot 15: wrote=1 (older in frame F).
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1, kFrame);
    // Slot 0 (wrapped!): wrote=0 (newer in frame F!).
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 0, kFrame);
    assert(!check(ring, next));
    // Reverse order across wrap: slot 15 wrote=0, slot 0 wrote=1 -> true!
    ring[15] = make_entry(kBase, 0, 0, kW, kH, 0, kFrame);
    ring[0] = make_entry(kBase, 0, 0, kW, kH, 1, kFrame);
    assert(check(ring, next));
  }

  // Case 8: Resolve starting BEFORE kBase whose byte extent overlaps [kBase,
  // kBase + kSize) invalidates coverage -> false; disjoint extent stays true!
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] =
        make_entry(kBase, 0, 0, kW, kH, 1, kFrame, kFmt8888, kPitch, kEndian,
                   kBase, kSize);
    // Disjoint buffer right after surface -> still covered.
    ring[next++ % kHist] =
        make_entry(kBase + kSize, 0, 0, kW, kH, 0, kFrame, kFmt8888, kPitch,
                   kEndian, kBase + kSize, 4096u);
    assert(check(ring, next));
    // Preceding buffer overlapping the first 4 KB of kBase -> invalidated!
    ring[next++ % kHist] =
        make_entry(kBase - 4096u, 0, 0, kW, 16, 0, kFrame, kFmt8888, kPitch,
                   kEndian, kBase - 4096u, 8192u);
    assert(!check(ring, next));
  }

  // Case 9: Newer frame entry overlapping the range invalidates older query.
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, kH, 1, kFrame);
    ring[next++ % kHist] = make_entry(kBase, 0, 0, kW, 64, 1, kFrame + 1);
    assert(!check(ring, next, kFrame));
  }

  // Case 10: Partial-width wrote=1 alone never covers, and zero dimensions /
  // invalid endian always return false.
  {
    std::array<ResolveDestCoverageEntry, kHist> ring{};
    size_t next = 0;
    ring[next++ % kHist] = make_entry(kBase, 0, 0, 640, kH, 1);
    assert(!check(ring, next));
    assert(!EvaluateResolveDestsCoverSurface<kHist>(
        next, kBase, kSize, kPitch, 0, kH, kFmt8888, kEndian, kFrame,
        [&](size_t idx) { return ring[idx]; }));
    assert(!EvaluateResolveDestsCoverSurface<kHist>(
        next, kBase, kSize, kPitch, kW, kH, kFmt8888, /*endian=*/4u, kFrame,
        [&](size_t idx) { return ring[idx]; }));
  }
}

void TestBug04StrictPitchFormatEndianMatching() {
  constexpr uint32_t kBase = 0x04000000u;
  constexpr uint32_t kSize = 0x00400000u;
  constexpr uint32_t kPitch = 40u;
  constexpr uint32_t kFmt = 6u;
  constexpr uint32_t kEndian = 2u;

  // Exact base and contained strip base match.
  assert(MatchesInPassResolveDestCandidate(kBase, kPitch, kFmt, kEndian, kBase,
                                           kSize, kPitch, kFmt, kEndian));
  assert(MatchesInPassResolveDestCandidate(kBase + 0x10000u, kPitch, kFmt,
                                           kEndian, kBase, kSize, kPitch, kFmt,
                                           kEndian));
  // Out-of-range base rejected (including end boundary and zero size).
  assert(!MatchesInPassResolveDestCandidate(kBase - 4u, kPitch, kFmt, kEndian,
                                            kBase, kSize, kPitch, kFmt,
                                            kEndian));
  assert(!MatchesInPassResolveDestCandidate(kBase + kSize, kPitch, kFmt,
                                            kEndian, kBase, kSize, kPitch, kFmt,
                                            kEndian));
  assert(!MatchesInPassResolveDestCandidate(kBase, kPitch, kFmt, kEndian, kBase,
                                            0u, kPitch, kFmt, kEndian));
  // Pitch, format, and endian mismatches rejected inside candidate filter
  // (prevents AC1's 7,106 pitch refusals when another texture shares base!).
  assert(!MatchesInPassResolveDestCandidate(kBase, kPitch, kFmt, kEndian, kBase,
                                            kSize, 20u, kFmt, kEndian));
  assert(!MatchesInPassResolveDestCandidate(kBase, kPitch, kFmt, kEndian, kBase,
                                            kSize, kPitch, 7u, kEndian));
  assert(!MatchesInPassResolveDestCandidate(kBase, kPitch, kFmt, kEndian, kBase,
                                            kSize, kPitch, kFmt, 0u));
  // Invalid endian >= 4 rejected even if texture field matched.
  assert(!MatchesInPassResolveDestCandidate(kBase, kPitch, kFmt, 4u, kBase,
                                            kSize, kPitch, kFmt, 4u));

  // Simulated AC1 overlapping textures: closer base has wrong pitch (20),
  // earlier base has exact pitch (40) -> candidate loop selects the matching
  // texture instead of failing on the mismatched closer one!
  struct FakeTex {
    uint32_t base, size, pitch, fmt, endian, id;
  };
  const FakeTex textures[] = {
      {kBase, kSize, 40u, kFmt, kEndian, 1u},
      {kBase + 0x1000u, 0x20000u, 20u, kFmt, kEndian, 2u},
      {kBase + 0x2000u, 0x20000u, 40u, kFmt, 0u, 3u},
  };
  const FakeTex* best = nullptr;
  for (const auto& t : textures) {
    if (!MatchesInPassResolveDestCandidate(kBase + 0x4000u, 40u, kFmt, kEndian,
                                           t.base, t.size, t.pitch, t.fmt,
                                           t.endian)) {
      continue;
    }
    if (!best || t.base > best->base) {
      best = &t;
    }
  }
  assert(best != nullptr && best->id == 1u);

  // Defense-in-depth validation helper checks pitch, format, k_10_11_11,
  // endian, and negative/OOB origin.
  assert(ValidateInPassResolveDestMatch(40, 6, 2, false, 0, 384, 1280, 720, 40,
                                        6, 2)
             .ok());
  {
    auto v = ValidateInPassResolveDestMatch(40, 6, 2, false, 0, 0, 1280, 720,
                                            20, 6, 2);
    assert(!v.ok() && v.pitch_bad && !v.format_bad && !v.endian_bad &&
           !v.bounds_bad);
  }
  {
    auto v = ValidateInPassResolveDestMatch(40, 6, 2, true, 0, 0, 1280, 720, 40,
                                            6, 2);
    assert(!v.ok() && v.format_bad);
  }
  {
    auto v = ValidateInPassResolveDestMatch(40, 6, 2, false, 0, 0, 1280, 720,
                                            40, 6, 1);
    assert(!v.ok() && v.endian_bad);
  }
  {
    auto v = ValidateInPassResolveDestMatch(40, 6, 4, false, 0, 0, 1280, 720,
                                            40, 6, 4);
    assert(!v.ok() && v.endian_bad);
  }
  {
    auto v = ValidateInPassResolveDestMatch(40, 6, 2, false, -1, 0, 1280, 720,
                                            40, 6, 2);
    assert(!v.ok() && v.bounds_bad);
  }
  {
    auto v = ValidateInPassResolveDestMatch(40, 6, 2, false, 0, 720, 1280, 720,
                                            40, 6, 2);
    assert(!v.ok() && v.bounds_bad);
  }
}

void TestBug12SingleSampleMsaaRasterization() {
  // Normal mode (msaa_single_sample_rasterization == false):
  {
    auto c = ResolveMultisampleRasterizationConfig(kMsaa1X, false, true);
    assert(c.effective_host_msaa == kMsaa1X);
    assert(c.rasterization_samples == 1u);
    assert(!c.use_sample_mask);
    assert(c.sample_mask == 0xFFFFFFFFu);
    assert(!c.allow_sample_shading);
  }
  {
    auto c = ResolveMultisampleRasterizationConfig(kMsaa2X, false, true);
    assert(c.effective_host_msaa == kMsaa2X);
    assert(c.rasterization_samples == 2u);
    assert(!c.use_sample_mask);
    assert(c.sample_mask == 0xFFFFFFFFu);
    assert(c.allow_sample_shading);
  }
  {
    // 2x emulated as 4x with sample_mask = 0b1001 when 2x unsupported.
    auto c = ResolveMultisampleRasterizationConfig(kMsaa2X, false, false);
    assert(c.effective_host_msaa == kMsaa2X);
    assert(c.rasterization_samples == 4u);
    assert(c.use_sample_mask);
    assert(c.sample_mask == 0b1001u);
    assert(c.allow_sample_shading);
  }
  {
    auto c = ResolveMultisampleRasterizationConfig(kMsaa4X, false, false);
    assert(c.effective_host_msaa == kMsaa4X);
    assert(c.rasterization_samples == 4u);
    assert(!c.use_sample_mask);
    assert(c.sample_mask == 0xFFFFFFFFu);
    assert(c.allow_sample_shading);
  }

  // Single-sample MSAA storage mode (msaa_single_sample_rasterization == true):
  // 1x, 2x (even without native 2x!), and 4x MUST all collapse to 1x, no
  // pSampleMask (0b1001 forbidden!), and allow_sample_shading == false.
  for (uint32_t msaa : {kMsaa1X, kMsaa2X, kMsaa4X}) {
    for (bool msaa_2x_supported : {false, true}) {
      auto c = ResolveMultisampleRasterizationConfig(msaa, true,
                                                     msaa_2x_supported);
      assert(c.effective_host_msaa == kMsaa1X);
      assert(c.rasterization_samples == 1u);
      assert(!c.use_sample_mask);
      assert(c.sample_mask == 0xFFFFFFFFu);
      assert(!c.allow_sample_shading);
    }
  }
}

void TestPostHwGta4ActiveGuestPassGuard() {
  // Valid guest dynamic rendering pass (e.g. GTA IV D4190 -> R13 color1@1024,
  // IP-ac1, IP-gow1): ready for in-pass resolve.
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/true, /*is_dynamic_rendering_pass=*/true,
             /*is_transfer_pass=*/false,
             /*framebuffer_matches_guest_pass=*/true,
             /*is_minimal_rasterizer_discard_pass=*/false) ==
         InPassRenderPassState::kReady);

  // Exact IP-gta4 crushed-blacks reproduction (R13 -> R14, R18 -> R19,
  // R23 -> R24):
  // 1) D4190 opens 4-attachment guest dynamic rendering pass (depth@0 +
  //    color0@512 + color1@1024 + color2@1536) and samples 03F20000.
  // 2) R13 (color1@1024 -> 042B8000, clrC=1) runs in-pass; its immediate clear
  //    calls PerformTransfersAndResolveClears(), which ends D4190's pass (so
  //    OnRenderPassEnded clears 03F20000's hazard!) and opens a 1-attachment
  //    transfer pass for color1@1024 (current_transfer_dest_view_ != null,
  //    current_framebuffer_ != last_update_framebuffer_), leaving
  //    in_render_pass_ == true.
  // 3) R14 (color2@1536 -> 03F20000) arrives immediately after R13 while UMA
  //    readback skipped (unread) and MUST be rejected with kTransferPassOpen
  //    instead of binding a 3-color-attachment pipeline (color_slot=2) inside
  //    R13's 1-attachment transfer pass and zeroing GTA IV's color2 G-buffer!
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/true, /*is_dynamic_rendering_pass=*/true,
             /*is_transfer_pass=*/true,
             /*framebuffer_matches_guest_pass=*/false,
             /*is_minimal_rasterizer_discard_pass=*/false) ==
         InPassRenderPassState::kTransferPassOpen);
  // Even if framebuffer pointers happened to alias, transfer pass is rejected.
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/true, /*is_dynamic_rendering_pass=*/true,
             /*is_transfer_pass=*/true,
             /*framebuffer_matches_guest_pass=*/true,
             /*is_minimal_rasterizer_discard_pass=*/false) ==
         InPassRenderPassState::kTransferPassOpen);

  // Closed pass -> kNoPassOpen.
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/false, /*is_dynamic_rendering_pass=*/true,
             /*is_transfer_pass=*/false,
             /*framebuffer_matches_guest_pass=*/true,
             /*is_minimal_rasterizer_discard_pass=*/false) ==
         InPassRenderPassState::kNoPassOpen);

  // Legacy VkRenderPass (not dynamic rendering) -> kNotDynamicRendering.
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/true, /*is_dynamic_rendering_pass=*/false,
             /*is_transfer_pass=*/false,
             /*framebuffer_matches_guest_pass=*/true,
             /*is_minimal_rasterizer_discard_pass=*/false) ==
         InPassRenderPassState::kNotDynamicRendering);

  // Mismatched framebuffer -> kFramebufferMismatch.
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/true, /*is_dynamic_rendering_pass=*/true,
             /*is_transfer_pass=*/false,
             /*framebuffer_matches_guest_pass=*/false,
             /*is_minimal_rasterizer_discard_pass=*/false) ==
         InPassRenderPassState::kFramebufferMismatch);

  // 1x1 minimal rasterizer-discard pass -> kMinimalRasterizerDiscardPass
  // (preventing resolve draws from exceeding the 1x1 renderArea).
  assert(EvaluateInPassActiveRenderPass(
             /*in_render_pass=*/true, /*is_dynamic_rendering_pass=*/true,
             /*is_transfer_pass=*/false,
             /*framebuffer_matches_guest_pass=*/true,
             /*is_minimal_rasterizer_discard_pass=*/true) ==
         InPassRenderPassState::kMinimalRasterizerDiscardPass);
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string vk_dir = cpp_root + "/xenia/src/xenia/gpu/vulkan";
  const std::string vcp_h = ReadFileText(vk_dir + "/vulkan_command_processor.h");
  const std::string vrtc_cc = ReadFileText(vk_dir + "/vulkan_render_target_cache.cc");
  const std::string vtc_h = ReadFileText(vk_dir + "/vulkan_texture_cache.h");
  const std::string vtc_cc = ReadFileText(vk_dir + "/vulkan_texture_cache.cc");
  const std::string vpc_cc = ReadFileText(vk_dir + "/vulkan_pipeline_cache.cc");

  // BUG-01: default vulkan_in_pass_resolve stays false; ROAA gated via helper.
  assert(vrtc_cc.find("vulkan_in_pass_resolve, false,") != std::string::npos);
  assert(vrtc_cc.find("IsTurnipSysmemActive(") != std::string::npos);
  assert(vrtc_cc.find("ShouldEnableRasterizationOrderColorAccess(") !=
         std::string::npos);
  assert(vrtc_cc.find("kGuestPipelinesEnableRoaa = false") !=
         std::string::npos);

  // BUG-02: hazard state tracking & EndRenderPass barrier flush present.
  assert(vtc_h.find("ResolveDestStoreHazardState") != std::string::npos);
  assert(vtc_h.find("OnRenderPassEnded()") != std::string::npos);
  assert(vtc_h.find("CommitPendingResolveDestSampleReads()") !=
         std::string::npos);
  assert(vtc_cc.find("best->CanInPassStore(current_pass_id_)") !=
         std::string::npos);
  assert(vtc_cc.find("VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT") !=
         std::string::npos);

  // BUG-03: Begin/EndResolveStoreRangeWrite wraps MarkRangeAsResolved inside
  // TryInPassResolveCopy, ResolveStoreWatchCallback clears written frame, and
  // ResolveDestsCoverSurface delegates to EvaluateResolveDestsCoverSurface.
  const size_t inpass_pos = vrtc_cc.find("TryInPassResolveCopy(");
  assert(inpass_pos != std::string::npos);
  const size_t direct_pos = vrtc_cc.find("TryDirectHostResolveCopy(", inpass_pos);
  assert(direct_pos != std::string::npos);
  const std::string inpass_body =
      vrtc_cc.substr(inpass_pos, direct_pos - inpass_pos);
  const size_t begin_pos = inpass_body.find("BeginResolveStoreRangeWrite(");
  const size_t mark_pos = inpass_body.find("MarkRangeAsResolved(");
  const size_t end_pos = inpass_body.find("EndResolveStoreRangeWrite(");
  assert(begin_pos != std::string::npos && mark_pos != std::string::npos &&
         end_pos != std::string::npos);
  assert(begin_pos < mark_pos && mark_pos < end_pos);
  assert(vtc_cc.find("EvaluateResolveDestsCoverSurface<kResolveDestHistory>") !=
         std::string::npos);
  assert(vtc_cc.find("texture.SetResolveDestWrittenFrame(0);") !=
         std::string::npos);

  // BUG-04: GetResolveDestStorageView filters strictly & populates texture +
  // endian; TryInPassResolveCopy validates endian and passes info to
  // MarkResolveDestWritten with in_pass=true.
  assert(vtc_cc.find("MatchesInPassResolveDestCandidate(") !=
         std::string::npos);
  assert(vtc_cc.find("FindResolveDestTexture") == std::string::npos);
  assert(inpass_body.find("ValidateInPassResolveDestMatch(") !=
         std::string::npos);
  assert(inpass_body.find("MarkResolveDestWritten(resolve_dest_texture_info,") !=
         std::string::npos);
  assert(inpass_body.find("/*in_pass=*/true") != std::string::npos);

  // BUG-12: both VkPipeline and VkShaderEXT paths use
  // ResolveMultisampleRasterizationConfig + msaa_single_sample_rasterization(),
  // and .vk.bin cache name separates .msaa1x.
  const size_t first_msaa =
      vpc_cc.find("ResolveMultisampleRasterizationConfig(");
  assert(first_msaa != std::string::npos);
  const size_t second_msaa =
      vpc_cc.find("ResolveMultisampleRasterizationConfig(", first_msaa + 1);
  assert(second_msaa != std::string::npos);
  assert(vpc_cc.find("vk_pipeline_cache_name += \".msaa1x\";") !=
         std::string::npos);

  // Post-HW IP-gta4 fix: TryInPassResolveCopy verifies the active guest
  // dynamic rendering pass (not a standalone transfer/resolve-clear pass or
  // minimal rasterizer-discard pass) both at entry and after RequestRange.
  assert(vcp_h.find("EvaluateInPassActiveRenderPass(") != std::string::npos);
  assert(vcp_h.find("current_transfer_dest_view_ != VK_NULL_HANDLE") !=
         std::string::npos);
  const size_t first_pass_check =
      inpass_body.find("GetInPassRenderPassState(");
  assert(first_pass_check != std::string::npos);
  const size_t second_pass_check = inpass_body.find(
      "GetInPassRenderPassState(", first_pass_check + 1);
  assert(second_pass_check != std::string::npos);
  assert(inpass_body.find("kTransferPassOpen") != std::string::npos);
  assert(inpass_body.find("command_processor_.in_render_pass()") ==
         std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestBug01TurnipTokenParsingAndRoaaGate();
  TestBug02WarWawHazardStateMachine();
  TestBug03ResolveDestsCoverSurface();
  TestBug04StrictPitchFormatEndianMatching();
  TestBug12SingleSampleMsaaRasterization();
  TestPostHwGta4ActiveGuestPassGuard();
  if (argc >= 2) {
    TestSourceContracts(argv[1]);
  }
  std::printf("in_pass_resolve_logic_test: PASS\n");
  return 0;
}
