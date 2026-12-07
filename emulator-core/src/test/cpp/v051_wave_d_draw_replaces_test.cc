#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "xenia/gpu/draw_replaces_area_logic.h"

namespace {

using xe::gpu::draw_replace::CanDrawUnconditionallyReplacePixels;
using xe::gpu::draw_replace::ColorReplaceState;
using xe::gpu::draw_replace::DecideDepthTransferSkipAction;
using xe::gpu::draw_replace::DepthStencilReplaceState;
using xe::gpu::draw_replace::DepthTransferSkipAction;
using xe::gpu::draw_replace::DoesDrawReplaceColorTarget;
using xe::gpu::draw_replace::DrawReplaceCommonState;
using xe::gpu::draw_replace::EvaluateDepthStencilReplaceAspects;
using xe::gpu::draw_replace::kDepthReplaceBothBits;
using xe::gpu::draw_replace::kDepthReplaceDepthBit;
using xe::gpu::draw_replace::kDepthReplaceNone;
using xe::gpu::draw_replace::kDepthReplaceStencilBit;
using xe::gpu::draw_replace::ShouldKeepVerticalSamplesFor4xDraw;

std::string ReadTextFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  assert(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

DrawReplaceCommonState CleanCommon(bool has_ps = true) {
  DrawReplaceCommonState s;
  s.pixel_shader_kills = false;
  s.has_pixel_shader = has_ps;
  s.alpha_test_enable = false;
  s.alpha_func_is_always = false;
  s.alpha_to_mask_enable = false;
  return s;
}

ColorReplaceState ReplaceBlendColor(uint32_t mask, uint32_t rt_index) {
  ColorReplaceState c;
  c.normalized_color_mask = mask;
  c.color_rt_index = rt_index;
  c.color_srcblend_is_one = true;
  c.color_destblend_is_zero = true;
  c.color_comb_is_add = true;
  c.alpha_srcblend_is_one = true;
  c.alpha_destblend_is_zero = true;
  c.alpha_comb_is_add = true;
  return c;
}

void TestCommonRejections() {
  auto c = CleanCommon(true);
  assert(CanDrawUnconditionallyReplacePixels(c));

  c.pixel_shader_kills = true;
  assert(!CanDrawUnconditionallyReplacePixels(c));

  c = CleanCommon(true);
  c.alpha_test_enable = true;
  c.alpha_func_is_always = false;
  assert(!CanDrawUnconditionallyReplacePixels(c));

  c.alpha_func_is_always = true;
  assert(CanDrawUnconditionallyReplacePixels(c));

  // Without a pixel shader, alpha test and A2C do not apply (Xenos contract).
  c = CleanCommon(false);
  c.alpha_test_enable = true;
  c.alpha_func_is_always = false;
  c.alpha_to_mask_enable = true;
  assert(CanDrawUnconditionallyReplacePixels(c));

  c = CleanCommon(true);
  c.alpha_to_mask_enable = true;
  assert(!CanDrawUnconditionallyReplacePixels(c));
}

void TestDepthStencilAspectSplit() {
  const auto common = CleanCommon(true);

  // Full depth + stencil overwrite (both bits).
  DepthStencilReplaceState ds;
  ds.z_enable = true;
  ds.z_write_enable = true;
  ds.zfunc_is_always = true;
  ds.stencil_enable = true;
  ds.stencilfunc_is_always = true;
  ds.stencilzpass_is_replace = true;
  ds.stencil_write_mask = 0xFF;
  assert(EvaluateDepthStencilReplaceAspects(common, ds) ==
         kDepthReplaceBothBits);

  // Depth-only overwrite with stencil disabled (RoF 1280x720, GTA IV 0t, GoW1
  // shadow clear).
  DepthStencilReplaceState depth_only;
  depth_only.z_enable = true;
  depth_only.z_write_enable = true;
  depth_only.zfunc_is_always = true;
  depth_only.stencil_enable = false;
  assert(EvaluateDepthStencilReplaceAspects(common, depth_only) ==
         kDepthReplaceDepthBit);

  // Depth-only overwrite with stencil enabled, always passing, op=KEEP.
  auto ds_keep = ds;
  ds_keep.stencilzpass_is_replace = false;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_keep) ==
         kDepthReplaceDepthBit);

  // Stencil partial write mask (0x7F): depth is still replaced when stencil
  // test always passes, stencil is NOT fully replaced.
  auto ds_partial_mask = ds;
  ds_partial_mask.stencil_write_mask = 0x7F;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_partial_mask) ==
         kDepthReplaceDepthBit);

  // Stencil test can fail -> depth CANNOT be skipped (stencil runs before Z).
  auto ds_stencil_fail = ds;
  ds_stencil_fail.stencilfunc_is_always = false;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_stencil_fail) ==
         kDepthReplaceNone);

  // Backface stencil enabled with non-ALWAYS func rejects both depth & stencil.
  auto ds_bf_func = ds;
  ds_bf_func.backface_enable = true;
  ds_bf_func.stencilfunc_bf_is_always = false;
  ds_bf_func.stencilzpass_bf_is_replace = true;
  ds_bf_func.stencil_write_mask_bf = 0xFF;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_bf_func) ==
         kDepthReplaceNone);

  // Backface stencil ALWAYS passes but doesn't replace / partial write mask:
  // depth is replaced, stencil is NOT.
  auto ds_bf_mask = ds;
  ds_bf_mask.backface_enable = true;
  ds_bf_mask.stencilfunc_bf_is_always = true;
  ds_bf_mask.stencilzpass_bf_is_replace = true;
  ds_bf_mask.stencil_write_mask_bf = 0xFE;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_bf_mask) ==
         kDepthReplaceDepthBit);

  auto ds_bf_op = ds_bf_mask;
  ds_bf_op.stencil_write_mask_bf = 0xFF;
  ds_bf_op.stencilzpass_bf_is_replace = false;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_bf_op) ==
         kDepthReplaceDepthBit);

  auto ds_bf_full = ds_bf_op;
  ds_bf_full.stencilzpass_bf_is_replace = true;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_bf_full) ==
         kDepthReplaceBothBits);

  // Stencil-only overwrite with depth disabled (GoW1 stencil clear quad).
  DepthStencilReplaceState stencil_only;
  stencil_only.z_enable = false;
  stencil_only.stencil_enable = true;
  stencil_only.stencilfunc_is_always = true;
  stencil_only.stencilzpass_is_replace = true;
  stencil_only.stencil_write_mask = 0xFF;
  assert(EvaluateDepthStencilReplaceAspects(CleanCommon(false), stencil_only) ==
         kDepthReplaceStencilBit);

  // Stencil-only with depth test enabled and non-ALWAYS requires zfail=REPLACE.
  stencil_only.z_enable = true;
  stencil_only.zfunc_is_always = false;
  stencil_only.stencilzfail_is_replace = false;
  assert(EvaluateDepthStencilReplaceAspects(common, stencil_only) ==
         kDepthReplaceNone);
  stencil_only.stencilzfail_is_replace = true;
  assert(EvaluateDepthStencilReplaceAspects(common, stencil_only) ==
         kDepthReplaceStencilBit);

  // Backface zfail mismatch when depth test can fail.
  stencil_only.backface_enable = true;
  stencil_only.stencilfunc_bf_is_always = true;
  stencil_only.stencilzpass_bf_is_replace = true;
  stencil_only.stencilzfail_bf_is_replace = false;
  stencil_only.stencil_write_mask_bf = 0xFF;
  assert(EvaluateDepthStencilReplaceAspects(common, stencil_only) ==
         kDepthReplaceNone);
  stencil_only.stencilzfail_bf_is_replace = true;
  assert(EvaluateDepthStencilReplaceAspects(common, stencil_only) ==
         kDepthReplaceStencilBit);

  // Depth read-only (z_write_enable = false) cannot replace depth.
  auto ds_ro = depth_only;
  ds_ro.z_write_enable = false;
  assert(EvaluateDepthStencilReplaceAspects(common, ds_ro) ==
         kDepthReplaceNone);

  // Kill / alpha test / A2C block all depth/stencil aspects.
  auto kill_common = CleanCommon(true);
  kill_common.pixel_shader_kills = true;
  assert(EvaluateDepthStencilReplaceAspects(kill_common, ds) ==
         kDepthReplaceNone);
}

void TestMultiRtColorReplace() {
  const auto common = CleanCommon(true);

  // Test each MRT 0..3 independently.
  for (uint32_t rt = 0; rt < 4; ++rt) {
    const uint32_t mask = 0xFu << (rt * 4u);
    for (uint32_t check = 0; check < 4; ++check) {
      const bool expected = (check == rt);
      assert(DoesDrawReplaceColorTarget(
                 common, ReplaceBlendColor(mask, check)) == expected);
    }
  }

  // Out-of-range RT index must never read past kMaxColorRenderTargets.
  assert(!DoesDrawReplaceColorTarget(common, ReplaceBlendColor(0xFFFFu, 4)));

  // Partial channel mask on RT 2 fails even when RT 0..1,3 are full.
  assert(!DoesDrawReplaceColorTarget(common, ReplaceBlendColor(0xF7FFu, 2)));
  assert(DoesDrawReplaceColorTarget(common, ReplaceBlendColor(0xF7FFu, 3)));

  // Any non-replace blend state fails.
  auto b = ReplaceBlendColor(0xFFFFu, 1);
  b.color_srcblend_is_one = false;
  assert(!DoesDrawReplaceColorTarget(common, b));
  b = ReplaceBlendColor(0xFFFFu, 1);
  b.color_destblend_is_zero = false;
  assert(!DoesDrawReplaceColorTarget(common, b));
  b = ReplaceBlendColor(0xFFFFu, 1);
  b.color_comb_is_add = false;
  assert(!DoesDrawReplaceColorTarget(common, b));
  b = ReplaceBlendColor(0xFFFFu, 1);
  b.alpha_srcblend_is_one = false;
  assert(!DoesDrawReplaceColorTarget(common, b));
  b = ReplaceBlendColor(0xFFFFu, 1);
  b.alpha_destblend_is_zero = false;
  assert(!DoesDrawReplaceColorTarget(common, b));
  b = ReplaceBlendColor(0xFFFFu, 1);
  b.alpha_comb_is_add = false;
  assert(!DoesDrawReplaceColorTarget(common, b));
}

void TestTransferSkipDecision() {
  // Partial coverage never skips a single-aspect transfer.
  assert(DecideDepthTransferSkipAction(kDepthReplaceDepthBit, false, true, true,
                                       true) ==
         DepthTransferSkipAction::kKeepBoth);
  assert(DecideDepthTransferSkipAction(kDepthReplaceBothBits, true, false,
                                       false, false) ==
         DepthTransferSkipAction::kSkipAll);
  // Depth-only + both source & dest stencil known zero -> full skip (no-op).
  assert(DecideDepthTransferSkipAction(kDepthReplaceDepthBit, true, false,
                                       false, true) ==
         DepthTransferSkipAction::kSkipAll);
  // Depth-only + unknown stencil + stencil-only backend -> skip depth only.
  assert(DecideDepthTransferSkipAction(kDepthReplaceDepthBit, true, true, false,
                                       false) ==
         DepthTransferSkipAction::kSkipDepthKeepStencil);
  // Depth-only + unknown stencil + no stencil-only backend -> keep both.
  assert(DecideDepthTransferSkipAction(kDepthReplaceDepthBit, true, false, true,
                                       false) ==
         DepthTransferSkipAction::kKeepBoth);
  // Stencil-only -> skip stencil only if backend supports it.
  assert(DecideDepthTransferSkipAction(kDepthReplaceStencilBit, true, true,
                                       true, false) ==
         DepthTransferSkipAction::kSkipStencilKeepDepth);
  assert(DecideDepthTransferSkipAction(kDepthReplaceStencilBit, true, true,
                                       false, false) ==
         DepthTransferSkipAction::kKeepBoth);
}

void TestKeepVerticalSamplesFor4xDraw() {
  // RoF 4x clear quad over 2xMSAA surface with cvar off -> keep vertical 2x.
  assert(ShouldKeepVerticalSamplesFor4xDraw(false, false, true, true));
  // Explicit cvar on with non-clear simple PS over 2xMSAA -> keep vertical 2x.
  assert(ShouldKeepVerticalSamplesFor4xDraw(true, false, false, true));
  // Coarse 2x2 VRS draw cannot target 2x vertical samples.
  assert(!ShouldKeepVerticalSamplesFor4xDraw(true, true, true, true));
  // Non-2x owner (e.g. GoW1 1x stencil clear) stays on 1x.
  assert(!ShouldKeepVerticalSamplesFor4xDraw(false, false, true, false));
  // Non-clear draw with cvar off stays on 1x.
  assert(!ShouldKeepVerticalSamplesFor4xDraw(false, false, false, true));
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string rtc_h =
      ReadTextFile(cpp_root + "/xenia/src/xenia/gpu/render_target_cache.h");
  const std::string rtc_cc =
      ReadTextFile(cpp_root + "/xenia/src/xenia/gpu/render_target_cache.cc");
  const std::string vrtc_h = ReadTextFile(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.h");
  const std::string vrtc_cc = ReadTextFile(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.cc");
  const std::string vcp_cc = ReadTextFile(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_command_processor.cc");
  const std::string hds2 = ReadTextFile(
      cpp_root +
      "/xenia/src/xenia/gpu/shaders/host_depth_store_2xmsaa.cs.slang");
  const std::string hds4 = ReadTextFile(
      cpp_root +
      "/xenia/src/xenia/gpu/shaders/host_depth_store_4xmsaa.cs.slang");

  assert(rtc_h.find("uint8_t overwritten_aspects = 0;") != std::string::npos);
  assert(rtc_h.find("DrawReplacesDepthAspects(") != std::string::npos);
  assert(rtc_h.find("uint32_t color_rt_index = 0") != std::string::npos);
  assert(rtc_h.find("SupportsPartialDepthStencilTransferSkip()") !=
         std::string::npos);

  assert(rtc_cc.find("EvaluateDepthStencilReplaceAspects(") !=
         std::string::npos);
  assert(rtc_cc.find("DoesDrawReplaceColorTarget(") != std::string::npos);
  assert(rtc_cc.find("transfer.host_depth_source = nullptr;") !=
         std::string::npos);

  assert(vrtc_h.find("SupportsPartialDepthStencilTransferSkip() const override") !=
         std::string::npos);
  assert(vrtc_h.find("kColorToStencil,") != std::string::npos);
  assert(vrtc_h.find("kDepthToStencil,") != std::string::npos);
  assert(vrtc_h.find("kStencil,") != std::string::npos);

  // Vulkan backend wires stencil-only path, zero-stencil full skip, band merge
  // depth aspects, and conservative load-op full-overwrite check.
  assert(vrtc_cc.find("TransferOutput::kStencil") != std::string::npos);
  assert(vrtc_cc.find("DrawReplacesDepthAspects(") != std::string::npos);
  assert(vrtc_cc.find("transfer.overwritten_aspects != draw_replace::kDepthReplaceNone") !=
         std::string::npos);
  assert(vrtc_cc.find("source/dest stencil known zero") != std::string::npos);
  assert(vrtc_cc.find("clear_attachment.aspectMask &= ~VK_IMAGE_ASPECT_DEPTH_BIT;") !=
         std::string::npos);
  // RoF/GTA IV 4x clear quad kept on owning 2x surface.
  assert(vcp_cc.find("ShouldKeepVerticalSamplesFor4xDraw(") !=
         std::string::npos);

  // #1222 and #1238 remain intact (ported in 35b7c7753).
  assert(rtc_cc.find("aliased_depth_read_only") != std::string::npos);
  assert(hds2.find("kXenosMsaaSamples_1X") != std::string::npos);
  assert(hds4.find("uint2_xe(0u, in_global_thread_id_xe.y & 1u)") !=
         std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestCommonRejections();
  TestDepthStencilAspectSplit();
  TestMultiRtColorReplace();
  TestTransferSkipDecision();
  TestKeepVerticalSamplesFor4xDraw();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_draw_replaces_test: PASS\n");
  return 0;
}
