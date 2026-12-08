/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/cpu/compiler/passes/memory_sequence_combination_pass.h"

#include "xenia/base/profiling.h"

namespace xe {
namespace cpu {
namespace compiler {
namespace passes {

// TODO(benvanik): remove when enums redefined.
using namespace xe::cpu::hir;

using xe::cpu::hir::HIRBuilder;
using xe::cpu::hir::Instr;
using xe::cpu::hir::Value;

MemorySequenceCombinationPass::MemorySequenceCombinationPass()
    : CompilerPass() {}

MemorySequenceCombinationPass::~MemorySequenceCombinationPass() = default;

bool MemorySequenceCombinationPass::Run(HIRBuilder* builder) {
  // Run over all loads and stores and see if we can collapse sequences into the
  // fat opcodes. See the respective utility functions for examples.
  auto block = builder->first_block();
  while (block) {
    auto i = block->instr_head;
    while (i) {
      if (i->opcode == &OPCODE_LOAD_info ||
          i->opcode == &OPCODE_LOAD_OFFSET_info) {
        CombineLoadSequence(i);
      } else if (i->opcode == &OPCODE_STORE_info ||
                 i->opcode == &OPCODE_STORE_OFFSET_info) {
        CombineStoreSequence(i);
      }
      i = i->next;
    }
    block = block->next;
  }
  return true;
}

void MemorySequenceCombinationPass::CombineLoadSequence(Instr* i) {
  // Load with swap:
  //   v1.i32 = load v0
  //   v2.i32 = byte_swap v1.i32
  // becomes:
  //   v1.i32 = load v0, [swap]
  //
  // Load with swap and extend:
  //   v1.i32 = load v0
  //   v2.i32 = byte_swap v1.i32
  //   v3.i64 = zero_extend v2.i32
  // becomes:
  //   v1.i64 = load_convert v0, [swap|i32->i64,zero]

  if (!i->dest->use_head) {
    // No uses of the load result - ignore. Will be killed by DCE.
    return;
  }

  // Ensure all uses of the load result are BYTE_SWAP - if it's mixed we
  // shouldn't transform as we'd have to introduce new swaps!
  auto use = i->dest->use_head;
  while (use) {
    if (use->instr->opcode != &OPCODE_BYTE_SWAP_info) {
      // Not a swap.
      return;
    }
    // TODO(benvanik): allow uses by STORE (we can make that swap).
    use = use->next;
  }

  // Merge byte swap into load.
  // Note that we may have already been a swapped operation - this inverts that.
  i->flags ^= LoadStoreFlags::LOAD_STORE_BYTE_SWAP;

  // Replace use of byte swap value with loaded value.
  // It's byte_swap vN -> assign vN, so not much to do.
  use = i->dest->use_head;
  while (use) {
    auto next_use = use->next;
    use->instr->opcode = &OPCODE_ASSIGN_info;
    use->instr->flags = 0;
    use = next_use;
  }

  // TODO(benvanik): merge in extend/truncate.

  RetypeSwappedFloatLoad(i);
}

// lfs/lfd as a float load, swapped in the vector bank:
//   v1.i64 = load v0, [swap]
//   v2.i64 = assign v1.i64
//   v3.f64 = cast v2.i64
// becomes:
//   v1.f64 = load v0, [swap]
//   v2.f64 = assign v1.f64
//   v3.f64 = assign v2.f64
// so the backend does ldr d + rev64 instead of ldr x + rev x + fmov d, x.
// The single form also takes the A64 lfs path, single_bits_to_double of the
// loaded word, which has an f32-source sequence. Every use must be one of
// those, or the value is left as an integer.
void MemorySequenceCombinationPass::RetypeSwappedFloatLoad(Instr* i) {
#if XE_ARCH_ARM64
  if (i->opcode != &OPCODE_LOAD_info ||
      !(i->flags & LoadStoreFlags::LOAD_STORE_BYTE_SWAP)) {
    return;
  }
  const TypeName int_type = i->dest->type;
  TypeName float_type;
  if (int_type == INT32_TYPE) {
    float_type = FLOAT32_TYPE;
  } else if (int_type == INT64_TYPE) {
    float_type = FLOAT64_TYPE;
  } else {
    return;
  }
  auto is_float_use = [&](const Instr* use) {
    if (use->opcode == &OPCODE_CAST_info) {
      return use->dest->type == float_type;
    }
    return int_type == INT32_TYPE &&
           use->opcode == &OPCODE_SINGLE_BITS_TO_DOUBLE_info;
  };
  for (auto use = i->dest->use_head; use; use = use->next) {
    // The byte swaps CombineLoadSequence turned into assigns.
    const Instr* assign = use->instr;
    if (assign->opcode != &OPCODE_ASSIGN_info || !assign->dest->use_head) {
      return;
    }
    for (auto use2 = assign->dest->use_head; use2; use2 = use2->next) {
      if (!is_float_use(use2->instr)) {
        return;
      }
    }
  }
  i->dest->type = float_type;
  for (auto use = i->dest->use_head; use; use = use->next) {
    Instr* assign = use->instr;
    assign->dest->type = float_type;
    for (auto use2 = assign->dest->use_head; use2; use2 = use2->next) {
      if (use2->instr->opcode == &OPCODE_CAST_info) {
        use2->instr->opcode = &OPCODE_ASSIGN_info;
        use2->instr->flags = 0;
      }
    }
  }
#endif  // XE_ARCH_ARM64
}

void MemorySequenceCombinationPass::CombineStoreSequence(Instr* i) {
  // Store with swap:
  //   v1.i32 = ...
  //   v2.i32 = byte_swap v1.i32
  //   store v0, v2.i32
  // becomes:
  //   store v0, v1.i32, [swap]
  //
  // Store with truncate and swap:
  //   v1.i64 = ...
  //   v2.i32 = truncate v1.i64
  //   v3.i32 = byte_swap v2.i32
  //   store v0, v3.i32
  // becomes:
  //   store_convert v0, v1.i64, [swap|i64->i32,trunc]

  auto src = i->src2.value;
  if (i->opcode == &OPCODE_STORE_OFFSET_info) {
    src = i->src3.value;
  }

  if (src->IsConstant()) {
    // Constant value write - ignore.
    return;
  }

  // Find source and ensure it is a byte swap.
  auto def = src->def;
  while (def && def->opcode == &OPCODE_ASSIGN_info) {
    // Skip asignments.
    def = def->src1.value->def;
  }
  if (!def || def->opcode != &OPCODE_BYTE_SWAP_info) {
    // Not a swap/not defined?
    return;
  }

  // Merge byte swap into store.
  // Note that we may have already been a swapped operation - this inverts
  // that.
  i->flags ^= LoadStoreFlags::LOAD_STORE_BYTE_SWAP;

  // Pull the original value (from before the byte swap).
  // The byte swap itself will go away in DCE.
  if (i->opcode == &OPCODE_STORE_info) {
    i->set_src2(def->src1.value);
  } else if (i->opcode == &OPCODE_STORE_OFFSET_info) {
    i->set_src3(def->src1.value);
  }

  // TODO(benvanik): extend/truncate.

  RetypeSwappedFloatStore(i);
}

// stfs/stfd as a float store, swapped in the vector bank:
//   v1.i64 = cast v0.f64            v1.i32 = double_to_single_bits v0.f64
//   store v2, v1.i64, [swap]        store v2, v1.i32, [swap]
// becomes:
//   store v2, v0.f64, [swap]        v1.f32 = double_to_single_bits v0.f64
//                                   store v2, v1.f32, [swap]
// The byte swap merged into the store is dropped here so the retyped value
// has no integer user left.
void MemorySequenceCombinationPass::RetypeSwappedFloatStore(Instr* i) {
#if XE_ARCH_ARM64
  if (i->opcode != &OPCODE_STORE_info ||
      !(i->flags & LoadStoreFlags::LOAD_STORE_BYTE_SWAP)) {
    return;
  }
  Value* src = i->src2.value;
  if (src->IsConstant() || !src->def) {
    return;
  }
  // Drop the byte swap folded into the store if nothing else reads it.
  for (auto use = src->use_head; use; use = use->next) {
    Instr* swap = use->instr;
    if (swap->opcode == &OPCODE_BYTE_SWAP_info && !swap->dest->use_head) {
      swap->UnlinkAndNOP();
      break;
    }
  }
  Instr* def = src->def;
  if (def->opcode == &OPCODE_CAST_info &&
      ((src->type == INT64_TYPE && def->src1.value->type == FLOAT64_TYPE) ||
       (src->type == INT32_TYPE && def->src1.value->type == FLOAT32_TYPE))) {
    i->set_src2(def->src1.value);
    return;
  }
  if (def->opcode == &OPCODE_DOUBLE_TO_SINGLE_BITS_info &&
      src->type == INT32_TYPE && src->use_head && !src->use_head->next &&
      src->use_head->instr == i) {
    src->type = FLOAT32_TYPE;
  }
#endif  // XE_ARCH_ARM64
}

}  // namespace passes
}  // namespace compiler
}  // namespace cpu
}  // namespace xe
