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
  Span spans[kHistory];
  size_t span_count = 0;

  auto insert_span = [&](uint32_t begin, uint32_t end) -> bool {
    if (begin >= end) {
      return true;
    }
    size_t i = 0;
    while (i < span_count && spans[i].end < begin) {
      ++i;
    }
    uint32_t merged_begin = begin;
    uint32_t merged_end = end;
    size_t k = i;
    while (k < span_count && spans[k].begin <= merged_end) {
      merged_begin = std::min(merged_begin, spans[k].begin);
      merged_end = std::max(merged_end, spans[k].end);
      ++k;
    }
    if (k > i) {
      spans[i] = {merged_begin, merged_end};
      const size_t removed = k - i - 1;
      if (removed > 0) {
        for (size_t j = i + 1; j + removed < span_count; ++j) {
          spans[j] = spans[j + removed];
        }
        span_count -= removed;
      }
      return true;
    }
    if (span_count >= kHistory) {
      return false;
    }
    for (size_t j = span_count; j > i; --j) {
      spans[j] = spans[j - 1];
    }
    spans[i] = {begin, end};
    ++span_count;
    return true;
  };

  auto subtract_span = [&](uint32_t cut_begin, uint32_t cut_end) {
    if (cut_begin >= cut_end || !span_count) {
      return;
    }
    size_t i = 0;
    while (i < span_count) {
      if (spans[i].end <= cut_begin) {
        ++i;
        continue;
      }
      if (spans[i].begin >= cut_end) {
        break;
      }
      if (cut_begin <= spans[i].begin && cut_end >= spans[i].end) {
        for (size_t j = i; j + 1 < span_count; ++j) {
          spans[j] = spans[j + 1];
        }
        --span_count;
      } else if (cut_begin <= spans[i].begin) {
        spans[i].begin = cut_end;
        break;
      } else if (cut_end >= spans[i].end) {
        spans[i].end = cut_begin;
        ++i;
      } else {
        if (span_count >= kHistory) {
          span_count = 0;
          break;
        }
        for (size_t j = span_count; j > i + 1; --j) {
          spans[j] = spans[j - 1];
        }
        spans[i + 1] = {cut_end, spans[i].end};
        spans[i].end = cut_begin;
        ++span_count;
        break;
      }
    }
  };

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
      if (static_cast<int32_t>(d.y0) < 0) {
        continue;
      }
      if (d.x0 == 0u && d.width >= width) {
        const uint32_t s_begin = std::min(d.y0, height);
        const uint32_t s_end = uint32_t(std::min<uint64_t>(
            uint64_t(d.y0) + uint64_t(d.height), uint64_t(height)));
        if (!insert_span(s_begin, s_end)) {
          return false;
        }
      } else if (d.base != base) {
        // A partial-width strip at a shifted base could have targeted a
        // distinct promoted texture overlapping this surface.
        span_count = 0;
      }
    } else {
      // Any later overlapping resolve that did not store into this texture
      // invalidates the previously recorded coverage. Only a same-base,
      // structurally matching resolve has reliable row coordinates (refused
      // strips leave dest_delta_y == 0).
      if (!matches_surface || d.base != base ||
          static_cast<int32_t>(d.y0) < 0) {
        span_count = 0;
      } else {
        const uint32_t s_begin = std::min(d.y0, height);
        const uint32_t s_end = uint32_t(std::min<uint64_t>(
            uint64_t(d.y0) + uint64_t(d.height), uint64_t(height)));
        subtract_span(s_begin, s_end);
      }
    }
  }
  return span_count == 1u && spans[0].begin == 0u && spans[0].end == height;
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

}  // namespace resolve_opts
}  // namespace vulkan
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_VULKAN_IN_PASS_RESOLVE_LOGIC_H_
