// Host pure-logic, math-accuracy & source-contract tests for Xenolith Lote 2:
//   - B1: vexptefp / vlogefp shared VMX leaf helpers in A64HelperEmitter
//         (accuracy on 0, -0, +-Inf, qNaN, sNaN, denormals, powers of 2, and
//          200K normal inputs)
//   - B2: vmrghb / vmrglb as 2-instruction zip + rev64 .4s
//   - B3: LoadV128Const / V128FromU64 literal pool for PACK/UNPACK & lvsl/lvsr
//   - B5: tail_code_ std::deque, lvx/stvx fused_addr_mask, 0xE0000000 remap on
//         base+offset sum (preserving skip_physical_skew), EmitFloatToXenosHalf4
//         truncate, vupkhpx/vupklpx, VECTOR_SHL/SHR_BITS, lswi/lswx/stswi/stswx,
//         mulh* OE, mtfsfx mask order
//   - Guard D4: desktop/x64/Win32 paths preserved.

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "xenia/cpu/backend/a64/a64_vmx_exp_log.h"

namespace {

using xe::cpu::backend::a64::EmulateVmxLog2PolyLaneBits;
using xe::cpu::backend::a64::EmulateVmxPow2PolyLaneBits;
using xe::cpu::backend::a64::FlushFloat32DenormalVmx;

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    std::fprintf(stderr, "FAIL: unable to open %s\n", path.c_str());
    std::abort();
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void RequireContains(const std::string& content, const std::string& needle,
                     const char* label) {
  if (content.find(needle) == std::string::npos) {
    std::fprintf(stderr, "FAIL [%s]: expected substring not found:\n  %s\n",
                 label, needle.c_str());
    std::abort();
  }
}

void RequireNotContains(const std::string& content, const std::string& needle,
                        const char* label) {
  if (content.find(needle) != std::string::npos) {
    std::fprintf(stderr, "FAIL [%s]: forbidden substring found:\n  %s\n", label,
                 needle.c_str());
    std::abort();
  }
}

uint32_t FloatToBits(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, sizeof(u));
  return u;
}

float BitsToFloat(uint32_t u) {
  float f = 0.0f;
  std::memcpy(&f, &u, sizeof(f));
  return f;
}

void TestVexptefpAndVlogefpSpecialVectors() {
  // Exact vectors from instr_vexptefp_vlogefp_special.s.
  // test_vlogefp_special_1
  assert(EmulateVmxLog2PolyLaneBits(0xBF800000u) == 0x7FC00000u);  // -1.0 -> QNaN
  assert(EmulateVmxLog2PolyLaneBits(0x00000000u) == 0xFF800000u);  // +0.0 -> -Inf
  assert(EmulateVmxLog2PolyLaneBits(0x7F800000u) == 0x7F800000u);  // +Inf -> +Inf
  assert(EmulateVmxLog2PolyLaneBits(0x7F800001u) == 0x7FC00001u);  // sNaN -> quieted
  // test_vlogefp_special_2
  assert(EmulateVmxLog2PolyLaneBits(0x80000000u) == 0xFF800000u);  // -0.0 -> -Inf
  assert(EmulateVmxLog2PolyLaneBits(0x00000001u) == 0xFF800000u);  // +denorm -> -Inf
  assert(EmulateVmxLog2PolyLaneBits(0xFF800000u) == 0x7FC00000u);  // -Inf -> QNaN
  assert(EmulateVmxLog2PolyLaneBits(0x3FC00000u) == 0x3F15C01Au);  // log2(1.5)
  // test_vlogefp_special_in_place
  assert(EmulateVmxLog2PolyLaneBits(0x41000000u) == 0x40400000u);  // log2(8.0) == 3.0
  assert(EmulateVmxLog2PolyLaneBits(0x00800000u) == 0xC2FC0000u);  // log2(2^-126) == -126.0
  assert(EmulateVmxLog2PolyLaneBits(0x7F7FFFFFu) == 0x43000000u);  // log2(FLT_MAX) == 128.0
  // Extra negative denormal & negative sNaN checks for vlogefp:
  assert(EmulateVmxLog2PolyLaneBits(0x80000001u) == 0xFF800000u);  // -denorm -> -Inf (FZ)
  assert(EmulateVmxLog2PolyLaneBits(0xFF800042u) == 0xFFC00042u);  // -sNaN -> quieted

  // test_vexptefp_special_1
  assert(EmulateVmxPow2PolyLaneBits(0x3FC00000u) == 0x403504F3u);  // 2^1.5
  assert(EmulateVmxPow2PolyLaneBits(0xBF000000u) == 0x3F3504F3u);  // 2^-0.5
  assert(EmulateVmxPow2PolyLaneBits(0xC3160000u) == 0x00000000u);  // 2^-150 -> 0
  assert(EmulateVmxPow2PolyLaneBits(0x43000000u) == 0x7F800000u);  // 2^128 -> +Inf
  // test_vexptefp_special_2
  assert(EmulateVmxPow2PolyLaneBits(0xFF800000u) == 0x00000000u);  // 2^-Inf -> +0
  assert(EmulateVmxPow2PolyLaneBits(0x7F800000u) == 0x7F800000u);  // 2^+Inf -> +Inf
  assert(EmulateVmxPow2PolyLaneBits(0x7F800001u) == 0x7FC00001u);  // sNaN -> quieted
  assert(EmulateVmxPow2PolyLaneBits(0xC2FD0000u) == 0x00000000u);  // 2^-126.5 -> denorm flushed
  // test_vexptefp_special_in_place
  assert(EmulateVmxPow2PolyLaneBits(0x00000001u) == 0x3F800000u);  // 2^(+denorm->0) == 1.0
  assert(EmulateVmxPow2PolyLaneBits(0x80000000u) == 0x3F800000u);  // 2^(-0.0) == 1.0
  assert(EmulateVmxPow2PolyLaneBits(0xC2FC0000u) == 0x00800000u);  // 2^-126 == FLT_MIN
  assert(EmulateVmxPow2PolyLaneBits(0x42FE0000u) == 0x7F000000u);  // 2^127
  // Extra checks: +0.0, -denorm, negative sNaN
  assert(EmulateVmxPow2PolyLaneBits(0x00000000u) == 0x3F800000u);  // 2^+0.0 == 1.0
  assert(EmulateVmxPow2PolyLaneBits(0x80000001u) == 0x3F800000u);  // 2^(-denorm->-0) == 1.0
  assert(EmulateVmxPow2PolyLaneBits(0xFF800077u) == 0xFFC00077u);  // -sNaN -> quieted
}

void TestVexptefpAndVlogefpPowersOfTwoAndSweep() {
  // Exact powers of 2 across the entire normal float32 exponent range [-126, 127].
  for (int k = -126; k <= 127; ++k) {
    const float fk = static_cast<float>(k);
    const float p2 = std::ldexp(1.0f, k);
    assert(EmulateVmxPow2PolyLaneBits(FloatToBits(fk)) == FloatToBits(p2));
    assert(EmulateVmxLog2PolyLaneBits(FloatToBits(p2)) == FloatToBits(fk));
  }

  // Sweep 200,000 normal inputs in parallel across 4 threads (also TSan stress).
  constexpr int kThreads = 4;
  constexpr uint32_t kSamplesPerThread = 50000u;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([t]() {
      // Deterministic LCG covering wide exponent/mantissa range.
      uint32_t state = 0x13579BDFu + static_cast<uint32_t>(t) * 0x9E3779B9u;
      for (uint32_t s = 0; s < kSamplesPerThread; ++s) {
        state = state * 1664525u + 1013904223u;
        // 1. Test vexptefp on normal inputs in [-135, +135].
        const float x_pow =
            (static_cast<float>(static_cast<int32_t>(state)) / 2147483648.0f) *
            135.0f;
        const uint32_t x_pow_bits = FloatToBits(x_pow);
        const uint32_t got_pow = EmulateVmxPow2PolyLaneBits(x_pow_bits);
        const float ref_pow_f = static_cast<float>(
            std::exp2(static_cast<double>(BitsToFloat(
                FlushFloat32DenormalVmx(x_pow_bits)))));
        const uint32_t ref_pow = FlushFloat32DenormalVmx(FloatToBits(ref_pow_f));
        assert(got_pow == ref_pow);

        // 2. Test vlogefp on positive normal float32 values across all exponents.
        const uint32_t exp_field = 1u + ((state >> 23) % 254u);
        const uint32_t mantissa = state & 0x007FFFFFu;
        const uint32_t x_log_bits = (exp_field << 23) | mantissa;
        const uint32_t got_log = EmulateVmxLog2PolyLaneBits(x_log_bits);
        const float ref_log_f = static_cast<float>(
            std::log2(static_cast<double>(BitsToFloat(x_log_bits))));
        const uint32_t ref_log = FlushFloat32DenormalVmx(FloatToBits(ref_log_f));
        assert(got_log == ref_log);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string a64_dir =
      cpp_root + "/xenia/src/xenia/cpu/backend/a64/";
  const std::string ppc_dir = cpp_root + "/xenia/src/xenia/cpu/ppc/";
  const std::string hir_dir = cpp_root + "/xenia/src/xenia/cpu/hir/";

  const std::string backend_h = ReadFile(a64_dir + "a64_backend.h");
  const std::string backend_cc = ReadFile(a64_dir + "a64_backend.cc");
  const std::string emitter_h = ReadFile(a64_dir + "a64_emitter.h");
  const std::string seq_util_h = ReadFile(a64_dir + "a64_seq_util.h");
  const std::string seq_vec_cc = ReadFile(a64_dir + "a64_seq_vector.cc");
  const std::string seq_ctrl_cc = ReadFile(a64_dir + "a64_seq_control.cc");
  const std::string sequences_cc = ReadFile(a64_dir + "a64_sequences.cc");
  const std::string opcodes_h = ReadFile(hir_dir + "opcodes.h");
  const std::string ppc_ctx_h = ReadFile(ppc_dir + "ppc_context.h");
  const std::string ppc_altivec_cc = ReadFile(ppc_dir + "ppc_emit_altivec.cc");
  const std::string ppc_alu_cc = ReadFile(ppc_dir + "ppc_emit_alu.cc");
  const std::string ppc_fpu_cc = ReadFile(ppc_dir + "ppc_emit_fpu.cc");
  const std::string ppc_mem_cc = ReadFile(ppc_dir + "ppc_emit_memory.cc");
  const std::string processor_cc =
      ReadFile(cpp_root + "/xenia/src/xenia/cpu/processor.cc");

  // B1: Shared VMX leaf helpers in A64HelperEmitter, called via blr x17 in Vmx mode.
  RequireContains(backend_h, "vmx_pow2_helper_address;", "b1_bctx_pow2");
  RequireContains(backend_h, "vmx_log2_helper_address;", "b1_bctx_log2");
  RequireContains(backend_cc, "A64HelperEmitter::EmitVmxPow2Helper()",
                  "b1_emit_pow2_helper");
  RequireContains(backend_cc, "A64HelperEmitter::EmitVmxLog2Helper()",
                  "b1_emit_log2_helper");
  RequireContains(backend_cc, "FlushV128ConstPool(false)",
                  "b1_helper_const_pool_flush");
  const size_t pow2_pos = sequences_cc.find("struct POW2_V128");
  const size_t log2_pos = sequences_cc.find("struct LOG2_V128");
  assert(pow2_pos != std::string::npos && log2_pos != std::string::npos);
  const std::string pow2_body = sequences_cc.substr(pow2_pos, 700);
  const std::string log2_body = sequences_cc.substr(log2_pos, 700);
  RequireContains(pow2_body, "vmx_pow2_helper_address", "b1_pow2_call_helper");
  RequireContains(pow2_body, "e.blr(e.x17);", "b1_pow2_blr_x17");
  RequireNotContains(pow2_body, "CallNativeSafe", "b1_pow2_no_thunk");
  RequireContains(log2_body, "vmx_log2_helper_address", "b1_log2_call_helper");
  RequireContains(log2_body, "e.blr(e.x17);", "b1_log2_blr_x17");
  RequireNotContains(log2_body, "CallNativeSafe", "b1_log2_no_thunk");

  // B2: vmrghb/vmrglb 2-instruction zip + rev64 .4s.
  RequireContains(seq_vec_cc, "e.zip1(VReg(d).b16, VReg(b).b16, VReg(a).b16);",
                  "b2_vmrghb_zip1");
  RequireContains(seq_vec_cc, "e.rev64(VReg(d).s4, VReg(d).s4);",
                  "b2_vmrghb_rev64");

  // B3: V128FromU64 + LoadV128Const in lvsl/lvsr, PACK, UNPACK.
  RequireContains(seq_util_h, "inline vec128_t V128FromU64(", "b3_v128_from_u64");
  RequireContains(seq_vec_cc,
                  "V128FromU64(0x0405060700010203ull, 0x0C0D0E0F08090A0Bull)",
                  "b3_lvsl_const");
  RequireContains(seq_vec_cc,
                  "V128FromU64(0x000FFC00000003FFull,",
                  "b3_unpack_2101010_const");

  // B5: deque tail_code_, fused_addr_mask, base+offset remap w/ skip_skew,
  // Xenos half truncate, VECTOR_SHL/SHR_BITS, vupk*px, lsw*/stsw*, mulh* OE, mtfsf.
  RequireContains(emitter_h, "std::deque<TailEmitter> tail_code_;",
                  "b5_tail_deque");
  RequireContains(emitter_h, "HasFusedAddressMask(", "b5_has_fused_mask");
  RequireContains(seq_util_h, "!e.HasFusedAddressMask(guest.reg().getIdx())",
                  "b5_guest_mem_fused_mask_guard");
  RequireContains(seq_util_h, "EmitPhysicalRemapW0(e);",
                  "b5_physical_remap_sum");
  RequireContains(seq_ctrl_cc, "MarkX0HoldsConstant(", "b5_x0_const");
  RequireContains(sequences_cc, "TryFuseAddressMask(", "b5_and_fuse_mask");
  RequireContains(sequences_cc, "CompareFlagsAlreadySet(", "b5_cmp_flags_reuse");
  RequireContains(seq_vec_cc, "EmitFloatToXenosHalf4(A64Emitter& e, int tmp)",
                  "b5_xenos_half_truncate");
  RequireContains(opcodes_h, "OPCODE_VECTOR_SHL_BITS,", "b5_shl_bits_opcode");
  RequireContains(opcodes_h, "OPCODE_VECTOR_SHR_BITS,", "b5_shr_bits_opcode");
  RequireContains(seq_vec_cc, "VECTOR_SHL_BITS_V128", "b5_a64_shl_bits");
  RequireContains(ppc_ctx_h, "uint8_t xer_count;", "b5_xer_count");
  RequireContains(ppc_mem_cc, "InstrEmit_StringIndexed", "b5_lswx_stswx");
  RequireContains(ppc_altivec_cc, "InstrEmit_vupkpx_", "b5_vupkpx");
  RequireContains(ppc_alu_cc, "Bit 21 (OE) is reserved here", "b5_mulh_oe");
  RequireContains(ppc_fpu_cc, "if (i.XFL.FM & (1 << j))", "b5_mtfsf_mask_order");

  // Guard D4: desktop/x64 paths preserved intact.
  RequireContains(ppc_altivec_cc, "#if XE_ARCH_ARM64", "d4_altivec_arm64_guard");
  RequireContains(processor_cc, "#if XE_ARCH_AMD64", "d4_processor_x64_preserved");
}

}  // namespace

int main(int argc, char** argv) {
  TestVexptefpAndVlogefpSpecialVectors();
  TestVexptefpAndVlogefpPowersOfTwoAndSweep();
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    TestSourceContracts(argv[1]);
  }
  std::printf("xenolith_a64_b1_b5_test: ALL PASS\n");
  return 0;
}
