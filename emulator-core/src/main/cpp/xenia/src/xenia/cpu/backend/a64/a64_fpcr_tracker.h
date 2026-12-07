/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_CPU_BACKEND_A64_A64_FPCR_TRACKER_H_
#define XENIA_CPU_BACKEND_A64_A64_FPCR_TRACKER_H_

#include <cstdint>
#include <vector>

namespace xe {
namespace cpu {
namespace backend {
namespace a64 {

enum class FPCRMode : uint32_t { Unknown, Fpu, Vmx };

// Flat-vector cross-block FPCR mode tracker indexed by block index and HIR
// label ID (replaces std::unordered_map lookups with reusable contiguous
// arrays).
//
// Contract (xenia-edge fc0ed6e81, 8f2154246, df7d6d95d):
// - Every guest function is entered and exited, and every guest call made, in
//   FPCRMode::Fpu.
// - GuestToHostThunk enters host FPCR and returns in FPCRMode::Fpu.
// - Inline fast-paths that bypass GuestToHostThunk on their uncontended path
//   (such as TryEmitInlineHleSync in CallExtern) MUST merge with entry_mode via
//   MergeAfterConditional(entry_mode) instead of setting FPCRMode::Fpu blindly.
// - Functions that never touch VEC128 stay in FPCRMode::Fpu throughout
//   (UntrackedMode() == FPCRMode::Fpu), eliminating msr FPCR writes completely.
class A64FpcrTracker {
 public:
  static constexpr uint32_t kInvalidBlockIndex = 0xFFFFFFFFu;

  struct IncomingState {
    FPCRMode meet = FPCRMode::Unknown;
    uint32_t count = 0;
  };

  void Reset(uint32_t block_count, uint32_t label_id_capacity,
             bool function_has_vmx) {
    function_has_vmx_ = function_has_vmx;
    expected_preds_.assign(block_count, 0u);
    incoming_.assign(block_count, IncomingState{});
    label_to_block_.assign(label_id_capacity, kInvalidBlockIndex);
    mode_ = FPCRMode::Fpu;
  }

  void BindLabelToBlock(uint32_t label_id, uint32_t block_index) {
    if (label_id < label_to_block_.size()) {
      label_to_block_[label_id] = block_index;
    }
  }

  uint32_t ResolveLabelBlock(uint32_t label_id) const {
    return label_id < label_to_block_.size() ? label_to_block_[label_id]
                                             : kInvalidBlockIndex;
  }

  void AddExpectedPred(uint32_t block_index) {
    if (block_index < expected_preds_.size()) {
      ++expected_preds_[block_index];
    }
  }

  void RecordEdge(uint32_t target_block_index, FPCRMode mode) {
    if (target_block_index >= incoming_.size()) {
      return;
    }
    IncomingState& in = incoming_[target_block_index];
    if (in.count == 0u) {
      in.meet = mode;
    } else if (in.meet != mode) {
      in.meet = FPCRMode::Unknown;
    }
    ++in.count;
  }

  // Start in the meet of the incoming FPCR modes once every incoming edge has
  // been emitted. A loop header's back-edge has not been emitted yet, so it
  // starts untracked (Unknown in a VMX function, Fpu in any other).
  FPCRMode BeginBlock(uint32_t block_index) {
    FPCRMode incoming_mode = FPCRMode::Unknown;
    if (block_index < expected_preds_.size() &&
        expected_preds_[block_index] > 0u &&
        incoming_[block_index].count == expected_preds_[block_index]) {
      incoming_mode = incoming_[block_index].meet;
    }
    mode_ =
        (incoming_mode == FPCRMode::Unknown) ? UntrackedMode() : incoming_mode;
    return mode_;
  }

  FPCRMode mode() const { return mode_; }
  void set_mode(FPCRMode mode) { mode_ = mode; }
  bool function_has_vmx() const { return function_has_vmx_; }

  FPCRMode UntrackedMode() const {
    return function_has_vmx_ ? FPCRMode::Unknown : FPCRMode::Fpu;
  }

  // Meet of the mode on a path that skipped a conditional region and the mode
  // left by the region itself.
  void MergeAfterConditional(FPCRMode skip_path_mode) {
    if (mode_ != skip_path_mode) {
      mode_ = UntrackedMode();
    }
  }

  // After a helper or inline fast-path that may either keep entry_mode or pass
  // through GuestToHostThunk (which returns in FPCRMode::Fpu).
  void MergeAfterPossibleHostCall() {
    const FPCRMode entry_mode = mode_;
    mode_ = FPCRMode::Fpu;
    MergeAfterConditional(entry_mode);
  }

  void Clear() {
    function_has_vmx_ = false;
    expected_preds_.clear();
    incoming_.clear();
    label_to_block_.clear();
    mode_ = FPCRMode::Unknown;
  }

 private:
  bool function_has_vmx_ = false;
  FPCRMode mode_ = FPCRMode::Unknown;
  std::vector<uint32_t> expected_preds_;
  std::vector<IncomingState> incoming_;
  std::vector<uint32_t> label_to_block_;
};

}  // namespace a64
}  // namespace backend
}  // namespace cpu
}  // namespace xe

#endif  // XENIA_CPU_BACKEND_A64_A64_FPCR_TRACKER_H_
