// Pure C++20 unit & source-contract tests for v0.5.1 Wave D BUG-13:
// Split D24S8 precision probe (passed_unorm24_24bit vs
// passed_bit_exact_aliasing) and kD24FS8 <-> kD24S8 aliasing protection.

#include "xenia/gpu/vulkan/d24s8_precision_probe.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace {

using namespace xe::gpu::vulkan;

std::string ReadFileText(const std::string& path) {
  std::ifstream ifs(path);
  assert(ifs.is_open() && "Failed to open source file for contract test");
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

void TestAdreno825PartialPass() {
  // Adreno 825: 4-bit fractional UNORM24 converter rounds 0x800000 -> 0x800001
  // (+0.5 ULP), while all 7 strictly unambiguous indices {0..4, 6..7} are exact.
  uint32_t words[kD24S8ProbeValueCount] = {};
  for (size_t i = 0; i < kD24S8ProbeValueCount; ++i) {
    // Include undefined upper stencil byte [31:24] to verify masking.
    words[i] = kD24S8ProbeValues[i] | (uint32_t(0xA0u + i) << 24);
  }
  words[kD24S8ProbeBitExactAliasingIndex] = 0x55800001u;

  D24S8PrecisionProbeResult res{};
  const bool all_exact =
      EvaluateD24S8ProbeReadbackSplit(words, kD24S8ProbeValueCount, &res);
  assert(!all_exact);
  assert(!res.passed());
  assert(res.is_precision_mismatch());
  assert(!res.is_api_error());
  assert(res.passed_unorm24_24bit);
  assert(!res.passed_bit_exact_aliasing);
  assert(res.first_mismatch_index == 5u);
  assert(res.expected_word == 0x800000u);
  assert(res.actual_word == 0x800001u);
}

void TestD16Failure() {
  // Complete D16-style truncation where both unambiguous indices and index 5 fail.
  uint32_t words_both_fail[kD24S8ProbeValueCount] = {};
  for (size_t i = 0; i < kD24S8ProbeValueCount; ++i) {
    words_both_fail[i] = (kD24S8ProbeValues[i] & 0xFFFF00u);
  }
  words_both_fail[kD24S8ProbeBitExactAliasingIndex] = 0x7F0000u;

  D24S8PrecisionProbeResult res{};
  assert(!EvaluateD24S8ProbeReadbackSplit(words_both_fail,
                                          kD24S8ProbeValueCount, &res));
  assert(!res.passed());
  assert(res.is_precision_mismatch());
  assert(!res.passed_unorm24_24bit);
  assert(!res.passed_bit_exact_aliasing);
  assert(res.first_mismatch_index == 0u);
  assert(res.expected_word == 0x000001u);
  assert(res.actual_word == 0x000000u);

  // D16 truncation that happens to preserve 0x800000 (upper 16 bits intact)
  // must STILL fail passed_unorm24_24bit and reject D24_UNORM_S8_UINT.
  uint32_t words_d16[kD24S8ProbeValueCount] = {};
  for (size_t i = 0; i < kD24S8ProbeValueCount; ++i) {
    words_d16[i] = kD24S8ProbeValues[i] & 0xFFFF00u;
  }
  assert(!EvaluateD24S8ProbeReadbackSplit(words_d16, kD24S8ProbeValueCount,
                                          &res));
  assert(!res.passed_unorm24_24bit);
  assert(res.passed_bit_exact_aliasing);
  assert(!ShouldUseDepthUnorm24VulkanFormat(
      res.passed_unorm24_24bit, res.passed_bit_exact_aliasing, true, false,
      false));

  // Null / short buffer rejected cleanly.
  assert(!EvaluateD24S8ProbeReadbackSplit(nullptr, kD24S8ProbeValueCount, &res));
  assert(!res.passed_unorm24_24bit && !res.passed_bit_exact_aliasing);
  assert(!EvaluateD24S8ProbeReadbackSplit(words_d16, 7u, &res));
  assert(!res.passed_unorm24_24bit && !res.passed_bit_exact_aliasing);
}

void TestAllExactPass() {
  uint32_t words[kD24S8ProbeValueCount] = {};
  for (size_t i = 0; i < kD24S8ProbeValueCount; ++i) {
    words[i] = kD24S8ProbeValues[i] | 0xFF000000u;
  }
  D24S8PrecisionProbeResult res{};
  assert(EvaluateD24S8ProbeReadbackSplit(words, kD24S8ProbeValueCount, &res));
  assert(res.passed());
  assert(!res.is_precision_mismatch());
  assert(!res.is_api_error());
  assert(res.passed_unorm24_24bit);
  assert(res.passed_bit_exact_aliasing);
}

void TestFormatPolicyAndAliasingGuard() {
  // Adreno 825 (passed_unorm24_24bit=true, passed_bit_exact_aliasing=false):
  // - Pure kD24S8 titles (GTA IV, AC1, GoW1) get 32-bit D24_UNORM_S8_UINT.
  assert(ShouldUseDepthUnorm24VulkanFormat(true, false, true, false, false));
  // - Fable II (depth_float24_convert_in_pixel_shader=true) keeps D32_SFLOAT_S8
  //   so the Y<50% blue-neon aliasing bug can never recur.
  assert(!ShouldUseDepthUnorm24VulkanFormat(true, false, true, true, false));
  // - Live kD24FS8 <-> kD24S8 aliasing fallback keeps D32_SFLOAT_S8.
  assert(!ShouldUseDepthUnorm24VulkanFormat(true, false, true, false, true));
  // - Explicit per-game override vulkan_depth_unorm24=false disables it.
  assert(!ShouldUseDepthUnorm24VulkanFormat(true, false, false, false, false));

  // D16 / API error: always D32_SFLOAT_S8.
  assert(!ShouldUseDepthUnorm24VulkanFormat(false, false, true, false, false));

  // Full 8/8 exact GPU: D24_UNORM_S8_UINT allowed even with float24 PS or alias.
  assert(ShouldUseDepthUnorm24VulkanFormat(true, true, true, true, true));
  assert(!ShouldUseDepthUnorm24VulkanFormat(true, true, false, false, false));

  // Cross-aliasing transfer detection.
  assert(IsDepthFormatCrossAliasingTransfer(true, 1u, true, 0u));
  assert(IsDepthFormatCrossAliasingTransfer(true, 0u, true, 1u));
  assert(!IsDepthFormatCrossAliasingTransfer(true, 0u, true, 0u));
  assert(!IsDepthFormatCrossAliasingTransfer(true, 1u, true, 1u));
  assert(!IsDepthFormatCrossAliasingTransfer(false, 1u, true, 0u));
  assert(!IsDepthFormatCrossAliasingTransfer(true, 1u, false, 0u));
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string vrtc_h = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.h");
  const std::string vrtc_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.cc");
  const std::string vcp_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_command_processor.cc");

  assert(vrtc_h.find("depth_unorm24_bit_exact_aliasing_supported_") !=
         std::string::npos);
  assert(vrtc_h.find("depth_unorm24_d24s8_format_locked_") !=
         std::string::npos);
  assert(vrtc_h.find("ShouldUseDepthUnorm24VulkanFormat(") !=
         std::string::npos);
  assert(vrtc_cc.find("passed_unorm24_24bit=") != std::string::npos);
  assert(vrtc_cc.find("passed_bit_exact_aliasing=") != std::string::npos);
  assert(vrtc_cc.find("IsDepthFormatCrossAliasingTransfer(") !=
         std::string::npos);
  assert(vcp_cc.find("passed_unorm24_24bit=") != std::string::npos);
  assert(vcp_cc.find("passed_bit_exact_aliasing=") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestAdreno825PartialPass();
  TestD16Failure();
  TestAllExactPass();
  TestFormatPolicyAndAliasingGuard();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_d24s8_probe_test: PASS\n");
  return 0;
}
