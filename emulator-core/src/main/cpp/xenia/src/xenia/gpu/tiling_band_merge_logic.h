/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_TILING_BAND_MERGE_LOGIC_H_
#define XENIA_GPU_TILING_BAND_MERGE_LOGIC_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace xe {
namespace gpu {
namespace tiling_bands {

// Pure C++20 decision helpers for predicated tiling band merging
// (`merge_tiling_bands`: BUG-05, BUG-06, BUG-07, BUG-08). Kept header-only with
// zero Vulkan/Xenia backend dependencies so host unit tests compile directly
// against production logic under -Wall -Wextra -Werror.

inline constexpr uint32_t kMergedTilingBandsHeight = 720u;
// Minimum band height accepted during lazy latch. Rejects 16x16 dummy EDRAM
// flush/clear draws emitted by Xbox 360 D3D9 between/before bands while still
// permitting fine multi-band splits (>= 32 px, aligned to 8 px MSAA tile rows).
inline constexpr uint32_t kMinTilingBandRows = 32u;
inline constexpr uint32_t kMaxColorRenderTargets = 4u;
inline constexpr uint32_t kMaxPhysicalTilingBands = 32u;
inline constexpr uint32_t kMaxBand0ResolvedTargets = 8u;
inline constexpr uint32_t kMaxFullscreenWrittenRts = 16u;
// Shared Xbox 360 Xenos unbinned/first-tile bit in bin_select that may appear
// alongside distinct band bits across paused transitions (P1-2).
inline constexpr uint64_t kBinSelectUnbinnedBit = UINT64_C(0x80000000);

constexpr bool HasCommonBinBits(uint64_t a, uint64_t b) {
  const uint64_t a_bins = a & ~kBinSelectUnbinnedBit;
  const uint64_t b_bins = b & ~kBinSelectUnbinnedBit;
  if (a_bins != 0u || b_bins != 0u) {
    return (a_bins & b_bins) != 0u;
  }
  return (a & b) != 0u;
}

// BUG-07: 5-bit tiling-band replication mask matching RenderPassKey's
// depth_and_color_used bit layout: bit 0 = depth (rts[0]), bits 1..4 =
// color0..3 (rts[1..4]).
inline constexpr uint32_t kTilingBandReplicateDepthBit = UINT32_C(1) << 0;
constexpr uint32_t TilingBandReplicateColorBit(uint32_t color_rt_index) {
  return UINT32_C(1) << (1u + color_rt_index);
}
inline constexpr uint32_t kTilingBandReplicateAllMask =
    (UINT32_C(1) << (1u + kMaxColorRenderTargets)) - 1u;

// BUG-08: Full 64-bit bin_select classification (no 64->32 truncation).
// Treats UINT64_MAX (64-bit all-ones) and 0x00000000FFFFFFFF (32-bit LO-only
// all-ones) as unpredicated, while preserving upper-bit masks such as
// 0x00000001FFFFFFFF, 0x0000000100000000, and 0x0000000200000000 as distinct
// predicated selects.
constexpr bool IsUnpredicatedBinSelect(uint64_t select) {
  return select == UINT64_MAX || select == UINT64_C(0x00000000FFFFFFFF);
}

// A bin_select of 0 disables all predicated draws; treat it like a pause rather
// than starting or advancing a tiling band.
constexpr bool IsPausedOrInactiveBinSelect(uint64_t select) {
  return select == 0u || IsUnpredicatedBinSelect(select);
}

// BUG-05: Allow asymmetric 2-band splits (e.g. Fable II 576+144, AC1 384+336,
// GoW1 512+208) by rejecting rows >= merged_height instead of rows * 2 >
// merged_height. Band rows must be aligned to 8 px (one 16-sample EDRAM tile
// row at 2x/4x MSAA).
constexpr bool IsValidTilingBandRows(
    uint32_t rows, uint32_t merged_height = kMergedTilingBandsHeight) {
  return rows >= kMinTilingBandRows && rows < merged_height &&
         (rows & 7u) == 0u;
}

// Determines whether the backend's per-draw effective scale (which folds in
// both draw_resolution_scale and per-draw draw_samples_as_pixels_ from
// vulkan_depth_4x_as_1x / vulkan_msaa_4x_as_2x2) is incompatible with merged
// tiling bands. Non-participating deferred draws (such as pre-band 4x MSAA
// aliased depth/color clear quads rewritten via draw_samples_as_pixels_ to
// 1x/2x double-pitch in GTA IV, AC1, GoW1, and Fable II) must NOT disable
// merging for the sequence; only participating band draws require 1x1
// effective draw scale.
constexpr bool ShouldDisableMergeForDrawScale(bool draw_participates,
                                              uint32_t effective_draw_scale_x,
                                              uint32_t effective_draw_scale_y) {
  return draw_participates &&
         (effective_draw_scale_x != 1u || effective_draw_scale_y != 1u);
}

struct EffectiveScissorY {
  uint32_t tl_y = 0;
  uint32_t height = 0;
};

// Computes the RT-local effective vertical scissor span after applying
// PA_SC_WINDOW_OFFSET (when !window_offset_disable) and intersecting with
// PA_SC_SCREEN_SCISSOR, using int64_t to avoid signed overflow.
constexpr EffectiveScissorY ComputeEffectiveScissorY(
    uint32_t window_scissor_tl_y, uint32_t window_scissor_br_y,
    bool window_offset_disable, int32_t window_y_offset,
    uint32_t screen_scissor_tl_y, uint32_t screen_scissor_br_y) {
  const int64_t wo_apply =
      window_offset_disable ? int64_t(0) : int64_t(window_y_offset);
  const int64_t win_tl = int64_t(window_scissor_tl_y) + wo_apply;
  const int64_t win_br = int64_t(window_scissor_br_y) + wo_apply;
  const int64_t eff_tl = std::max<int64_t>(
      int64_t(0), std::max<int64_t>(win_tl, int64_t(screen_scissor_tl_y)));
  const int64_t eff_br =
      std::min<int64_t>(win_br, int64_t(screen_scissor_br_y));
  if (eff_br <= eff_tl) {
    return EffectiveScissorY{0u, 0u};
  }
  const int64_t span = eff_br - eff_tl;
  return EffectiveScissorY{
      static_cast<uint32_t>(std::min<int64_t>(eff_tl, int64_t(UINT32_MAX))),
      static_cast<uint32_t>(std::min<int64_t>(span, int64_t(UINT32_MAX))),
  };
}

// BUG-05: Per-band bounds validation ensuring band_y_offset and its bounded
// vertical scissor stay strictly inside [0, merged_height].
constexpr bool IsBandYOffsetInBounds(
    uint32_t band_y_offset, uint32_t band_rows, uint32_t eff_tl_y,
    uint32_t eff_height, uint32_t merged_height = kMergedTilingBandsHeight) {
  if (!IsValidTilingBandRows(band_rows, merged_height)) {
    return false;
  }
  if (band_y_offset >= merged_height || (band_y_offset & 7u) != 0u) {
    return false;
  }
  if (band_y_offset == 0u) {
    return true;
  }
  if (eff_height > 0u && eff_height < merged_height) {
    const uint64_t band_y_end =
        uint64_t(band_y_offset) + uint64_t(eff_tl_y) + uint64_t(eff_height);
    return band_y_end <= uint64_t(merged_height);
  }
  return true;
}

enum class BandLatchStatus : uint8_t {
  kDefer,
  kLatchedFromScissor,
  kLatchedFromRtHint,
  kLatchedFromWindowOffset,
  kDisable,
};

struct BandLatchInput {
  uint32_t window_scissor_tl_y = 0;
  uint32_t window_scissor_br_y = 0;
  bool window_offset_disable = false;
  int32_t window_y_offset = 0;
  uint32_t screen_scissor_tl_y = 0;
  uint32_t screen_scissor_br_y = 8192u;
  uint32_t rt_allocated_height_hint = 0;
  bool is_multisampled = true;
  uint32_t draw_scale_x = 1u;
  uint32_t draw_scale_y = 1u;
  uint32_t merged_height = kMergedTilingBandsHeight;
};

// BUG-05 + BUG-06: Lazy latch of tiling_band_rows_. Preliminary draws with
// unbounded window_scissor (e.g. 0x2000 = 8192x8192 clears in GTA IV / AC1 /
// GoW1), full-screen 720p Z-prepasses (Fable II R9), 1x MSAA aux passes,
// 16x16 dummy flush draws, or sub-rects with tl_y > 0 return kDefer without
// disabling band merging for the sequence.
constexpr BandLatchStatus TryLatchTilingBandRows(const BandLatchInput& in,
                                                 uint32_t& rows_out) {
  rows_out = 0u;
  if (in.draw_scale_x != 1u || in.draw_scale_y != 1u) {
    return BandLatchStatus::kDisable;
  }
  if (!in.is_multisampled || in.window_y_offset > 0) {
    return BandLatchStatus::kDefer;
  }
  if (in.window_y_offset < 0) {
    // Fallback: derive Band 0 height from the first later band's
    // -window_y_offset when Band 0 never set a bounded scissor.
    const uint32_t neg_wo = static_cast<uint32_t>(-int64_t(in.window_y_offset));
    if (IsValidTilingBandRows(neg_wo, in.merged_height)) {
      rows_out = neg_wo;
      return BandLatchStatus::kLatchedFromWindowOffset;
    }
    return BandLatchStatus::kDisable;
  }
  const EffectiveScissorY eff = ComputeEffectiveScissorY(
      in.window_scissor_tl_y, in.window_scissor_br_y, in.window_offset_disable,
      in.window_y_offset, in.screen_scissor_tl_y, in.screen_scissor_br_y);
  // Covers both primary window_scissor (when screen_scissor is 0..8192) and
  // screen_scissor fallback (when window_scissor is 0..8192).
  if (eff.tl_y == 0u && IsValidTilingBandRows(eff.height, in.merged_height)) {
    rows_out = eff.height;
    return BandLatchStatus::kLatchedFromScissor;
  }
  // RT height / previously-learned hint fallback only when both scissors are
  // genuinely unbounded (>= merged_height) starting at y == 0.
  if (eff.tl_y == 0u && eff.height >= in.merged_height &&
      IsValidTilingBandRows(in.rt_allocated_height_hint, in.merged_height)) {
    rows_out = in.rt_allocated_height_hint;
    return BandLatchStatus::kLatchedFromRtHint;
  }
  return BandLatchStatus::kDefer;
}

struct AdjustedScissorY {
  int32_t offset_y = 0;
  uint32_t extent_height = 0;
};

// Adjusts a draw's RT-local vertical scissor to the merged [0, merged_height)
// render target. When |expand| is true, full-band draws expand downward to
// merged_height starting at draw_y_offset; when |expand| is false (e.g. P0-1
// post-resolve per-band draws), always shift by draw_y_offset and clamp.
constexpr AdjustedScissorY AdjustMergedBandScissorY(
    int32_t offset_y, uint32_t extent_height, uint32_t band_rows,
    int32_t draw_y_offset, uint32_t merged_height = kMergedTilingBandsHeight,
    bool expand = true) {
  if (expand && offset_y == 0 && band_rows > 0u && extent_height >= band_rows &&
      draw_y_offset >= 0 &&
      static_cast<uint32_t>(draw_y_offset) < merged_height) {
    return AdjustedScissorY{
        draw_y_offset,
        merged_height - static_cast<uint32_t>(draw_y_offset),
    };
  }
  const int64_t shifted = int64_t(offset_y) + int64_t(draw_y_offset);
  const int32_t clamped_off = static_cast<int32_t>(
      std::clamp<int64_t>(shifted, int64_t(INT32_MIN), int64_t(INT32_MAX)));
  if (shifted < 0) {
    return AdjustedScissorY{clamped_off, extent_height};
  }
  if (uint64_t(shifted) >= uint64_t(merged_height)) {
    return AdjustedScissorY{clamped_off, 0u};
  }
  const uint32_t remaining = merged_height - static_cast<uint32_t>(shifted);
  return AdjustedScissorY{clamped_off, std::min(extent_height, remaining)};
}

enum class BinSelectAction : uint8_t {
  kNone,
  kEndedSequence,
  kPaused,
  kStartedNewSequence,
  kContinuedSequence,
};

enum class Band0PostResolveAction : uint8_t {
  // Draw does not touch any Band-0-resolved target (or in Band >= 1, no
  // touched target had a non-mutating post-resolve draw in Band 0).
  kNone,
  // Draw touches a Band-0-resolved target without mutating it (e.g. GTA IV
  // D 4190/5356/6522: stencil_enable=1 with all stencil ops kKeep on resolved
  // depth@0, writing unresolved color2@1536 while sampling R 11/12). Execute
  // strictly per-band without scissor expansion or tiling_band_draws_ insert.
  kPerBandOnly,
  // Band 0 draw actually mutates a target already resolved in Band 0 (color
  // write to resolved color_base, or z_write / non-kKeep stencil write to
  // resolved depth_base — e.g. AC1 D 1720/1721/1733 after R 4/R 5). Disable
  // band merge so Band 0's prior resolves stay clean and Band >= 1 runs
  // natively (preventing resolve-clear offset and aliased stencil clear bugs).
  kDisableMerge,
};

struct DepthPostResolveFlags {
  bool touches_depth = false;
  bool modifies_depth = false;
};

// Pure helper evaluating whether RB_DEPTHCONTROL + RB_STENCILREFMASK(_BF)
// touches or actually mutates the bound depth/stencil target.
// Stencil op values use Xenos encoding where kKeep == 0.
constexpr DepthPostResolveFlags EvaluateDepthPostResolveFlags(
    bool depth_enabled_mode, bool z_enable, bool z_write_enable,
    bool stencil_enable, bool backface_enable, uint32_t stencil_write_mask,
    uint32_t stencil_write_mask_bf, uint32_t stencil_fail,
    uint32_t stencil_zpass, uint32_t stencil_zfail, uint32_t stencil_fail_bf,
    uint32_t stencil_zpass_bf, uint32_t stencil_zfail_bf) {
  if (!depth_enabled_mode) {
    return DepthPostResolveFlags{false, false};
  }
  const bool z_writes = z_enable && z_write_enable;
  const bool stencil_touches =
      stencil_enable &&
      (stencil_write_mask != 0u ||
       (backface_enable && stencil_write_mask_bf != 0u));
  const bool stencil_modifies_front =
      stencil_enable && stencil_write_mask != 0u &&
      (stencil_fail != 0u || stencil_zpass != 0u || stencil_zfail != 0u);
  const bool stencil_modifies_back =
      stencil_enable && backface_enable && stencil_write_mask_bf != 0u &&
      (stencil_fail_bf != 0u || stencil_zpass_bf != 0u ||
       stencil_zfail_bf != 0u);
  return DepthPostResolveFlags{
      z_writes || stencil_touches,
      z_writes || stencil_modifies_front || stencil_modifies_back};
}

enum class DrawEvalStatus : uint8_t {
  // Draw executes normally without merging/dedup or disabling merge_ok.
  kDefer,
  // Draw participates in band deduplication at (physical_band, y_offset).
  kParticipate,
  // Sequence is incompatible (e.g. out-of-bounds band or scale != 1x); caller
  // disables merge for the remainder of the sequence and executes the draw.
  kDisable,
};

struct DrawEvalInput {
  uint32_t window_scissor_tl_y = 0;
  uint32_t window_scissor_br_y = 0;
  bool window_offset_disable = false;
  int32_t window_y_offset = 0;
  uint32_t screen_scissor_tl_y = 0;
  uint32_t screen_scissor_br_y = 8192u;
  uint32_t rt_allocated_height_hint = 0;
  uint32_t msaa_samples = 0;
  uint32_t surface_pitch = 0;
  float vport_y_scale = 0.0f;
  float vport_y_offset = 0.0f;
  bool is_multisampled = true;
  uint32_t draw_scale_x = 1u;
  uint32_t draw_scale_y = 1u;
  uint32_t merged_height = kMergedTilingBandsHeight;
};

enum class DeferredKind : uint8_t {
  kNone,
  kUnboundedBand0,
  kUnboundedLaterBand,
};

struct DrawEvalResult {
  DrawEvalStatus status = DrawEvalStatus::kDefer;
  DeferredKind deferred_kind = DeferredKind::kNone;
  uint32_t physical_band = 0;
  uint32_t y_offset = 0;
  uint32_t band_rows = 0;
};

// Pure state machine owned by CommandProcessor tracking 64-bit lazy bin_select
// transitions (BUG-08), non-destructive UINT64_MAX/0xFFFFFFFF pauses (BUG-06),
// lazy band-row latching (BUG-05/06), and physical Y-band indexing via
// -window_y_offset so nested bin_select transitions (Fable II) map onto their
// actual physical Y strips instead of inflating band indices.
struct TilingBandSequenceState {
  int32_t logical_band = -1;
  bool paused = false;
  bool merge_ok = false;
  bool select_dirty = false;
  bool pending_was_unpredicated = true;
  uint32_t pending_call_depth = 0;
  uint32_t call_depth = 0;
  uint32_t sequence = 0;
  uint64_t current_select = 0;
  uint64_t seen_select_mask = 0;
  uint64_t latched_band0_select_mask = 0;
  uint32_t band_rows = 0;
  bool latched_from_hint = false;
  bool saw_unlatched_band0_draw = false;
  bool uses_window_y_offset = false;
  float band0_vport_y_scale = 0.0f;
  float band0_vport_y_offset = 0.0f;
  uint32_t active_physical_band = 0;
  uint32_t active_y_offset = 0;
  std::array<uint32_t, kMaxPhysicalTilingBands> physical_y_offsets{};
  uint32_t physical_y_count = 1u;
  uint32_t learned_band_rows_hint = 0;
  uint32_t learned_band_rows_msaa = 0;
  uint32_t learned_band_rows_pitch = 0;
  // P0-1: Fixed tracker of EDRAM targets resolved in Band 0 (resolve_y_offset
  // == 0 after band_rows latches). A target only switches Band >= 1 draws to
  // per-band execution if Band 0 ALSO drew to that target post-resolve (e.g.
  // AC1 R4/R5 -> D1720..1746 -> R6/R7), preserving Band 1 -> Band 2 first_band
  // scissor expansion & deduplication in single-pass 3-band games (Forza
  // Horizon, GTA IV).
  struct Band0ResolvedTarget {
    bool is_depth = false;
    uint32_t edram_base = 0;
    bool drawn_after_resolve_in_band0 = false;
  };
  std::array<Band0ResolvedTarget, kMaxBand0ResolvedTargets>
      band0_resolved_targets{};
  uint32_t band0_resolved_target_count = 0;

  void MarkBand0ResolvedTarget(bool is_depth, uint32_t edram_base) {
    if (IsBand0ResolvedTarget(is_depth, edram_base)) {
      return;
    }
    if (band0_resolved_target_count < kMaxBand0ResolvedTargets) {
      band0_resolved_targets[band0_resolved_target_count++] =
          Band0ResolvedTarget{is_depth, edram_base, false};
    }
  }

  bool IsBand0ResolvedTarget(bool is_depth, uint32_t edram_base) const {
    for (uint32_t i = 0; i < band0_resolved_target_count; ++i) {
      if (band0_resolved_targets[i].is_depth == is_depth &&
          band0_resolved_targets[i].edram_base == edram_base) {
        return true;
      }
    }
    return false;
  }

  Band0PostResolveAction ClassifyBand0PostResolveDraw(
      uint32_t physical_band, bool touches_depth, bool modifies_depth,
      uint32_t depth_base, uint32_t color_write_slot_mask,
      const std::array<uint32_t, kMaxColorRenderTargets>& color_bases,
      bool allow_record_per_band = true) {
    if (band0_resolved_target_count == 0u) {
      return Band0PostResolveAction::kNone;
    }
    if (physical_band == 0u) {
      // Any real mutation of a Band-0-resolved target (color write to a
      // resolved color_base, or z_write / non-kKeep stencil write to a
      // resolved depth_base) disables merge cleanly (AC1 D 1720/1721/1733).
      if (modifies_depth && IsBand0ResolvedTarget(true, depth_base)) {
        return Band0PostResolveAction::kDisableMerge;
      }
      for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
        if ((color_write_slot_mask & (UINT32_C(1) << i)) != 0u &&
            IsBand0ResolvedTarget(false, color_bases[i])) {
          return Band0PostResolveAction::kDisableMerge;
        }
      }
      // Non-mutating depth/stencil touch (stencil_enable with all ops kKeep,
      // e.g. GTA IV D 4190 writing unresolved color2@1536 while sampling
      // R 11/12) stays merged and runs strictly per-band.
      if (touches_depth) {
        for (uint32_t i = 0; i < band0_resolved_target_count; ++i) {
          auto& entry = band0_resolved_targets[i];
          if (entry.is_depth && entry.edram_base == depth_base) {
            if (allow_record_per_band) {
              entry.drawn_after_resolve_in_band0 = true;
            }
            return Band0PostResolveAction::kPerBandOnly;
          }
        }
      }
      return Band0PostResolveAction::kNone;
    }
    if (touches_depth || modifies_depth) {
      for (uint32_t i = 0; i < band0_resolved_target_count; ++i) {
        const auto& entry = band0_resolved_targets[i];
        if (entry.is_depth && entry.edram_base == depth_base &&
            entry.drawn_after_resolve_in_band0) {
          return Band0PostResolveAction::kPerBandOnly;
        }
      }
    }
    for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
      if ((color_write_slot_mask & (UINT32_C(1) << i)) != 0u) {
        for (uint32_t j = 0; j < band0_resolved_target_count; ++j) {
          const auto& entry = band0_resolved_targets[j];
          if (!entry.is_depth && entry.edram_base == color_bases[i] &&
              entry.drawn_after_resolve_in_band0) {
            return Band0PostResolveAction::kPerBandOnly;
          }
        }
      }
    }
    return Band0PostResolveAction::kNone;
  }

  void MarkBinSelectDirty(uint32_t current_call_depth, uint64_t select_value) {
    const bool is_unpred = IsPausedOrInactiveBinSelect(select_value);
    if (!select_dirty || pending_was_unpredicated) {
      pending_call_depth = current_call_depth;
    } else if (!is_unpred) {
      pending_call_depth = std::min(pending_call_depth, current_call_depth);
    }
    pending_was_unpredicated = is_unpred;
    select_dirty = true;
  }

  void EndSequence(bool reset_learned_hint = false) {
    logical_band = -1;
    paused = false;
    merge_ok = false;
    select_dirty = false;
    pending_was_unpredicated = true;
    current_select = 0;
    seen_select_mask = 0;
    latched_band0_select_mask = 0;
    band_rows = 0;
    latched_from_hint = false;
    saw_unlatched_band0_draw = false;
    uses_window_y_offset = false;
    band0_vport_y_scale = 0.0f;
    band0_vport_y_offset = 0.0f;
    active_physical_band = 0;
    active_y_offset = 0;
    physical_y_offsets.fill(0u);
    physical_y_count = 1u;
    band0_resolved_target_count = 0u;
    if (reset_learned_hint) {
      learned_band_rows_hint = 0u;
      learned_band_rows_msaa = 0u;
      learned_band_rows_pitch = 0u;
    }
  }

  void StartNewSequence(uint64_t select) {
    logical_band = 0;
    paused = false;
    merge_ok = true;
    ++sequence;
    call_depth = pending_call_depth;
    current_select = select;
    seen_select_mask = select;
    latched_band0_select_mask = 0;
    band_rows = 0;
    latched_from_hint = false;
    saw_unlatched_band0_draw = false;
    uses_window_y_offset = false;
    band0_vport_y_scale = 0.0f;
    band0_vport_y_offset = 0.0f;
    active_physical_band = 0;
    active_y_offset = 0;
    physical_y_offsets.fill(0u);
    physical_y_count = 1u;
    band0_resolved_target_count = 0u;
  }

  BinSelectAction CommitBinSelect(uint64_t select, bool merge_enabled) {
    select_dirty = false;
    pending_was_unpredicated = true;
    if (!merge_enabled) {
      if (logical_band >= 0) {
        EndSequence(/*reset_learned_hint=*/true);
        return BinSelectAction::kEndedSequence;
      }
      learned_band_rows_hint = 0u;
      learned_band_rows_msaa = 0u;
      learned_band_rows_pitch = 0u;
      return BinSelectAction::kNone;
    }
    if (IsPausedOrInactiveBinSelect(select)) {
      if (logical_band >= 0) {
        paused = true;
        current_select = select;
        return BinSelectAction::kPaused;
      }
      return BinSelectAction::kNone;
    }
    if (logical_band < 0) {
      StartNewSequence(select);
      return BinSelectAction::kStartedNewSequence;
    }
    if (paused) {
      // BUG-06 + P1-2: Resume the paused sequence when |select| introduces at
      // least one new bin bit (ignoring shared unbinned bit 31 = 0x80000000);
      // start a new sequence when all bin bits were already seen.
      const uint64_t bin_bits = select & ~kBinSelectUnbinnedBit;
      const uint64_t check_bits = bin_bits != 0u ? bin_bits : select;
      if ((check_bits & ~seen_select_mask) == 0u) {
        StartNewSequence(select);
        return BinSelectAction::kStartedNewSequence;
      }
      paused = false;
      ++logical_band;
      current_select = select;
      seen_select_mask |= select;
      return BinSelectAction::kContinuedSequence;
    }
    if (select != current_select) {
      // Unpaused transition (including Fable II nested bin_select with
      // overlapping bits inside a band): stay in the same sequence; physical
      // Y band indexing separates actual bands via -window_y_offset.
      ++logical_band;
      current_select = select;
      seen_select_mask |= select;
      return BinSelectAction::kContinuedSequence;
    }
    return BinSelectAction::kNone;
  }

  bool FindOrInsertPhysicalBand(uint32_t y_offset, uint32_t& band_out) {
    for (uint32_t i = 0; i < physical_y_count; ++i) {
      if (physical_y_offsets[i] == y_offset) {
        band_out = i;
        return true;
      }
    }
    if (physical_y_count >= kMaxPhysicalTilingBands) {
      return false;
    }
    band_out = physical_y_count;
    physical_y_offsets[physical_y_count++] = y_offset;
    return true;
  }

  DrawEvalResult EvaluateDraw(const DrawEvalInput& in) {
    DrawEvalResult out{};
    if (logical_band < 0 || paused || !merge_ok) {
      return out;
    }
    if (in.draw_scale_x != 1u || in.draw_scale_y != 1u) {
      merge_ok = false;
      out.status = DrawEvalStatus::kDisable;
      return out;
    }
    if (!in.is_multisampled) {
      return out;
    }

    const EffectiveScissorY eff = ComputeEffectiveScissorY(
        in.window_scissor_tl_y, in.window_scissor_br_y,
        in.window_offset_disable, in.window_y_offset, in.screen_scissor_tl_y,
        in.screen_scissor_br_y);

    if (band_rows == 0u) {
      BandLatchInput latch_in{};
      latch_in.window_scissor_tl_y = in.window_scissor_tl_y;
      latch_in.window_scissor_br_y = in.window_scissor_br_y;
      latch_in.window_offset_disable = in.window_offset_disable;
      latch_in.window_y_offset = in.window_y_offset;
      latch_in.screen_scissor_tl_y = in.screen_scissor_tl_y;
      latch_in.screen_scissor_br_y = in.screen_scissor_br_y;
      const uint32_t matched_learned_hint =
          (learned_band_rows_hint != 0u &&
           in.msaa_samples == learned_band_rows_msaa &&
           in.surface_pitch == learned_band_rows_pitch)
              ? learned_band_rows_hint
              : 0u;
      latch_in.rt_allocated_height_hint = in.rt_allocated_height_hint
                                              ? in.rt_allocated_height_hint
                                              : matched_learned_hint;
      latch_in.is_multisampled = in.is_multisampled;
      latch_in.draw_scale_x = in.draw_scale_x;
      latch_in.draw_scale_y = in.draw_scale_y;
      latch_in.merged_height = in.merged_height;

      uint32_t latched = 0u;
      const BandLatchStatus st = TryLatchTilingBandRows(latch_in, latched);
      if (st == BandLatchStatus::kDefer) {
        if (in.window_y_offset == 0 && eff.tl_y == 0u &&
            eff.height >= in.merged_height) {
          saw_unlatched_band0_draw = true;
        }
        return out;
      }
      if (st == BandLatchStatus::kDisable) {
        merge_ok = false;
        out.status = DrawEvalStatus::kDisable;
        return out;
      }
      if (st == BandLatchStatus::kLatchedFromWindowOffset) {
        // Band 0 never latched a bounded scissor (so NoteTilingBandDraw never
        // ran with first_band = true). Cache the learned height + (msaa, pitch)
        // signature (P1-1) for the next sequence/frame when Band 0 actually
        // executed unbounded MSAA draws, and disable merge for this sequence so
        // frame 0 renders cleanly.
        if (saw_unlatched_band0_draw) {
          learned_band_rows_hint = latched;
          learned_band_rows_msaa = in.msaa_samples;
          learned_band_rows_pitch = in.surface_pitch;
        }
        merge_ok = false;
        out.status = DrawEvalStatus::kDisable;
        return out;
      }
      band_rows = latched;
      latched_from_hint = (st == BandLatchStatus::kLatchedFromRtHint);
      if (st == BandLatchStatus::kLatchedFromScissor) {
        learned_band_rows_hint = 0u;
        learned_band_rows_msaa = 0u;
        learned_band_rows_pitch = 0u;
      }
      latched_band0_select_mask = current_select;
      band0_vport_y_scale = in.vport_y_scale;
      band0_vport_y_offset = in.vport_y_offset;
    }

    // Empty clipped scissor writes zero pixels; defer so a draw culled in
    // Band 0 is never falsely skipped when visible in a later band.
    if (eff.height == 0u) {
      return out;
    }
    if (in.window_y_offset > 0) {
      return out;
    }

    uint32_t y_offset = 0u;
    if (in.window_y_offset < 0) {
      y_offset = static_cast<uint32_t>(-int64_t(in.window_y_offset));
      uses_window_y_offset = true;
    } else {
      // Optional viewport-Y shift fallback for titles that shift
      // PA_CL_VPORT_YOFFSET instead of PA_SC_WINDOW_OFFSET across bands.
      if (logical_band > 0 && !uses_window_y_offset &&
          !HasCommonBinBits(current_select, latched_band0_select_mask) &&
          std::isfinite(in.vport_y_scale) &&
          std::isfinite(band0_vport_y_scale) &&
          in.vport_y_scale == band0_vport_y_scale &&
          std::isfinite(in.vport_y_offset) &&
          std::isfinite(band0_vport_y_offset) &&
          band0_vport_y_offset > in.vport_y_offset) {
        const float diff = band0_vport_y_offset - in.vport_y_offset;
        if (diff >= float(kMinTilingBandRows) &&
            diff < float(in.merged_height)) {
          const uint32_t diff_u = static_cast<uint32_t>(diff);
          if (float(diff_u) == diff && (diff_u & 7u) == 0u) {
            y_offset = diff_u;
          }
        }
      }
      if (y_offset == 0u) {
        // Defer inter-band dummy (0,0)-(16,16) flush draws (e.g. Fable II sel=8
        // draw #0) and unbounded 8192x8192 aliased clear quads (e.g. GTA IV
        // sel=C/30 and AC1 sel=C draw #0) without polluting band 0 keys or
        // overwriting active_y_offset.
        if (eff.tl_y == 0u && eff.height < kMinTilingBandRows) {
          return out;
        }
        if (!latched_from_hint && eff.tl_y == 0u &&
            eff.height >= in.merged_height) {
          if (active_y_offset == 0u &&
              HasCommonBinBits(current_select, latched_band0_select_mask)) {
            out.deferred_kind = DeferredKind::kUnboundedBand0;
          } else if (!HasCommonBinBits(current_select,
                                       latched_band0_select_mask)) {
            out.deferred_kind = DeferredKind::kUnboundedLaterBand;
          }
          return out;
        }
        if (!uses_window_y_offset) {
          latched_band0_select_mask |= current_select;
        }
      }
    }

    if (!IsBandYOffsetInBounds(y_offset, band_rows, eff.tl_y, eff.height,
                               in.merged_height)) {
      merge_ok = false;
      out.status = DrawEvalStatus::kDisable;
      return out;
    }

    uint32_t phys_band = 0u;
    if (!FindOrInsertPhysicalBand(y_offset, phys_band)) {
      merge_ok = false;
      out.status = DrawEvalStatus::kDisable;
      return out;
    }

    // Always record the active band's Y offset BEFORE deduplication may skip
    // the draw, so IssueCopy() resolves Band 1/2 from the right rows even when
    // every scene draw in that band was skipped as kEarlierBand.
    if (y_offset > 0u || !uses_window_y_offset ||
        HasCommonBinBits(current_select, latched_band0_select_mask)) {
      active_physical_band = phys_band;
      active_y_offset = y_offset;
    }

    out.status = DrawEvalStatus::kParticipate;
    out.physical_band = phys_band;
    out.y_offset = y_offset;
    out.band_rows = band_rows;
    return out;
  }

  bool is_active() const { return logical_band >= 0 && !paused && merge_ok; }
  bool is_resolve_active() const { return logical_band >= 0 && merge_ok; }
};

// P0-2 / NR-forza: Determines whether an unmerged (non-participating)
// rasterizing draw actually covers the full merged band height
// [0, merged_height) and therefore wrote valid content to later bands' rows
// (e.g. Fable II R9 1120x720 Z-prepass). Effective scissor Y alone is
// insufficient because single-band clear quads (e.g. Forza Horizon D1092 with
// vport y in [0, 256)) leave PA_SC_WINDOW_SCISSOR / PA_SC_SCREEN_SCISSOR
// unbounded (>= 720 / 8192x8192) while DrawExtentEstimator::EstimateMaxY()
// bounds actual draw coverage to 256 rows (< 720). Marking such partial-height
// draws in TilingBandFullscreenRtTracker falsely suppresses
// ReplicateTilingBandRenderTargetRows on Band 0, leaving rows [band_rows, 720)
// uncleared across frames.
constexpr bool ShouldMarkUnmergedFullscreenWrite(
    uint32_t eff_scissor_tl_y, uint32_t eff_scissor_height,
    uint32_t estimated_draw_max_y,
    uint32_t merged_height = kMergedTilingBandsHeight) {
  return eff_scissor_tl_y == 0u && eff_scissor_height >= merged_height &&
         estimated_draw_max_y >= merged_height;
}

// P0-2: Fixed tracker of MSAA render target keys written by unmerged full-height
// draws (eff.tl_y == 0 && eff.height >= kMergedTilingBandsHeight &&
// estimated_draw_max_y >= kMergedTilingBandsHeight, e.g. Fable II R9 1120x720
// Z-prepass on depth@1008). Suppresses row replication in NoteTilingBandDraw()
// so [0, 144) does not overwrite real [576, 720) depth, while partial-height
// draws (< 720 estimated Y) never mark the RT and partial-height resolve clears
// (< 720) erase the key to preserve band replication (Forza Horizon 1/2).
struct TilingBandFullscreenRtTracker {
  std::array<uint32_t, kMaxFullscreenWrittenRts> keys{};
  uint32_t count = 0;

  void Reset() {
    keys.fill(0u);
    count = 0u;
  }

  bool Contains(uint32_t key) const {
    if (!key) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (keys[i] == key) {
        return true;
      }
    }
    return false;
  }

  void MarkWritten(uint32_t key) {
    if (!key || Contains(key)) {
      return;
    }
    if (count < kMaxFullscreenWrittenRts) {
      keys[count++] = key;
    } else {
      for (uint32_t i = 1; i < kMaxFullscreenWrittenRts; ++i) {
        keys[i - 1] = keys[i];
      }
      keys[kMaxFullscreenWrittenRts - 1] = key;
    }
  }

  void Erase(uint32_t key) {
    if (!key) {
      return;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (keys[i] == key) {
        keys[i] = keys[--count];
        keys[count] = 0u;
        return;
      }
    }
  }
};

// BUG-07: Tracks depth + all 4 color MRT render target keys for the current
// merged tiling band sequence (e.g. GTA IV's 3-MRT G-buffer + depth).
struct TilingBandTargetTracker {
  uint32_t depth_key = 0;
  std::array<uint32_t, kMaxColorRenderTargets> color_keys{};

  void Reset() {
    depth_key = 0;
    color_keys.fill(0u);
  }

  bool ContainsColorKey(uint32_t key) const {
    if (!key) {
      return false;
    }
    for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
      if (color_keys[i] == key) {
        return true;
      }
    }
    return false;
  }

  bool ContainsKey(uint32_t key) const {
    if (!key) {
      return false;
    }
    return key == depth_key || ContainsColorKey(key);
  }

  bool CanRecordColorKey(uint32_t key) const {
    if (!key || ContainsColorKey(key)) {
      return false;
    }
    for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
      if (color_keys[i] == 0u) {
        return true;
      }
    }
    return false;
  }

  bool TryRecordColorKey(uint32_t slot_hint, uint32_t key) {
    if (!key || ContainsColorKey(key)) {
      return false;
    }
    if (slot_hint < kMaxColorRenderTargets && color_keys[slot_hint] == 0u) {
      color_keys[slot_hint] = key;
      return true;
    }
    for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
      if (color_keys[i] == 0u) {
        color_keys[i] = key;
        return true;
      }
    }
    return false;
  }

  bool IsDrawingIntoTrackedTargets(
      uint32_t bound_depth_key,
      const std::array<uint32_t, kMaxColorRenderTargets>& bound_color_keys)
      const {
    if (bound_depth_key && bound_depth_key == depth_key) {
      return true;
    }
    for (uint32_t i = 0; i < kMaxColorRenderTargets; ++i) {
      if (bound_color_keys[i] && ContainsColorKey(bound_color_keys[i])) {
        return true;
      }
    }
    return false;
  }

  // Returns the EDRAM tile offset to subtract from the resolve source base for
  // |key| when resolving a later band at |resolve_rows|. |msaa_samples| uses
  // Xenos encoding (0 = 1x, 1 = 2x, 2 = 4x).
  uint32_t ComputeSourceTileOffset(
      uint32_t key, uint32_t resolve_rows, uint32_t msaa_samples,
      uint32_t pitch_tiles, uint32_t tile_height_samples = 16u,
      uint32_t merged_height = kMergedTilingBandsHeight) const {
    if (!resolve_rows || resolve_rows >= merged_height || !ContainsKey(key) ||
        !tile_height_samples) {
      return 0u;
    }
    const uint32_t sample_rows = resolve_rows << uint32_t(msaa_samples >= 1u);
    return (sample_rows / tile_height_samples) * pitch_tiles;
  }
};

}  // namespace tiling_bands
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_TILING_BAND_MERGE_LOGIC_H_
