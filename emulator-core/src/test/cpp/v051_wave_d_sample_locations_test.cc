// Pure C++20 unit & source-contract tests for v0.5.1 Wave D BUG-21:
// - VK_EXT_sample_locations (#1271): Xenos 2x/4x sample position mapping,
//   coordinate clamping, GetD3D10SampleIndexForGuest2xMSAA parity, VUID
//   capability gating (variableSampleLocations, sampleCounts, grid >= 1x1,
//   subPixelBits >= 2, off for 1x / msaa_single_sample_storage / FSI, depth
//   image compatible flag).
// - Automatic depth_bias_shader_offset fallback when !depthBiasControl and
//   host depth format != VK_FORMAT_D24_UNORM_S8_UINT (coherent with BUG-13).

#include "xenia/gpu/vulkan/sample_locations_logic.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace {

using namespace xe::gpu::vulkan::sample_locations;

std::string ReadFileText(const std::string& path) {
  std::ifstream ifs(path);
  assert(ifs.is_open() && "Failed to open source file for contract test");
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

SampleLocationsCapabilities MakeTurnipAdreno825Caps() {
  SampleLocationsCapabilities caps{};
  caps.extension_enabled = true;
  caps.variable_sample_locations = true;
  caps.sample_location_sample_counts = 1u | 2u | 4u;
  caps.max_grid_width = 1u;
  caps.max_grid_height = 1u;
  caps.coordinate_range_min = 0.0f;
  caps.coordinate_range_max = 0.9375f;  // 15/16
  caps.sub_pixel_bits = 4u;
  return caps;
}

void TestSamplePositionMapping() {
  // Check raw Xenos 1/16 subpixel offsets.
  static_assert(kXenosSamplePositions2xSubpixel[0][0] == 0 &&
                kXenosSamplePositions2xSubpixel[0][1] == -4);
  static_assert(kXenosSamplePositions2xSubpixel[1][0] == 0 &&
                kXenosSamplePositions2xSubpixel[1][1] == 4);
  static_assert(kXenosSamplePositions4xSubpixel[0][0] == -4 &&
                kXenosSamplePositions4xSubpixel[0][1] == -4);
  static_assert(kXenosSamplePositions4xSubpixel[1][0] == 4 &&
                kXenosSamplePositions4xSubpixel[1][1] == -4);
  static_assert(kXenosSamplePositions4xSubpixel[2][0] == -4 &&
                kXenosSamplePositions4xSubpixel[2][1] == 4);
  static_assert(kXenosSamplePositions4xSubpixel[3][0] == 4 &&
                kXenosSamplePositions4xSubpixel[3][1] == 4);

  // Native 2x MSAA: host sample 0 = guest sample 1 (bottom), host sample 1 =
  // guest sample 0 (top), matching GetD3D10SampleIndexForGuest2xMSAA(g, true).
  SampleLocation2D locs[4]{};
  assert(BuildXenosHostSampleLocations(2u, false, 0.0f, 0.9375f, locs) == 2u);
  assert(locs[0].x == 0.5f && locs[0].y == 0.75f);
  assert(locs[1].x == 0.5f && locs[1].y == 0.25f);

  // Emulated 2x-as-4x MSAA (sample mask 0b1001): host 0 = top, host 3 = bottom.
  assert(BuildXenosHostSampleLocations(4u, true, 0.0f, 0.9375f, locs) == 4u);
  assert(locs[0].x == 0.5f && locs[0].y == 0.25f);
  assert(locs[3].x == 0.5f && locs[3].y == 0.75f);
  // Masked-off slots stay strictly inside valid coordinate range.
  for (int i = 0; i < 4; ++i) {
    assert(locs[i].x >= 0.0f && locs[i].x <= 0.9375f);
    assert(locs[i].y >= 0.0f && locs[i].y <= 0.9375f);
  }

  // Native 4x MSAA: TL, TR, BL, BR.
  assert(BuildXenosHostSampleLocations(4u, false, 0.0f, 0.9375f, locs) == 4u);
  assert(locs[0].x == 0.25f && locs[0].y == 0.25f);
  assert(locs[1].x == 0.75f && locs[1].y == 0.25f);
  assert(locs[2].x == 0.25f && locs[2].y == 0.75f);
  assert(locs[3].x == 0.75f && locs[3].y == 0.75f);

  // 1x MSAA and invalid counts return 0.
  assert(BuildXenosHostSampleLocations(1u, false, 0.0f, 0.9375f, locs) == 0u);
  assert(BuildXenosHostSampleLocations(8u, false, 0.0f, 0.9375f, locs) == 0u);

  // Coordinate clamping to driver range.
  assert(SubpixelOffsetToVulkanSampleCoord(-8, 0.125f, 0.875f) == 0.125f);
  assert(SubpixelOffsetToVulkanSampleCoord(8, 0.125f, 0.875f) == 0.875f);
  assert(SubpixelOffsetToVulkanSampleCoord(0, 0.125f, 0.875f) == 0.5f);
}

void TestEligibilityAndVuidGates() {
  const SampleLocationsCapabilities good = MakeTurnipAdreno825Caps();
  assert(AreDeviceSampleLocationsUsable(good));
  assert(CanUseCustomSampleLocationsForSamples(good, 2u, false, false));
  assert(CanUseCustomSampleLocationsForSamples(good, 4u, false, false));
  // Off for 1x, FSI, and msaa_single_sample_rasterization().
  assert(!CanUseCustomSampleLocationsForSamples(good, 1u, false, false));
  assert(!CanUseCustomSampleLocationsForSamples(good, 2u, true, false));
  assert(!CanUseCustomSampleLocationsForSamples(good, 4u, false, true));

  // Depth image compatible flag set ONLY for MSAA depth images when usable.
  assert(ShouldSetSampleLocationsCompatibleDepthFlag(good, true, 2u));
  assert(ShouldSetSampleLocationsCompatibleDepthFlag(good, true, 4u));
  assert(!ShouldSetSampleLocationsCompatibleDepthFlag(good, true, 1u));
  assert(!ShouldSetSampleLocationsCompatibleDepthFlag(good, false, 2u));
  assert(!ShouldSetSampleLocationsCompatibleDepthFlag(good, false, 4u));

  // Missing extension -> transparent fallback.
  SampleLocationsCapabilities bad = good;
  bad.extension_enabled = false;
  assert(!AreDeviceSampleLocationsUsable(bad));
  assert(!CanUseCustomSampleLocationsForSamples(bad, 2u, false, false));
  assert(!ShouldSetSampleLocationsCompatibleDepthFlag(bad, true, 2u));

  // variableSampleLocations == false rejected for dynamic rendering VUID safety.
  bad = good;
  bad.variable_sample_locations = false;
  assert(!AreDeviceSampleLocationsUsable(bad));
  assert(!CanUseCustomSampleLocationsForSamples(bad, 4u, false, false));

  // Missing sample count bit (e.g. supports 4x only, not 2x).
  bad = good;
  bad.sample_location_sample_counts = 4u;
  assert(AreDeviceSampleLocationsUsable(bad));
  assert(!CanUseCustomSampleLocationsForSamples(bad, 2u, false, false));
  assert(CanUseCustomSampleLocationsForSamples(bad, 4u, false, false));

  // Grid size 0 rejected.
  bad = good;
  bad.max_grid_width = 0u;
  assert(!AreDeviceSampleLocationsUsable(bad));
  assert(!CanUseCustomSampleLocationsForSamples(bad, 2u, false, false));

  // Insufficient subpixel bits (< 2 cannot represent 0.25 / 0.75).
  bad = good;
  bad.sub_pixel_bits = 1u;
  assert(!AreDeviceSampleLocationsUsable(bad));
  assert(!CanUseCustomSampleLocationsForSamples(bad, 4u, false, false));

  // Coordinate range too narrow or NaN rejected.
  bad = good;
  bad.coordinate_range_max = 0.5f;
  assert(!AreDeviceSampleLocationsUsable(bad));
  bad = good;
  bad.coordinate_range_min = std::numeric_limits<float>::quiet_NaN();
  assert(!AreDeviceSampleLocationsUsable(bad));
}

void TestDepthBiasAutoFallback() {
  // No VK_EXT_depth_bias_control (Turnip Adreno 825):
  // - D32_SFLOAT_S8_UINT (kD24FS8, or Fable II kD24S8 fallback) -> auto ON!
  assert(ShouldForceDepthBiasShaderOffsetFallback(false, false));
  // - Native D24_UNORM_S8_UINT (pure kD24S8 post-BUG-13) -> OFF (HW exact).
  assert(!ShouldForceDepthBiasShaderOffsetFallback(false, true));
  // Device has VK_EXT_depth_bias_control -> OFF regardless of depth format.
  assert(!ShouldForceDepthBiasShaderOffsetFallback(true, false));
  assert(!ShouldForceDepthBiasShaderOffsetFallback(true, true));
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string dev_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/ui/vulkan/vulkan_device.cc");
  const std::string pipe_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_pipeline_cache.cc");
  const std::string rtc_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.cc");
  const std::string vcp_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_command_processor.cc");
  const std::string du_cc =
      ReadFileText(cpp_root + "/xenia/src/xenia/gpu/draw_util.cc");

  assert(dev_cc.find("EXT_sample_locations") != std::string::npos);
  assert(dev_cc.find("VkPhysicalDeviceSampleLocationsPropertiesEXT") !=
         std::string::npos);
  assert(dev_cc.find("VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME") !=
         std::string::npos);
  assert(pipe_cc.find("VkPipelineSampleLocationsStateCreateInfoEXT") !=
         std::string::npos);
  assert(pipe_cc.find("sample_locations_enabled") != std::string::npos);
  assert(rtc_cc.find(
             "VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT") !=
         std::string::npos);
  assert(vcp_cc.find("ShouldForceDepthBiasShaderOffsetFallback(") !=
         std::string::npos);
  assert(vcp_cc.find("CmdVkSetSampleLocationsEnableEXT(") != std::string::npos);
  assert(du_cc.find("kXenosSamplePositions2x") != std::string::npos);
  assert(du_cc.find("kXenosSamplePositions4x") != std::string::npos);
  assert(du_cc.find("!cvars::depth_bias_shader_offset && !force_unorm_fallback") !=
         std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestSamplePositionMapping();
  TestEligibilityAndVuidGates();
  TestDepthBiasAutoFallback();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_sample_locations_test: PASS\n");
  return 0;
}
