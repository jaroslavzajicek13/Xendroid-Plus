/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_DRAW_REPLACES_AREA_LOGIC_H_
#define XENIA_GPU_DRAW_REPLACES_AREA_LOGIC_H_

#include <cstdint>

namespace xe {
namespace gpu {
namespace draw_replace {

constexpr uint32_t kMaxColorRenderTargets = 4;

// Bitmask of depth/stencil aspects unconditionally overwritten by a draw
// wherever a rectangle covers destination pixels (BUG-22).
constexpr uint8_t kDepthReplaceNone = 0;
constexpr uint8_t kDepthReplaceDepthBit = 1u << 0;
constexpr uint8_t kDepthReplaceStencilBit = 1u << 1;
constexpr uint8_t kDepthReplaceBothBits =
    kDepthReplaceDepthBit | kDepthReplaceStencilBit;

// Common fragment-rejection state shared by color and depth/stencil overwrite
// checks. Alpha test and alpha-to-coverage only apply when a pixel shader is
// bound.
struct DrawReplaceCommonState {
  bool pixel_shader_kills = false;
  bool has_pixel_shader = false;
  bool alpha_test_enable = false;
  bool alpha_func_is_always = true;
  bool alpha_to_mask_enable = false;
};

constexpr bool CanDrawUnconditionallyReplacePixels(
    const DrawReplaceCommonState& common) {
  if (common.pixel_shader_kills) {
    return false;
  }
  if (common.has_pixel_shader &&
      ((common.alpha_test_enable && !common.alpha_func_is_always) ||
       common.alpha_to_mask_enable)) {
    return false;
  }
  return true;
}

// Normalized depth/stencil output-merger state for evaluating which aspects of
// a depth-stencil render target are unconditionally replaced by a draw.
struct DepthStencilReplaceState {
  bool z_enable = false;
  bool z_write_enable = false;
  bool zfunc_is_always = false;
  bool stencil_enable = false;
  bool stencilfunc_is_always = false;
  bool stencilzpass_is_replace = false;
  bool stencilzfail_is_replace = false;
  uint8_t stencil_write_mask = 0;
  bool backface_enable = false;
  bool stencilfunc_bf_is_always = false;
  bool stencilzpass_bf_is_replace = false;
  bool stencilzfail_bf_is_replace = false;
  uint8_t stencil_write_mask_bf = 0;
};

// Returns a bitmask of kDepthReplaceDepthBit / kDepthReplaceStencilBit.
// Hardware order: stencil test runs before depth test, so depth is only
// unconditionally overwritten when stencil cannot fail. Conversely, stencil is
// unconditionally overwritten when stencil always passes with write mask 0xFF
// and replaces on depth pass (and on depth fail if depth test can fail).
constexpr uint8_t EvaluateDepthStencilReplaceAspects(
    const DrawReplaceCommonState& common, const DepthStencilReplaceState& ds) {
  if (!CanDrawUnconditionallyReplacePixels(common)) {
    return kDepthReplaceNone;
  }
  uint8_t aspects = kDepthReplaceNone;
  const bool stencil_always_passes =
      !ds.stencil_enable ||
      (ds.stencilfunc_is_always &&
       (!ds.backface_enable || ds.stencilfunc_bf_is_always));
  if (ds.z_enable && ds.z_write_enable && ds.zfunc_is_always &&
      stencil_always_passes) {
    aspects |= kDepthReplaceDepthBit;
  }
  if (ds.stencil_enable) {
    const bool depth_always_passes = !ds.z_enable || ds.zfunc_is_always;
    const bool front_replaces =
        ds.stencilfunc_is_always && ds.stencil_write_mask == 0xFFu &&
        ds.stencilzpass_is_replace &&
        (depth_always_passes || ds.stencilzfail_is_replace);
    const bool back_replaces =
        !ds.backface_enable ||
        (ds.stencilfunc_bf_is_always && ds.stencil_write_mask_bf == 0xFFu &&
         ds.stencilzpass_bf_is_replace &&
         (depth_always_passes || ds.stencilzfail_bf_is_replace));
    if (front_replaces && back_replaces) {
      aspects |= kDepthReplaceStencilBit;
    }
  }
  return aspects;
}

// Per-MRT color write mask and blend state.
struct ColorReplaceState {
  uint32_t normalized_color_mask = 0;
  uint32_t color_rt_index = 0;
  bool color_srcblend_is_one = false;
  bool color_destblend_is_zero = false;
  bool color_comb_is_add = false;
  bool alpha_srcblend_is_one = false;
  bool alpha_destblend_is_zero = false;
  bool alpha_comb_is_add = false;
};

constexpr bool DoesDrawReplaceColorTarget(const DrawReplaceCommonState& common,
                                          const ColorReplaceState& color) {
  if (!CanDrawUnconditionallyReplacePixels(common)) {
    return false;
  }
  if (color.color_rt_index >= kMaxColorRenderTargets) {
    return false;
  }
  if (((color.normalized_color_mask >> (color.color_rt_index * 4u)) & 0xFu) !=
      0xFu) {
    return false;
  }
  return color.color_srcblend_is_one && color.color_destblend_is_zero &&
         color.color_comb_is_add && color.alpha_srcblend_is_one &&
         color.alpha_destblend_is_zero && color.alpha_comb_is_add;
}

// Action for an EDRAM depth-stencil ownership transfer fully covered by a draw.
enum class DepthTransferSkipAction : uint8_t {
  kKeepBoth = 0,
  kSkipAll,
  kSkipDepthKeepStencil,
  kSkipStencilKeepDepth,
};

constexpr DepthTransferSkipAction DecideDepthTransferSkipAction(
    uint8_t replaced_aspects, bool rect_fully_covered,
    bool backend_supports_stencil_only, bool backend_supports_depth_only,
    bool source_and_dest_stencil_known_zero) {
  if (!rect_fully_covered) {
    return DepthTransferSkipAction::kKeepBoth;
  }
  if ((replaced_aspects & kDepthReplaceBothBits) == kDepthReplaceBothBits) {
    return DepthTransferSkipAction::kSkipAll;
  }
  if (replaced_aspects == kDepthReplaceDepthBit) {
    if (source_and_dest_stencil_known_zero) {
      return DepthTransferSkipAction::kSkipAll;
    }
    if (backend_supports_stencil_only) {
      return DepthTransferSkipAction::kSkipDepthKeepStencil;
    }
    return DepthTransferSkipAction::kKeepBoth;
  }
  if (replaced_aspects == kDepthReplaceStencilBit) {
    if (backend_supports_depth_only) {
      return DepthTransferSkipAction::kSkipStencilKeepDepth;
    }
    return DepthTransferSkipAction::kKeepBoth;
  }
  return DepthTransferSkipAction::kKeepBoth;
}

// Whether a 4x MSAA draw eligible for RewriteMsaa4xSurfaceInfoForDraw should
// keep vertical samples and render directly into the owning 2x MSAA surface
// (twice as wide, same height) instead of round-tripping 2x -> 1x -> 2x.
// Covers both the explicit vulkan_samples_as_pixels_2x toggle and provable
// D3D9 4x-quad clear draws (e.g. RoF 560x720 / 480x720 7e3+D24FS8, GTA IV
// 1280x256 / 1280x208 D24FS8).
constexpr bool ShouldKeepVerticalSamplesFor4xDraw(
    bool cvar_samples_as_pixels_2x, bool is_coarse_ps,
    bool is_single_rect_clear, bool all_bound_bases_owned_by_2x_same_pitch) {
  if (is_coarse_ps || !all_bound_bases_owned_by_2x_same_pitch) {
    return false;
  }
  return cvar_samples_as_pixels_2x || is_single_rect_clear;
}

}  // namespace draw_replace
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_DRAW_REPLACES_AREA_LOGIC_H_
