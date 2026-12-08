// Host pure-logic & source-contract tests for Xenolith Lote 2:
//   - A8 (CPU LDAPR in lwarx granule gated by kA64EmitLRCPC)
//   - A3 ([membase, wN, uxtw] with 16 KB skip_skew + vector-bank FP byte-swap)
//   - A4 (Flat-vector cross-block FPCR tracker, non-VMX msr elimination,
//         AddFpuModeTail, 1-compare fcmp / OPCODE_IS_UNORDERED, and critical
//         TryEmitInlineHleSync FPCR conditional-merge guard).

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define XENIA_CPU_BACKEND_A64_STACK_LAYOUT_PURE_LOGIC_ONLY
#include "xenia/cpu/backend/a64/a64_fpcr_tracker.h"
#include "xenia/cpu/backend/a64/a64_stack_layout.h"

namespace {

using xe::cpu::backend::a64::A64FpcrTracker;
using xe::cpu::backend::a64::FPCRMode;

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

void TestNonVmxFunctionStaysFpu() {
  A64FpcrTracker tracker;
  tracker.Reset(/*block_count=*/4, /*label_id_capacity=*/4,
                /*function_has_vmx=*/false);
  tracker.BindLabelToBlock(0, 0);
  tracker.BindLabelToBlock(1, 1);
  tracker.BindLabelToBlock(2, 2);
  tracker.BindLabelToBlock(3, 3);
  tracker.AddExpectedPred(0);  // entry
  tracker.AddExpectedPred(1);
  tracker.AddExpectedPred(2);
  tracker.AddExpectedPred(2);  // back-edge / merge

  assert(!tracker.function_has_vmx());
  assert(tracker.UntrackedMode() == FPCRMode::Fpu);

  tracker.RecordEdge(0, FPCRMode::Fpu);
  assert(tracker.BeginBlock(0) == FPCRMode::Fpu);
  tracker.RecordEdge(1, tracker.mode());
  tracker.RecordEdge(2, tracker.mode());

  // Loop header B2 with only 1 of 2 expected preds still starts in Fpu in a
  // non-VMX function (eliminating all msr FPCR writes).
  assert(tracker.BeginBlock(2) == FPCRMode::Fpu);

  // Unreachable block B3 also stays Fpu.
  assert(tracker.BeginBlock(3) == FPCRMode::Fpu);

  // Conditional & possible host call merges stay Fpu.
  tracker.MergeAfterConditional(FPCRMode::Unknown);
  assert(tracker.mode() == FPCRMode::Fpu);
  tracker.MergeAfterPossibleHostCall();
  assert(tracker.mode() == FPCRMode::Fpu);
}

void TestVmxCrossBlockMeetAndLoopBackEdge() {
  A64FpcrTracker tracker;
  // Diamond CFG: B0 -> B1, B2; B1 -> B3; B2 -> B3; B3 -> B4 (loop header);
  // B4 -> B4 (back-edge); B5 unreachable.
  tracker.Reset(/*block_count=*/6, /*label_id_capacity=*/8,
                /*function_has_vmx=*/true);
  for (uint32_t i = 0; i < 6; ++i) {
    tracker.BindLabelToBlock(i, i);
    assert(tracker.ResolveLabelBlock(i) == i);
  }
  assert(tracker.ResolveLabelBlock(7) == A64FpcrTracker::kInvalidBlockIndex);
  assert(tracker.ResolveLabelBlock(99) == A64FpcrTracker::kInvalidBlockIndex);

  tracker.AddExpectedPred(0);  // entry
  tracker.AddExpectedPred(1);  // B0 -> B1
  tracker.AddExpectedPred(2);  // B0 -> B2
  tracker.AddExpectedPred(3);  // B1 -> B3
  tracker.AddExpectedPred(3);  // B2 -> B3
  tracker.AddExpectedPred(4);  // B3 -> B4
  tracker.AddExpectedPred(4);  // B4 -> B4 back-edge
  // B5 has 0 expected preds (unreachable).

  tracker.RecordEdge(0, FPCRMode::Fpu);
  assert(tracker.BeginBlock(0) == FPCRMode::Fpu);
  tracker.set_mode(FPCRMode::Vmx);
  tracker.RecordEdge(1, tracker.mode());
  tracker.RecordEdge(2, tracker.mode());

  assert(tracker.BeginBlock(1) == FPCRMode::Vmx);
  tracker.RecordEdge(3, FPCRMode::Vmx);

  assert(tracker.BeginBlock(2) == FPCRMode::Vmx);
  tracker.RecordEdge(3, FPCRMode::Vmx);

  // Both predecessors agreed on Vmx -> B3 inherits Vmx without msr!
  assert(tracker.BeginBlock(3) == FPCRMode::Vmx);
  tracker.RecordEdge(4, tracker.mode());

  // Loop header B4 has 2 expected preds, only 1 seen before back-edge -> must
  // start Unknown in a VMX function.
  assert(tracker.BeginBlock(4) == FPCRMode::Unknown);
  tracker.set_mode(FPCRMode::Vmx);
  tracker.RecordEdge(4, tracker.mode());

  // Unreachable block B5 starts Unknown in a VMX function.
  assert(tracker.BeginBlock(5) == FPCRMode::Unknown);

  // Now verify mixed predecessor meet (Vmx + Fpu -> Unknown).
  tracker.Reset(/*block_count=*/4, /*label_id_capacity=*/4,
                /*function_has_vmx=*/true);
  tracker.AddExpectedPred(0);
  tracker.AddExpectedPred(1);
  tracker.AddExpectedPred(2);
  tracker.AddExpectedPred(3);
  tracker.AddExpectedPred(3);

  tracker.RecordEdge(0, FPCRMode::Fpu);
  assert(tracker.BeginBlock(0) == FPCRMode::Fpu);
  tracker.RecordEdge(1, FPCRMode::Fpu);
  tracker.RecordEdge(2, FPCRMode::Fpu);

  assert(tracker.BeginBlock(1) == FPCRMode::Fpu);
  tracker.set_mode(FPCRMode::Vmx);
  tracker.RecordEdge(3, tracker.mode());

  assert(tracker.BeginBlock(2) == FPCRMode::Fpu);
  tracker.RecordEdge(3, tracker.mode());

  assert(tracker.BeginBlock(3) == FPCRMode::Unknown);
}

void TestTryEmitInlineHleSyncConditionalMergeGuard() {
  A64FpcrTracker tracker;
  tracker.Reset(/*block_count=*/1, /*label_id_capacity=*/1,
                /*function_has_vmx=*/true);
  tracker.AddExpectedPred(0);
  tracker.RecordEdge(0, FPCRMode::Fpu);
  assert(tracker.BeginBlock(0) == FPCRMode::Fpu);

  // Case 1: Enter CallExtern while in Vmx mode; TryEmitInlineHleSync takes an
  // uncontended fast-path (no GuestToHostThunk -> stays Vmx) OR contended
  // slow-path (GuestToHostThunk -> returns Fpu). Resulting mode MUST be
  // Unknown, NEVER blindly Fpu!
  tracker.set_mode(FPCRMode::Vmx);
  {
    const FPCRMode entry_mode = tracker.mode();
    tracker.set_mode(FPCRMode::Fpu);
    tracker.MergeAfterConditional(entry_mode);
  }
  assert(tracker.mode() == FPCRMode::Unknown);

  // Case 2: Enter CallExtern while already in Fpu mode -> both paths leave Fpu.
  tracker.set_mode(FPCRMode::Fpu);
  {
    const FPCRMode entry_mode = tracker.mode();
    tracker.set_mode(FPCRMode::Fpu);
    tracker.MergeAfterConditional(entry_mode);
  }
  assert(tracker.mode() == FPCRMode::Fpu);

  // Case 3: Enter CallExtern in Unknown mode -> fast-path stays Unknown, slow
  // path leaves Fpu -> meet is Unknown.
  tracker.set_mode(FPCRMode::Unknown);
  {
    const FPCRMode entry_mode = tracker.mode();
    tracker.set_mode(FPCRMode::Fpu);
    tracker.MergeAfterConditional(entry_mode);
  }
  assert(tracker.mode() == FPCRMode::Unknown);

  // Case 4: MergeAfterPossibleHostCall (e.g. RESERVED_LOAD_I32/I64 helper).
  tracker.set_mode(FPCRMode::Vmx);
  tracker.MergeAfterPossibleHostCall();
  assert(tracker.mode() == FPCRMode::Unknown);

  tracker.set_mode(FPCRMode::Fpu);
  tracker.MergeAfterPossibleHostCall();
  assert(tracker.mode() == FPCRMode::Fpu);
}

void TestA64CodegenFingerprintBits() {
  using namespace xe::cpu::backend::a64;
  assert(kA64CodegenBitGuestMemUxtwFpSwap == (1u << 4));
  assert(kA64CodegenBitCrossBlockFpcr == (1u << 5));

  const A64CodegenFingerprint old_fp =
      MakeA64CodegenFingerprint(true, true, true, true);
  assert((old_fp & kA64CodegenBitGuestMemUxtwFpSwap) == 0u);
  assert((old_fp & kA64CodegenBitCrossBlockFpcr) == 0u);

  const A64CodegenFingerprint new_fp =
      MakeA64CodegenFingerprint(true, true, true, true, true, true);
  assert((new_fp & kA64CodegenBitGuestMemUxtwFpSwap) != 0u);
  assert((new_fp & kA64CodegenBitCrossBlockFpcr) != 0u);

  const std::string diff = FormatA64CodegenFingerprintDiff(old_fp, new_fp);
  RequireContains(diff, "a64_guest_mem_uxtw_fp_swap(0->1)", "fp_diff_a3");
  RequireContains(diff, "a64_cross_block_fpcr(0->1)", "fp_diff_a4");

  // Verify XSAV tail preempt yield relocator handles both plain
  // `blr x9; b after` and VMX FPCR reload `blr x9; ldr; msr; b after`.
  constexpr uint32_t kNop = 0xD503201Fu;
  constexpr uint32_t kBlrX9 = 0xD63F0120u;
  auto encode_b = [](int32_t byte_delta) -> uint32_t {
    const uint32_t imm26 =
        static_cast<uint32_t>(byte_delta / 4) & 0x03FFFFFFu;
    return 0x14000000u | imm26;
  };
  // Body: 3 NOPs (0..12), tail at 12: blr x9 (12), ldr (16), msr (20), b -> 4 (24).
  const uint32_t insns[7] = {
      kNop, kNop, kNop, kBlrX9, kNop, kNop, encode_b(4 - 24),
  };
  const A64SourceMapViewEntry smap[2] = {
      {0x82001000u, 0u},
      {0x82001004u, 4u},
  };
  A64JitStackFrameReloc reloc{};
  assert(ClassifyA64CallReturnSite(
      reinterpret_cast<const uint8_t*>(insns), sizeof(insns),
      /*tail_code_offset=*/12u, smap, 2u, 0x82001000u,
      StackLayout::GUEST_STACK_SIZE, 0u, /*ret_offset=*/16u, false, 0u, false,
      &reloc));
  assert(reloc.kind ==
         static_cast<uint8_t>(A64JitFrameRelocKind::kTailPreemptYield));
  assert(reloc.guest_target_pc == 0x82001004u);
  size_t resolved = 0;
  assert(ResolveA64RelocatedReturnOffset(
      reloc, reinterpret_cast<const uint8_t*>(insns), sizeof(insns),
      /*tail_code_offset=*/12u, StackLayout::GUEST_STACK_SIZE, smap, 2u,
      &resolved));
  assert(resolved == 16u);
}

void TestConcurrentTrackersTsan() {
  constexpr int kThreads = 4;
  constexpr int kIters = 2000;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([t]() {
      A64FpcrTracker tracker;
      for (int i = 0; i < kIters; ++i) {
        const bool vmx = ((i + t) & 1) != 0;
        tracker.Reset(3, 3, vmx);
        tracker.BindLabelToBlock(0, 0);
        tracker.BindLabelToBlock(1, 1);
        tracker.BindLabelToBlock(2, 2);
        tracker.AddExpectedPred(0);
        tracker.AddExpectedPred(1);
        tracker.AddExpectedPred(2);
        tracker.AddExpectedPred(2);
        tracker.RecordEdge(0, FPCRMode::Fpu);
        assert(tracker.BeginBlock(0) == FPCRMode::Fpu);
        if (vmx) {
          tracker.set_mode(FPCRMode::Vmx);
        }
        tracker.RecordEdge(1, tracker.mode());
        tracker.RecordEdge(2, tracker.mode());
        assert(tracker.BeginBlock(1) == (vmx ? FPCRMode::Vmx : FPCRMode::Fpu));
        tracker.MergeAfterPossibleHostCall();
        assert(tracker.mode() == (vmx ? FPCRMode::Unknown : FPCRMode::Fpu));
        tracker.RecordEdge(2, tracker.mode());
        assert(tracker.BeginBlock(2) ==
               (vmx ? FPCRMode::Unknown : FPCRMode::Fpu));
        tracker.Clear();
      }
      const std::string diff =
          xe::cpu::backend::a64::FormatA64CodegenFingerprintDiff(
              xe::cpu::backend::a64::kA64CodegenBitDirectCalls,
              xe::cpu::backend::a64::kA64CodegenKnownBitsMask);
      assert(diff.find("a64_cross_block_fpcr(0->1)") != std::string::npos);
    });
  }
  for (auto& w : workers) {
    w.join();
  }
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string a64_dir =
      cpp_root + "/xenia/src/xenia/cpu/backend/a64/";
  const std::string emitter_h = ReadFile(a64_dir + "a64_emitter.h");
  const std::string emitter_cc = ReadFile(a64_dir + "a64_emitter.cc");
  const std::string backend_cc = ReadFile(a64_dir + "a64_backend.cc");
  const std::string seq_mem_cc = ReadFile(a64_dir + "a64_seq_memory.cc");
  const std::string seq_ctrl_cc = ReadFile(a64_dir + "a64_seq_control.cc");
  const std::string sequences_cc = ReadFile(a64_dir + "a64_sequences.cc");
  const std::string ppc_fpu_cc =
      ReadFile(cpp_root + "/xenia/src/xenia/cpu/ppc/ppc_emit_fpu.cc");

  // Flat-vector FPCR tracker (no unordered_map in A64Emitter).
  RequireContains(emitter_h, "#include \"xenia/cpu/backend/a64/a64_fpcr_tracker.h\"",
                  "emitter_h_include_tracker");
  RequireContains(emitter_h, "A64FpcrTracker fpcr_tracker_;",
                  "emitter_h_tracker_member");
  RequireNotContains(emitter_h, "expected_preds_", "emitter_h_no_map_preds");
  RequireNotContains(emitter_h, "incoming_fpcr_", "emitter_h_no_map_incoming");
  RequireNotContains(emitter_h, "label_blocks_", "emitter_h_no_map_labels");

  // Critical TryEmitInlineHleSync FPCR guard in CallExtern.
  const size_t hle_pos = emitter_cc.find("if (TryEmitInlineHleSync(");
  assert(hle_pos != std::string::npos);
  const size_t hle_end = emitter_cc.find("return;", hle_pos);
  assert(hle_end != std::string::npos && hle_end - hle_pos < 600);
  const std::string hle_block = emitter_cc.substr(hle_pos, hle_end - hle_pos);
  RequireContains(hle_block, "MergeFpcrModeAfterConditional(entry_mode);",
                  "call_extern_hle_fpcr_guard");

  // Preempt yield tail restores Vmx mode, and Emit resets tail FPCR tracking.
  RequireContains(emitter_cc, "if (held_mode == FPCRMode::Vmx)",
                  "preempt_tail_vmx_restore");
  RequireContains(emitter_cc, "fpcr_tracker_.set_mode(UntrackedFpcrMode());",
                  "tail_emit_reset_fpcr");

  // Thunks & backend fingerprint / ordered float compare / LRCPC lwarx.
  RequireContains(backend_cc, "machine_info_.supports_ordered_float_compare = true;",
                  "backend_ordered_float_compare");
  RequireContains(backend_cc, "/*guest_mem_uxtw_fp_swap=*/true",
                  "backend_fp_a3");
  RequireContains(backend_cc, "/*cross_block_fpcr=*/true",
                  "backend_fp_a4");
  RequireContains(backend_cc, "kA64EmitLRCPC", "backend_lwarx_lrcpc_guard");

  // Verify EmitResolveFunctionThunk and EmitPatchDirectCallThunk both save/restore FPCR.
  const size_t resolve_pos =
      backend_cc.find("A64HelperEmitter::EmitResolveFunctionThunk");
  const size_t patch_pos =
      backend_cc.find("A64HelperEmitter::EmitPatchDirectCallThunk");
  assert(resolve_pos != std::string::npos && patch_pos != std::string::npos);
  RequireContains(backend_cc.substr(resolve_pos, 1600), "EmitEnterHostFpcr()",
                  "resolve_thunk_enter_fpcr");
  RequireContains(backend_cc.substr(resolve_pos, 1600), "EmitRestoreGuestFpcr()",
                  "resolve_thunk_restore_fpcr");
  RequireContains(backend_cc.substr(patch_pos, 1600), "EmitEnterHostFpcr()",
                  "patch_direct_thunk_enter_fpcr");
  RequireContains(backend_cc.substr(patch_pos, 1600), "EmitRestoreGuestFpcr()",
                  "patch_direct_thunk_restore_fpcr");

  // A3/A8 memory sequences: GuestMemOperand with skip_skew + UseLrcpcForTsoLoad preserved.
  RequireContains(seq_mem_cc, "GuestMemOperand(", "seq_mem_guest_mem_operand");
  RequireContains(seq_mem_cc, "LOAD_STORE_NO_PHYSICAL_SKEW",
                  "seq_mem_skip_skew");
  RequireContains(seq_mem_cc, "UseLrcpcForTsoLoad(i.instr)",
                  "seq_mem_tso_lrcpc_preserved");
  RequireContains(seq_mem_cc, "MergeFpcrModeAfterPossibleHostCall()",
                  "seq_mem_reserved_load_fpcr_merge");
  RequireContains(seq_mem_cc, "rev32(", "seq_mem_fp_vec_rev32");
  RequireContains(seq_mem_cc, "rev64(", "seq_mem_fp_vec_rev64");

  // Control flow FPCR transitions.
  RequireContains(seq_ctrl_cc, "EnsureFpuFpcrModeForTransition()",
                  "seq_ctrl_return_fpu_transition");
  RequireContains(seq_ctrl_cc, "MergeFpcrModeAfterConditional(",
                  "seq_ctrl_call_true_merge");

  // A4 sequences: AddFpuModeTail, 1-compare fcmp, vector-bank float bit casts.
  RequireContains(sequences_cc, "FloatCompareFlagsAlreadySet(",
                  "sequences_fcmp_flags_reuse");
  RequireContains(sequences_cc, "AddFpuModeTail(", "sequences_add_fpu_tail");
  RequireContains(sequences_cc, "IsNeverDenormalDouble(",
                  "sequences_never_denormal");
  RequireContains(sequences_cc, "IS_UNORDERED_F32", "sequences_is_unordered_f32");
  RequireContains(sequences_cc, "IS_UNORDERED_F64", "sequences_is_unordered_f64");
  RequireContains(sequences_cc, "SINGLE_BITS_TO_DOUBLE_F32",
                  "sequences_s2d_f32");
  RequireContains(sequences_cc, "DOUBLE_TO_SINGLE_BITS_F32",
                  "sequences_d2s_f32");
  RequireContains(sequences_cc, "kGuestFpcrTable", "sequences_shared_fpcr_table");

  // PPC fcmp ordered compares fast path.
  RequireContains(ppc_fpu_cc, "HasOrderedFloatCompares()",
                  "ppc_fpu_ordered_compares");
  RequireContains(ppc_fpu_cc, "f.IsUnordered(", "ppc_fpu_is_unordered");
}

}  // namespace

int main(int argc, char** argv) {
  TestNonVmxFunctionStaysFpu();
  TestVmxCrossBlockMeetAndLoopBackEdge();
  TestTryEmitInlineHleSyncConditionalMergeGuard();
  TestA64CodegenFingerprintBits();
  TestConcurrentTrackersTsan();
  if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
    TestSourceContracts(argv[1]);
  }
  std::printf("xenolith_a64_fpcr_codegen_test: ALL PASS\n");
  return 0;
}
