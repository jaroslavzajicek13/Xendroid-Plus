// SPDX-License-Identifier: BSD-3-Clause
// Unit & source-contract tests for merge_tiling_bands fixes (v0.5.1 Wave B):
// - BUG-05: Asymmetric 2-band splits (Fable II 576+144, AC1 384+336, GoW1
//   512+208), rejection of >= 720 / tiny / unaligned heights, and per-band
//   bounds validation + scissor clamping.
// - BUG-06: Lazy band-row latch (deferring preliminary 8192x8192 clears, 720p
//   Z-prepasses, 16x16 dummy flush draws, 1x MSAA passes, empty clipped
//   scissors), screen_scissor / RT-hint / -window_y_offset / VPORT_YOFFSET
//   fallbacks, non-destructive UINT64_MAX/0xFFFFFFFF pause across inter-band
//   resolves, Fable II nested bin_select mapping onto 2 physical Y strips
//   (0 and 576) via -window_y_offset, and Forza Horizon / FH2 regression
//   (first_band + call_sites + outermost pending_call_depth).
// - BUG-07: Full 4-MRT color0..3 + depth tracking (5-bit replicate mask and
//   GetTilingBandSourceTileOffset per slot, slot rebinding without duplicate).
// - BUG-08: 64-bit bin_select (bits 32..63 preserved), atomic lazy commit of
//   PM4_SET_BIN_SELECT_LO + PM4_SET_BIN_SELECT_HI, RoF unpredicated no-op, and
//   production source contracts (including BUG-02 VCP cross-hooks).
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "xenia/gpu/tiling_band_draw_set.h"
#include "xenia/gpu/tiling_band_merge_logic.h"

namespace {

namespace fs = std::filesystem;
using namespace xe::gpu;
using namespace xe::gpu::tiling_bands;
using InsertResult = TilingBandDrawSet::InsertResult;

#define TBM2_CHECK(cond)                                                \
  do {                                                                  \
    if (!(cond)) {                                                      \
      std::fprintf(stderr,                                              \
                   "tiling_band_merge_logic_test failed (%s:%d): %s\n", \
                   __FILE__, __LINE__, #cond);                          \
      std::abort();                                                     \
    }                                                                   \
  } while (false)

fs::path ResolveCppDir(int argc, char** argv) {
  auto is_cpp_dir = [](const fs::path& p) {
    std::error_code ec;
    return fs::exists(p / "xenia/src/xenia/gpu/command_processor.cc", ec);
  };
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    fs::path arg(argv[1]);
    if (is_cpp_dir(arg)) {
      return arg;
    }
    if (is_cpp_dir(arg / "emulator-core/src/main/cpp")) {
      return arg / "emulator-core/src/main/cpp";
    }
  }
  fs::path cur = fs::current_path();
  for (int depth = 0; depth < 8; ++depth) {
    if (is_cpp_dir(cur)) {
      return cur;
    }
    if (is_cpp_dir(cur / "emulator-core/src/main/cpp")) {
      return cur / "emulator-core/src/main/cpp";
    }
    if (!cur.has_parent_path() || cur.parent_path() == cur) {
      break;
    }
    cur = cur.parent_path();
  }
  std::fprintf(stderr, "Could not locate emulator-core/src/main/cpp\n");
  std::abort();
}

std::string ReadNormalizedFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  TBM2_CHECK(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string raw = ss.str();
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if (c != '\r') {
      out.push_back(c);
    }
  }
  return out;
}

std::string ExtractFunctionBody(const std::string& src,
                                const std::string& signature) {
  const size_t pos = src.find(signature);
  TBM2_CHECK(pos != std::string::npos);
  const size_t end = src.find("\n}", pos);
  TBM2_CHECK(end != std::string::npos);
  return src.substr(pos, end - pos + 2);
}

// Mirrors CommandProcessor::PrepareTilingBandDraw() call-site hashing & dedup.
struct SimHarness {
  TilingBandSequenceState state;
  TilingBandDrawSet draws;
  uint64_t bin_select = UINT64_C(0xFFFFFFFF);
  bool merge_enabled = true;
  bool call_sites_enabled = true;
  uint32_t ib_call_depth = 0;
  std::array<uint32_t, 16> ib_call_sites{};
  uint32_t stat_draws = 0;
  uint32_t stat_skipped = 0;

  void WriteBinSelectLo(uint32_t lo) {
    bin_select = (bin_select & UINT64_C(0xFFFFFFFF00000000)) | lo;
    OnBinSelectWritten();
  }
  void WriteBinSelectHi(uint32_t hi) {
    bin_select =
        (bin_select & UINT64_C(0xFFFFFFFF)) | (uint64_t(hi) << 32);
    OnBinSelectWritten();
  }
  void WriteBinSelect64(uint64_t val) {
    bin_select = val;
    OnBinSelectWritten();
  }
  void OnBinSelectWritten() {
    if (!merge_enabled) {
      state.EndSequence(/*reset_learned_hint=*/true);
      draws.Clear();
      return;
    }
    state.MarkBinSelectDirty(ib_call_depth, bin_select);
  }
  BinSelectAction CommitIfDirty() {
    if (!state.select_dirty) {
      return BinSelectAction::kNone;
    }
    const auto action = state.CommitBinSelect(bin_select, merge_enabled);
    if (action == BinSelectAction::kStartedNewSequence ||
        action == BinSelectAction::kEndedSequence) {
      draws.Clear();
      stat_draws = 0;
      stat_skipped = 0;
    }
    return action;
  }

  struct DrawOutcome {
    bool execute = true;
    bool participates = false;
    bool per_band_only = false;
    bool from_later_band = false;
    DeferredKind deferred_kind = DeferredKind::kNone;
    uint32_t physical_band = 0;
    uint32_t y_offset = 0;
  };

  DrawOutcome IssueDraw(
      uint32_t guest_post_addr, const DrawEvalInput& in,
      bool touches_depth = false, bool modifies_depth = false,
      uint32_t depth_base = 0u, uint32_t color_write_slot_mask = 0u,
      const std::array<uint32_t, kMaxColorRenderTargets>& color_bases = {}) {
    DrawOutcome out{};
    CommitIfDirty();
    if (!state.is_active()) {
      return out;
    }
    const DrawEvalResult eval = state.EvaluateDraw(in);
    out.deferred_kind = eval.deferred_kind;
    if (eval.status == DrawEvalStatus::kDisable) {
      state.merge_ok = false;
      return out;
    }
    if (eval.status == DrawEvalStatus::kDefer) {
      if (eval.deferred_kind == DeferredKind::kUnboundedBand0 &&
          state.band_rows > 0u && state.band0_resolved_target_count > 0u &&
          state.ClassifyBand0PostResolveDraw(
              0u, touches_depth, modifies_depth, depth_base,
              color_write_slot_mask, color_bases,
              /*allow_record_per_band=*/false) ==
              Band0PostResolveAction::kDisableMerge) {
        state.merge_ok = false;
      } else if (eval.deferred_kind == DeferredKind::kUnboundedLaterBand &&
                 state.band_rows > 0u &&
                 state.band0_resolved_target_count > 0u &&
                 state.ClassifyBand0PostResolveDraw(
                     0u, touches_depth, modifies_depth, depth_base,
                     color_write_slot_mask, color_bases,
                     /*allow_record_per_band=*/false) ==
                     Band0PostResolveAction::kDisableMerge) {
        ++stat_draws;
        ++stat_skipped;
        out.execute = false;
        return out;
      }
      return out;
    }
    uint64_t key = guest_post_addr;
    if (call_sites_enabled) {
      const uint32_t depth = std::min<uint32_t>(ib_call_depth, 16u);
      for (uint32_t i = state.call_depth + 1u; i < depth; ++i) {
        key = ((key ^ ib_call_sites[i]) * UINT64_C(0x9E3779B97F4A7C15)) |
              (UINT64_C(1) << 63);
      }
    }
    const Band0PostResolveAction post_action =
        state.ClassifyBand0PostResolveDraw(
            eval.physical_band, touches_depth, modifies_depth, depth_base,
            color_write_slot_mask, color_bases,
            /*allow_record_per_band=*/true);
    if (post_action == Band0PostResolveAction::kDisableMerge) {
      state.merge_ok = false;
      return out;
    }
    if (post_action == Band0PostResolveAction::kPerBandOnly) {
      if (eval.physical_band == 0u) {
        out.execute = true;
        out.participates = true;
        out.per_band_only = true;
        out.from_later_band = false;
        out.physical_band = 0u;
        out.y_offset = 0u;
        return out;
      }
      if (draws.ContainsEarlierBand(key, eval.physical_band)) {
        ++stat_draws;
        ++stat_skipped;
        out.execute = false;
        out.physical_band = eval.physical_band;
        out.y_offset = eval.y_offset;
        return out;
      }
      out.execute = true;
      out.participates = true;
      out.per_band_only = true;
      out.from_later_band = true;
      out.physical_band = eval.physical_band;
      out.y_offset = eval.y_offset;
      return out;
    }
    ++stat_draws;
    const InsertResult res = draws.Insert(key, eval.physical_band);
    if (res == InsertResult::kEarlierBand) {
      ++stat_skipped;
      out.execute = false;
      out.physical_band = eval.physical_band;
      out.y_offset = eval.y_offset;
      return out;
    }
    out.execute = true;
    out.participates = true;
    out.from_later_band = eval.physical_band > 0u;
    out.physical_band = eval.physical_band;
    out.y_offset = eval.y_offset;
    return out;
  }

  void MarkBand0ResolveIfActive(bool is_depth, uint32_t edram_base) {
    CommitIfDirty();
    if (state.is_resolve_active() && state.band_rows > 0u &&
        state.active_y_offset == 0u) {
      state.MarkBand0ResolvedTarget(is_depth, edram_base);
    }
  }

  uint32_t QueryResolveRows() {
    CommitIfDirty();
    if (state.is_resolve_active() && state.band_rows > 0u &&
        state.active_y_offset > 0u &&
        state.active_y_offset < kMergedTilingBandsHeight) {
      return state.active_y_offset;
    }
    return 0u;
  }

  void EndFrame() {
    state.EndSequence(/*reset_learned_hint=*/false);
    draws.Clear();
  }
};

DrawEvalInput MakeDraw(uint32_t ws_tl_y, uint32_t ws_br_y, int32_t wo_y,
                       bool msaa = true, bool wo_disable = false,
                       uint32_t ss_tl_y = 0u, uint32_t ss_br_y = 8192u,
                       float vp_scale = -360.0f, float vp_offset = 360.0f) {
  DrawEvalInput in{};
  in.window_scissor_tl_y = ws_tl_y;
  in.window_scissor_br_y = ws_br_y;
  in.window_offset_disable = wo_disable;
  in.window_y_offset = wo_y;
  in.screen_scissor_tl_y = ss_tl_y;
  in.screen_scissor_br_y = ss_br_y;
  in.vport_y_scale = vp_scale;
  in.vport_y_offset = vp_offset;
  in.is_multisampled = msaa;
  return in;
}

void TestBug05AsymmetricBandsAndBounds() {
  // Asymmetric 2-band splits previously rejected by rows * 2 > 720.
  TBM2_CHECK(IsValidTilingBandRows(576u));  // Fable II 576+144
  TBM2_CHECK(IsValidTilingBandRows(384u));  // AC1 384+336
  TBM2_CHECK(IsValidTilingBandRows(512u));  // GoW1 512+208
  TBM2_CHECK(IsValidTilingBandRows(256u));  // GTA IV 256+256+208
  TBM2_CHECK(IsValidTilingBandRows(360u));  // Forza 360+360
  TBM2_CHECK(IsValidTilingBandRows(240u));  // 240+240+240
  TBM2_CHECK(IsValidTilingBandRows(192u));  // 192+192+192+144
  TBM2_CHECK(IsValidTilingBandRows(144u));
  TBM2_CHECK(IsValidTilingBandRows(32u));   // Minimum valid band height
  TBM2_CHECK(IsValidTilingBandRows(712u));  // Max aligned < 720

  // Rejected values: >= 720, zero, tiny dummy flushes (< 32), unaligned.
  TBM2_CHECK(!IsValidTilingBandRows(0u));
  TBM2_CHECK(!IsValidTilingBandRows(8u));
  TBM2_CHECK(!IsValidTilingBandRows(16u));  // 16x16 dummy flush
  TBM2_CHECK(!IsValidTilingBandRows(24u));
  TBM2_CHECK(!IsValidTilingBandRows(255u));
  TBM2_CHECK(!IsValidTilingBandRows(300u));
  TBM2_CHECK(!IsValidTilingBandRows(575u));
  TBM2_CHECK(!IsValidTilingBandRows(720u));
  TBM2_CHECK(!IsValidTilingBandRows(728u));
  TBM2_CHECK(!IsValidTilingBandRows(1080u));
  TBM2_CHECK(!IsValidTilingBandRows(8192u));

  // Per-band bounds validation.
  TBM2_CHECK(IsBandYOffsetInBounds(0u, 576u, 0u, 576u));
  TBM2_CHECK(IsBandYOffsetInBounds(576u, 576u, 0u, 144u));   // Fable II
  TBM2_CHECK(IsBandYOffsetInBounds(384u, 384u, 0u, 336u));   // AC1
  TBM2_CHECK(IsBandYOffsetInBounds(512u, 512u, 0u, 208u));   // GoW1
  TBM2_CHECK(IsBandYOffsetInBounds(256u, 256u, 0u, 256u));   // GTA IV B1
  TBM2_CHECK(IsBandYOffsetInBounds(512u, 256u, 0u, 208u));   // GTA IV B2
  TBM2_CHECK(IsBandYOffsetInBounds(576u, 576u, 16u, 64u));   // Sub-band
  TBM2_CHECK(IsBandYOffsetInBounds(512u, 256u, 0u, 8192u));  // Unbounded

  // Out-of-bounds / 1080p / unaligned rejections.
  TBM2_CHECK(!IsBandYOffsetInBounds(720u, 256u, 0u, 144u));
  TBM2_CHECK(!IsBandYOffsetInBounds(768u, 256u, 0u, 144u));
  TBM2_CHECK(!IsBandYOffsetInBounds(252u, 256u, 0u, 200u));
  TBM2_CHECK(!IsBandYOffsetInBounds(576u, 576u, 0u, 504u));  // 1080p 576+504
  TBM2_CHECK(!IsBandYOffsetInBounds(512u, 256u, 0u, 256u));  // 512+256=768>720
  TBM2_CHECK(!IsBandYOffsetInBounds(576u, 576u, 100u, 64u)); // 740>720

  // Scissor adjustment & clamping.
  {
    const auto s0 = AdjustMergedBandScissorY(0, 576u, 576u, 0);
    TBM2_CHECK(s0.offset_y == 0 && s0.extent_height == 720u);
    const auto s1 = AdjustMergedBandScissorY(0, 256u, 256u, 256);
    TBM2_CHECK(s1.offset_y == 256 && s1.extent_height == 464u);
    const auto sf = AdjustMergedBandScissorY(0, 144u, 576u, 576);
    TBM2_CHECK(sf.offset_y == 576 && sf.extent_height == 144u);
    const auto sg = AdjustMergedBandScissorY(0, 208u, 512u, 512);
    TBM2_CHECK(sg.offset_y == 512 && sg.extent_height == 208u);
    const auto sa = AdjustMergedBandScissorY(0, 336u, 384u, 384);
    TBM2_CHECK(sa.offset_y == 384 && sa.extent_height == 336u);
    const auto sc = AdjustMergedBandScissorY(20, 200u, 576u, 576);
    TBM2_CHECK(sc.offset_y == 596 && sc.extent_height == 124u);
  }
}

void TestBug06GtaIvAc1Gow1LazyLatch() {
  // GTA IV: 3 bands (256+256+208), draw #0 with ws=8192x8192 + 1170 scene draws
  // per band under sel=80000003, C, 30 -> 2,340 skipped draws!
  {
    SimHarness sim;
    constexpr uint32_t kSceneDraws = 1170u;

    // Band 0 (sel=80000003)
    sim.WriteBinSelectLo(0x80000003u);
    // Draw #0: 4xMSAA aliased clear with ws=8192x8192 (must defer, NOT disable!)
    const auto clr0 = sim.IssueDraw(0x10000000u, MakeDraw(0u, 8192u, 0));
    TBM2_CHECK(clr0.execute && !clr0.participates);
    TBM2_CHECK(sim.state.merge_ok && sim.state.band_rows == 0u);
    // Dummy 16x16 flush draw (must also defer!)
    const auto dum0 = sim.IssueDraw(0x10000010u, MakeDraw(0u, 16u, 0));
    TBM2_CHECK(dum0.execute && !dum0.participates);
    TBM2_CHECK(sim.state.merge_ok && sim.state.band_rows == 0u);
    // 1170 real scene draws with ws=(0,0)-(1280,256)
    for (uint32_t i = 0; i < kSceneDraws; ++i) {
      const auto d =
          sim.IssueDraw(0x1FA50000u + i * 16u, MakeDraw(0u, 256u, 0));
      TBM2_CHECK(d.execute && d.participates && !d.from_later_band);
      TBM2_CHECK(d.physical_band == 0u && d.y_offset == 0u);
    }
    TBM2_CHECK(sim.state.band_rows == 256u);
    TBM2_CHECK(sim.QueryResolveRows() == 0u);

    // Band 1 (sel=C, wo=-256)
    sim.WriteBinSelectLo(0xCu);
    const auto clr1 = sim.IssueDraw(0x10001000u, MakeDraw(0u, 8192u, 0));
    TBM2_CHECK(clr1.execute && !clr1.participates);
    for (uint32_t i = 0; i < kSceneDraws; ++i) {
      const auto d =
          sim.IssueDraw(0x1FA50000u + i * 16u, MakeDraw(256u, 512u, -256));
      TBM2_CHECK(!d.execute && d.physical_band == 1u && d.y_offset == 256u);
    }
    // Even with 100% of Band 1 scene draws skipped, resolve offset MUST be 256!
    TBM2_CHECK(sim.QueryResolveRows() == 256u);

    // Band 2 (sel=30, wo=-512, height=208 -> 512+208=720)
    sim.WriteBinSelectLo(0x30u);
    const auto clr2 = sim.IssueDraw(0x10002000u, MakeDraw(0u, 8192u, 0));
    TBM2_CHECK(clr2.execute && !clr2.participates);
    for (uint32_t i = 0; i < kSceneDraws; ++i) {
      const auto d =
          sim.IssueDraw(0x1FA50000u + i * 16u, MakeDraw(512u, 720u, -512));
      TBM2_CHECK(!d.execute && d.physical_band == 2u && d.y_offset == 512u);
    }
    TBM2_CHECK(sim.QueryResolveRows() == 512u);
    TBM2_CHECK(sim.stat_skipped == kSceneDraws * 2u);  // 2,340 skipped!
    TBM2_CHECK(sim.state.physical_y_count == 3u);
  }

  // AC1 (384+336) with repeated sel=80000003 writes inside Band 0.
  {
    SimHarness sim;
    sim.WriteBinSelectLo(0x80000003u);
    TBM2_CHECK(!sim.IssueDraw(0x2000u, MakeDraw(0u, 8192u, 0)).participates);
    sim.WriteBinSelectLo(0x80000003u);  // Redundant write
    const auto b0 = sim.IssueDraw(0x2100u, MakeDraw(0u, 384u, 0));
    TBM2_CHECK(b0.execute && b0.participates && sim.state.band_rows == 384u);
    sim.WriteBinSelectLo(0xCu);
    TBM2_CHECK(!sim.IssueDraw(0x2200u, MakeDraw(0u, 8192u, 0)).participates);
    const auto b1 = sim.IssueDraw(0x2100u, MakeDraw(384u, 720u, -384));
    TBM2_CHECK(!b1.execute && b1.physical_band == 1u && b1.y_offset == 384u);
    TBM2_CHECK(sim.QueryResolveRows() == 384u);
  }

  // GoW1 (512+208).
  {
    SimHarness sim;
    sim.WriteBinSelectLo(0x80000003u);
    TBM2_CHECK(!sim.IssueDraw(0x3000u, MakeDraw(0u, 8192u, 0)).participates);
    const auto b0 = sim.IssueDraw(0x3100u, MakeDraw(0u, 512u, 0));
    TBM2_CHECK(b0.execute && b0.participates && sim.state.band_rows == 512u);
    sim.WriteBinSelectLo(0xCu);
    const auto b1 = sim.IssueDraw(0x3100u, MakeDraw(512u, 720u, -512));
    TBM2_CHECK(!b1.execute && b1.physical_band == 1u && b1.y_offset == 512u);
    TBM2_CHECK(sim.QueryResolveRows() == 512u);
  }
}

void TestBug06FallbacksAndEdgeCases() {
  // 1. screen_scissor fallback when window_scissor is unbounded 8192x8192.
  {
    BandLatchInput in{};
    in.window_scissor_tl_y = 0u;
    in.window_scissor_br_y = 8192u;
    in.screen_scissor_tl_y = 0u;
    in.screen_scissor_br_y = 256u;
    uint32_t rows = 0u;
    TBM2_CHECK(TryLatchTilingBandRows(in, rows) ==
               BandLatchStatus::kLatchedFromScissor);
    TBM2_CHECK(rows == 256u);
  }

  // 2. rt_allocated_height_hint fallback when both scissors are >= 720,
  //    but NOT triggered on 16x16 dummy draws.
  {
    BandLatchInput in{};
    in.window_scissor_tl_y = 0u;
    in.window_scissor_br_y = 8192u;
    in.screen_scissor_tl_y = 0u;
    in.screen_scissor_br_y = 8192u;
    in.rt_allocated_height_hint = 384u;
    uint32_t rows = 0u;
    TBM2_CHECK(TryLatchTilingBandRows(in, rows) ==
               BandLatchStatus::kLatchedFromRtHint);
    TBM2_CHECK(rows == 384u);

    in.window_scissor_br_y = 16u;
    TBM2_CHECK(TryLatchTilingBandRows(in, rows) == BandLatchStatus::kDefer);
    TBM2_CHECK(rows == 0u);
  }

  // 3. Resolution scale != 1x disables merge.
  {
    BandLatchInput in{};
    in.window_scissor_br_y = 256u;
    in.draw_scale_x = 2u;
    uint32_t rows = 0u;
    TBM2_CHECK(TryLatchTilingBandRows(in, rows) == BandLatchStatus::kDisable);
  }

  // 4. -window_y_offset fallback across frames when ALL Band 0 draws leave
  //    scissors at 8192x8192.
  {
    SimHarness sim;
    // Frame 0: Band 0 unbounded -> Band 1 reveals wo=-256 -> safely disables
    // frame 0 while learning hint=256.
    sim.WriteBinSelectLo(0x1u);
    TBM2_CHECK(!sim.IssueDraw(0x4000u, MakeDraw(0u, 8192u, 0)).participates);
    sim.WriteBinSelectLo(0x2u);
    const auto f0_b1 = sim.IssueDraw(0x4000u, MakeDraw(0u, 8192u, -256));
    TBM2_CHECK(f0_b1.execute && !f0_b1.participates);
    TBM2_CHECK(!sim.state.merge_ok);
    TBM2_CHECK(sim.state.learned_band_rows_hint == 256u);
    sim.EndFrame();
    TBM2_CHECK(sim.state.learned_band_rows_hint == 256u);

    // Frame 1: Band 0 latches 256 from learned hint and merges Band 1 cleanly!
    sim.WriteBinSelectLo(0x1u);
    const auto f1_b0 = sim.IssueDraw(0x4000u, MakeDraw(0u, 8192u, 0));
    TBM2_CHECK(f1_b0.execute && f1_b0.participates &&
               sim.state.band_rows == 256u);
    sim.WriteBinSelectLo(0x2u);
    const auto f1_b1 = sim.IssueDraw(0x4000u, MakeDraw(0u, 8192u, -256));
    TBM2_CHECK(!f1_b1.execute && f1_b1.physical_band == 1u &&
               f1_b1.y_offset == 256u);
    TBM2_CHECK(sim.QueryResolveRows() == 256u);
  }

  // 5. Empty clipped scissor in Band 0 defers so visible Band 1 draw runs.
  {
    SimHarness sim;
    sim.WriteBinSelectLo(0x1u);
    TBM2_CHECK(sim.IssueDraw(0x5000u, MakeDraw(0u, 256u, 0)).participates);
    // Culled sub-scissor [300, 400) against screen_scissor [0, 256) -> empty!
    const auto culled =
        sim.IssueDraw(0x5010u, MakeDraw(300u, 400u, 0, true, false, 0u, 256u));
    TBM2_CHECK(culled.execute && !culled.participates);
    sim.WriteBinSelectLo(0x2u);
    const auto vis = sim.IssueDraw(
        0x5010u, MakeDraw(300u, 400u, -256, true, false, 0u, 256u));
    TBM2_CHECK(vis.execute && vis.participates && vis.from_later_band &&
               vis.y_offset == 256u);
  }

  // 6. PA_CL_VPORT_YOFFSET fallback + NaN safety.
  {
    SimHarness sim;
    sim.WriteBinSelectLo(0x1u);
    TBM2_CHECK(sim.IssueDraw(0x6000u, MakeDraw(0u, 256u, 0, true, false, 0u,
                                               8192u, -360.0f, 360.0f))
                   .participates);
    sim.WriteBinSelectLo(0x2u);
    const auto b1 = sim.IssueDraw(
        0x6000u,
        MakeDraw(0u, 256u, 0, true, false, 0u, 8192u, -360.0f, 104.0f));
    TBM2_CHECK(!b1.execute && b1.physical_band == 1u && b1.y_offset == 256u);

    // NaN viewport offset never triggers UB or bogus band offset.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const auto bn = sim.IssueDraw(
        0x6010u,
        MakeDraw(0u, 256u, 0, true, false, 0u, 8192u, -360.0f, qnan));
    TBM2_CHECK(bn.execute && bn.physical_band == 0u && bn.y_offset == 0u);
  }
}

void TestBug06NonDestructivePause() {
  SimHarness sim;
  sim.WriteBinSelect64(0x1ull);
  const auto b0 = sim.IssueDraw(0x7000u, MakeDraw(0u, 256u, 0));
  TBM2_CHECK(b0.execute && b0.participates);
  const uint32_t seq1 = sim.state.sequence;

  // Pause with 0xFFFFFFFF between Band 0 and Band 1 (e.g. for resolve).
  sim.WriteBinSelect64(UINT64_C(0xFFFFFFFF));
  TBM2_CHECK(sim.CommitIfDirty() == BinSelectAction::kPaused);
  TBM2_CHECK(sim.state.paused && !sim.state.is_active() &&
             sim.state.is_resolve_active());
  TBM2_CHECK(sim.QueryResolveRows() == 0u);

  // Resume with disjoint Band 1 select -> keeps draw set & sequence!
  sim.WriteBinSelect64(0x2ull);
  const auto b1 = sim.IssueDraw(0x7000u, MakeDraw(256u, 512u, -256));
  TBM2_CHECK(sim.state.sequence == seq1 && !sim.state.paused);
  TBM2_CHECK(!b1.execute && b1.physical_band == 1u && b1.y_offset == 256u);

  // Pause with UINT64_MAX for Band 1 resolve -> resolve rows MUST stay 256!
  sim.WriteBinSelect64(UINT64_MAX);
  TBM2_CHECK(sim.QueryResolveRows() == 256u);
  TBM2_CHECK(sim.state.paused && sim.state.is_resolve_active());

  // Resume with disjoint Band 2 select -> still same sequence!
  sim.WriteBinSelect64(0x4ull);
  const auto b2 = sim.IssueDraw(0x7000u, MakeDraw(512u, 720u, -512));
  TBM2_CHECK(sim.state.sequence == seq1 && !b2.execute && b2.y_offset == 512u);

  // Pause with UINT64_MAX for Band 2 resolve -> resolve rows MUST stay 512!
  sim.WriteBinSelect64(UINT64_MAX);
  TBM2_CHECK(sim.QueryResolveRows() == 512u);

  // Next tiling pass reuses bit 0x1 while paused -> MUST start a new sequence!
  sim.WriteBinSelect64(0x1ull);
  const auto next_b0 = sim.IssueDraw(0x7000u, MakeDraw(0u, 256u, 0));
  TBM2_CHECK(sim.state.sequence == seq1 + 1u);
  TBM2_CHECK(next_b0.execute && next_b0.participates &&
             next_b0.physical_band == 0u && next_b0.y_offset == 0u);
  TBM2_CHECK(sim.QueryResolveRows() == 0u);

  // EndFrame resets cleanly (even while paused).
  sim.WriteBinSelect64(UINT64_MAX);
  sim.CommitIfDirty();
  sim.EndFrame();
  TBM2_CHECK(sim.state.logical_band == -1 && !sim.state.paused &&
             !sim.state.is_resolve_active());
}

void TestBug06FableIINestedBinSelect() {
  // Exact Fable II BinTrace nested sequence without 0xFFFFFFFF between bands:
  // 80000003 [0d] -> 80000001 [625d Z-prepass] -> 80000003 [0d] ->
  // 2 [657d: clear + 29d 1xMSAA + 627d 2xMSAA 576] ->
  // 80000003 [210d 2xMSAA 576] -> C [0d] ->
  // 8 [24 dummy 16x16 + 603d 2xMSAA wo=-576 144] ->
  // C [234d 2xMSAA wo=-576 144] -> FFFFFFFF
  {
    SimHarness sim;
    sim.WriteBinSelectLo(0x80000003u);  // 0 draws -> absorbed by lazy commit
    sim.WriteBinSelectLo(0x80000001u);
    // Draw #0: 8192x8192 clear
    TBM2_CHECK(!sim.IssueDraw(0x800000u, MakeDraw(0u, 8192u, 0)).participates);
    // 625 Z-prepass draws at 1120x720 (full screen -> deferred, NOT inserted!)
    for (uint32_t i = 0; i < 625u; ++i) {
      const auto z =
          sim.IssueDraw(0x810000u + i * 8u, MakeDraw(0u, 720u, 0, true));
      TBM2_CHECK(z.execute && !z.participates);
    }
    TBM2_CHECK(sim.state.merge_ok && sim.state.band_rows == 0u);

    sim.WriteBinSelectLo(0x80000003u);  // 0 draws
    sim.WriteBinSelectLo(0x2u);
    TBM2_CHECK(!sim.IssueDraw(0x800010u, MakeDraw(0u, 8192u, 0)).participates);
    // 29 1xMSAA R10 draws (deferred even if scissor < 720!)
    for (uint32_t i = 0; i < 29u; ++i) {
      TBM2_CHECK(
          !sim.IssueDraw(0x801000u + i * 8u, MakeDraw(0u, 576u, 0, false))
               .participates);
    }
    TBM2_CHECK(sim.state.band_rows == 0u);

    // 627 color draws in Band 0 (sharing addresses with Z-prepass must still
    // execute because Z-prepass was deferred!).
    for (uint32_t i = 0; i < 627u; ++i) {
      const auto d = sim.IssueDraw(0x810000u + i * 8u, MakeDraw(0u, 576u, 0));
      TBM2_CHECK(d.execute && d.participates && !d.from_later_band);
      TBM2_CHECK(d.physical_band == 0u && d.y_offset == 0u);
    }
    TBM2_CHECK(sim.state.band_rows == 576u);

    // Nested sel=80000003 still in Band 0 (wo=0): replay of 0x810000 MUST get
    // kSameBand and execute; 210 new draws record with first_band = 0!
    sim.WriteBinSelectLo(0x80000003u);
    const auto replay_b0 = sim.IssueDraw(0x810000u, MakeDraw(0u, 576u, 0));
    TBM2_CHECK(replay_b0.execute && replay_b0.participates &&
               replay_b0.physical_band == 0u && replay_b0.y_offset == 0u);
    for (uint32_t i = 0; i < 210u; ++i) {
      const auto d = sim.IssueDraw(0x820000u + i * 8u, MakeDraw(0u, 576u, 0));
      TBM2_CHECK(d.execute && d.participates && d.physical_band == 0u &&
                 d.y_offset == 0u);
    }
    // Resolve R11 (Band 0): offset 0.
    TBM2_CHECK(sim.QueryResolveRows() == 0u);
    TBM2_CHECK(sim.state.physical_y_count == 1u);

    // Band 1: C [0d] -> 8 [24 dummy 16x16 wo=0 + 603d wo=-576] -> C [234d wo=-576]
    sim.WriteBinSelectLo(0xCu);  // 0 draws
    sim.WriteBinSelectLo(0x8u);
    for (uint32_t i = 0; i < 24u; ++i) {
      const auto dum = sim.IssueDraw(0x830000u + i * 8u, MakeDraw(0u, 16u, 0));
      TBM2_CHECK(dum.execute && !dum.participates);
    }
    // 600 replayed draws from sel=2 -> skipped as kEarlierBand!
    for (uint32_t i = 0; i < 600u; ++i) {
      const auto d =
          sim.IssueDraw(0x810000u + i * 8u, MakeDraw(576u, 720u, -576));
      TBM2_CHECK(!d.execute && d.physical_band == 1u && d.y_offset == 576u);
    }
    // 3 draws unique to Band 1 under sel=8 -> executed with first_band = 1!
    for (uint32_t i = 0; i < 3u; ++i) {
      const auto d =
          sim.IssueDraw(0x840000u + i * 8u, MakeDraw(576u, 720u, -576));
      TBM2_CHECK(d.execute && d.participates && d.from_later_band &&
                 d.physical_band == 1u && d.y_offset == 576u);
    }

    // Nested sel=C inside Band 1 (wo=-576): STILL physical_band == 1!
    sim.WriteBinSelectLo(0xCu);
    // Replay of draw first seen in sel=8 (same physical band 1!) MUST execute!
    const auto replay_b1 =
        sim.IssueDraw(0x840000u, MakeDraw(576u, 720u, -576));
    TBM2_CHECK(replay_b1.execute && replay_b1.participates &&
               replay_b1.from_later_band && replay_b1.physical_band == 1u &&
               replay_b1.y_offset == 576u);
    // 210 duplicates from Band 0's sel=80000003 -> skipped as kEarlierBand!
    for (uint32_t i = 0; i < 210u; ++i) {
      const auto d =
          sim.IssueDraw(0x820000u + i * 8u, MakeDraw(576u, 720u, -576));
      TBM2_CHECK(!d.execute && d.physical_band == 1u && d.y_offset == 576u);
    }
    // 23 new draws in sel=C -> executed at y_offset = 576.
    for (uint32_t i = 0; i < 23u; ++i) {
      const auto d =
          sim.IssueDraw(0x850000u + i * 8u, MakeDraw(576u, 720u, -576));
      TBM2_CHECK(d.execute && d.participates && d.from_later_band &&
                 d.physical_band == 1u && d.y_offset == 576u);
    }
    // Resolve R12 (Band 1): offset 576, strictly 2 physical bands (NOT 5)!
    TBM2_CHECK(sim.QueryResolveRows() == 576u);
    TBM2_CHECK(sim.state.logical_band == 4);  // 5 logical selects
    TBM2_CHECK(sim.state.physical_y_count == 2u);
    TBM2_CHECK(sim.state.physical_y_offsets[0] == 0u);
    TBM2_CHECK(sim.state.physical_y_offsets[1] == 576u);
    TBM2_CHECK(sim.stat_skipped == 810u);
  }

  // Nested 80000003->80000001->80000003->2->C->8->C when all draws have bounded
  // 576/144 scissors: still maps to strictly 2 physical Y strips (0 and 576).
  {
    SimHarness sim;
    sim.WriteBinSelectLo(0x80000003u);
    TBM2_CHECK(sim.IssueDraw(0x100u, MakeDraw(0u, 576u, 0)).physical_band ==
               0u);
    sim.WriteBinSelectLo(0x80000001u);
    TBM2_CHECK(sim.IssueDraw(0x104u, MakeDraw(0u, 576u, 0)).physical_band ==
               0u);
    sim.WriteBinSelectLo(0x80000003u);
    TBM2_CHECK(sim.IssueDraw(0x108u, MakeDraw(0u, 576u, 0)).physical_band ==
               0u);
    sim.WriteBinSelectLo(0x2u);
    TBM2_CHECK(sim.IssueDraw(0x10Cu, MakeDraw(0u, 576u, 0)).physical_band ==
               0u);
    sim.WriteBinSelectLo(0xCu);
    TBM2_CHECK(sim.IssueDraw(0x110u, MakeDraw(576u, 720u, -576))
                   .physical_band == 1u);
    sim.WriteBinSelectLo(0x8u);
    TBM2_CHECK(sim.IssueDraw(0x114u, MakeDraw(576u, 720u, -576))
                   .physical_band == 1u);
    sim.WriteBinSelectLo(0xCu);
    TBM2_CHECK(sim.IssueDraw(0x118u, MakeDraw(576u, 720u, -576))
                   .physical_band == 1u);
    TBM2_CHECK(sim.state.physical_y_count == 2u);
    TBM2_CHECK(sim.QueryResolveRows() == 576u);
  }
}

void TestBug06ForzaHorizonRegression() {
  // Preserves e2e69a3c4 semantics:
  // 1) Lazy commit preserves outermost ib_call_depth (0) even if a redundant
  //    bin_select is written after entering scene_ib (depth 1).
  // 2) Different top-level ringbuffer call sites (ib_call_sites[0]) still match
  //    across bands, while nested object IB call sites (ib_call_sites[1])
  //    rescue distinct objects in Band 1!
  // 3) Intra-band replays in Band 1 (first_band == 1) execute via kSameBand,
  //    then skip in Band 2 via kEarlierBand.
  SimHarness sim;
  sim.ib_call_depth = 0u;
  sim.WriteBinSelect64(0x1ull);
  // Enter scene_ib from Band 0 ringbuffer site 0xAA00.
  sim.ib_call_sites[0] = 0xAA00u;
  sim.ib_call_depth = 1u;
  sim.WriteBinSelect64(0x1ull);  // Redundant inside scene_ib before 1st draw
  // Call object IB from site 0x1000.
  sim.ib_call_sites[1] = 0x1000u;
  sim.ib_call_depth = 2u;
  const auto b0_obj1 = sim.IssueDraw(0x5000u, MakeDraw(0u, 256u, 0));
  TBM2_CHECK(b0_obj1.execute && b0_obj1.participates &&
             sim.state.call_depth == 0u);

  // Band 1: enter scene_ib from DIFFERENT ringbuffer site 0xBB00.
  sim.ib_call_depth = 0u;
  sim.WriteBinSelect64(0x2ull);
  sim.ib_call_sites[0] = 0xBB00u;
  sim.ib_call_depth = 2u;
  // Same object IB call site 0x1000 -> skipped!
  sim.ib_call_sites[1] = 0x1000u;
  const auto b1_obj1 = sim.IssueDraw(0x5000u, MakeDraw(256u, 512u, -256));
  TBM2_CHECK(!b1_obj1.execute);
  // Different object IB call site 0x2000 (same packet addr 0x5000) -> RESCUED!
  sim.ib_call_sites[1] = 0x2000u;
  const auto b1_obj2_pass1 = sim.IssueDraw(0x5000u, MakeDraw(256u, 512u, -256));
  const auto b1_obj2_pass2 = sim.IssueDraw(0x5000u, MakeDraw(256u, 512u, -256));
  TBM2_CHECK(b1_obj2_pass1.execute && b1_obj2_pass1.from_later_band &&
             b1_obj2_pass1.y_offset == 256u);
  TBM2_CHECK(b1_obj2_pass2.execute && b1_obj2_pass2.from_later_band &&
             b1_obj2_pass2.y_offset == 256u);

  // Band 2: both obj1 (first_band=0) and obj2 (first_band=1) skipped!
  sim.ib_call_depth = 0u;
  sim.WriteBinSelect64(0x4ull);
  sim.ib_call_sites[0] = 0xCC00u;
  sim.ib_call_depth = 2u;
  sim.ib_call_sites[1] = 0x1000u;
  TBM2_CHECK(!sim.IssueDraw(0x5000u, MakeDraw(512u, 720u, -512)).execute);
  sim.ib_call_sites[1] = 0x2000u;
  TBM2_CHECK(!sim.IssueDraw(0x5000u, MakeDraw(512u, 720u, -512)).execute);
}

void TestBug07MrtTrackerAndTileOffsets() {
  static_assert(kTilingBandReplicateDepthBit == 0b00001u);
  static_assert(TilingBandReplicateColorBit(0u) == 0b00010u);
  static_assert(TilingBandReplicateColorBit(1u) == 0b00100u);
  static_assert(TilingBandReplicateColorBit(2u) == 0b01000u);
  static_assert(TilingBandReplicateColorBit(3u) == 0b10000u);
  static_assert(kTilingBandReplicateAllMask == 0b11111u);

  TilingBandTargetTracker tracker;
  constexpr uint32_t kDepth = 0xD0000001u;
  constexpr uint32_t kColor0 = 0xC0000200u;  // GTA IV 512t
  constexpr uint32_t kColor1 = 0xC0000400u;  // GTA IV 1024t
  constexpr uint32_t kColor2 = 0xC0000600u;  // GTA IV 1536t
  constexpr uint32_t kColor3 = 0xC0000700u;  // 4th MRT
  constexpr uint32_t kColor4 = 0xC0000780u;  // 5th distinct (overflow)

  tracker.depth_key = kDepth;
  TBM2_CHECK(tracker.CanRecordColorKey(kColor0));
  TBM2_CHECK(tracker.TryRecordColorKey(0u, kColor0));
  TBM2_CHECK(tracker.TryRecordColorKey(1u, kColor1));
  TBM2_CHECK(tracker.TryRecordColorKey(2u, kColor2));

  // Rebinding kColor1 into slot 0 (e.g. GTA IV D4190) MUST NOT duplicate!
  TBM2_CHECK(!tracker.CanRecordColorKey(kColor1));
  TBM2_CHECK(!tracker.TryRecordColorKey(0u, kColor1));
  TBM2_CHECK(tracker.color_keys[3] == 0u);

  // Recording a 4th distinct RT at slot hint 0 places it in free slot 3.
  TBM2_CHECK(tracker.CanRecordColorKey(kColor3));
  TBM2_CHECK(tracker.TryRecordColorKey(0u, kColor3));
  TBM2_CHECK(tracker.color_keys[3] == kColor3);

  // A 5th distinct color RT is cleanly rejected without overwriting slots 0..3.
  TBM2_CHECK(!tracker.CanRecordColorKey(kColor4));
  TBM2_CHECK(!tracker.TryRecordColorKey(0u, kColor4));
  TBM2_CHECK(!tracker.ContainsKey(kColor4));

  // IsDrawingIntoTrackedTargets matches any slot or depth.
  TBM2_CHECK(tracker.IsDrawingIntoTrackedTargets(0u, {kColor2, 0u, 0u, 0u}));
  TBM2_CHECK(tracker.IsDrawingIntoTrackedTargets(0u, {0u, 0u, 0u, kColor3}));
  TBM2_CHECK(tracker.IsDrawingIntoTrackedTargets(kDepth, {0u, 0u, 0u, 0u}));
  TBM2_CHECK(!tracker.IsDrawingIntoTrackedTargets(0u, {kColor4, 0u, 0u, 0u}));

  // Per-slot source tile offsets (2x MSAA -> msaa_samples = 1, tile height = 16).
  for (uint32_t key : {kDepth, kColor0, kColor1, kColor2, kColor3}) {
    // GTA IV Band 1 (256 rows, pitch 16): (256*2/16)*16 = 512 tiles.
    TBM2_CHECK(tracker.ComputeSourceTileOffset(key, 256u, 1u, 16u) == 512u);
    // GTA IV Band 2 / GoW1 Band 1 (512 rows, pitch 16): 1024 tiles.
    TBM2_CHECK(tracker.ComputeSourceTileOffset(key, 512u, 1u, 16u) == 1024u);
    // AC1 Band 1 (384 rows, pitch 16): 768 tiles.
    TBM2_CHECK(tracker.ComputeSourceTileOffset(key, 384u, 1u, 16u) == 768u);
    // Fable II Band 1 (576 rows, pitch 14): (576*2/16)*14 = 1008 tiles.
    TBM2_CHECK(tracker.ComputeSourceTileOffset(key, 576u, 1u, 14u) == 1008u);
    // Out-of-bounds / zero resolve rows return 0.
    TBM2_CHECK(tracker.ComputeSourceTileOffset(key, 0u, 1u, 16u) == 0u);
    TBM2_CHECK(tracker.ComputeSourceTileOffset(key, 720u, 1u, 16u) == 0u);
  }
  TBM2_CHECK(tracker.ComputeSourceTileOffset(kColor4, 256u, 1u, 16u) == 0u);
  TBM2_CHECK(tracker.ComputeSourceTileOffset(0u, 256u, 1u, 16u) == 0u);

  tracker.Reset();
  TBM2_CHECK(tracker.depth_key == 0u);
  for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
    TBM2_CHECK(tracker.color_keys[i] == 0u);
  }
}

void TestBug08BinSelect64BitAndLazyCommit() {
  // 64-bit classification preserves upper 32 bits.
  TBM2_CHECK(IsUnpredicatedBinSelect(UINT64_MAX));
  TBM2_CHECK(IsUnpredicatedBinSelect(UINT64_C(0x00000000FFFFFFFF)));
  TBM2_CHECK(!IsUnpredicatedBinSelect(UINT64_C(0x00000001FFFFFFFF)));
  TBM2_CHECK(!IsUnpredicatedBinSelect(UINT64_C(0xFFFFFFFF00000000)));
  TBM2_CHECK(!IsUnpredicatedBinSelect(UINT64_C(0x0000000100000000)));
  TBM2_CHECK(IsPausedOrInactiveBinSelect(0ull));

  // Atomic lazy commit of PM4_SET_BIN_SELECT_LO + PM4_SET_BIN_SELECT_HI pairs
  // for bins 32..63 (previously truncated to 0 and HI ignored!).
  SimHarness sim;
  sim.bin_select = UINT64_MAX;
  // Enter Band 0 = bit 32 (0x00000001_00000000) via LO then HI.
  sim.WriteBinSelectLo(0x00000000u);  // Transient 0xFFFFFFFF_00000000
  sim.WriteBinSelectHi(0x00000001u);  // Final     0x00000001_00000000
  const auto b0 = sim.IssueDraw(0x9000u, MakeDraw(0u, 256u, 0));
  TBM2_CHECK(b0.execute && b0.participates);
  TBM2_CHECK(sim.state.logical_band == 0);
  TBM2_CHECK(sim.state.current_select == UINT64_C(0x0000000100000000));

  // Transition to Band 1 = bit 33 (0x00000002_00000000) via LO(0) + HI(2).
  // Must count as ONE transition, not pause on transient LO=0!
  sim.WriteBinSelectLo(0x00000000u);
  sim.WriteBinSelectHi(0x00000002u);
  const auto b1 = sim.IssueDraw(0x9000u, MakeDraw(256u, 512u, -256));
  TBM2_CHECK(!b1.execute && b1.physical_band == 1u && b1.y_offset == 256u);
  TBM2_CHECK(sim.state.logical_band == 1);
  TBM2_CHECK(sim.state.current_select == UINT64_C(0x0000000200000000));

  // Pause via split LO(0xFFFFFFFF) + HI(0xFFFFFFFF) -> single pause!
  sim.WriteBinSelectLo(0xFFFFFFFFu);  // Transient 0x00000002_FFFFFFFF
  sim.WriteBinSelectHi(0xFFFFFFFFu);  // Final     0xFFFFFFFF_FFFFFFFF
  TBM2_CHECK(sim.QueryResolveRows() == 256u);
  TBM2_CHECK(sim.state.paused && sim.state.current_select == UINT64_MAX);

  // Resume with bit 34 (disjoint upper bit) -> continues same sequence!
  const uint32_t seq = sim.state.sequence;
  sim.WriteBinSelectLo(0x00000000u);
  sim.WriteBinSelectHi(0x00000004u);
  const auto b2 = sim.IssueDraw(0x9000u, MakeDraw(512u, 720u, -512));
  TBM2_CHECK(sim.state.sequence == seq && !b2.execute && b2.y_offset == 512u);

  // 0x00000001_FFFFFFFF is NOT treated as unpredicated when committed!
  sim.WriteBinSelectLo(0xFFFFFFFFu);
  sim.WriteBinSelectHi(0x00000008u);
  TBM2_CHECK(sim.CommitIfDirty() == BinSelectAction::kContinuedSequence);
  TBM2_CHECK(!sim.state.paused);
  TBM2_CHECK(sim.state.current_select == UINT64_C(0x00000008FFFFFFFF));

  // Pause then repeat upper bit 32 -> starts new sequence!
  sim.WriteBinSelect64(UINT64_MAX);
  sim.CommitIfDirty();
  sim.WriteBinSelect64(UINT64_C(0x0000000100000000));
  TBM2_CHECK(sim.CommitIfDirty() == BinSelectAction::kStartedNewSequence);
  TBM2_CHECK(sim.state.sequence == seq + 1u);

  // Resonance of Fate: 100% of draws under sel=0xFFFFFFFF stays inactive.
  SimHarness rof;
  rof.WriteBinSelectLo(0xFFFFFFFFu);
  const auto rd = rof.IssueDraw(0xA000u, MakeDraw(0u, 720u, 0));
  TBM2_CHECK(rd.execute && !rd.participates && rof.state.logical_band == -1);
}

void TestP01Ac1PostResolvePerBandExecution() {
  // 1) Pure helper EvaluateDepthPostResolveFlags against real frame-dump
  // RB_DEPTHCONTROL bitfields:
  auto from_depthcontrol = [](bool depth_enabled, uint32_t dc, uint32_t mask,
                              uint32_t mask_bf = 0u) {
    return EvaluateDepthPostResolveFlags(
        depth_enabled, ((dc >> 1) & 1u) != 0u, ((dc >> 2) & 1u) != 0u,
        (dc & 1u) != 0u, ((dc >> 7) & 1u) != 0u, mask, mask_bf,
        (dc >> 11) & 7u, (dc >> 14) & 7u, (dc >> 17) & 7u, (dc >> 23) & 7u,
        (dc >> 26) & 7u, (dc >> 29) & 7u);
  };
  // AC1 D 1625 (0x00700762: z_enable=1, z_write=0, stencil_enable=0).
  const auto ac1_d1625 = from_depthcontrol(true, 0x00700762u, 0xFFu);
  TBM2_CHECK(!ac1_d1625.touches_depth && !ac1_d1625.modifies_depth);
  // AC1 D 1720 (0x00008701: stencil_enable=1, stencilzpass=2/kReplace).
  const auto ac1_d1720 = from_depthcontrol(true, 0x00008701u, 0xFFu);
  TBM2_CHECK(ac1_d1720.touches_depth && ac1_d1720.modifies_depth);
  // AC1 D 1721 (0x00708763: z_enable=1, z_write=0, stencilzpass=2/kReplace).
  const auto ac1_d1721 = from_depthcontrol(true, 0x00708763u, 0xFFu);
  TBM2_CHECK(ac1_d1721.touches_depth && ac1_d1721.modifies_depth);
  // GTA IV D 4190/5356/6522 (0x00700771: stencil_enable=1, all ops 0/kKeep).
  const auto gta4_d4190 = from_depthcontrol(true, 0x00700771u, 0xFFu);
  TBM2_CHECK(gta4_d4190.touches_depth && !gta4_d4190.modifies_depth);
  // Backface non-kKeep stencil op modifies only when backface_enable=1.
  const auto bf_off = from_depthcontrol(true, (2u << 26) | 1u, 0u, 0xFFu);
  TBM2_CHECK(!bf_off.touches_depth && !bf_off.modifies_depth);
  const auto bf_on =
      from_depthcontrol(true, (2u << 26) | (1u << 7) | 1u, 0u, 0xFFu);
  TBM2_CHECK(bf_on.touches_depth && bf_on.modifies_depth);

  // 2) AC1 real sequence (P0-B): Band 0 R 4 (depth@0) -> D 1625..1719
  // (transparent, z_write=0, merges!) -> R 5 (color@768) -> D 1720 (4xMSAA
  // ws=8192x8192 stencilzpass=kReplace on depth@0) disables band merge cleanly
  // so R 4/R 5 stay clean and Band 1 (R 9 clear + D 2456 stencil clear +
  // D 2457..2482 + R 10/11) executes 100% natively without corruption!
  {
    SimHarness ac1;
    constexpr uint32_t kDepthBase = 0u;
    constexpr uint32_t kColor0Base = 768u;
    const std::array<uint32_t, 4> kColorBases = {kColor0Base, 0u, 0u, 0u};

    ac1.WriteBinSelectLo(0x80000003u);
    for (uint32_t i = 0; i < 8u; ++i) {
      const auto d = ac1.IssueDraw(0xA0000u + i * 8u, MakeDraw(0u, 384u, 0),
                                   /*touches_depth=*/true,
                                   /*modifies_depth=*/true, kDepthBase,
                                   0b0001u, kColorBases);
      TBM2_CHECK(d.execute && d.participates && !d.per_band_only);
    }
    ac1.MarkBand0ResolveIfActive(/*is_depth=*/true, kDepthBase);
    TBM2_CHECK(ac1.state.IsBand0ResolvedTarget(true, kDepthBase));
    // D 1625..1719: z_write=0, color@768 not resolved yet -> still merges!
    for (uint32_t i = 0; i < 4u; ++i) {
      const auto d = ac1.IssueDraw(0xA1000u + i * 8u, MakeDraw(0u, 384u, 0),
                                   ac1_d1625.touches_depth,
                                   ac1_d1625.modifies_depth, kDepthBase,
                                   0b0001u, kColorBases);
      TBM2_CHECK(d.execute && d.participates && !d.per_band_only &&
                 ac1.state.merge_ok);
    }
    ac1.MarkBand0ResolveIfActive(/*is_depth=*/false, kColor0Base);
    TBM2_CHECK(ac1.state.IsBand0ResolvedTarget(false, kColor0Base));
    // D 1720: deferred 4xMSAA ws=8192x8192 stencilzpass=kReplace on depth@0 ->
    // kUnboundedBand0 + kDisableMerge disables merge immediately!
    DrawEvalInput d1720_in = MakeDraw(0u, 8192u, 0);
    d1720_in.msaa_samples = 2u;
    d1720_in.surface_pitch = 640u;
    const auto d1720 = ac1.IssueDraw(0xA2000u, d1720_in,
                                     ac1_d1720.touches_depth,
                                     ac1_d1720.modifies_depth, kDepthBase, 0u,
                                     kColorBases);
    TBM2_CHECK(d1720.execute && !d1720.participates &&
               d1720.deferred_kind == DeferredKind::kUnboundedBand0 &&
               !ac1.state.merge_ok);
    TBM2_CHECK(!ac1.state.is_resolve_active());
    // Band 1: every draw runs natively (execute=true, participates=false) and
    // QueryResolveRows()==0 so R 9 clear & D 2456 stencil clear stay aligned!
    ac1.WriteBinSelectLo(0xCu);
    for (uint32_t i = 0; i < 8u; ++i) {
      const auto d = ac1.IssueDraw(0xA0000u + i * 8u, MakeDraw(384u, 720u, -384),
                                   true, true, kDepthBase, 0b0001u, kColorBases);
      TBM2_CHECK(d.execute && !d.participates);
    }
    TBM2_CHECK(ac1.QueryResolveRows() == 0u);
  }
  // AC1 variants: participating Band 0 D 1721 (stencilzpass=kReplace) and
  // D 1733 (color@768 write) also return kDisableMerge independently!
  for (int variant = 0; variant < 2; ++variant) {
    SimHarness ac1_v;
    const std::array<uint32_t, 4> kColorBases = {768u, 0u, 0u, 0u};
    ac1_v.WriteBinSelectLo(0x80000003u);
    TBM2_CHECK(ac1_v.IssueDraw(0xA0000u, MakeDraw(0u, 384u, 0), true, true, 0u,
                               0b0001u, kColorBases).participates);
    ac1_v.MarkBand0ResolveIfActive(true, 0u);
    ac1_v.MarkBand0ResolveIfActive(false, 768u);
    if (variant == 0) {
      // D 1721: participating stencilzpass=kReplace on depth@0.
      const auto d = ac1_v.IssueDraw(0xA2008u, MakeDraw(0u, 384u, 0),
                                     ac1_d1721.touches_depth,
                                     ac1_d1721.modifies_depth, 0u, 0u,
                                     kColorBases);
      TBM2_CHECK(d.execute && !d.participates && !ac1_v.state.merge_ok);
    } else {
      // D 1733: color write to resolved color0@768.
      const auto d = ac1_v.IssueDraw(0xA3000u, MakeDraw(0u, 384u, 0), false,
                                     false, 0u, 0b0001u, kColorBases);
      TBM2_CHECK(d.execute && !d.participates && !ac1_v.state.merge_ok);
    }
  }

  // 3) GTA IV 3-band sequence (D 4190 / D 5356 / D 6522):
  // Band 0 draws G-buffer (depth@0, color0@512, color1@1024, color2@1536) ->
  // R 10 (depth@0), R 11/12 (color0@512) -> D 4190 (stencil_enable=1, all ops
  // kKeep, writes unresolved color2@1536, samples R 11/12) -> kPerBandOnly!
  // Band 1 & Band 2 skip ALL scene draws while executing D 5356 (+256) and
  // D 6522 (+512) strictly per-band!
  {
    SimHarness gta;
    constexpr uint32_t kDepth = 0u;
    const std::array<uint32_t, 4> kGbuf = {512u, 1024u, 1536u, 0u};
    gta.WriteBinSelectLo(0x1u);
    for (uint32_t i = 0; i < 16u; ++i) {
      const auto d = gta.IssueDraw(0xC0000u + i * 8u, MakeDraw(0u, 256u, 0),
                                   true, true, kDepth, 0b0111u, kGbuf);
      TBM2_CHECK(d.execute && d.participates && !d.per_band_only);
    }
    gta.MarkBand0ResolveIfActive(true, kDepth);
    gta.MarkBand0ResolveIfActive(false, 512u);
    // D 4190: non-mutating stencil_enable/kKeep on depth@0, writes color2@1536.
    const auto d4190 = gta.IssueDraw(
        0xC9000u, MakeDraw(0u, 256u, 0), gta4_d4190.touches_depth,
        gta4_d4190.modifies_depth, kDepth, 0b0100u, kGbuf);
    TBM2_CHECK(d4190.execute && d4190.participates && d4190.per_band_only &&
               !d4190.from_later_band && d4190.y_offset == 0u &&
               gta.state.merge_ok);
    TBM2_CHECK(!gta.draws.ContainsEarlierBand(0xC9000u, 1u));
    gta.MarkBand0ResolveIfActive(false, 1024u);
    gta.MarkBand0ResolveIfActive(false, 1536u);

    // Band 1 (sel=0xC, active_y_offset STILL 0 before D 4216!):
    // P0-C: D 4215 is a 4xMSAA pitch=640 ws=8192x8192 wo=0 depth clear quad
    // (depthcontrol=0x76 -> z_write=1 on resolved depth@0). It MUST classify as
    // kUnboundedLaterBand and SKIP (execute=false) WITHOUT disabling merge_ok,
    // preserving depth@0 (2xMSAA pitch=1280) ownership for R 15!
    gta.WriteBinSelectLo(0xCu);
    DrawEvalInput d4215_in = MakeDraw(0u, 8192u, 0);
    d4215_in.msaa_samples = 2u;
    d4215_in.surface_pitch = 640u;
    const auto d4215 =
        gta.IssueDraw(0xC0000u - 8u, d4215_in, /*touches_depth=*/true,
                      /*modifies_depth=*/true, kDepth, 0u, kGbuf);
    TBM2_CHECK(!d4215.execute && !d4215.participates &&
               d4215.deferred_kind == DeferredKind::kUnboundedLaterBand &&
               gta.state.merge_ok);
    // An unbounded draw in Band 1 targeting an UNRESOLVED RT still executes.
    const std::array<uint32_t, 4> kUnresolvedColor = {1800u, 0u, 0u, 0u};
    const auto aux_unbounded =
        gta.IssueDraw(0xC0000u - 4u, d4215_in, false, false, 999u, 0b0001u,
                      kUnresolvedColor);
    TBM2_CHECK(aux_unbounded.execute && !aux_unbounded.participates &&
               aux_unbounded.deferred_kind ==
                   DeferredKind::kUnboundedLaterBand &&
               gta.state.merge_ok);
    // All 16 scene draws SKIP; D 5356 runs per-band at +256!
    for (uint32_t i = 0; i < 16u; ++i) {
      const auto d = gta.IssueDraw(0xC0000u + i * 8u, MakeDraw(256u, 512u, -256),
                                   true, true, kDepth, 0b0111u, kGbuf);
      TBM2_CHECK(!d.execute && d.physical_band == 1u && d.y_offset == 256u);
    }
    TBM2_CHECK(gta.QueryResolveRows() == 256u);
    const auto d5356 = gta.IssueDraw(
        0xC9000u, MakeDraw(256u, 512u, -256), gta4_d4190.touches_depth,
        gta4_d4190.modifies_depth, kDepth, 0b0100u, kGbuf);
    TBM2_CHECK(d5356.execute && d5356.participates && d5356.per_band_only &&
               d5356.from_later_band && d5356.physical_band == 1u &&
               d5356.y_offset == 256u);
    const auto sc3_noexp =
        AdjustMergedBandScissorY(0, 256u, 256u, 256, 720u, /*expand=*/false);
    TBM2_CHECK(sc3_noexp.offset_y == 256 && sc3_noexp.extent_height == 256u);
    const auto sc3_exp =
        AdjustMergedBandScissorY(0, 256u, 256u, 256, 720u, /*expand=*/true);
    TBM2_CHECK(sc3_exp.offset_y == 256 && sc3_exp.extent_height == 464u);

    // Band 2 (sel=0x30): D 5381 (4xMSAA ws=8192x8192 depth@0 clear quad) MUST
    // ALSO classify as kUnboundedLaterBand and SKIP without disabling merge!
    gta.WriteBinSelectLo(0x30u);
    const auto d5381 =
        gta.IssueDraw(0xC0000u - 8u, d4215_in, /*touches_depth=*/true,
                      /*modifies_depth=*/true, kDepth, 0u, kGbuf);
    TBM2_CHECK(!d5381.execute && !d5381.participates &&
               d5381.deferred_kind == DeferredKind::kUnboundedLaterBand &&
               gta.state.merge_ok);
    // All 16 scene draws SKIP; D 6522 runs per-band at +512!
    for (uint32_t i = 0; i < 16u; ++i) {
      const auto d = gta.IssueDraw(0xC0000u + i * 8u, MakeDraw(512u, 720u, -512),
                                   true, true, kDepth, 0b0111u, kGbuf);
      TBM2_CHECK(!d.execute && d.physical_band == 2u && d.y_offset == 512u);
    }
    const auto d6522 = gta.IssueDraw(
        0xC9000u, MakeDraw(512u, 720u, -512), gta4_d4190.touches_depth,
        gta4_d4190.modifies_depth, kDepth, 0b0100u, kGbuf);
    TBM2_CHECK(d6522.execute && d6522.participates && d6522.per_band_only &&
               d6522.from_later_band && d6522.physical_band == 2u &&
               d6522.y_offset == 512u);
    TBM2_CHECK(gta.QueryResolveRows() == 512u);
    TBM2_CHECK(gta.stat_skipped == 34u);
  }

  // 3b) P0-C1: Empty-scissor draw (eff.height == 0) at the very start of Band 1
  // (while active_y_offset is still 0) MUST return DeferredKind::kNone and
  // NEVER disable merge_ok or skip!
  {
    SimHarness empty_sc;
    const std::array<uint32_t, 4> kColor = {0x200u, 0u, 0u, 0u};
    empty_sc.WriteBinSelectLo(0x1u);
    TBM2_CHECK(empty_sc.IssueDraw(0xD0000u, MakeDraw(0u, 256u, 0), true, true,
                                  0u, 0b0001u, kColor)
                   .participates);
    empty_sc.MarkBand0ResolveIfActive(true, 0u);
    empty_sc.MarkBand0ResolveIfActive(false, 0x200u);
    empty_sc.WriteBinSelectLo(0x2u);
    TBM2_CHECK(empty_sc.state.active_y_offset == 0u);
    const auto empty_b1 = empty_sc.IssueDraw(
        0xD0004u, MakeDraw(256u, 256u, -256), true, true, 0u, 0b0001u, kColor);
    TBM2_CHECK(empty_b1.execute && !empty_b1.participates &&
               empty_b1.deferred_kind == DeferredKind::kNone &&
               empty_sc.state.merge_ok);
    const auto next_b1 = empty_sc.IssueDraw(
        0xD0000u, MakeDraw(256u, 512u, -256), true, true, 0u, 0b0001u, kColor);
    TBM2_CHECK(!next_b1.execute && next_b1.physical_band == 1u &&
               next_b1.y_offset == 256u && empty_sc.state.merge_ok);
  }

  // 4) 3-band single-pass regression (Forza Horizon): when Band 0 resolves
  // color0 at end-of-band with NO post-resolve Band 0 draws, Band 1's
  // Band-1-only draws MUST preserve first_band scissor expansion & Band 2 skip!
  {
    SimHarness fh;
    const std::array<uint32_t, 4> kFhColor = {0x200u, 0u, 0u, 0u};
    fh.WriteBinSelectLo(0x1u);
    const auto b0_a = fh.IssueDraw(0xB0000u, MakeDraw(0u, 256u, 0), false,
                                   false, 0u, 0b0001u, kFhColor);
    TBM2_CHECK(b0_a.execute && b0_a.participates && !b0_a.per_band_only);
    fh.MarkBand0ResolveIfActive(/*is_depth=*/false, 0x200u);
    fh.WriteBinSelectLo(0x2u);
    const auto b1_a = fh.IssueDraw(0xB0000u, MakeDraw(256u, 512u, -256), false,
                                   false, 0u, 0b0001u, kFhColor);
    TBM2_CHECK(!b1_a.execute);
    const auto b1_only = fh.IssueDraw(0xB0008u, MakeDraw(256u, 512u, -256),
                                      false, false, 0u, 0b0001u, kFhColor);
    TBM2_CHECK(b1_only.execute && b1_only.participates &&
               !b1_only.per_band_only && b1_only.from_later_band &&
               b1_only.y_offset == 256u);
    fh.WriteBinSelectLo(0x4u);
    const auto b2_only = fh.IssueDraw(0xB0008u, MakeDraw(512u, 720u, -512),
                                      false, false, 0u, 0b0001u, kFhColor);
    TBM2_CHECK(!b2_only.execute && b2_only.physical_band == 2u);
  }

  // 5) Pre-latch resolve (Fable II R9 when band_rows == 0) MUST NOT mark target!
  SimHarness prelatch;
  prelatch.WriteBinSelectLo(0x80000001u);
  TBM2_CHECK(
      !prelatch.IssueDraw(0xB000u, MakeDraw(0u, 720u, 0)).participates);
  prelatch.MarkBand0ResolveIfActive(/*is_depth=*/true, 1008u);
  TBM2_CHECK(!prelatch.state.IsBand0ResolvedTarget(true, 1008u));
}

void TestP02FableIIFullscreenPreLatchSuppression() {
  // Fable II R9 -> R11 depth@1008: unmerged fullscreen Z-prepass (720 rows)
  // marks depth@1008 in TilingBandFullscreenRtTracker -> NoteTilingBandDraw
  // suppresses replication on depth@1008 so [0,144) never overwrites [576,720).
  // Meanwhile color0@0 was NOT written at 1120x720 2xMSAA, so replication stays
  // enabled; and a partial-height resolve clear (< 720) erases the key to
  // re-enable replication (preserving Forza Horizon 1/2).
  TilingBandFullscreenRtTracker fs_rts;
  constexpr uint32_t kDepth1008 = 0xD00003F0u;
  constexpr uint32_t kColor0 = 0xC0000000u;
  constexpr uint32_t kForzaColor = 0xC0000100u;

  fs_rts.MarkWritten(kDepth1008);
  TBM2_CHECK(fs_rts.Contains(kDepth1008));
  TBM2_CHECK(!fs_rts.Contains(kColor0));

  // Simulated NoteTilingBandDraw replication gating:
  const bool replicate_depth = !fs_rts.Contains(kDepth1008);
  const bool replicate_color0 = !fs_rts.Contains(kColor0);
  TBM2_CHECK(!replicate_depth);
  TBM2_CHECK(replicate_color0);

  // Partial-height resolve clear (< 720, e.g. Forza Horizon 256-row clear)
  // erases prior fullscreen tracking and re-enables replication.
  fs_rts.MarkWritten(kForzaColor);
  TBM2_CHECK(fs_rts.Contains(kForzaColor));
  fs_rts.Erase(kForzaColor);
  TBM2_CHECK(!fs_rts.Contains(kForzaColor));

  // Capacity saturation (> 16 unique keys) keeps most recent keys without OOB.
  for (uint32_t i = 1u; i <= 20u; ++i) {
    fs_rts.MarkWritten(0xE0000000u + i);
  }
  TBM2_CHECK(fs_rts.count == kMaxFullscreenWrittenRts);
  TBM2_CHECK(fs_rts.Contains(0xE0000000u + 20u));
  fs_rts.Reset();
  TBM2_CHECK(fs_rts.count == 0u && !fs_rts.Contains(kDepth1008));
}

void TestP11LearnedHintMatchesMsaaAndPitch() {
  // Frame 0: Band 0 unbounded 2xMSAA pitch=1280 -> Band 1 wo=-256 learns
  // (hint=256, msaa=1, pitch=1280).
  // Frame 1: Preliminary 4xMSAA aliased clear (msaa=2, pitch=640, ws=8192x8192)
  // MUST NOT latch; 1st real 2xMSAA scene draw (msaa=1, pitch=1280) latches!
  SimHarness sim;
  auto make_surf_draw = [](uint32_t ws_br, int32_t wo_y, uint32_t msaa,
                           uint32_t pitch) {
    DrawEvalInput in = MakeDraw(0u, ws_br, wo_y, msaa >= 1u);
    in.msaa_samples = msaa;
    in.surface_pitch = pitch;
    return in;
  };

  sim.WriteBinSelectLo(0x80000003u);
  TBM2_CHECK(!sim.IssueDraw(0xC000u, make_surf_draw(8192u, 0, 2u, 640u))
                  .participates);
  TBM2_CHECK(!sim.IssueDraw(0xC010u, make_surf_draw(8192u, 0, 1u, 1280u))
                  .participates);
  sim.WriteBinSelectLo(0xCu);
  const auto f0_b1 =
      sim.IssueDraw(0xC010u, make_surf_draw(8192u, -256, 1u, 1280u));
  TBM2_CHECK(f0_b1.execute && !f0_b1.participates && !sim.state.merge_ok);
  TBM2_CHECK(sim.state.learned_band_rows_hint == 256u);
  TBM2_CHECK(sim.state.learned_band_rows_msaa == 1u);
  TBM2_CHECK(sim.state.learned_band_rows_pitch == 1280u);
  sim.EndFrame();

  // Frame 1: draw #0 is 4xMSAA pitch=640 clear -> MUST DEFER (not hijack depth_key!).
  sim.WriteBinSelectLo(0x80000003u);
  const auto f1_clr =
      sim.IssueDraw(0xC000u, make_surf_draw(8192u, 0, 2u, 640u));
  TBM2_CHECK(f1_clr.execute && !f1_clr.participates &&
             sim.state.band_rows == 0u && sim.state.merge_ok);
  // Real scene draw (2xMSAA pitch=1280) matches hint and latches 256!
  const auto f1_scene =
      sim.IssueDraw(0xC010u, make_surf_draw(8192u, 0, 1u, 1280u));
  TBM2_CHECK(f1_scene.execute && f1_scene.participates &&
             sim.state.band_rows == 256u);
  sim.WriteBinSelectLo(0xCu);
  const auto f1_b1 =
      sim.IssueDraw(0xC010u, make_surf_draw(8192u, -256, 1u, 1280u));
  TBM2_CHECK(!f1_b1.execute && f1_b1.y_offset == 256u);
}

void TestP12Bit31PausedAndBand0SelectMask() {
  // HasCommonBinBits ignores shared unbinned bit 31 (0x80000000) when bin bits
  // are present, falling back to exact match only when neither has bin bits.
  TBM2_CHECK(!HasCommonBinBits(0x80000003ull, 0x8000000Cull));
  TBM2_CHECK(HasCommonBinBits(0x80000003ull, 0x80000001ull));
  TBM2_CHECK(HasCommonBinBits(0x80000000ull, 0x80000000ull));
  TBM2_CHECK(!HasCommonBinBits(0x80000000ull, 0x80000003ull));

  // Paused transition 0x80000003 -> 0xFFFFFFFF -> 0x8000000C MUST continue the
  // same sequence (introducing new bin bits 0xC despite shared bit 31)!
  SimHarness sim;
  sim.WriteBinSelectLo(0x80000003u);
  const auto b0 = sim.IssueDraw(0xD000u, MakeDraw(0u, 384u, 0));
  TBM2_CHECK(b0.execute && b0.participates);
  const uint32_t seq = sim.state.sequence;

  sim.WriteBinSelectLo(0xFFFFFFFFu);
  TBM2_CHECK(sim.CommitIfDirty() == BinSelectAction::kPaused);

  sim.WriteBinSelectLo(0x8000000Cu);
  const auto b1 = sim.IssueDraw(0xD000u, MakeDraw(384u, 720u, -384));
  TBM2_CHECK(sim.state.sequence == seq && !sim.state.paused);
  TBM2_CHECK(!b1.execute && b1.physical_band == 1u && b1.y_offset == 384u);
  TBM2_CHECK(sim.QueryResolveRows() == 384u);

  // Stray wo=0 draw in Band 1 under 0x8000000C must NOT clobber active_y_offset
  // back to 0 (HasCommonBinBits(0x8000000C, 0x80000003) == false)!
  const auto stray = sim.IssueDraw(0xD010u, MakeDraw(0u, 384u, 0));
  TBM2_CHECK(stray.execute && sim.QueryResolveRows() == 384u);

  // Paused transition 0x80000003 -> 0xFFFFFFFF -> 0x80000003 repeats all bin
  // bits -> MUST start a new sequence!
  sim.WriteBinSelectLo(0xFFFFFFFFu);
  TBM2_CHECK(sim.CommitIfDirty() == BinSelectAction::kPaused);
  sim.WriteBinSelectLo(0x80000003u);
  TBM2_CHECK(sim.CommitIfDirty() == BinSelectAction::kStartedNewSequence);
  TBM2_CHECK(sim.state.sequence == seq + 1u);
}

void TestPostHwDeferredDrawSamplesAsPixelsAndFramedumps() {
  // Pure decision helper: deferred draws with draw_samples_as_pixels_ (2x2 or
  // 2x1) MUST NOT disable merging; only participating draws require 1x1 scale.
  TBM2_CHECK(!ShouldDisableMergeForDrawScale(/*draw_participates=*/false, 2u, 2u));
  TBM2_CHECK(!ShouldDisableMergeForDrawScale(/*draw_participates=*/false, 2u, 1u));
  TBM2_CHECK(!ShouldDisableMergeForDrawScale(/*draw_participates=*/false, 1u, 2u));
  TBM2_CHECK(!ShouldDisableMergeForDrawScale(/*draw_participates=*/true, 1u, 1u));
  TBM2_CHECK(ShouldDisableMergeForDrawScale(/*draw_participates=*/true, 2u, 1u));
  TBM2_CHECK(ShouldDisableMergeForDrawScale(/*draw_participates=*/true, 1u, 2u));
  TBM2_CHECK(ShouldDisableMergeForDrawScale(/*draw_participates=*/true, 2u, 2u));

  // Helper simulating VulkanCommandProcessor::IssueDraw() sequence-seen + scale
  // gate on top of CommandProcessor::PrepareTilingBandDraw().
  auto issue_with_backend_scale =
      [](SimHarness& sim, uint32_t& seq_seen, uint32_t& backend_rows,
         uint32_t addr, const DrawEvalInput& in, uint32_t draw_scale_x,
         uint32_t draw_scale_y, bool touches_depth = false,
         bool modifies_depth = false, uint32_t depth_base = 0u,
         uint32_t color_write_slot_mask = 0u,
         const std::array<uint32_t, kMaxColorRenderTargets>& color_bases = {}) {
        const auto out = sim.IssueDraw(addr, in, touches_depth, modifies_depth,
                                       depth_base, color_write_slot_mask,
                                       color_bases);
        if (out.execute && sim.state.is_active()) {
          if (seq_seen != sim.state.sequence) {
            seq_seen = sim.state.sequence;
            backend_rows = 0u;
          }
          if (out.participates) {
            if (ShouldDisableMergeForDrawScale(true, draw_scale_x,
                                               draw_scale_y)) {
              sim.state.merge_ok = false;
              backend_rows = 0u;
            } else {
              backend_rows = sim.state.band_rows;
            }
          }
        }
        return out;
      };

  // 1) GTA IV real framedump sequence (framedumps_050/gta4):
  //    Band 0 (sel=80000003): D 3049 4xMSAA depth clear rewritten via
  //    vulkan_depth_4x_as_1x (draw_samples_as_pixels=true -> GetDrawScale=2x2),
  //    1,115 2xMSAA scene draws (256px), R 10/11/12 (depth@0, color0@512),
  //    D 4190 (stencil kKeep on depth@0, writing color2@1536 -> kPerBandOnly),
  //    R 13/14. Band 1 (sel=C): D 4215 4xMSAA depth clear (skipped), 1,115
  //    scene draws (wo_y=-256 -> skipped), D 5356 (kPerBandOnly). Band 2
  //    (sel=30): D 5381 4xMSAA depth clear (skipped), 1,115 scene draws
  //    (wo_y=-512 -> skipped), D 6522 (kPerBandOnly).
  {
    SimHarness sim;
    uint32_t seq_seen = UINT32_MAX;
    uint32_t backend_rows = 0u;
    const std::array<uint32_t, kMaxColorRenderTargets> gta_colors = {
        512u, 1024u, 1536u, 0u};

    sim.WriteBinSelectLo(0x80000003u);
    // D 3049: 4xMSAA unbounded clear quad with GetDrawScaleX/Y == 2x2.
    const auto d3049 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u);
    TBM2_CHECK(d3049.execute && !d3049.participates);
    TBM2_CHECK(sim.state.is_active() && sim.state.merge_ok);

    // 1,115 Band 0 2xMSAA draws (0..256) at native 1x1 scale.
    for (uint32_t i = 0; i < 1115u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x2000u + i * 16u, MakeDraw(0u, 256u, 0),
          1u, 1u, true, true, 0u, 0x7u, gta_colors);
      TBM2_CHECK(r.execute && r.participates && r.physical_band == 0u);
    }
    TBM2_CHECK(sim.state.band_rows == 256u && backend_rows == 256u);
    // R 10/11/12 resolve depth@0 & color0@512 in Band 0.
    sim.state.MarkBand0ResolvedTarget(/*is_depth=*/true, 0u);
    sim.state.MarkBand0ResolvedTarget(/*is_depth=*/false, 512u);
    // D 4190: non-mutating stencil_enable/kKeep on depth@0, writing color2@1536.
    const auto d4190 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x9000u, MakeDraw(0u, 256u, 0), 1u, 1u,
        /*touches_depth=*/true, /*modifies_depth=*/false, 0u, 0x4u, gta_colors);
    TBM2_CHECK(d4190.execute && d4190.participates && d4190.per_band_only);
    TBM2_CHECK(sim.state.merge_ok);

    // Band 1 (sel=C): D 4215 aliased 4xMSAA clear skipped, 1,115 draws skipped.
    sim.WriteBinSelectLo(0xCu);
    const auto d4215 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u,
        true, true, 0u, 0u, gta_colors);
    TBM2_CHECK(!d4215.execute &&
               d4215.deferred_kind == DeferredKind::kUnboundedLaterBand);
    for (uint32_t i = 0; i < 1115u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x2000u + i * 16u,
          MakeDraw(256u, 512u, -256), 1u, 1u, true, true, 0u, 0x7u, gta_colors);
      TBM2_CHECK(!r.execute);
    }
    TBM2_CHECK(sim.QueryResolveRows() == 256u);
    const auto d5356 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x9000u, MakeDraw(256u, 512u, -256), 1u,
        1u, true, false, 0u, 0x4u, gta_colors);
    TBM2_CHECK(d5356.execute && d5356.per_band_only && d5356.y_offset == 256u);

    // Band 2 (sel=30): D 5381 aliased clear skipped, 1,115 draws skipped.
    sim.WriteBinSelectLo(0x30u);
    const auto d5381 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u,
        true, true, 0u, 0u, gta_colors);
    TBM2_CHECK(!d5381.execute &&
               d5381.deferred_kind == DeferredKind::kUnboundedLaterBand);
    for (uint32_t i = 0; i < 1115u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x2000u + i * 16u,
          MakeDraw(512u, 720u, -512), 1u, 1u, true, true, 0u, 0x7u, gta_colors);
      TBM2_CHECK(!r.execute);
    }
    TBM2_CHECK(sim.QueryResolveRows() == 512u);
    const auto d6522 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x9000u, MakeDraw(512u, 720u, -512), 1u,
        1u, true, false, 0u, 0x4u, gta_colors);
    TBM2_CHECK(d6522.execute && d6522.per_band_only && d6522.y_offset == 512u);

    // Proves > 2,000 draws skipped (2 * 1,115 scene draws + 2 aliased clears).
    TBM2_CHECK(sim.stat_draws == 3347u);
    TBM2_CHECK(sim.stat_skipped == 2232u);
  }

  // 2) GoW1 real framedump sequence (framedumps_050/gow1):
  //    Band 0 (sel=80000003): D 794 4xMSAA clear (2x2 draw_samples_as_pixels),
  //    661 2xMSAA draws (512px), R 0/1. Band 1 (sel=C): 661 draws (wo_y=-512)
  //    all skipped, R 2/3 resolves at y_offset=512.
  {
    SimHarness sim;
    uint32_t seq_seen = UINT32_MAX;
    uint32_t backend_rows = 0u;
    const std::array<uint32_t, kMaxColorRenderTargets> gow_colors = {
        1024u, 0u, 0u, 0u};

    sim.WriteBinSelectLo(0x80000003u);
    const auto d794 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u);
    TBM2_CHECK(d794.execute && !d794.participates && sim.state.merge_ok);

    for (uint32_t i = 0; i < 661u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x3000u + i * 16u, MakeDraw(0u, 512u, 0),
          1u, 1u, true, true, 0u, 0x1u, gow_colors);
      TBM2_CHECK(r.execute && r.participates && r.physical_band == 0u);
    }
    TBM2_CHECK(sim.state.band_rows == 512u && backend_rows == 512u);
    sim.state.MarkBand0ResolvedTarget(/*is_depth=*/false, 1024u);
    sim.state.MarkBand0ResolvedTarget(/*is_depth=*/true, 0u);

    sim.WriteBinSelectLo(0xCu);
    for (uint32_t i = 0; i < 661u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x3000u + i * 16u,
          MakeDraw(512u, 720u, -512), 1u, 1u, true, true, 0u, 0x1u, gow_colors);
      TBM2_CHECK(!r.execute);
    }
    TBM2_CHECK(sim.QueryResolveRows() == 512u);
    TBM2_CHECK(sim.stat_draws == 1322u && sim.stat_skipped == 661u);
  }

  // 3) Fable II real framedump sequence (framedumps_050/fable2):
  //    sel=80000003 -> sel=80000001: D 397 4xMSAA clear (2x2), 24x 16x16 dummy
  //    draws, 484x 720p Z-prepass (marks depth@1008 fullscreen), R 9.
  //    sel=80000003 -> sel=2: D 906 4xMSAA clear (2x2), R 10 (1xMSAA), 517
  //    Band 0 draws (576px) + sel=80000003: 210 Band 0 draws, R 11.
  //    sel=C -> sel=8: 24x 16x16 dummies, 600 Band 1 draws (wo_y=-576) skipped,
  //    sel=C: 126 Band 1 draws skipped + 10 Band-1-only draws executed at y=576.
  {
    SimHarness sim;
    uint32_t seq_seen = UINT32_MAX;
    uint32_t backend_rows = 0u;
    TilingBandFullscreenRtTracker fullscreen_rts;
    constexpr uint32_t kFableDepthKey = 0x1008u;
    const std::array<uint32_t, kMaxColorRenderTargets> fable_colors = {
        0u, 0u, 0u, 0u};

    sim.WriteBinSelectLo(0x80000003u);
    sim.WriteBinSelectLo(0x80000001u);
    const auto d397 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u);
    TBM2_CHECK(d397.execute && !d397.participates && sim.state.merge_ok);
    for (uint32_t i = 0; i < 24u; ++i) {
      const auto dm = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x1100u + i * 4u, MakeDraw(0u, 16u, 0),
          1u, 1u);
      TBM2_CHECK(dm.execute && !dm.participates);
    }
    for (uint32_t i = 0; i < 484u; ++i) {
      const auto zp = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x1200u + i * 8u, MakeDraw(0u, 720u, 0),
          1u, 1u);
      TBM2_CHECK(zp.execute && !zp.participates);
      fullscreen_rts.MarkWritten(kFableDepthKey);
    }
    TBM2_CHECK(sim.state.band_rows == 0u &&
               fullscreen_rts.Contains(kFableDepthKey));

    sim.WriteBinSelectLo(0x80000003u);
    sim.WriteBinSelectLo(0x2u);
    const auto d906 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1F00u, MakeDraw(0u, 8192u, 0), 2u, 2u);
    TBM2_CHECK(d906.execute && !d906.participates && sim.state.merge_ok);
    for (uint32_t i = 0; i < 517u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x4000u + i * 16u, MakeDraw(0u, 576u, 0),
          1u, 1u, true, true, 1008u, 0x1u, fable_colors);
      TBM2_CHECK(r.execute && r.participates && r.physical_band == 0u);
    }
    sim.WriteBinSelectLo(0x80000003u);
    for (uint32_t i = 0; i < 210u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x4000u + (517u + i) * 16u,
          MakeDraw(0u, 576u, 0), 1u, 1u, true, true, 1008u, 0x1u, fable_colors);
      TBM2_CHECK(r.execute && r.participates && r.physical_band == 0u);
    }
    TBM2_CHECK(sim.state.band_rows == 576u && backend_rows == 576u);
    TBM2_CHECK(fullscreen_rts.Contains(kFableDepthKey));
    sim.state.MarkBand0ResolvedTarget(/*is_depth=*/false, 0u);

    sim.WriteBinSelectLo(0xCu);
    sim.WriteBinSelectLo(0x8u);
    for (uint32_t i = 0; i < 24u; ++i) {
      const auto dm = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x1100u + i * 4u, MakeDraw(0u, 16u, 0),
          1u, 1u);
      TBM2_CHECK(dm.execute && !dm.participates);
    }
    for (uint32_t i = 0; i < 600u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x4000u + i * 16u,
          MakeDraw(576u, 720u, -576), 1u, 1u, true, true, 1008u, 0x1u,
          fable_colors);
      TBM2_CHECK(!r.execute);
    }
    sim.WriteBinSelectLo(0xCu);
    for (uint32_t i = 600u; i < 726u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x4000u + i * 16u,
          MakeDraw(576u, 720u, -576), 1u, 1u, true, true, 1008u, 0x1u,
          fable_colors);
      TBM2_CHECK(!r.execute);
    }
    for (uint32_t i = 0; i < 10u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x9000u + i * 16u,
          MakeDraw(576u, 720u, -576), 1u, 1u, true, true, 1008u, 0x1u,
          fable_colors);
      TBM2_CHECK(r.execute && r.participates && r.from_later_band &&
                 r.y_offset == 576u);
    }
    TBM2_CHECK(sim.QueryResolveRows() == 576u);
    TBM2_CHECK(sim.stat_skipped == 726u);
  }

  // 4) AC1 real framedump sequence (framedumps_050/ac1):
  //    Band 0 (sel=80000003): Draw #0 4xMSAA clear (2x2 draw_samples_as_pixels),
  //    624 2xMSAA draws (384px), R 4 (depth@0), D 1659 mutates depth@0 ->
  //    disables merge cleanly (P0-B) so D 1720 and Band 1 (sel=C) run natively!
  {
    SimHarness sim;
    uint32_t seq_seen = UINT32_MAX;
    uint32_t backend_rows = 0u;
    const std::array<uint32_t, kMaxColorRenderTargets> ac1_colors = {
        768u, 0u, 0u, 0u};

    sim.WriteBinSelectLo(0x80000003u);
    const auto clr0 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u);
    TBM2_CHECK(clr0.execute && !clr0.participates && sim.state.merge_ok);

    for (uint32_t i = 0; i < 624u; ++i) {
      const auto r = issue_with_backend_scale(
          sim, seq_seen, backend_rows, 0x5000u + i * 16u, MakeDraw(0u, 384u, 0),
          1u, 1u, true, true, 0u, 0x1u, ac1_colors);
      TBM2_CHECK(r.execute && r.participates && r.physical_band == 0u);
    }
    TBM2_CHECK(sim.state.band_rows == 384u && backend_rows == 384u);
    // R 4 resolves depth@0.
    sim.state.MarkBand0ResolvedTarget(/*is_depth=*/true, 0u);
    // D 1659 writes depth@0 post-resolve -> disables merge safely (P0-B).
    const auto d1659 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x8F00u, MakeDraw(0u, 384u, 0), 1u, 1u,
        /*touches_depth=*/true, /*modifies_depth=*/true, 0u, 0u, ac1_colors);
    TBM2_CHECK(d1659.execute && !sim.state.merge_ok);
    // Band 1 runs natively with zero skipped draws.
    sim.WriteBinSelectLo(0xCu);
    const auto b1 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x5000u, MakeDraw(384u, 720u, -384), 1u,
        1u, true, true, 0u, 0x1u, ac1_colors);
    TBM2_CHECK(b1.execute && !b1.participates);
    TBM2_CHECK(sim.stat_draws == 624u && sim.stat_skipped == 0u);
  }

  // 5) Scaled rendering (draw_resolution_scale = 2x2) on a participating draw
  //    still disables merging immediately and skips 0 draws.
  {
    SimHarness sim;
    uint32_t seq_seen = UINT32_MAX;
    uint32_t backend_rows = 0u;
    sim.WriteBinSelectLo(0x80000003u);
    const auto clr0 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x1000u, MakeDraw(0u, 8192u, 0), 2u, 2u);
    TBM2_CHECK(clr0.execute && sim.state.merge_ok);
    const auto d0 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x2000u, MakeDraw(0u, 256u, 0), 2u, 2u);
    TBM2_CHECK(d0.execute && !sim.state.merge_ok && backend_rows == 0u);
    sim.WriteBinSelectLo(0xCu);
    const auto d1 = issue_with_backend_scale(
        sim, seq_seen, backend_rows, 0x2000u, MakeDraw(256u, 512u, -256), 2u,
        2u);
    TBM2_CHECK(d1.execute && sim.stat_skipped == 0u);
  }
}

void TestForzaHorizonUnmergedPartialClearPreservesReplication() {
  // Pure decision helper truth table: requires BOTH full-height effective
  // scissor starting at y==0 AND estimated actual draw Y extent >= 720.
  TBM2_CHECK(!ShouldMarkUnmergedFullscreenWrite(0u, 8192u, 256u, 720u));
  TBM2_CHECK(!ShouldMarkUnmergedFullscreenWrite(0u, 720u, 256u, 720u));
  TBM2_CHECK(!ShouldMarkUnmergedFullscreenWrite(0u, 8192u, 0u, 720u));
  TBM2_CHECK(!ShouldMarkUnmergedFullscreenWrite(0u, 8192u, 719u, 720u));
  TBM2_CHECK(!ShouldMarkUnmergedFullscreenWrite(256u, 720u, 720u, 720u));
  TBM2_CHECK(!ShouldMarkUnmergedFullscreenWrite(0u, 256u, 720u, 720u));
  TBM2_CHECK(ShouldMarkUnmergedFullscreenWrite(0u, 720u, 720u, 720u));
  TBM2_CHECK(ShouldMarkUnmergedFullscreenWrite(0u, 8192u, 720u, 720u));
  TBM2_CHECK(ShouldMarkUnmergedFullscreenWrite(0u, 8192u, 1080u, 720u));

  // Reproduces NR-forza (4D5309C9, f:261 -> f:262+):
  // - f:261: D1092 clear quad (color0@0 + depth@1024, vport=[0,256),
  //   ws=[0,8192)) runs rewritten to 1xMSAA 2560x512 before Band 0, then
  //   Band 0..2 (256+256+208) replicate both color0 & depth and register
  //   depth@1024 in msaa_4x_scene_depth_surfaces_.
  // - f:262+: D1092 stays 4xMSAA (ws=[0,8192), estimated_height_used=256).
  //   Both when D1092 runs unpredicated before Band 0 (f:262) and when it runs
  //   deferred inside Band 0 pre-latch (f:263), ShouldMarkUnmergedFullscreenWrite
  //   MUST return false so neither color0@0 nor depth@1024 is marked in
  //   TilingBandFullscreenRtTracker and Band 0 replicates BOTH targets every
  //   frame (preventing stale hall-of-mirrors in Band 1 + Band 2 rows [256,720)).
  constexpr uint32_t kForzaColor0Key = 0xC4000000u;
  constexpr uint32_t kForzaDepth1024Key = 0xD4000400u;
  const std::array<uint32_t, kMaxColorRenderTargets> forza_colors = {0u, 0u, 0u,
                                                                     0u};

  SimHarness fh;
  TilingBandFullscreenRtTracker fullscreen_rts;
  TilingBandTargetTracker band_targets;
  bool depth1024_in_scene_set = false;

  for (uint32_t frame = 261u; frame <= 263u; ++frame) {
    fullscreen_rts.Reset();
    band_targets.Reset();
    const bool d1092_is_4x = depth1024_in_scene_set;
    const bool d1092_inside_band0 = (frame == 263u);
    const uint32_t d1092_est_height = d1092_is_4x ? 256u : 512u;

    if (d1092_inside_band0) {
      fh.WriteBinSelectLo(0x3u);
    } else {
      fh.WriteBinSelectLo(0xFFFFFFFFu);
    }

    // D1092: clear quad with unbounded scissor [0, 8192) and vport [0, 256).
    const DrawEvalInput d1092_in =
        MakeDraw(0u, 8192u, 0, /*is_msaa=*/d1092_is_4x);
    const auto d1092_out =
        fh.IssueDraw(0x1092u, d1092_in, /*touches_depth=*/true,
                     /*modifies_depth=*/true, 1024u, 0x1u, forza_colors);
    TBM2_CHECK(d1092_out.execute && !d1092_out.participates);
    const EffectiveScissorY d1092_eff = ComputeEffectiveScissorY(
        d1092_in.window_scissor_tl_y, d1092_in.window_scissor_br_y,
        d1092_in.window_offset_disable, d1092_in.window_y_offset,
        d1092_in.screen_scissor_tl_y, d1092_in.screen_scissor_br_y);
    if (d1092_is_4x &&
        ShouldMarkUnmergedFullscreenWrite(d1092_eff.tl_y, d1092_eff.height,
                                          d1092_est_height,
                                          kMergedTilingBandsHeight)) {
      fullscreen_rts.MarkWritten(kForzaDepth1024Key);
      fullscreen_rts.MarkWritten(kForzaColor0Key);
    }
    TBM2_CHECK(!fullscreen_rts.Contains(kForzaColor0Key));
    TBM2_CHECK(!fullscreen_rts.Contains(kForzaDepth1024Key));

    if (!d1092_inside_band0) {
      fh.WriteBinSelectLo(0x3u);
    }

    // Band 0 scene draws (4xMSAA, 0..256): latch 256 rows and replicate BOTH
    // color0@0 and depth@1024 on every single frame (f:261, f:262, f:263).
    uint32_t replicate_mask = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
      const auto b0 = fh.IssueDraw(0x2000u + i * 16u, MakeDraw(0u, 256u, 0),
                                   true, true, 1024u, 0x1u, forza_colors);
      TBM2_CHECK(b0.execute && b0.participates && b0.physical_band == 0u);
      depth1024_in_scene_set = true;
      if (band_targets.TryRecordColorKey(0u, kForzaColor0Key) &&
          !fullscreen_rts.Contains(kForzaColor0Key)) {
        replicate_mask |= TilingBandReplicateColorBit(0u);
      }
      if (!band_targets.depth_key) {
        band_targets.depth_key = kForzaDepth1024Key;
        if (!fullscreen_rts.Contains(kForzaDepth1024Key)) {
          replicate_mask |= kTilingBandReplicateDepthBit;
        }
      }
    }
    TBM2_CHECK(fh.state.band_rows == 256u);
    TBM2_CHECK(replicate_mask ==
               (kTilingBandReplicateDepthBit | TilingBandReplicateColorBit(0u)));
    // R64 (depth) + R65 (color0 + clear [0,256)).
    TBM2_CHECK(fh.QueryResolveRows() == 0u);
    fh.MarkBand0ResolveIfActive(/*is_depth=*/true, 1024u);
    fh.MarkBand0ResolveIfActive(/*is_depth=*/false, 0u);

    // Band 1 (sel=0xC, wo=-256): Band-0 draws skip; Band-1-only draws run.
    fh.WriteBinSelectLo(0xCu);
    for (uint32_t i = 0u; i < 4u; ++i) {
      const auto dup = fh.IssueDraw(0x2000u + i * 16u,
                                    MakeDraw(256u, 512u, -256), true, true,
                                    1024u, 0x1u, forza_colors);
      TBM2_CHECK(!dup.execute && dup.physical_band == 1u);
    }
    const auto b1_new = fh.IssueDraw(0x3000u, MakeDraw(256u, 512u, -256), true,
                                     true, 1024u, 0x1u, forza_colors);
    TBM2_CHECK(b1_new.execute && b1_new.participates && !b1_new.per_band_only &&
               b1_new.from_later_band && b1_new.y_offset == 256u);
    TBM2_CHECK(fh.QueryResolveRows() == 256u);

    // Band 2 (sel=0x30, wo=-512): Band-0/1 draws skip; R72/R75 resolve at 512.
    fh.WriteBinSelectLo(0x30u);
    const auto b2_dup = fh.IssueDraw(0x3000u, MakeDraw(512u, 720u, -512), true,
                                     true, 1024u, 0x1u, forza_colors);
    TBM2_CHECK(!b2_dup.execute && b2_dup.physical_band == 2u);
    TBM2_CHECK(fh.QueryResolveRows() == 512u);

    fh.EndFrame();
  }

  // Paired Fable II R9 -> R11 check: a genuine full-height unmerged Z-prepass
  // (eff=[0,720), estimated_height_used=720) STILL marks depth@1008 so
  // replication is suppressed on depth while color0 still replicates.
  {
    TilingBandFullscreenRtTracker fable_fs;
    constexpr uint32_t kFableDepth1008Key = 0xD20003F0u;
    constexpr uint32_t kFableColor0Key = 0xC2000000u;
    const EffectiveScissorY r9_eff =
        ComputeEffectiveScissorY(0u, 720u, false, 0, 0u, 8192u);
    TBM2_CHECK(ShouldMarkUnmergedFullscreenWrite(r9_eff.tl_y, r9_eff.height,
                                                 720u,
                                                 kMergedTilingBandsHeight));
    fable_fs.MarkWritten(kFableDepth1008Key);
    TBM2_CHECK(fable_fs.Contains(kFableDepth1008Key));
    TBM2_CHECK(!fable_fs.Contains(kFableColor0Key));
  }
}

void TestSourceContracts(const fs::path& cpp_dir) {
  const fs::path xenia_dir = cpp_dir / "xenia/src/xenia";
  const fs::path gpu_dir = xenia_dir / "gpu";
  const fs::path vk_dir = gpu_dir / "vulkan";

  const std::string cp_h = ReadNormalizedFile(gpu_dir / "command_processor.h");
  const std::string cp_cc = ReadNormalizedFile(gpu_dir / "command_processor.cc");
  const std::string pm4_h =
      ReadNormalizedFile(gpu_dir / "pm4_command_processor_implement.h");
  const std::string rtc_h =
      ReadNormalizedFile(gpu_dir / "render_target_cache.h");
  const std::string rtc_cc =
      ReadNormalizedFile(gpu_dir / "render_target_cache.cc");
  const std::string vcp_cc =
      ReadNormalizedFile(vk_dir / "vulkan_command_processor.cc");
  const std::string vrtc_h =
      ReadNormalizedFile(vk_dir / "vulkan_render_target_cache.h");
  const std::string vrtc_cc =
      ReadNormalizedFile(vk_dir / "vulkan_render_target_cache.cc");
  const std::string quirks_cc =
      ReadNormalizedFile(xenia_dir / "game_quirks.cc");

  // Default global merge_tiling_bands and vulkan_in_pass_resolve remain false.
  TBM2_CHECK(cp_cc.find("merge_tiling_bands, false,") != std::string::npos);
  TBM2_CHECK(vrtc_cc.find("vulkan_in_pass_resolve, false,") !=
             std::string::npos);
  // Forza Horizon 1 & 2 keep merge_tiling_bands=true via game_quirks.cc.
  TBM2_CHECK(quirks_cc.find("{0x4D5309C9, \"merge_tiling_bands\", true,") !=
             std::string::npos);
  TBM2_CHECK(quirks_cc.find("{0x4D530AA4, \"merge_tiling_bands\", true,") !=
             std::string::npos);

  // BUG-02 cross-hooks in vulkan_command_processor.cc (#517).
  const std::string end_rp =
      ExtractFunctionBody(vcp_cc, "void VulkanCommandProcessor::EndRenderPass()");
  const size_t irp_pos = end_rp.find("in_render_pass_ = false;");
  const size_t hook_rp = end_rp.find("texture_cache_->OnRenderPassEnded();");
  const size_t close_ts = end_rp.find("ClosePassTimestamp();");
  TBM2_CHECK(irp_pos != std::string::npos && hook_rp != std::string::npos &&
             close_ts != std::string::npos && irp_pos < hook_rp &&
             hook_rp < close_ts);
  const size_t rep_pos = vcp_cc.find("if (tiling_band_replicate_) {");
  const size_t commit_reads =
      vcp_cc.find("texture_cache_->CommitPendingResolveDestSampleReads();");
  const size_t draw_cnt = vcp_cc.find("++submission_in_progress_.draw_count;");
  TBM2_CHECK(rep_pos != std::string::npos && commit_reads != std::string::npos &&
             draw_cnt != std::string::npos && rep_pos < commit_reads &&
             commit_reads < draw_cnt);

  // BUG-05: no rows * 2 > kMergedTilingBandsHeight guard left in vcp.cc.
  TBM2_CHECK(vcp_cc.find("tiling_band_rows_ * 2 >") == std::string::npos);
  TBM2_CHECK(vcp_cc.find("AdjustMergedBandScissorY(") != std::string::npos);
  TBM2_CHECK(vcp_cc.find("tiling_band_paused()") != std::string::npos);
  TBM2_CHECK(vcp_cc.find("tiling_band_resolve_active()") != std::string::npos);
  TBM2_CHECK(vcp_cc.find("CommitPendingBinSelectIfDirty();") !=
             std::string::npos);

  // BUG-06 + BUG-08: 64-bit tiling_band_select_, lazy commit, HI callback,
  // swap reset.
  TBM2_CHECK(cp_h.find("#include \"xenia/gpu/tiling_band_merge_logic.h\"") !=
             std::string::npos);
  TBM2_CHECK(cp_h.find("uint64_t tiling_band_select_ = 0;") !=
             std::string::npos);
  TBM2_CHECK(cp_h.find("bool tiling_band_paused_ = false;") !=
             std::string::npos);
  TBM2_CHECK(cp_h.find("bool tiling_band_select_dirty_ = false;") !=
             std::string::npos);
  TBM2_CHECK(cp_cc.find("uint32_t(bin_select_)") == std::string::npos);
  TBM2_CHECK(cp_cc.find("void CommandProcessor::CommitPendingBinSelect()") !=
             std::string::npos);
  TBM2_CHECK(cp_cc.find("void CommandProcessor::OnTilingBandEndFrame()") !=
             std::string::npos);

  for (const char* tag : {"case IbOpKind::kBinSelectLo:",
                          "case IbOpKind::kBinSelectHi:",
                          "case IbOpKind::kBinSelect:"}) {
    const size_t p = pm4_h.find(tag);
    TBM2_CHECK(p != std::string::npos);
    const size_t e = pm4_h.find("break;", p);
    TBM2_CHECK(e != std::string::npos);
    TBM2_CHECK(pm4_h.substr(p, e - p).find(
                   "COMMAND_PROCESSOR::OnBinSelectWritten();") !=
               std::string::npos);
  }
  for (const char* tag : {"case PM4_SET_BIN_SELECT_LO: {",
                          "case PM4_SET_BIN_SELECT_HI: {",
                          "case PM4_SET_BIN_SELECT: {"}) {
    const size_t p = pm4_h.find(tag);
    TBM2_CHECK(p != std::string::npos);
    const size_t e = pm4_h.find("} break;", p);
    TBM2_CHECK(e != std::string::npos);
    TBM2_CHECK(pm4_h.substr(p, e - p).find(
                   "COMMAND_PROCESSOR::OnBinSelectWritten();") !=
               std::string::npos);
  }
  TBM2_CHECK(pm4_h.find("tiling_band_ >= 0 || tiling_band_select_dirty_") !=
             std::string::npos);
  TBM2_CHECK(pm4_h.find("COMMAND_PROCESSOR::OnTilingBandEndFrame();") !=
             std::string::npos);

  // BUG-07: 4-MRT tracker + 5-bit replicate mask + color_rt_index.
  TBM2_CHECK(vrtc_h.find("TilingBandTargetTracker tiling_band_targets_;") !=
             std::string::npos);
  TBM2_CHECK(vrtc_h.find("IsLastUpdateDrawingIntoTilingBandTargets() const;") !=
             std::string::npos);
  TBM2_CHECK(vrtc_cc.find("TilingBandReplicateColorBit(") != std::string::npos);
  TBM2_CHECK(vrtc_cc.find("kTilingBandReplicateDepthBit") != std::string::npos);
  TBM2_CHECK(vrtc_cc.find("while (y < height)") != std::string::npos);
  TBM2_CHECK(rtc_h.find("uint32_t color_rt_index = 0") != std::string::npos);
  TBM2_CHECK(rtc_cc.find("rt_register_indices[color_rt_index]") !=
             std::string::npos);
  // P0-1, P0-2, P1-1, P1-2 source contracts.
  const std::string draw_set_h =
      ReadNormalizedFile(gpu_dir / "tiling_band_draw_set.h");
  TBM2_CHECK(draw_set_h.find("ContainsEarlierBand(") != std::string::npos);
  TBM2_CHECK(cp_h.find("tiling_band_draw_per_band_only_") != std::string::npos);
  TBM2_CHECK(cp_h.find("MarkTilingBand0ResolvedTarget(") != std::string::npos);
  TBM2_CHECK(cp_cc.find("EvaluateDepthPostResolveFlags(") != std::string::npos);
  TBM2_CHECK(cp_cc.find("ClassifyBand0PostResolveDraw(") != std::string::npos);
  TBM2_CHECK(cp_cc.find("Band0PostResolveAction::kDisableMerge") !=
             std::string::npos);
  TBM2_CHECK(cp_cc.find("Band0PostResolveAction::kPerBandOnly") !=
             std::string::npos);
  TBM2_CHECK(cp_cc.find("DeferredKind::kUnboundedBand0") != std::string::npos);
  TBM2_CHECK(cp_cc.find("DeferredKind::kUnboundedLaterBand") !=
             std::string::npos);
  TBM2_CHECK(cp_cc.find("ContainsEarlierBand(") != std::string::npos);
  TBM2_CHECK(cp_cc.find("eval_in.msaa_samples =") != std::string::npos);
  TBM2_CHECK(cp_cc.find("eval_in.surface_pitch =") != std::string::npos);
  TBM2_CHECK(vcp_cc.find("tiling_band_draw_per_band_only()") !=
             std::string::npos);
  TBM2_CHECK(vcp_cc.find("MarkTilingBand0ResolvedTarget(") !=
             std::string::npos);
  TBM2_CHECK(vcp_cc.find("NoteUnmergedFullscreenDraw(") != std::string::npos);
  TBM2_CHECK(vcp_cc.find("tiling_band_draw_expand_scissor_ || "
                         "tiling_band_draw_y_offset_") != std::string::npos);
  TBM2_CHECK(vrtc_h.find("void BeginFrame() override") != std::string::npos);
  TBM2_CHECK(vrtc_h.find("RenderTargetCache::BeginFrame();") !=
             std::string::npos);
  TBM2_CHECK(vrtc_h.find("TilingBandFullscreenRtTracker") != std::string::npos);
  TBM2_CHECK(vrtc_cc.find("tiling_band_fullscreen_written_rts_.Erase(") !=
             std::string::npos);
  TBM2_CHECK(vrtc_cc.find("!tiling_band_fullscreen_written_rts_.Contains(") !=
             std::string::npos);

  // Post-HW Fix 2: backend draw-scale guard MUST run only on participating
  // draws via ShouldDisableMergeForDrawScale (never on deferred 4xMSAA clear
  // quads with draw_samples_as_pixels_), and Restore() must clear tiling-band
  // backend/RT-cache state.
  const size_t seq_seen_pos =
      vcp_cc.find("if (tiling_band_sequence_seen_ != tiling_band_sequence()) {");
  const size_t part_pos = vcp_cc.find(
      "if (tiling_band_merge_active() && tiling_band_draw_participates()) {",
      seq_seen_pos);
  const size_t scale_guard_pos =
      vcp_cc.find("ShouldDisableMergeForDrawScale(", part_pos);
  TBM2_CHECK(seq_seen_pos != std::string::npos &&
             part_pos != std::string::npos &&
             scale_guard_pos != std::string::npos && seq_seen_pos < part_pos &&
             part_pos < scale_guard_pos);
  // Ensure the sequence-seen block itself no longer calls DisableTilingBandMerge.
  TBM2_CHECK(vcp_cc.substr(seq_seen_pos, part_pos - seq_seen_pos)
                 .find("DisableTilingBandMerge") == std::string::npos);
  const std::string restore_body =
      ExtractFunctionBody(vcp_cc, "bool VulkanCommandProcessor::Restore(");
  TBM2_CHECK(restore_body.find("tiling_band_sequence_seen_ = UINT32_MAX;") !=
             std::string::npos);
  TBM2_CHECK(restore_body.find("ResetTilingBandRenderTargets();") !=
             std::string::npos);
  TBM2_CHECK(restore_body.find("SetTilingBandResolveRows(0);") !=
             std::string::npos);

  // NR-forza fix: RenderTargetCache exposes last_update_height_used(), resets
  // it on every Update() and DestroyAllRenderTargets(), and VCP gates
  // NoteUnmergedFullscreenDraw() via ShouldMarkUnmergedFullscreenWrite().
  TBM2_CHECK(rtc_h.find("uint32_t last_update_height_used() const") !=
             std::string::npos);
  TBM2_CHECK(rtc_cc.find("last_update_height_used_ = 0;") != std::string::npos);
  TBM2_CHECK(rtc_cc.find("last_update_height_used_ = height_used;") !=
             std::string::npos);
  const size_t fs_gate_pos =
      vcp_cc.find("ShouldMarkUnmergedFullscreenWrite(");
  const size_t fs_call_pos =
      vcp_cc.find("NoteUnmergedFullscreenDraw(", fs_gate_pos);
  TBM2_CHECK(fs_gate_pos != std::string::npos &&
             fs_call_pos != std::string::npos && fs_gate_pos < fs_call_pos);
  TBM2_CHECK(vcp_cc.substr(fs_gate_pos, fs_call_pos - fs_gate_pos)
                 .find("last_update_height_used()") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestBug05AsymmetricBandsAndBounds();
  TestBug06GtaIvAc1Gow1LazyLatch();
  TestBug06FallbacksAndEdgeCases();
  TestBug06NonDestructivePause();
  TestBug06FableIINestedBinSelect();
  TestBug06ForzaHorizonRegression();
  TestBug07MrtTrackerAndTileOffsets();
  TestBug08BinSelect64BitAndLazyCommit();
  TestP01Ac1PostResolvePerBandExecution();
  TestP02FableIIFullscreenPreLatchSuppression();
  TestP11LearnedHintMatchesMsaaAndPitch();
  TestP12Bit31PausedAndBand0SelectMask();
  TestPostHwDeferredDrawSamplesAsPixelsAndFramedumps();
  TestForzaHorizonUnmergedPartialClearPreservesReplication();
  TestSourceContracts(ResolveCppDir(argc, argv));
  std::puts("tiling_band_merge_logic_test: PASS");
  return 0;
}
