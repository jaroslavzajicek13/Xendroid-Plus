// SPDX-License-Identifier: BSD-3-Clause
// Unit & source-contract tests for MSAA float24 sample-rate shading (Fable II
// 0x4D5307F1 / Vulkan backend):
// 1. BuiltIn::FragCoord must NOT carry invalid DecorationSample; IsSampleRate()
//    declares and statically loads BuiltIn::SampleId (Flat + SampleRateShading).
// 2. ExecutionModeDepthLess is only emitted when sample-rate shading is
//    guaranteed (or not in sample-rate mode).
// 3. VulkanPipelineCache enables sampleShadingEnable = VK_TRUE /
//    minSampleShading = 1.0f for MSAA float24 pipelines (guest PS and depth-only
//    float24_{truncate,round} substitute shaders) and hashes both fields into
//    GPL fs_key and fo_key.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "xenia/gpu/gpu_spirv_wave7_helpers.h"

namespace {

namespace fs = std::filesystem;
using xe::gpu::wave7_spirv::ShouldConvertDepthToFloat24ForDepthState;
using xe::gpu::wave7_spirv::ShouldEmitFloat24DepthLessMode;
using xe::gpu::wave7_spirv::ShouldEnableSampleRateShading;
using xe::gpu::wave7_spirv::ShouldUseFloat24DepthOnlySubstitute;

#define F24_CHECK(cond)                                                     \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "gpu_float24_sample_rate_test failed (%s:%d): "  \
                           "%s\n",                                          \
                   __FILE__, __LINE__, #cond);                              \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

fs::path ResolveCppDir(int argc, char** argv) {
  auto is_cpp_dir = [](const fs::path& p) {
    std::error_code ec;
    return fs::exists(p / "xenia/src/xenia/gpu/spirv_shader_translator.cc", ec);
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
  F24_CHECK(in.good());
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

void TestSampleRateShadingMatrix() {
  // 1. 1x MSAA -> never enable sample shading.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/false,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/false,
      /*ps_writes_depth=*/false, /*is_f24_sub=*/false));
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/false,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/false, /*ps_writes_f24=*/false,
      /*draw_samples_as_pixels=*/false, /*ps_writes_depth=*/false,
      /*is_f24_sub=*/true));

  // 2. 2x/4x MSAA + guest PS in kFloat24* mode + !writes_depth -> TRUE.
  F24_CHECK(ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/false,
      /*ps_writes_depth=*/false, /*is_f24_sub=*/false));

  // 3. 2x/4x MSAA + float24_{truncate,round}_fragment_shader_ (no guest PS) -> TRUE.
  F24_CHECK(ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/false, /*ps_writes_f24=*/false,
      /*draw_samples_as_pixels=*/false, /*ps_writes_depth=*/false,
      /*is_f24_sub=*/true));

  // 4. 2x/4x MSAA + guest PS writes_depth (oDepth is per-pixel) -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/false,
      /*ps_writes_depth=*/true, /*is_f24_sub=*/false));

  // 5. 2x/4x MSAA + draw_samples_as_pixels -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/true,
      /*ps_writes_depth=*/false, /*is_f24_sub=*/false));

  // 6. 2x/4x MSAA + non-float24 PS -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/false,
      /*draw_samples_as_pixels=*/false, /*ps_writes_depth=*/false,
      /*is_f24_sub=*/false));

  // 7. 2x/4x MSAA + no guest PS + non-float24 (plain depth-only) -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/false, /*ps_writes_f24=*/false,
      /*draw_samples_as_pixels=*/false, /*ps_writes_depth=*/false,
      /*is_f24_sub=*/false));

  // 8. FSI path -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/true, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/false,
      /*ps_writes_depth=*/false, /*is_f24_sub=*/false));

  // 9. Device lacks sampleRateShading -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/false, /*has_override=*/false,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/false,
      /*ps_writes_depth=*/false, /*is_f24_sub=*/false));
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/false, /*has_override=*/false,
      /*has_ps=*/false, /*ps_writes_f24=*/false,
      /*draw_samples_as_pixels=*/false, /*ps_writes_depth=*/false,
      /*is_f24_sub=*/true));

  // 10. Placeholder fragment shader override -> FALSE.
  F24_CHECK(!ShouldEnableSampleRateShading(
      /*edram_fsi=*/false, /*host_msaa_multisampled=*/true,
      /*sample_rate_shading_supported=*/true, /*has_override=*/true,
      /*has_ps=*/true, /*ps_writes_f24=*/true, /*draw_samples_as_pixels=*/false,
      /*ps_writes_depth=*/false, /*is_f24_sub=*/false));
}

void TestDepthLessEmissionGuard() {
  // Sample-rate kFloat24Truncating with sampleRateShading supported -> TRUE.
  F24_CHECK(ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/false, /*polygon_offset=*/false,
      /*is_float24_truncating=*/true, /*is_sample_rate=*/true,
      /*sample_rate_shading_supported=*/true));

  // Sample-rate kFloat24Truncating WITHOUT sampleRateShading -> FALSE (never
  // promise DepthLess when pixel-center trunc(z_c) could exceed z_sample).
  F24_CHECK(!ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/false, /*polygon_offset=*/false,
      /*is_float24_truncating=*/true, /*is_sample_rate=*/true,
      /*sample_rate_shading_supported=*/false));

  // Non-sample-rate (e.g. samples-as-pixels 1:1) kFloat24Truncating -> TRUE.
  F24_CHECK(ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/false, /*polygon_offset=*/false,
      /*is_float24_truncating=*/true, /*is_sample_rate=*/false,
      /*sample_rate_shading_supported=*/false));

  // Writes depth, applies polygon offset, or non-truncating -> FALSE.
  F24_CHECK(!ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/true, /*polygon_offset=*/false,
      /*is_float24_truncating=*/true, /*is_sample_rate=*/true,
      /*sample_rate_shading_supported=*/true));
  F24_CHECK(!ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/false, /*polygon_offset=*/true,
      /*is_float24_truncating=*/true, /*is_sample_rate=*/true,
      /*sample_rate_shading_supported=*/true));
  F24_CHECK(!ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/false, /*polygon_offset=*/false,
      /*is_float24_truncating=*/false, /*is_sample_rate=*/true,
      /*sample_rate_shading_supported=*/true));

  // Sample-rate kFloat24Truncating with sample_shading_allowed == false -> FALSE.
  F24_CHECK(!ShouldEmitFloat24DepthLessMode(
      /*writes_depth=*/false, /*polygon_offset=*/false,
      /*is_float24_truncating=*/true, /*is_sample_rate=*/true,
      /*sample_rate_shading_supported=*/true,
      /*sample_shading_allowed=*/false));
}

void TestBug11DepthStateFloat24AndSampleShadingMatrix() {
  using namespace xe::gpu::wave7_spirv;
  constexpr uint32_t kAllOps[] = {
      kDepthCompareNever,        kDepthCompareLess,   kDepthCompareEqual,
      kDepthCompareLessEqual,    kDepthCompareGreater, kDepthCompareNotEqual,
      kDepthCompareGreaterEqual, kDepthCompareAlways,
  };
  for (bool depth_float24_round : {false, true}) {
    for (bool depth_test : {false, true}) {
      for (bool depth_write : {false, true}) {
        for (uint32_t op : kAllOps) {
          // P1-3: Only !depth_test, kNever, kAlways, and (kLess under
          // truncating) are mathematically exact without float24 conversion.
          // kGreater MUST always convert (avoids 87.5% coplanar reverse-Z
          // leak under truncating), and kLess MUST convert under rounding.
          const bool exact_read_only_skip =
              !depth_test || op == kDepthCompareNever ||
              op == kDepthCompareAlways ||
              (op == kDepthCompareLess && !depth_float24_round);
          const bool expected_f24 = depth_write || !exact_read_only_skip;
          F24_CHECK(ShouldConvertDepthToFloat24ForDepthState(
                        depth_test, depth_write, op, depth_float24_round) ==
                    expected_f24);

          // Verify full 1x / 2x / 4x MSAA matrix for guest PS + DepthLess:
          for (uint32_t msaa_samples : {1u, 2u, 4u}) {
            const bool is_msaa = msaa_samples > 1u;
            const bool sample_shading = ShouldEnableSampleRateShading(
                /*edram_fsi=*/false, is_msaa,
                /*sample_rate_shading_supported=*/true, /*has_override=*/false,
                /*has_ps=*/true, /*ps_writes_f24=*/expected_f24,
                /*draw_samples_as_pixels=*/false, /*ps_writes_depth=*/false,
                /*is_f24_sub=*/false,
                /*depth_state_needs_float24=*/expected_f24);
            F24_CHECK(sample_shading == (is_msaa && expected_f24));

            // Even if an older cached PS had ps_writes_f24=true while non-EDS
            // depth_state_needs_float24=false, sampleShadingEnable stays false.
            if (!expected_f24) {
              F24_CHECK(!ShouldEnableSampleRateShading(
                  false, is_msaa, true, false, true, /*ps_writes_f24=*/true,
                  false, false, false, /*depth_state_needs_float24=*/false));
            }

            // When Level 1 disables kFloat24*, SpirvShaderTranslator produces
            // is_float24_truncating = false and IsSampleRate() = false ->
            // ShouldEmitFloat24DepthLessMode receives is_sample_rate = false and
            // returns false.
            const bool is_sample_rate = expected_f24 && is_msaa;
            const bool is_f24_truncating =
                expected_f24 && !depth_float24_round;
            const bool depth_less = ShouldEmitFloat24DepthLessMode(
                /*writes_depth=*/false, /*polygon_offset=*/false,
                /*is_float24_truncating=*/is_f24_truncating,
                /*is_sample_rate=*/is_sample_rate,
                /*sample_rate_shading_supported=*/true,
                /*sample_shading_allowed=*/sample_shading);
            F24_CHECK(depth_less == is_f24_truncating);
          }

          // Depth-only substitute shader: non-EDS evaluates exact depth state.
          F24_CHECK(ShouldUseFloat24DepthOnlySubstitute(
                        /*eds=*/false, /*skip_bit=*/false, depth_test,
                        depth_write, op, depth_float24_round) == expected_f24);
          // EDS: canonicalized fields (write=0, op=kNever) MUST NOT break
          // Fable II R9 Z-prepass (skip_bit=0 -> true), while skip_bit=1 skips.
          F24_CHECK(ShouldUseFloat24DepthOnlySubstitute(
                        /*eds=*/true, /*skip_bit=*/!expected_f24,
                        /*canonical_test=*/true, /*canonical_write=*/false,
                        kDepthCompareNever, depth_float24_round) ==
                    expected_f24);
        }
      }
    }
  }
  // Explicit P1-3 regression checks:
  // - Read-only kGreater MUST convert in BOTH truncating and rounding modes.
  F24_CHECK(ShouldConvertDepthToFloat24ForDepthState(
      true, false, kDepthCompareGreater, /*depth_float24_round=*/false));
  F24_CHECK(ShouldConvertDepthToFloat24ForDepthState(
      true, false, kDepthCompareGreater, /*depth_float24_round=*/true));
  // - Read-only kLess skips ONLY under truncating, converts under rounding.
  F24_CHECK(!ShouldConvertDepthToFloat24ForDepthState(
      true, false, kDepthCompareLess, /*depth_float24_round=*/false));
  F24_CHECK(ShouldConvertDepthToFloat24ForDepthState(
      true, false, kDepthCompareLess, /*depth_float24_round=*/true));
}

void TestSourceContracts(const fs::path& cpp_dir) {
  const fs::path gpu_dir = cpp_dir / "xenia/src/xenia/gpu";
  const std::string translator_cc =
      ReadNormalizedFile(gpu_dir / "spirv_shader_translator.cc");
  const std::string translator_rb =
      ReadNormalizedFile(gpu_dir / "spirv_shader_translator_rb.cc");
  const std::string shader_cache_cc =
      ReadNormalizedFile(gpu_dir / "guest_spirv_shader_cache.cc");
  const std::string pipeline_cache_cc =
      ReadNormalizedFile(gpu_dir / "vulkan/vulkan_pipeline_cache.cc");
  const std::string pipeline_cache_h =
      ReadNormalizedFile(gpu_dir / "vulkan/vulkan_pipeline_cache.h");

  // 1. BuiltIn::FragCoord must NEVER be decorated with spv::DecorationSample.
  F24_CHECK(translator_cc.find("spv::DecorationSample") == std::string::npos);

  // 2. IsSampleRate() declares BuiltIn::SampleId with Flat + SampleRateShading.
  const auto sid_if =
      translator_cc.find("if (IsSampleRate() && features_.sample_rate_shading)");
  F24_CHECK(sid_if != std::string::npos);
  const auto sid_end = translator_cc.find("main_interface_.push_back(input_sample_id_);", sid_if);
  F24_CHECK(sid_end != std::string::npos && sid_end < sid_if + 700);
  const std::string sid_block = translator_cc.substr(sid_if, sid_end - sid_if);
  F24_CHECK(sid_block.find("spv::CapabilitySampleRateShading") !=
            std::string::npos);
  F24_CHECK(sid_block.find("spv::DecorationFlat") != std::string::npos);
  F24_CHECK(sid_block.find("spv::BuiltIn::SampleId") != std::string::npos);

  // 3. ExecutionModeDepthLess is guarded by ShouldEmitFloat24DepthLessMode.
  const auto dl_guard =
      translator_cc.find("wave7_spirv::ShouldEmitFloat24DepthLessMode(");
  F24_CHECK(dl_guard != std::string::npos);
  const auto dl_emit =
      translator_cc.find("spv::ExecutionModeDepthLess", dl_guard);
  F24_CHECK(dl_emit != std::string::npos && dl_emit < dl_guard + 400);

  // 4. BuiltIn::SampleId is statically loaded in CompleteFragmentShader_DSV_DepthTo24Bit.
  const auto load_sid =
      translator_rb.find("builder_->createLoad(input_sample_id_, spv::NoPrecision);");
  F24_CHECK(load_sid != std::string::npos);

  // 5. VulkanPipelineCache sets sampleShadingEnable + minSampleShading via helper.
  const auto pc_helper =
      pipeline_cache_cc.find("wave7_spirv::ShouldEnableSampleRateShading(");
  F24_CHECK(pc_helper != std::string::npos);
  const auto pc_set = pipeline_cache_cc.find(
      "multisample_state.sampleShadingEnable = VK_TRUE;", pc_helper);
  F24_CHECK(pc_set != std::string::npos && pc_set < pc_helper + 600);
  const auto pc_min = pipeline_cache_cc.find(
      "multisample_state.minSampleShading = 1.0f;", pc_set);
  F24_CHECK(pc_min != std::string::npos && pc_min < pc_set + 120);

  // 6. Both GPL fs_key and fo_key include sampleShadingEnable and minSampleShading.
  const auto fs_key_pos =
      pipeline_cache_cc.find("const uint64_t fs_key = XXH3_64bits_digest(&hstate);");
  F24_CHECK(fs_key_pos != std::string::npos && fs_key_pos > 600);
  const std::string fs_key_window =
      pipeline_cache_cc.substr(fs_key_pos - 600, 600);
  F24_CHECK(fs_key_window.find("&multisample_state.sampleShadingEnable") !=
            std::string::npos);
  F24_CHECK(fs_key_window.find("&multisample_state.minSampleShading") !=
            std::string::npos);

  const auto fo_key_pos =
      pipeline_cache_cc.find("const uint64_t fo_key = XXH3_64bits_digest(&hstate);");
  F24_CHECK(fo_key_pos != std::string::npos && fo_key_pos > 600);
  const std::string fo_key_window =
      pipeline_cache_cc.substr(fo_key_pos - 600, 600);
  F24_CHECK(fo_key_window.find("&multisample_state.sampleShadingEnable") !=
            std::string::npos);
  F24_CHECK(fo_key_window.find("&multisample_state.minSampleShading") !=
            std::string::npos);

  // 7. BUG-11 Level 1: GuestSpirvShaderCache and VulkanPipelineCache (both
  //    VkPipeline and VK_EXT_shader_object depth-only paths) gate kFloat24* on
  //    ShouldConvertDepthToFloat24ForDepthState / depth_only_skip_float24.
  F24_CHECK(shader_cache_cc.find("ShouldConvertDepthToFloat24ForDepthState(") !=
            std::string::npos);
  F24_CHECK(shader_cache_cc.find("host_.depth_float24_round()") !=
            std::string::npos);
  F24_CHECK(pipeline_cache_h.find("depth_only_skip_float24 : 1;") !=
            std::string::npos);
  F24_CHECK(pipeline_cache_cc.find("ShouldUseFloat24DepthOnlySubstitute(") !=
            std::string::npos);
  F24_CHECK(pipeline_cache_cc.find("render_target_cache_.depth_float24_round()") !=
            std::string::npos);
  F24_CHECK(pipeline_cache_cc.find("depth_state_needs_f24") !=
            std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestSampleRateShadingMatrix();
  TestDepthLessEmissionGuard();
  TestBug11DepthStateFloat24AndSampleShadingMatrix();
  TestSourceContracts(ResolveCppDir(argc, argv));
  std::puts("gpu_float24_sample_rate_test: PASS");
  return 0;
}
