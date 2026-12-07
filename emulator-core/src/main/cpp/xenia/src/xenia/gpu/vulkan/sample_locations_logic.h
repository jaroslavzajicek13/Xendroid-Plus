/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_VULKAN_SAMPLE_LOCATIONS_LOGIC_H_
#define XENIA_GPU_VULKAN_SAMPLE_LOCATIONS_LOGIC_H_

#include <cstdint>

namespace xe {
namespace gpu {
namespace vulkan {
namespace sample_locations {

// Pure C++20 helpers for BUG-21:
// 1. Xenos MSAA 2x/4x sample positions via VK_EXT_sample_locations (#1271),
//    with strict VUID capability gating for VK_KHR_dynamic_rendering and
//    mixed guest/internal pipelines inside a render pass.
// 2. Auto-fallback of depth_bias_shader_offset when VK_EXT_depth_bias_control
//    is unavailable and the current depth attachment is not D24_UNORM_S8_UINT.

// Xenos hardware sample positions in 1/16th-pixel signed offsets relative to
// pixel center (0.5, 0.5), +X right, +Y down (guest sample order: 2x is top
// then bottom; 4x is TL, TR, BL, BR).
inline constexpr int8_t kXenosSamplePositions2xSubpixel[2][2] = {
    {0, -4},
    {0, 4},
};
inline constexpr int8_t kXenosSamplePositions4xSubpixel[4][2] = {
    {-4, -4},
    {4, -4},
    {-4, 4},
    {4, 4},
};

struct SampleLocation2D {
  float x = 0.5f;
  float y = 0.5f;
};

struct SampleLocationsCapabilities {
  bool extension_enabled = false;
  // Require variableSampleLocations == VK_TRUE so guest pipelines
  // (sampleLocationsEnable = VK_TRUE) and internal pipelines (in-pass resolve,
  // clears, ownership transfers with sampleLocationsEnable = VK_FALSE) can
  // safely share VK_KHR_dynamic_rendering passes without
  // VkRenderPassSampleLocationsBeginInfoEXT or per-barrier sample location
  // pNext chains.
  bool variable_sample_locations = false;
  uint32_t sample_location_sample_counts = 0;  // VkSampleCountFlags bitmask.
  uint32_t max_grid_width = 0;
  uint32_t max_grid_height = 0;
  float coordinate_range_min = 0.0f;
  float coordinate_range_max = 0.0f;
  uint32_t sub_pixel_bits = 0;
};

inline constexpr bool IsSampleLocationsRangeValid(float range_min,
                                                  float range_max) {
  // NaN-safe ordering check plus ability to represent quarter-pixel 0.25/0.75.
  return (range_min <= range_max) && (range_min <= 0.25f) &&
         (range_max >= 0.75f);
}

// Device-level qualification checked during VulkanDevice initialization before
// keeping VK_EXT_sample_locations enabled.
inline constexpr bool AreDeviceSampleLocationsUsable(
    const SampleLocationsCapabilities& caps) {
  constexpr uint32_t kMsaa2xOr4xMask = (1u << 1) | (1u << 2);  // 2 | 4
  return caps.extension_enabled && caps.variable_sample_locations &&
         (caps.sample_location_sample_counts & kMsaa2xOr4xMask) != 0u &&
         caps.max_grid_width >= 1u && caps.max_grid_height >= 1u &&
         caps.sub_pixel_bits >= 2u &&
         IsSampleLocationsRangeValid(caps.coordinate_range_min,
                                     caps.coordinate_range_max);
}

// Per-pipeline / per-draw qualification. Explicitly disabled for 1x MSAA,
// single-sample rasterization mode (msaa_single_sample_storage), and FSI.
inline constexpr bool CanUseCustomSampleLocationsForSamples(
    const SampleLocationsCapabilities& caps, uint32_t rasterization_samples,
    bool edram_fragment_shader_interlock,
    bool msaa_single_sample_rasterization) {
  if (edram_fragment_shader_interlock || msaa_single_sample_rasterization) {
    return false;
  }
  if (rasterization_samples != 2u && rasterization_samples != 4u) {
    return false;
  }
  if (!caps.extension_enabled || !caps.variable_sample_locations) {
    return false;
  }
  if ((caps.sample_location_sample_counts & rasterization_samples) == 0u) {
    return false;
  }
  if (caps.max_grid_width < 1u || caps.max_grid_height < 1u ||
      caps.sub_pixel_bits < 2u) {
    return false;
  }
  return IsSampleLocationsRangeValid(caps.coordinate_range_min,
                                     caps.coordinate_range_max);
}

// Depth/stencil MSAA images used with sampleLocationsEnable = VK_TRUE must set
// VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT (VUID safety).
inline constexpr bool ShouldSetSampleLocationsCompatibleDepthFlag(
    const SampleLocationsCapabilities& caps, bool is_depth,
    uint32_t image_samples) {
  return is_depth &&
         CanUseCustomSampleLocationsForSamples(
             caps, image_samples,
             /*edram_fragment_shader_interlock=*/false,
             /*msaa_single_sample_rasterization=*/false);
}

inline constexpr float SubpixelOffsetToVulkanSampleCoord(int8_t subpixel_16th,
                                                         float range_min,
                                                         float range_max) {
  const float raw = 0.5f + static_cast<float>(subpixel_16th) * (1.0f / 16.0f);
  if (range_min <= range_max) {
    if (raw < range_min) {
      return range_min;
    }
    if (raw > range_max) {
      return range_max;
    }
  }
  return raw;
}

// Populates Vulkan host-sample-indexed locations (matching Xenia's
// GetD3D10SampleIndexForGuest2xMSAA convention so direct/in-pass resolves and
// EDRAM ownership transfers keep top/bottom sample mapping identical):
// - Native 2x MSAA (rasterization_samples == 2):
//     host sample 0 = guest sample 1 (bottom: {0, +4} -> {0.50, 0.75})
//     host sample 1 = guest sample 0 (top:    {0, -4} -> {0.50, 0.25})
// - Emulated 2x-as-4x MSAA (rasterization_samples == 4, emulated_2x_as_4x):
//     host sample 0 = guest sample 0 (top:    {0, -4} -> {0.50, 0.25})
//     host sample 3 = guest sample 1 (bottom: {0, +4} -> {0.50, 0.75})
//     masked-off samples 1 and 2 set to valid clamped coordinates inside pixel.
// - Native 4x MSAA (rasterization_samples == 4, !emulated_2x_as_4x):
//     host 0..3 = TL {-4,-4}, TR {+4,-4}, BL {-4,+4}, BR {+4,+4}
//     -> (0.25,0.25), (0.75,0.25), (0.25,0.75), (0.75,0.75).
// Returns sample count written (2 or 4), or 0 for unsupported counts (e.g. 1x).
inline constexpr uint32_t BuildXenosHostSampleLocations(
    uint32_t rasterization_samples, bool emulated_2x_as_4x, float range_min,
    float range_max, SampleLocation2D out_locations[4]) {
  auto map_pos = [&](const int8_t pos[2]) -> SampleLocation2D {
    return {SubpixelOffsetToVulkanSampleCoord(pos[0], range_min, range_max),
            SubpixelOffsetToVulkanSampleCoord(pos[1], range_min, range_max)};
  };
  if (rasterization_samples == 2u && !emulated_2x_as_4x) {
    // GetD3D10SampleIndexForGuest2xMSAA(0, true) == 1 (top), (1, true) == 0 (bottom).
    out_locations[0] = map_pos(kXenosSamplePositions2xSubpixel[1]);
    out_locations[1] = map_pos(kXenosSamplePositions2xSubpixel[0]);
    return 2u;
  }
  if (rasterization_samples == 4u && emulated_2x_as_4x) {
    // GetD3D10SampleIndexForGuest2xMSAA(0, false) == 0 (top), (1, false) == 3 (bottom).
    const SampleLocation2D top = map_pos(kXenosSamplePositions2xSubpixel[0]);
    const SampleLocation2D bottom = map_pos(kXenosSamplePositions2xSubpixel[1]);
    out_locations[0] = top;
    out_locations[1] = top;
    out_locations[2] = bottom;
    out_locations[3] = bottom;
    return 4u;
  }
  if (rasterization_samples == 4u) {
    for (uint32_t i = 0; i < 4u; ++i) {
      out_locations[i] = map_pos(kXenosSamplePositions4xSubpixel[i]);
    }
    return 4u;
  }
  return 0u;
}

// BUG-21: Automatic shader depth-bias fallback coherent with BUG-13.
// Enabled automatically when the device lacks VK_EXT_depth_bias_control AND
// the current depth attachment's host Vulkan format is NOT D24_UNORM_S8_UINT
// (e.g. D32_SFLOAT_S8_UINT where Vulkan polygon offset shrinks as 2^(e-23)).
inline constexpr bool ShouldForceDepthBiasShaderOffsetFallback(
    bool device_depth_bias_control, bool current_host_depth_is_unorm24) {
  return !device_depth_bias_control && !current_host_depth_is_unorm24;
}

}  // namespace sample_locations
}  // namespace vulkan
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_VULKAN_SAMPLE_LOCATIONS_LOGIC_H_
