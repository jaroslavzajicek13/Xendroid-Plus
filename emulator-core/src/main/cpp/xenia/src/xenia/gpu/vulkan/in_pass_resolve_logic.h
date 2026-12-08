/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_VULKAN_IN_PASS_RESOLVE_LOGIC_H_
#define XENIA_GPU_VULKAN_IN_PASS_RESOLVE_LOGIC_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace xe {
namespace gpu {
namespace vulkan {
namespace resolve_opts {

// Pure C++20 decision helpers for in-pass resolve synchronization, resolve-dest
// coverage/matching, and single-sample MSAA rasterization (BUG-01..04, BUG-12).
// Kept header-only with zero Vulkan dependencies so host unit tests compile
// directly against the production logic under -Wall -Wextra -Werror.

constexpr bool IsTurnipDebugDelimiter(char c) {
  return c == ',' || c == ':' || c == ';' || c == ' ' || c == '\t' ||
         c == '\r' || c == '\n';
}

// Exact token match against Mesa/Turnip's TU_DEBUG string (e.g. "sysmem",
// "sysmem,flushall", "flushall, sysmem"). Avoids substring false positives such
// as "nosysmem", "no_sysmem", or "sysmem2", and honors Mesa's leading '-'
// negation override in left-to-right order (e.g. "sysmem,-sysmem" -> false).
constexpr bool ContainsTurnipDebugToken(const char* debug_str,
                                        const char* token) {
  if (!debug_str || !token || token[0] == '\0') {
    return false;
  }
  size_t token_len = 0;
  while (token[token_len] != '\0') {
    ++token_len;
  }
  bool active = false;
  const char* p = debug_str;
  while (*p != '\0') {
    while (*p != '\0' && IsTurnipDebugDelimiter(*p)) {
      ++p;
    }
    if (*p == '\0') {
      break;
    }
    const char* start = p;
    while (*p != '\0' && !IsTurnipDebugDelimiter(*p)) {
      ++p;
    }
    const char* cmp_start = start;
    size_t cmp_len = size_t(p - start);
    bool negated = false;
    if (cmp_len > 1 && cmp_start[0] == '-') {
      negated = true;
      ++cmp_start;
      --cmp_len;
    }
    if (cmp_len == token_len) {
      bool equal = true;
      for (size_t i = 0; i < token_len; ++i) {
        if (cmp_start[i] != token[i]) {
          equal = false;
          break;
        }
      }
      if (equal) {
        active = !negated;
      }
    }
  }
  return active;
}

constexpr bool IsTurnipSysmemActive(bool is_turnip_driver,
                                    const char* env_tu_debug,
                                    const char* cvar_turnip_debug) {
  if (!is_turnip_driver) {
    return false;
  }
  return ContainsTurnipDebugToken(env_tu_debug, "sysmem") ||
         ContainsTurnipDebugToken(cvar_turnip_debug, "sysmem");
}

// BUG-01: VK_EXT_rasterization_order_attachment_access requires BOTH writer
// (guest) pipelines and reader (in-pass resolve) pipelines to set
// VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT.
// Under Turnip TU_DEBUG=sysmem (bypass), color attachment writes land in CCU
// while subpassLoad() reads via UCHE, so explicit VK_DEPENDENCY_BY_REGION_BIT
// barriers are also mandatory.
constexpr bool ShouldEnableRasterizationOrderColorAccess(
    bool cvar_roaa, bool device_supports_roaa, bool guest_pipelines_enable_roaa,
    bool turnip_sysmem) {
  return cvar_roaa && device_supports_roaa && guest_pipelines_enable_roaa &&
         !turnip_sysmem;
}

// Monotonic non-zero render pass identifier (0 is reserved for "never bound").
constexpr uint64_t AdvanceRenderPassId(uint64_t current_pass_id) {
  const uint64_t next = current_pass_id + 1u;
  return next == 0u ? 1u : next;
}

// BUG-02: Per-texture WAR/WAW hazard state for promoted kResolveDestStorage
// images written via fragment imageStore inside dynamic rendering.
// Image memory barriers on non-attachment resources are illegal inside dynamic
// rendering, so:
//   - Any guest shader read (requested in RequestTextures, committed when the
//     draw executes in its active pass) or in-pass resolve imageStore marks the
//     texture as needing a pre-store barrier and stamps last_bound_pass_id.
//   - GetResolveDestStorageView refuses writes_texture while
//     needs_pre_store_barrier() is true OR last_bound_pass_id == current_pass_id.
//   - OnRenderPassEnded (outside the pass) emits a batched SHADER_READ|WRITE ->
//     FRAGMENT_SHADER(SHADER_WRITE) barrier for committed accesses and preserves
//     sample_draw_pending across pre-draw pass breaks (re-tagging to
//     next_pass_id so a draw that breaks the previous pass cannot lose its
//     in-pass read hazard tracking).
struct ResolveDestStoreHazardState {
  bool committed_needs_pre_store_barrier = false;
  bool sample_draw_pending = false;
  uint64_t last_bound_pass_id = 0;
  uint64_t last_access_submission = 0;

  constexpr bool needs_pre_store_barrier() const {
    return committed_needs_pre_store_barrier || sample_draw_pending;
  }

  constexpr bool CanInPassStore(uint64_t current_pass_id) const {
    return !committed_needs_pre_store_barrier && !sample_draw_pending &&
           last_bound_pass_id != current_pass_id;
  }

  constexpr void OnGuestShaderSampleRequested(uint64_t current_pass_id,
                                              uint64_t current_submission) {
    sample_draw_pending = true;
    last_bound_pass_id = current_pass_id;
    last_access_submission = current_submission;
  }

  constexpr void OnGuestDrawCommitted(uint64_t current_pass_id) {
    if (!sample_draw_pending) {
      return;
    }
    sample_draw_pending = false;
    committed_needs_pre_store_barrier = true;
    last_bound_pass_id = current_pass_id;
  }

  constexpr void OnInPassStore(uint64_t current_pass_id,
                               uint64_t current_submission) {
    committed_needs_pre_store_barrier = true;
    last_bound_pass_id = current_pass_id;
    last_access_submission = current_submission;
  }

  constexpr void OnExternalBarrierToResolveDestStorage() {
    committed_needs_pre_store_barrier = false;
  }

  constexpr void OnLeftResolveDestStorage() {
    committed_needs_pre_store_barrier = false;
    sample_draw_pending = false;
  }

  // Returns true if the caller must emit a GENERAL->GENERAL image memory
  // barrier from guest_shader_pipeline_stages_ (SHADER_READ|SHADER_WRITE) to
  // FRAGMENT_SHADER (SHADER_WRITE).
  constexpr bool OnRenderPassEnded(uint64_t next_pass_id,
                                   bool is_resolve_dest_storage) {
    bool emit_barrier = false;
    if (committed_needs_pre_store_barrier) {
      emit_barrier = is_resolve_dest_storage;
      committed_needs_pre_store_barrier = false;
    }
    if (sample_draw_pending) {
      if (is_resolve_dest_storage) {
        last_bound_pass_id = next_pass_id;
      } else {
        sample_draw_pending = false;
      }
    }
    return emit_barrier;
  }
};

// BUG-03: Chronological surface row coverage check over the resolve destination
// ring buffer. Unlike the buggy unordered loop that skipped wrote_texture == 0,
// any later overlapping overwrite that did not write into this texture
// (wrote_texture == 0, mismatched pitch/format/endian/array, newer frame, or a
// strip overwrite with unknown delta) subtracts or clears previously covered
// spans so stale texels from an earlier pass in the same frame are never served.
struct ResolveDestCoverageEntry {
  uint32_t base = 0;
  uint32_t extent_start = 0;
  uint32_t extent_length = 0;
  uint32_t pitch_div_32 = 0;
  uint32_t x0 = 0;
  uint32_t y0 = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t base_format = 0;
  uint32_t endian = 0;
  uint32_t is_array = 0;
  uint32_t wrote_texture = 0;
  uint64_t frame = 0;
};

template <size_t kHistory, typename GetEntryFn>
inline bool EvaluateResolveDestsCoverSurface(
    size_t next_index, uint32_t base, uint32_t size_bytes,
    uint32_t pitch_div_32, uint32_t width, uint32_t height,
    uint32_t base_format, uint32_t endian, uint64_t frame,
    GetEntryFn&& get_entry) {
  if (!width || !height || !size_bytes || endian >= 4u) {
    return false;
  }
  struct Span {
    uint32_t begin;
    uint32_t end;
  };
  struct SpanList {
    Span items[kHistory];
    size_t count = 0;

    void Clear() { count = 0; }

    bool Insert(uint32_t begin, uint32_t end) {
      if (begin >= end) {
        return true;
      }
      size_t i = 0;
      while (i < count && items[i].end < begin) {
        ++i;
      }
      uint32_t merged_begin = begin;
      uint32_t merged_end = end;
      size_t k = i;
      while (k < count && items[k].begin <= merged_end) {
        merged_begin = std::min(merged_begin, items[k].begin);
        merged_end = std::max(merged_end, items[k].end);
        ++k;
      }
      if (k > i) {
        items[i] = {merged_begin, merged_end};
        const size_t removed = k - i - 1;
        if (removed > 0) {
          for (size_t j = i + 1; j + removed < count; ++j) {
            items[j] = items[j + removed];
          }
          count -= removed;
        }
        return true;
      }
      if (count >= kHistory) {
        return false;
      }
      for (size_t j = count; j > i; --j) {
        items[j] = items[j - 1];
      }
      items[i] = {begin, end};
      ++count;
      return true;
    }

    void Subtract(uint32_t cut_begin, uint32_t cut_end) {
      if (cut_begin >= cut_end || !count) {
        return;
      }
      size_t i = 0;
      while (i < count) {
        if (items[i].end <= cut_begin) {
          ++i;
          continue;
        }
        if (items[i].begin >= cut_end) {
          break;
        }
        if (cut_begin <= items[i].begin && cut_end >= items[i].end) {
          for (size_t j = i; j + 1 < count; ++j) {
            items[j] = items[j + 1];
          }
          --count;
        } else if (cut_begin <= items[i].begin) {
          items[i].begin = cut_end;
          break;
        } else if (cut_end >= items[i].end) {
          items[i].end = cut_begin;
          ++i;
        } else {
          if (count >= kHistory) {
            count = 0;
            break;
          }
          for (size_t j = count; j > i + 1; --j) {
            items[j] = items[j - 1];
          }
          items[i + 1] = {cut_end, items[i].end};
          items[i].end = cut_begin;
          ++count;
          break;
        }
      }
    }

    bool Covers(uint32_t extent) const {
      return count == 1u && items[0].begin == 0u && items[0].end == extent;
    }
  };
  SpanList row_spans;
  SpanList col_spans;

  const uint64_t surf_begin = uint64_t(base);
  const uint64_t surf_end = surf_begin + uint64_t(size_bytes);

  // Iterate oldest-to-newest across the ring buffer.
  for (size_t step = 0; step < kHistory; ++step) {
    const size_t idx = (next_index + step) % kHistory;
    const ResolveDestCoverageEntry d = get_entry(idx);
    if (!d.width || !d.height || d.frame < frame) {
      continue;
    }
    bool overlaps = false;
    if (d.extent_length > 0u) {
      const uint64_t d_begin = uint64_t(d.extent_start);
      const uint64_t d_end = d_begin + uint64_t(d.extent_length);
      overlaps = d_begin < surf_end && d_end > surf_begin;
    } else {
      overlaps =
          uint64_t(d.base) >= surf_begin && uint64_t(d.base) < surf_end;
    }
    if (!overlaps) {
      continue;
    }
    const bool matches_surface =
        d.frame == frame && uint64_t(d.base) >= surf_begin &&
        uint64_t(d.base) < surf_end && d.pitch_div_32 == pitch_div_32 &&
        !d.is_array && d.base_format == base_format && d.endian < 4u &&
        d.endian == endian;
    if (d.wrote_texture != 0u && matches_surface) {
      if (static_cast<int32_t>(d.x0) < 0 || static_cast<int32_t>(d.y0) < 0) {
        continue;
      }
      const bool full_width = (d.x0 == 0u && d.width >= width);
      const bool full_height = (d.y0 == 0u && d.height >= height);
      if (full_width) {
        const uint32_t r_begin = std::min(d.y0, height);
        const uint32_t r_end = uint32_t(std::min<uint64_t>(
            uint64_t(d.y0) + uint64_t(d.height), uint64_t(height)));
        if (!row_spans.Insert(r_begin, r_end)) {
          row_spans.Clear();
        }
      }
      if (full_height && (d.base == base || d.x0 > 0u || full_width)) {
        const uint32_t c_begin = std::min(d.x0, width);
        const uint32_t c_end = uint32_t(std::min<uint64_t>(
            uint64_t(d.x0) + uint64_t(d.width), uint64_t(width)));
        if (!col_spans.Insert(c_begin, c_end)) {
          col_spans.Clear();
        }
      } else if (!full_width && d.base != base) {
        // A partial strip/column at a shifted base (with x0 == 0 for columns)
        // could have targeted a distinct promoted texture overlapping this
        // surface.
        row_spans.Clear();
        col_spans.Clear();
      }
    } else {
      // Any later overlapping resolve that did not store into this texture
      // invalidates the previously recorded coverage. Only a same-base,
      // structurally matching resolve has reliable texel coordinates (refused
      // strips leave dest_delta_x/y == 0).
      if (!matches_surface || d.base != base ||
          static_cast<int32_t>(d.x0) < 0 || static_cast<int32_t>(d.y0) < 0) {
        row_spans.Clear();
        col_spans.Clear();
      } else {
        const uint32_t r_begin = std::min(d.y0, height);
        const uint32_t r_end = uint32_t(std::min<uint64_t>(
            uint64_t(d.y0) + uint64_t(d.height), uint64_t(height)));
        row_spans.Subtract(r_begin, r_end);
        const uint32_t c_begin = std::min(d.x0, width);
        const uint32_t c_end = uint32_t(std::min<uint64_t>(
            uint64_t(d.x0) + uint64_t(d.width), uint64_t(width)));
        col_spans.Subtract(c_begin, c_end);
      }
    }
  }
  return row_spans.Covers(height) || col_spans.Covers(width);
}

// BUG-04: Strict pitch / base-format / endian candidate filtering mirroring
// GetResolveDestStorageViewForCompute.
constexpr bool MatchesInPassResolveDestCandidate(
    uint32_t resolve_base, uint32_t resolve_pitch_div_32,
    uint32_t resolve_base_format, uint32_t resolve_endian,
    uint32_t texture_base, uint32_t texture_size_bytes,
    uint32_t texture_pitch_div_32, uint32_t texture_format,
    uint32_t texture_endian) {
  if (resolve_endian >= 4u || texture_size_bytes == 0u) {
    return false;
  }
  if (resolve_base < texture_base ||
      uint64_t(resolve_base) >=
          uint64_t(texture_base) + uint64_t(texture_size_bytes)) {
    return false;
  }
  return texture_pitch_div_32 == resolve_pitch_div_32 &&
         texture_format == resolve_base_format &&
         texture_endian == resolve_endian;
}

struct InPassResolveDestValidation {
  bool pitch_bad = false;
  bool format_bad = false;
  bool endian_bad = false;
  bool bounds_bad = false;

  constexpr bool ok() const {
    return !pitch_bad && !format_bad && !endian_bad && !bounds_bad;
  }
};

constexpr InPassResolveDestValidation ValidateInPassResolveDestMatch(
    uint32_t resolve_pitch_div_32, uint32_t resolve_base_format,
    uint32_t resolve_endian, bool format_is_expanded_10_11_11,
    int32_t dest_origin_x, int32_t dest_origin_y, uint32_t texture_width,
    uint32_t texture_height, uint32_t texture_pitch_div_32,
    uint32_t texture_format, uint32_t texture_endian) {
  InPassResolveDestValidation v{};
  v.pitch_bad = (texture_pitch_div_32 != resolve_pitch_div_32);
  v.format_bad =
      (texture_format != resolve_base_format) || format_is_expanded_10_11_11;
  v.endian_bad = (resolve_endian >= 4u) || (texture_endian != resolve_endian);
  v.bounds_bad = (dest_origin_x < 0) || (dest_origin_y < 0) ||
                 (uint32_t(dest_origin_x) >= texture_width) ||
                 (uint32_t(dest_origin_y) >= texture_height);
  return v;
}

// BUG-12: Align pipeline/shader-object rasterizationSamples, sample mask, and
// sample-rate shading eligibility with msaa_single_sample_rasterization().
// Encoding matches xenos::MsaaSamples: 0 = k1X, 1 = k2X, 2 = k4X.
struct MultisampleRasterizationConfig {
  uint32_t effective_host_msaa = 0u;
  uint32_t rasterization_samples = 1u;
  bool use_sample_mask = false;
  uint32_t sample_mask = 0xFFFFFFFFu;
  bool allow_sample_shading = false;
};

constexpr MultisampleRasterizationConfig ResolveMultisampleRasterizationConfig(
    uint32_t render_pass_host_msaa, bool msaa_single_sample_rasterization,
    bool msaa_2x_supported) {
  constexpr uint32_t kMsaa1XLocal = 0u;
  constexpr uint32_t kMsaa2XLocal = 1u;
  constexpr uint32_t kMsaa4XLocal = 2u;
  MultisampleRasterizationConfig cfg{};
  cfg.effective_host_msaa =
      msaa_single_sample_rasterization ? kMsaa1XLocal : render_pass_host_msaa;
  if (cfg.effective_host_msaa == kMsaa2XLocal && !msaa_2x_supported) {
    cfg.rasterization_samples = 4u;
    cfg.use_sample_mask = true;
    cfg.sample_mask = 0b1001u;
    cfg.allow_sample_shading = true;
  } else {
    const uint32_t clamped = cfg.effective_host_msaa <= kMsaa4XLocal
                                 ? cfg.effective_host_msaa
                                 : kMsaa1XLocal;
    cfg.rasterization_samples = uint32_t(1u) << clamped;
    cfg.use_sample_mask = false;
    cfg.sample_mask = 0xFFFFFFFFu;
    cfg.allow_sample_shading = (cfg.rasterization_samples > 1u);
  }
  return cfg;
}

// Post-HW IP-gta4 fix: TryInPassResolveCopy reads from the active dynamic
// rendering pass's color attachments using last_update_render_pass_key() and
// last_update_accumulated_render_targets(). It is ONLY valid when the currently
// open pass is that guest dynamic rendering pass — never inside a standalone
// 1-attachment transfer/resolve-clear pass (left open by
// PerformTransfersAndResolveClears() / FlushDeferredResolveClearForTarget()
// after a prior resolve with color_clear_enable=1, e.g. GTA IV R13->R14 /
// R18->R19 / R23->R24), a legacy VkRenderPass, a different framebuffer, or a
// 1x1 minimal rasterizer-discard pass.
enum class InPassRenderPassState {
  kReady,
  kNoPassOpen,
  kNotDynamicRendering,
  kTransferPassOpen,
  kFramebufferMismatch,
  kMinimalRasterizerDiscardPass,
};

constexpr InPassRenderPassState EvaluateInPassActiveRenderPass(
    bool in_render_pass, bool is_dynamic_rendering_pass,
    bool is_transfer_pass, bool framebuffer_matches_guest_pass,
    bool is_minimal_rasterizer_discard_pass) {
  if (!in_render_pass) {
    return InPassRenderPassState::kNoPassOpen;
  }
  if (!is_dynamic_rendering_pass) {
    return InPassRenderPassState::kNotDynamicRendering;
  }
  if (is_transfer_pass) {
    return InPassRenderPassState::kTransferPassOpen;
  }
  if (!framebuffer_matches_guest_pass) {
    return InPassRenderPassState::kFramebufferMismatch;
  }
  if (is_minimal_rasterizer_discard_pass) {
    return InPassRenderPassState::kMinimalRasterizerDiscardPass;
  }
  return InPassRenderPassState::kReady;
}

// BUG-14: Depth resolve (k_24_8 / k_24_8_FLOAT) -> k_8_8_8_8 texture aliasing
// helper shared by ShouldPromoteToResolveDest() and unit tests.
constexpr bool IsDepthTo8888ResolveAlias(bool allow_depth_to_8888,
                                         uint32_t texture_format,
                                         uint32_t resolve_base_format,
                                         uint32_t format_8_8_8_8,
                                         uint32_t format_24_8,
                                         uint32_t format_24_8_float) {
  return allow_depth_to_8888 && texture_format == format_8_8_8_8 &&
         (resolve_base_format == format_24_8 ||
          resolve_base_format == format_24_8_float);
}

constexpr bool MatchesResolveDestPromotionFormat(
    uint32_t texture_format, uint32_t resolve_base_format,
    bool allow_depth_to_8888, bool has_exact_depth_promoted_at_base,
    uint32_t format_8_8_8_8, uint32_t format_24_8, uint32_t format_24_8_float) {
  if (texture_format == resolve_base_format) {
    return true;
  }
  if (has_exact_depth_promoted_at_base) {
    return false;
  }
  return IsDepthTo8888ResolveAlias(allow_depth_to_8888, texture_format,
                                   resolve_base_format, format_8_8_8_8,
                                   format_24_8, format_24_8_float);
}

// BUG-14: Deterministic candidate tie-breaking for
// GetResolveDestStorageViewForCompute(). An exact format match ALWAYS takes
// precedence over a depth -> k_8_8_8_8 alias so promoting k_8_8_8_8 (e.g. when
// AC1 1D990000 or GTA IV 049E8000 holds both k_24_8_FLOAT and k_8_8_8_8 at the
// same base, or an aliased k_8_8_8_8 at a strip base) never shadows or steals
// stores from the exact-format promoted depth texture regardless of
// unordered_multimap bucket order.
constexpr bool ShouldPreferComputeResolveDestCandidate(
    bool has_best, uint32_t best_base, bool best_exact_format,
    uint32_t cand_base, bool cand_exact_format) {
  if (!has_best) {
    return true;
  }
  if (cand_exact_format != best_exact_format) {
    return cand_exact_format;
  }
  return cand_base > best_base;
}

// BUG-15: 64bpp resolve-dest promotion gating. Allows promoting 64bpp uint
// aliases (R32G32_UINT) when a store path that can actually write 64bpp is
// enabled (direct host compute 64bpp store or in-pass resolve to texture),
// avoiding asymmetric loss of UBWC/AFBC when neither path is active.
constexpr bool ShouldPromote64bppResolveDest(
    bool is_64bpb_load_shader, bool is_r11g11b10_load_shader,
    bool is_rgba16_unorm, bool direct_host_64bpp_store_enabled,
    bool in_pass_64bpp_store_enabled) {
  if (is_rgba16_unorm && is_r11g11b10_load_shader) {
    return direct_host_64bpp_store_enabled;
  }
  if (!is_64bpb_load_shader) {
    return false;
  }
  return direct_host_64bpp_store_enabled || in_pass_64bpp_store_enabled;
}

// BUG-15: Bounded merged-interval coverage tracker for EndResolveStoreRangeWrite.
// Handles both monotonic top-to-bottom / left-to-right strips (RoF 560x720 +
// 528x720) and out-of-order cascades (AC1 4096x1024 4x1024x1024 shadow atlas).
template <size_t kMaxSpans = 8>
struct StoreAxisCoverage {
  struct Span {
    uint32_t begin = 0;
    uint32_t end = 0;
  };
  Span spans[kMaxSpans]{};
  uint32_t count = 0;

  constexpr void Clear() { count = 0; }
  constexpr bool Any() const { return count > 0u; }

  constexpr uint32_t CoveredPrefix() const {
    return (count > 0u && spans[0].begin == 0u) ? spans[0].end : 0u;
  }

  constexpr bool IsFullyCovered(uint32_t extent) const {
    return extent > 0u && count == 1u && spans[0].begin == 0u &&
           spans[0].end >= extent;
  }

  constexpr bool Insert(int32_t origin, uint32_t length, uint32_t limit) {
    if (!length || !limit) {
      return false;
    }
    const int64_t raw_end = int64_t(origin) + int64_t(length);
    if (raw_end <= 0 || int64_t(origin) >= int64_t(limit)) {
      return false;
    }
    const uint32_t begin = origin <= 0 ? 0u : uint32_t(origin);
    const uint32_t end =
        uint32_t(std::min<int64_t>(raw_end, int64_t(limit)));
    if (begin >= end) {
      return false;
    }
    uint32_t i = 0;
    while (i < count && spans[i].end < begin) {
      ++i;
    }
    uint32_t merged_begin = begin;
    uint32_t merged_end = end;
    uint32_t k = i;
    while (k < count && spans[k].begin <= merged_end) {
      merged_begin = std::min(merged_begin, spans[k].begin);
      merged_end = std::max(merged_end, spans[k].end);
      ++k;
    }
    if (k > i) {
      spans[i] = {merged_begin, merged_end};
      const uint32_t removed = k - i - 1u;
      if (removed > 0u) {
        for (uint32_t j = i + 1u; j + removed < count; ++j) {
          spans[j] = spans[j + removed];
        }
        count -= removed;
      }
      return true;
    }
    if (count >= kMaxSpans) {
      return false;
    }
    for (uint32_t j = count; j > i; --j) {
      spans[j] = spans[j - 1u];
    }
    spans[i] = {begin, end};
    ++count;
    return true;
  }
};

struct StoreRectCoverage {
  StoreAxisCoverage<8> rows{};
  StoreAxisCoverage<8> cols{};

  constexpr void Clear() {
    rows.Clear();
    cols.Clear();
  }

  constexpr bool Any() const { return rows.Any() || cols.Any(); }

  constexpr bool IsFullyCovered(uint32_t tex_width, uint32_t tex_height) const {
    return rows.IsFullyCovered(tex_height) || cols.IsFullyCovered(tex_width);
  }

  // Records a stored rectangle into full-width row spans and/or full-height
  // column spans. Returns true if the texture slice is now fully covered.
  constexpr bool RecordRect(int32_t x0, int32_t y0, uint32_t rect_width,
                            uint32_t rect_height, uint32_t tex_width,
                            uint32_t tex_height) {
    if (!rect_width || !rect_height || !tex_width || !tex_height) {
      return false;
    }
    if (x0 <= 0 && int64_t(x0) + int64_t(rect_width) >= int64_t(tex_width)) {
      rows.Insert(y0, rect_height, tex_height);
    }
    if (y0 <= 0 && int64_t(y0) + int64_t(rect_height) >= int64_t(tex_height)) {
      cols.Insert(x0, rect_width, tex_width);
    }
    return IsFullyCovered(tex_width, tex_height);
  }
};

// BUG-15: 2D array (k2DOrStacked, not 3D/cube) shadow map slice promotion and
// exact base_delta == slice * slice_bytes matching (RoF 1024x1024 x 2).
// Rejects GoW3-style multi-slice stacked resolves (e.g. 16x512 into 16x16 x 16)
// by requiring resolve_y0 + resolve_height <= tex_height and !resolve_is_array.
constexpr uint32_t kMaxPromotedResolveDestArrayLayers = 32u;

constexpr bool CanPromoteResolveDestDimension(bool is_2d_or_stacked,
                                              uint32_t array_layers,
                                              bool resolve_is_array,
                                              uint32_t resolve_y0,
                                              uint32_t resolve_height,
                                              uint32_t tex_height) {
  if (!is_2d_or_stacked || resolve_is_array || array_layers == 0u) {
    return false;
  }
  if (array_layers == 1u) {
    return true;
  }
  if (array_layers > kMaxPromotedResolveDestArrayLayers || tex_height == 0u) {
    return false;
  }
  return uint64_t(resolve_y0) + uint64_t(resolve_height) <=
         uint64_t(tex_height);
}

constexpr bool MatchResolveDest2DArraySlice(uint32_t base_delta,
                                            uint32_t slice_bytes,
                                            uint32_t array_layers,
                                            uint32_t& slice_out) {
  slice_out = 0u;
  if (array_layers <= 1u || slice_bytes == 0u) {
    return false;
  }
  if ((base_delta % slice_bytes) != 0u) {
    return false;
  }
  const uint32_t slice = base_delta / slice_bytes;
  if (slice >= array_layers) {
    return false;
  }
  slice_out = slice;
  return true;
}

}  // namespace resolve_opts
}  // namespace vulkan
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_VULKAN_IN_PASS_RESOLVE_LOGIC_H_
