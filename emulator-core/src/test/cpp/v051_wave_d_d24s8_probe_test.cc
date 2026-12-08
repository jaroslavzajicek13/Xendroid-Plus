// Pure C++20 unit & source-contract tests for v0.5.1 Wave D BUG-13:
// Split D24S8 precision probe (passed_unorm24_24bit vs
// passed_bit_exact_aliasing) and kD24FS8 <-> kD24S8 aliasing protection.

#include "xenia/gpu/vulkan/d24s8_precision_probe.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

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

  // Cross-aliasing transfer detection (kD24FS8 <-> kD24S8).
  assert(IsDepthFormatCrossAliasingTransfer(true, 1u, true, 0u));
  assert(IsDepthFormatCrossAliasingTransfer(true, 0u, true, 1u));
  assert(!IsDepthFormatCrossAliasingTransfer(true, 0u, true, 0u));
  assert(!IsDepthFormatCrossAliasingTransfer(true, 1u, true, 1u));
  assert(!IsDepthFormatCrossAliasingTransfer(false, 1u, true, 0u));
  assert(!IsDepthFormatCrossAliasingTransfer(true, 1u, false, 0u));

  // P1-7: Full kD24S8 aliasing detection (covers BOTH kD24FS8 <-> kD24S8 AND
  // color <-> kD24S8 in both directions, while ignoring non-kD24S8 transfers).
  assert(IsDepthUnorm24AliasingTransfer(true, 1u, true, 0u));    // D24FS8->D24S8
  assert(IsDepthUnorm24AliasingTransfer(true, 0u, true, 1u));    // D24S8->D24FS8
  assert(IsDepthUnorm24AliasingTransfer(false, 0u, true, 0u));   // color->D24S8
  assert(IsDepthUnorm24AliasingTransfer(false, 7u, true, 0u));   // color->D24S8
  assert(IsDepthUnorm24AliasingTransfer(true, 0u, false, 0u));   // D24S8->color
  assert(IsDepthUnorm24AliasingTransfer(true, 0u, false, 7u));   // D24S8->color
  assert(!IsDepthUnorm24AliasingTransfer(true, 0u, true, 0u));   // D24S8->D24S8
  assert(!IsDepthUnorm24AliasingTransfer(true, 1u, true, 1u));   // D24FS8->D24FS8
  assert(!IsDepthUnorm24AliasingTransfer(false, 0u, false, 0u)); // color->color
  assert(!IsDepthUnorm24AliasingTransfer(false, 0u, true, 1u));  // color->D24FS8
  assert(!IsDepthUnorm24AliasingTransfer(true, 1u, false, 0u));  // D24FS8->color
}

void TestFormatLatchAndConcurrencyP16() {
  D24S8FormatLatch latch;
  assert(!latch.IsLocked());

  // Non-latching peek reflects live candidate changes before commitment.
  assert(latch.PeekOrEvaluate(true));
  assert(!latch.PeekOrEvaluate(false));
  assert(!latch.IsLocked());

  // First LatchOrGet commits atomically; subsequent calls ignore candidate flips.
  assert(latch.LatchOrGet(true));
  assert(latch.IsLocked());
  assert(latch.LatchOrGet(false));
  assert(latch.PeekOrEvaluate(false));

  // Reset unlocks cleanly and permits latching the opposite value.
  latch.Reset();
  assert(!latch.IsLocked());
  assert(!latch.LatchOrGet(false));
  assert(latch.IsLocked());
  assert(!latch.LatchOrGet(true));
  assert(!latch.PeekOrEvaluate(true));

  // Multi-threaded TSan race test: 8 threads competing to commit opposite
  // values must agree 100% on a single committed format with zero data races.
  constexpr int kRounds = 1500;
  constexpr int kThreads = 8;
  for (int r = 0; r < kRounds; ++r) {
    latch.Reset();
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<int> observed(kThreads, -1);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&, t]() {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (!go.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        const bool cand = ((t + r) & 1) == 0;
        const bool val = latch.LatchOrGet(cand);
        assert(latch.IsLocked());
        assert(latch.PeekOrEvaluate(!val) == val);
        observed[t] = val ? 1 : 0;
      });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {
      std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (auto& th : threads) {
      th.join();
    }
    for (int t = 1; t < kThreads; ++t) {
      assert(observed[t] == observed[0]);
    }
  }
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string rtc_h =
      ReadFileText(cpp_root + "/xenia/src/xenia/gpu/render_target_cache.h");
  const std::string rtc_cc =
      ReadFileText(cpp_root + "/xenia/src/xenia/gpu/render_target_cache.cc");
  const std::string vrtc_h = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.h");
  const std::string vrtc_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.cc");
  const std::string vcp_cc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_command_processor.cc");

  assert(vrtc_h.find("depth_unorm24_bit_exact_aliasing_supported_") !=
         std::string::npos);
  // P1-6: Single atomic latch + atomic aliasing flags (no non-atomic lock bools).
  assert(vrtc_h.find("D24S8FormatLatch depth_unorm24_d24s8_format_latch_;") !=
         std::string::npos);
  assert(vrtc_h.find("std::atomic<bool> depth_unorm24_aliasing_detected_") !=
         std::string::npos);
  assert(vrtc_h.find("std::atomic<bool> depth_unorm24_aliasing_warned_") !=
         std::string::npos);
  assert(vrtc_h.find("depth_unorm24_d24s8_format_locked_") ==
         std::string::npos);
  assert(vrtc_h.find("depth_unorm24_d24s8_format_latch_.LatchOrGet(") !=
         std::string::npos);
  assert(vrtc_h.find("PeekDepthUnorm24VulkanFormatSupported()") !=
         std::string::npos);
  assert(vrtc_h.find("ShouldUseDepthUnorm24VulkanFormat(") !=
         std::string::npos);
  // P1-7: Live pre-latch overlap detection + color<->kD24S8 aliasing transfer.
  assert(rtc_h.find("HasDepthFormatCrossAliasingOwnershipOverlap(") !=
         std::string::npos);
  assert(rtc_cc.find("RenderTargetCache::HasDepthFormatCrossAliasingOwnershipOverlap(") !=
         std::string::npos);
  assert(vrtc_cc.find("HasDepthFormatCrossAliasingOwnershipOverlap(") !=
         std::string::npos);
  assert(vrtc_cc.find("passed_unorm24_24bit=") != std::string::npos);
  assert(vrtc_cc.find("passed_bit_exact_aliasing=") != std::string::npos);
  assert(vrtc_cc.find("IsDepthUnorm24AliasingTransfer(") != std::string::npos);
  assert(vcp_cc.find("PeekDepthUnorm24VulkanFormatSupported()") !=
         std::string::npos);
  assert(vcp_cc.find("passed_unorm24_24bit=") != std::string::npos);
  assert(vcp_cc.find("passed_bit_exact_aliasing=") != std::string::npos);

  // R2-P1-1: IssueDraw MUST NOT call GetDepthVulkanFormat( before
  // render_target_cache_->Update(, because RB_DEPTH_INFO resets to kD24S8 (0)
  // and latching before Update() would bypass pre-latch kD24FS8 -> kD24S8
  // EDRAM overlap detection in CreateRenderTargetBackingResources().
  const size_t issue_draw_pos =
      vcp_cc.find("bool VulkanCommandProcessor::IssueDraw(");
  assert(issue_draw_pos != std::string::npos);
  const size_t rtc_update_pos =
      vcp_cc.find("if (!render_target_cache_->Update(", issue_draw_pos);
  assert(rtc_update_pos != std::string::npos);
  const std::string pre_update_issue_draw =
      vcp_cc.substr(issue_draw_pos, rtc_update_pos - issue_draw_pos);
  assert(pre_update_issue_draw.find("GetDepthVulkanFormat(") ==
         std::string::npos);
  assert(pre_update_issue_draw.find("PeekDepthUnorm24ForDraw(") !=
         std::string::npos);
  assert(pre_update_issue_draw.find("normalized_depth_control.z_enable") !=
         std::string::npos);
  assert(pre_update_issue_draw.find("DepthRenderTargetFormat::kD24S8") !=
         std::string::npos);
  // PeekDepthUnorm24ForDraw must check pre-latch overlap without latching.
  const size_t peek_draw_pos =
      vrtc_cc.find("bool VulkanRenderTargetCache::PeekDepthUnorm24ForDraw(");
  assert(peek_draw_pos != std::string::npos);
  const size_t get_depth_fmt_pos =
      vrtc_cc.find("VkFormat VulkanRenderTargetCache::GetDepthVulkanFormat(",
                   peek_draw_pos);
  assert(get_depth_fmt_pos != std::string::npos);
  const std::string peek_draw_body =
      vrtc_cc.substr(peek_draw_pos, get_depth_fmt_pos - peek_draw_pos);
  assert(peek_draw_body.find("HasDepthFormatCrossAliasingOwnershipOverlap(") !=
         std::string::npos);
  assert(peek_draw_body.find("PeekDepthUnorm24VulkanFormatSupported()") !=
         std::string::npos);
  assert(peek_draw_body.find("depth_unorm24_vulkan_format_supported()") ==
         std::string::npos);
  assert(peek_draw_body.find("LatchOrGet(") == std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestAdreno825PartialPass();
  TestD16Failure();
  TestAllExactPass();
  TestFormatPolicyAndAliasingGuard();
  TestFormatLatchAndConcurrencyP16();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_d24s8_probe_test: PASS\n");
  return 0;
}
