// Xenolith A2 (25e19f1fb / XDroid360 6e75cb2e2): SPIR-V translator fixes
// (kVersion 19->20, loop count==0 skip before push, kSetpClr predicate_written,
// 2D register gradients H/V order, unnormalized stacked layer NClamp) and
// auto-indexed kLineLoop 16-bit closing index buffer conversion.
//
// Compile (Windows / WSL2 / TSan):
//   g++ -std=c++20 -O1 -g -Wall -Wextra -Werror
//       emulator-core/src/test/cpp/xenolith_spirv_lineloop_test.cc
//       -o xenolith_spirv_lineloop_test
//   ./xenolith_spirv_lineloop_test <emulator-core/src/main/cpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__,      \
                   __LINE__, #cond);                                         \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define EXPECT_EQ(a, b)                                                      \
  do {                                                                       \
    const auto _va = (a);                                                    \
    const auto _vb = (b);                                                    \
    if (!(_va == _vb)) {                                                     \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__,    \
                   __LINE__, #a, #b);                                        \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Reference model of the 4-deep Xenos SPIR-V loop count / aL stack.
struct LoopStackModel {
  std::array<uint32_t, 4> count = {0, 0, 0, 0};
  std::array<int32_t, 4> aL = {0, 0, 0, 0};

  // Returns true if loop body is entered, false if skipped (count == 0).
  bool LoopStart(uint32_t loop_constant, bool is_repeat) {
    const uint32_t loop_count_new = loop_constant & 0xFFu;
    if (loop_count_new == 0) {
      // Skip directly past loop_end without pushing onto the stacks.
      return false;
    }
    const int32_t new_al =
        is_repeat ? aL[0] : static_cast<int32_t>((loop_constant >> 8) & 0xFFu);
    count = {loop_count_new, count[0], count[1], count[2]};
    aL = {new_al, aL[0], aL[1], aL[2]};
    return true;
  }

  // Returns true if another iteration should run, false when popped.
  bool LoopEnd(int32_t step) {
    const uint32_t remaining = count[0] - 1u;
    if (remaining != 0) {
      count[0] = remaining;
      aL[0] += step;
      return true;
    }
    count = {count[1], count[2], count[3], 0};
    aL = {aL[1], aL[2], aL[3], 0};
    return false;
  }
};

// Reference model for SPIR-V GLSLstd450NClamp(x, min_val, max_val):
// If x is NaN, NMin/NMax return the non-NaN operand, yielding a valid layer.
float SpirvNClamp(float x, float min_val, float max_val) {
  const float upper = std::isnan(x) ? max_val : (x > max_val ? max_val : x);
  return std::isnan(upper) ? min_val : (upper < min_val ? min_val : upper);
}

uint32_t GetLineLoopStripIndexCountModel(uint32_t guest_count) {
  return guest_count >= 2 ? guest_count + 1 : 0;
}

void TestNestedZeroCountLoopStack() {
  LoopStackModel stack;
  // Outer loop: count = 3, initial aL = 10.
  const uint32_t outer_const = 3u | (10u << 8);
  // Inner loop: count = 0, initial aL = 99 (skipped).
  const uint32_t inner_zero_const = 0u | (99u << 8);

  EXPECT_TRUE(stack.LoopStart(outer_const, false));
  uint32_t outer_iters = 0;
  std::vector<int32_t> observed_al;
  do {
    ++outer_iters;
    observed_al.push_back(stack.aL[0]);
    // Inner loop has count == 0 -> must not push or disturb outer aL/count.
    EXPECT_TRUE(!stack.LoopStart(inner_zero_const, false));
    EXPECT_EQ(stack.count[0], 4u - outer_iters);
    EXPECT_EQ(stack.aL[0], 10 + static_cast<int32_t>(outer_iters - 1) * 2);
  } while (stack.LoopEnd(2) && outer_iters < 16);

  EXPECT_EQ(outer_iters, 3u);
  EXPECT_EQ(observed_al.size(), size_t(3));
  EXPECT_EQ(observed_al[0], 10);
  EXPECT_EQ(observed_al[1], 12);
  EXPECT_EQ(observed_al[2], 14);
  EXPECT_EQ(stack.count[0], 0u);
  EXPECT_EQ(stack.aL[0], 0);
}

void TestUnnormalizedStackedLayerClamp() {
  const float z_size = 8.0f;
  const float max_layer = z_size - 1.0f;
  EXPECT_EQ(SpirvNClamp(3.0f, 0.0f, max_layer), 3.0f);
  EXPECT_EQ(SpirvNClamp(-5.0f, 0.0f, max_layer), 0.0f);
  EXPECT_EQ(SpirvNClamp(100.0f, 0.0f, max_layer), 7.0f);
  EXPECT_EQ(SpirvNClamp(std::numeric_limits<float>::infinity(), 0.0f, max_layer),
            7.0f);
  EXPECT_EQ(
      SpirvNClamp(-std::numeric_limits<float>::infinity(), 0.0f, max_layer),
      0.0f);
  const float nan_clamped =
      SpirvNClamp(std::numeric_limits<float>::quiet_NaN(), 0.0f, max_layer);
  EXPECT_TRUE(std::isfinite(nan_clamped));
  EXPECT_TRUE(nan_clamped >= 0.0f && nan_clamped <= max_layer);
}

void TestAutoIndexedLineLoopConversion() {
  EXPECT_EQ(GetLineLoopStripIndexCountModel(0), 0u);
  EXPECT_EQ(GetLineLoopStripIndexCountModel(1), 0u);

  for (uint32_t n : {2u, 3u, 5u, 256u, 65535u}) {
    const uint32_t host_count = GetLineLoopStripIndexCountModel(n);
    EXPECT_EQ(host_count, n + 1u);
    const uint32_t closing_index = host_count - 1u;
    std::vector<uint16_t> ib(host_count);
    for (uint32_t i = 0; i < closing_index; ++i) {
      ib[i] = static_cast<uint16_t>(i);
    }
    ib[closing_index] = 0;
    EXPECT_EQ(ib.front(), uint16_t(0));
    EXPECT_EQ(ib[closing_index - 1u], static_cast<uint16_t>(n - 1u));
    EXPECT_EQ(ib.back(), uint16_t(0));
  }
}

void TestSourceContracts(const std::filesystem::path& cpp_root) {
  const std::filesystem::path gpu = cpp_root / "xenia/src/xenia/gpu";

  // 1) SpirvShaderTranslator::Modification::kVersion bumped 19 -> 20.
  const std::string spv_h = ReadFile(gpu / "spirv_shader_translator.h");
  EXPECT_TRUE(spv_h.find("static constexpr uint32_t kVersion = 20;") !=
              std::string::npos);

  // 2) ProcessLoopStartInstruction moves push_loop_state() into body_block for
  //    both main_forward_segments_ and main switch paths, AND StructuredLoopStart
  //    skips without pushing when count == 0.
  const std::string spv_cc = ReadFile(gpu / "spirv_shader_translator.cc");
  const size_t loop_start_pos =
      spv_cc.find("SpirvShaderTranslator::ProcessLoopStartInstruction(");
  const size_t loop_end_pos =
      spv_cc.find("SpirvShaderTranslator::ProcessLoopEndInstruction(");
  EXPECT_TRUE(loop_start_pos != std::string::npos &&
              loop_end_pos != std::string::npos &&
              loop_end_pos > loop_start_pos);
  if (loop_start_pos != std::string::npos && loop_end_pos > loop_start_pos) {
    const std::string body =
        spv_cc.substr(loop_start_pos, loop_end_pos - loop_start_pos);
    const size_t lambda_pos = body.find("auto push_loop_state = [&]()");
    const size_t skip_branch_pos = body.find("loop_count_zero");
    const size_t first_call = body.find("push_loop_state();");
    const size_t second_call =
        first_call != std::string::npos
            ? body.find("push_loop_state();", first_call + 18)
            : std::string::npos;
    EXPECT_TRUE(lambda_pos != std::string::npos);
    EXPECT_TRUE(skip_branch_pos != std::string::npos);
    EXPECT_TRUE(first_call != std::string::npos && first_call > skip_branch_pos);
    EXPECT_TRUE(second_call != std::string::npos && second_call > first_call);
  }
  const size_t sls_pos =
      spv_cc.find("SpirvShaderTranslator::StructuredLoopStart(");
  const size_t sle_pos =
      spv_cc.find("SpirvShaderTranslator::StructuredLoopEnd(");
  EXPECT_TRUE(sls_pos != std::string::npos && sle_pos != std::string::npos &&
              sle_pos > sls_pos);
  if (sls_pos != std::string::npos && sle_pos > sls_pos) {
    const std::string sls = spv_cc.substr(sls_pos, sle_pos - sls_pos);
    const size_t else_pos = sls.find("if_loop_count_zero.makeBeginElse();");
    const size_t push_pos = sls.find("var_main_loop_count_");
    EXPECT_TRUE(else_pos != std::string::npos);
    EXPECT_TRUE(push_pos != std::string::npos && push_pos > else_pos);
  }

  // 3) kSetpClr marks predicate_written = true.
  const std::string alu_cc = ReadFile(gpu / "spirv_shader_translator_alu.cc");
  const size_t setp_clr_pos = alu_cc.find("case ucode::AluScalarOpcode::kSetpClr:");
  const size_t setp_rstr_pos =
      alu_cc.find("case ucode::AluScalarOpcode::kSetpRstr:");
  EXPECT_TRUE(setp_clr_pos != std::string::npos &&
              setp_rstr_pos != std::string::npos &&
              setp_rstr_pos > setp_clr_pos);
  if (setp_clr_pos != std::string::npos && setp_rstr_pos > setp_clr_pos) {
    const std::string setp_clr_body =
        alu_cc.substr(setp_clr_pos, setp_rstr_pos - setp_clr_pos);
    EXPECT_TRUE(setp_clr_body.find("predicate_written = true;") !=
                std::string::npos);
  }

  // 4) 2D register gradients load H for i==0, V for i==1; unnormalized stacked
  //    Z coordinate clamps via GLSLstd450NClamp in makeBeginElse().
  const std::string fetch_cc =
      ReadFile(gpu / "spirv_shader_translator_fetch.cc");
  EXPECT_TRUE(fetch_cc.find("i ? var_main_tfetch_gradients_v_") !=
              std::string::npos);
  EXPECT_TRUE(fetch_cc.find("i ? var_main_tfetch_gradients_h_") ==
              std::string::npos);
  const size_t unnorm_pos =
      fetch_cc.find("// Apply the offset, and normalize the Z coordinate");
  const size_t norm_pos =
      fetch_cc.find("// Denormalize the Z coordinate for a stacked texture");
  EXPECT_TRUE(unnorm_pos != std::string::npos &&
              norm_pos != std::string::npos && norm_pos > unnorm_pos);
  if (unnorm_pos != std::string::npos && norm_pos > unnorm_pos) {
    const std::string unnorm_body =
        fetch_cc.substr(unnorm_pos, norm_pos - unnorm_pos);
    EXPECT_TRUE(unnorm_body.find("if_data_is_3d.makeBeginElse();") !=
                std::string::npos);
    EXPECT_TRUE(unnorm_body.find("GLSLstd450NClamp") != std::string::npos);
    EXPECT_TRUE(unnorm_body.find("createMergePhi(z_3d, z_stacked)") !=
                std::string::npos);
  }

  // 5) Auto-indexed kLineLoop converts to 16-bit host IB closing on vertex 0.
  const std::string prim_cc = ReadFile(gpu / "primitive_processor.cc");
  const size_t auto_pos = prim_cc.find("xenos::SourceSelect::kAutoIndex");
  EXPECT_TRUE(auto_pos != std::string::npos);
  const size_t ll_pos =
      auto_pos != std::string::npos
          ? prim_cc.find("case xenos::PrimitiveType::kLineLoop:", auto_pos)
          : std::string::npos;
  const size_t ql_pos =
      ll_pos != std::string::npos
          ? prim_cc.find("case xenos::PrimitiveType::kQuadList:", ll_pos)
          : std::string::npos;
  EXPECT_TRUE(ll_pos != std::string::npos && ql_pos != std::string::npos &&
              ql_pos > ll_pos);
  if (ll_pos != std::string::npos && ql_pos > ll_pos) {
    const std::string ll_body = prim_cc.substr(ll_pos, ql_pos - ll_pos);
    EXPECT_TRUE(ll_body.find("ProcessedIndexBufferType::kHostConverted") !=
                std::string::npos);
    EXPECT_TRUE(
        ll_body.find("RequestHostConvertedIndexBufferForCurrentFrame(") !=
        std::string::npos);
    EXPECT_TRUE(ll_body.find("host_indices[line_loop_closing_index] = 0;") !=
                std::string::npos);
  }
}

}  // namespace

int main(int argc, char** argv) {
  TestNestedZeroCountLoopStack();
  TestUnnormalizedStackedLayerClamp();
  TestAutoIndexedLineLoopConversion();
  if (argc > 1) {
    TestSourceContracts(std::filesystem::path(argv[1]));
  }
  if (g_failures != 0) {
    std::fprintf(stderr, "xenolith_spirv_lineloop_test: %d FAILURE(S)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_spirv_lineloop_test: ALL TESTS PASSED\n");
  return 0;
}
