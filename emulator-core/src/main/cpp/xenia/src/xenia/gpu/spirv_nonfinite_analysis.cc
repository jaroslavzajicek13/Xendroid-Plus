/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 *                                                                            *
 * Adapted from XDroid360 (TheCafeGuy/XDroid360, commit f5c2ef55f,            *
 * BSD-3-Clause): translation-time static fixpoint +/-Inf/NaN taint analysis. *
 ******************************************************************************
 */

#include "xenia/gpu/spirv_nonfinite_analysis.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "xenia/gpu/shader.h"
#include "xenia/gpu/ucode.h"

namespace xe {
namespace gpu {

namespace {

using ucode::AluScalarOpcode;
using ucode::AluVectorOpcode;
using ucode::ControlFlowOpcode;
using ucode::FetchOpcode;

constexpr uint32_t kMaxIterations = 64u;
constexpr uint8_t kAllMayBeNonFinite = 0x0Fu;

constexpr std::array<NonFiniteClass, 4> Splat(NonFiniteClass c) {
  return {c, c, c, c};
}

bool HasFetchDestination(FetchOpcode opcode) {
  switch (opcode) {
    case FetchOpcode::kVertexFetch:
    case FetchOpcode::kTextureFetch:
    case FetchOpcode::kGetTextureBorderColorFrac:
    case FetchOpcode::kGetTextureComputedLod:
    case FetchOpcode::kGetTextureGradients:
    case FetchOpcode::kGetTextureWeights:
      return true;
    case FetchOpcode::kSetTextureLod:
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      return false;
    default:
      return false;
  }
}

struct ExecEntry {
  uint32_t address = 0;
  bool is_fetch = false;
  // Conditional exec or predicated: the writes may not happen.
  bool may_skip = false;
  ParsedAluInstruction alu{};
  InstructionResult fetch_result{};
};

struct NonFiniteAnalyzer {
  nonfinite::DomainState state{};
  bool assume_constants_finite = false;

  bool operator==(const NonFiniteAnalyzer& other) const {
    return state == other.state;
  }

  NonFiniteClass Operand(const InstructionOperand& op, uint32_t comps) const {
    uint8_t swiz[4];
    for (uint32_t i = 0; i < 4u; ++i) {
      swiz[i] = static_cast<uint8_t>(op.GetComponent(i));
    }
    return state.ReadOperand(
        op.storage_source == InstructionStorageSource::kRegister,
        op.storage_source == InstructionStorageSource::kConstantFloat,
        op.storage_index,
        op.storage_addressing_mode ==
            InstructionStorageAddressingMode::kAbsolute,
        swiz, comps, assume_constants_finite);
  }

  NonFiniteClass OperandComp(const InstructionOperand& op,
                             uint32_t comp) const {
    return Operand(op, 1u << (comp & 3u));
  }

  std::array<NonFiniteClass, 4> VectorResult(
      const ParsedAluInstruction& instr) const {
    switch (instr.vector_opcode) {
      case AluVectorOpcode::kSeq:
      case AluVectorOpcode::kSgt:
      case AluVectorOpcode::kSge:
      case AluVectorOpcode::kSne:
      case AluVectorOpcode::kKillEq:
      case AluVectorOpcode::kKillGt:
      case AluVectorOpcode::kKillGe:
      case AluVectorOpcode::kKillNe:
        return Splat(NonFiniteClass::kBounded);

      case AluVectorOpcode::kAdd: {
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] = nonfinite::EvalAddOrSub(
              OperandComp(instr.vector_operands[0], c),
              OperandComp(instr.vector_operands[1], c));
        }
        return out;
      }

      case AluVectorOpcode::kMul: {
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] = nonfinite::EvalMul(
              OperandComp(instr.vector_operands[0], c),
              OperandComp(instr.vector_operands[1], c));
        }
        return out;
      }

      case AluVectorOpcode::kMad: {
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] = nonfinite::EvalMad(
              OperandComp(instr.vector_operands[0], c),
              OperandComp(instr.vector_operands[1], c),
              OperandComp(instr.vector_operands[2], c));
        }
        return out;
      }

      case AluVectorOpcode::kMax:
      case AluVectorOpcode::kMin:
      case AluVectorOpcode::kMaxA: {
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] = nonfinite::Join(OperandComp(instr.vector_operands[0], c),
                                   OperandComp(instr.vector_operands[1], c));
        }
        return out;
      }

      case AluVectorOpcode::kCndEq:
      case AluVectorOpcode::kCndGe:
      case AluVectorOpcode::kCndGt: {
        // Selects src1 or src2; src0 only drives the predicate comparison.
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] = nonfinite::Join(OperandComp(instr.vector_operands[1], c),
                                   OperandComp(instr.vector_operands[2], c));
        }
        return out;
      }

      case AluVectorOpcode::kFrc: {
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] =
              nonfinite::EvalFrc(OperandComp(instr.vector_operands[0], c));
        }
        return out;
      }

      case AluVectorOpcode::kTrunc:
      case AluVectorOpcode::kFloor: {
        std::array<NonFiniteClass, 4> out{};
        for (uint32_t c = 0; c < 4u; ++c) {
          out[c] = nonfinite::EvalFloorOrTrunc(
              OperandComp(instr.vector_operands[0], c));
        }
        return out;
      }

      case AluVectorOpcode::kDp4:
        return Splat(nonfinite::EvalDot(nonfinite::Join(
            Operand(instr.vector_operands[0], 0b1111u),
            Operand(instr.vector_operands[1], 0b1111u))));

      case AluVectorOpcode::kDp3:
        return Splat(nonfinite::EvalDot(nonfinite::Join(
            Operand(instr.vector_operands[0], 0b0111u),
            Operand(instr.vector_operands[1], 0b0111u))));

      case AluVectorOpcode::kDp2Add:
        return Splat(nonfinite::EvalDot(nonfinite::Join3(
            Operand(instr.vector_operands[0], 0b0011u),
            Operand(instr.vector_operands[1], 0b0011u),
            Operand(instr.vector_operands[2], 0b0001u))));

      case AluVectorOpcode::kCube:
        return Splat(nonfinite::EvalCube(
            Operand(instr.vector_operands[0], 0b1111u),
            Operand(instr.vector_operands[1], 0b1111u)));

      case AluVectorOpcode::kMax4:
        return Splat(Operand(instr.vector_operands[0], 0b1111u));

      case AluVectorOpcode::kSetpEqPush:
      case AluVectorOpcode::kSetpNePush:
      case AluVectorOpcode::kSetpGtPush:
      case AluVectorOpcode::kSetpGePush:
        return Splat(nonfinite::EvalAddOrSub(
            Operand(instr.vector_operands[0], 0b0001u),
            NonFiniteClass::kBounded));

      case AluVectorOpcode::kDst:
        return {
            NonFiniteClass::kBounded,
            nonfinite::EvalMul(OperandComp(instr.vector_operands[0], 1u),
                               OperandComp(instr.vector_operands[1], 1u)),
            OperandComp(instr.vector_operands[0], 2u),
            OperandComp(instr.vector_operands[1], 3u),
        };

      default:
        return Splat(NonFiniteClass::kMayBeNonFinite);
    }
  }

  NonFiniteClass ScalarResult(const ParsedAluInstruction& instr) const {
    const InstructionOperand& op0 = instr.scalar_operands[0];
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kSeqs:
      case AluScalarOpcode::kSgts:
      case AluScalarOpcode::kSges:
      case AluScalarOpcode::kSnes:
      case AluScalarOpcode::kSetpEq:
      case AluScalarOpcode::kSetpNe:
      case AluScalarOpcode::kSetpGt:
      case AluScalarOpcode::kSetpGe:
      case AluScalarOpcode::kKillsEq:
      case AluScalarOpcode::kKillsGt:
      case AluScalarOpcode::kKillsGe:
      case AluScalarOpcode::kKillsNe:
      case AluScalarOpcode::kKillsOne:
        return NonFiniteClass::kBounded;

      case AluScalarOpcode::kAdds:
      case AluScalarOpcode::kSubs:
        return nonfinite::EvalAddOrSub(Operand(op0, 0b0001u),
                                       Operand(op0, 0b0010u));

      case AluScalarOpcode::kAddsPrev:
      case AluScalarOpcode::kSubsPrev:
        return nonfinite::EvalAddOrSub(Operand(op0, 0b0001u), state.prev);

      case AluScalarOpcode::kMuls:
        return nonfinite::EvalMul(Operand(op0, 0b0001u), Operand(op0, 0b0010u));

      case AluScalarOpcode::kMulsPrev:
        return nonfinite::EvalMul(Operand(op0, 0b0001u), state.prev);

      case AluScalarOpcode::kMulsc0:
      case AluScalarOpcode::kMulsc1:
        return nonfinite::EvalMul(
            Operand(op0, 0b0001u),
            Operand(instr.scalar_operands[1], 0b0001u));

      case AluScalarOpcode::kAddsc0:
      case AluScalarOpcode::kAddsc1:
      case AluScalarOpcode::kSubsc0:
      case AluScalarOpcode::kSubsc1:
        return nonfinite::EvalAddOrSub(
            Operand(op0, 0b0001u),
            Operand(instr.scalar_operands[1], 0b0001u));

      case AluScalarOpcode::kMaxs:
      case AluScalarOpcode::kMins:
      case AluScalarOpcode::kMaxAs:
      case AluScalarOpcode::kMaxAsf:
        return nonfinite::Join(Operand(op0, 0b0001u), Operand(op0, 0b0010u));

      case AluScalarOpcode::kFrcs:
        return nonfinite::EvalFrc(Operand(op0, 0b0001u));

      case AluScalarOpcode::kSin:
      case AluScalarOpcode::kCos:
        return nonfinite::EvalTrig(Operand(op0, 0b0001u));

      case AluScalarOpcode::kTruncs:
      case AluScalarOpcode::kFloors:
        return nonfinite::EvalFloorOrTrunc(Operand(op0, 0b0001u));

      case AluScalarOpcode::kExp:
        return nonfinite::EvalExp(Operand(op0, 0b0001u));

      case AluScalarOpcode::kSetpInv:
      case AluScalarOpcode::kSetpRstr:
        return Operand(op0, 0b0001u);

      case AluScalarOpcode::kSetpPop:
        return nonfinite::EvalAddOrSub(Operand(op0, 0b0001u),
                                       NonFiniteClass::kBounded);

      case AluScalarOpcode::kLog:
      case AluScalarOpcode::kLogc:
      case AluScalarOpcode::kRcp:
      case AluScalarOpcode::kRcpc:
      case AluScalarOpcode::kRcpf:
      case AluScalarOpcode::kRsq:
      case AluScalarOpcode::kRsqc:
      case AluScalarOpcode::kRsqf:
      case AluScalarOpcode::kSqrt:
      case AluScalarOpcode::kSetpClr:
      case AluScalarOpcode::kMulsPrev2:
        return NonFiniteClass::kMayBeNonFinite;

      case AluScalarOpcode::kRetainPrev:
        return state.prev;

      default:
        return NonFiniteClass::kMayBeNonFinite;
    }
  }

  // Bits 0/1: vector product operand 0/1, bits 2/3: scalar product operand 0/1,
  // matching ZeroIfAnyOperandIsZero argument order. Both kBounded and
  // kFiniteUnbounded are proven finite (0 * finite == 0 in IEEE-754).
  uint8_t Products(const ParsedAluInstruction& instr) const {
    uint32_t bits = 0u;
    switch (instr.vector_opcode) {
      case AluVectorOpcode::kMul:
      case AluVectorOpcode::kMad: {
        const uint32_t comps =
            instr.vector_and_constant_result.GetUsedResultComponents();
        if (comps) {
          bits |= uint32_t(nonfinite::MayBeNonFinite(
              Operand(instr.vector_operands[0], comps)));
          bits |= uint32_t(nonfinite::MayBeNonFinite(
                      Operand(instr.vector_operands[1], comps)))
                  << 1;
        }
      } break;
      case AluVectorOpcode::kDp4:
        bits |= uint32_t(nonfinite::MayBeNonFinite(
            Operand(instr.vector_operands[0], 0b1111u)));
        bits |= uint32_t(nonfinite::MayBeNonFinite(
                    Operand(instr.vector_operands[1], 0b1111u)))
                << 1;
        break;
      case AluVectorOpcode::kDp3:
        bits |= uint32_t(nonfinite::MayBeNonFinite(
            Operand(instr.vector_operands[0], 0b0111u)));
        bits |= uint32_t(nonfinite::MayBeNonFinite(
                    Operand(instr.vector_operands[1], 0b0111u)))
                << 1;
        break;
      case AluVectorOpcode::kDp2Add:
        bits |= uint32_t(nonfinite::MayBeNonFinite(
            Operand(instr.vector_operands[0], 0b0011u)));
        bits |= uint32_t(nonfinite::MayBeNonFinite(
                    Operand(instr.vector_operands[1], 0b0011u)))
                << 1;
        break;
      case AluVectorOpcode::kDst:
        bits |= uint32_t(nonfinite::MayBeNonFinite(
            Operand(instr.vector_operands[0], 0b0010u)));
        bits |= uint32_t(nonfinite::MayBeNonFinite(
                    Operand(instr.vector_operands[1], 0b0010u)))
                << 1;
        break;
      default:
        break;
    }
    const InstructionOperand& op0 = instr.scalar_operands[0];
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kMuls:
        bits |=
            uint32_t(nonfinite::MayBeNonFinite(Operand(op0, 0b0001u))) << 2;
        bits |=
            uint32_t(nonfinite::MayBeNonFinite(Operand(op0, 0b0010u))) << 3;
        break;
      case AluScalarOpcode::kMulsPrev:
        bits |=
            uint32_t(nonfinite::MayBeNonFinite(Operand(op0, 0b0001u))) << 2;
        bits |= uint32_t(nonfinite::MayBeNonFinite(state.prev)) << 3;
        break;
      case AluScalarOpcode::kMulsPrev2:
        // The multiplication branch already requires isfinite(ps).
        bits |=
            uint32_t(nonfinite::MayBeNonFinite(Operand(op0, 0b0001u))) << 2;
        break;
      case AluScalarOpcode::kMulsc0:
      case AluScalarOpcode::kMulsc1:
        bits |=
            uint32_t(nonfinite::MayBeNonFinite(Operand(op0, 0b0001u))) << 2;
        bits |= uint32_t(nonfinite::MayBeNonFinite(
                    Operand(instr.scalar_operands[1], 0b0001u)))
                << 3;
        break;
      default:
        break;
    }
    return static_cast<uint8_t>(bits);
  }

  void Write(const InstructionResult& result,
             const std::array<NonFiniteClass, 4>& values, bool union_only) {
    const uint32_t mask = result.GetUsedWriteMask();
    if (result.storage_target != InstructionStorageTarget::kRegister || !mask) {
      return;
    }
    uint8_t swiz[4];
    for (uint32_t i = 0; i < 4u; ++i) {
      swiz[i] = static_cast<uint8_t>(result.components[i]);
    }
    state.WriteComponents(
        result.storage_index,
        result.storage_addressing_mode ==
            InstructionStorageAddressingMode::kAbsolute,
        mask, result.is_clamped, swiz, values, union_only);
  }

  void Step(const ExecEntry& entry, bool union_only) {
    const bool keep = union_only || entry.may_skip;
    if (entry.is_fetch) {
      Write(entry.fetch_result, Splat(nonfinite::EvalFetch()), keep);
      return;
    }
    const ParsedAluInstruction& instr = entry.alu;
    const std::array<NonFiniteClass, 4> vector_vals = VectorResult(instr);
    const NonFiniteClass scalar_val = ScalarResult(instr);
    Write(instr.vector_and_constant_result, vector_vals, keep);
    Write(instr.scalar_result, Splat(scalar_val), keep);
    // `ps` (var_main_previous_scalar_) is stored BEFORE StoreResult applies
    // result.is_clamped (NClamp), so it retains the unclamped scalar_val.
    if (instr.scalar_opcode != AluScalarOpcode::kRetainPrev) {
      state.prev = keep ? nonfinite::Join(state.prev, scalar_val) : scalar_val;
    }
  }
};

}  // namespace

void AnalyzeShaderNonFiniteOperands(const Shader& shader,
                                    std::vector<uint8_t>& out) {
  const std::vector<uint32_t>& ucode = shader.ucode_data();
  const uint32_t address_count = static_cast<uint32_t>(ucode.size() / 3u);
  out.assign(address_count, kAllMayBeNonFinite);
  if (!address_count) {
    return;
  }

  std::vector<ExecEntry> entries;
  bool loopy = false;
  ucode::VertexFetchInstruction previous_vfetch_full{};
  for (uint32_t i = 0; i < shader.cf_pair_index_bound(); ++i) {
    ucode::ControlFlowInstruction cf_ab[2];
    ucode::UnpackControlFlowInstructions(ucode.data() + i * 3u, cf_ab);
    for (const auto& cf : cf_ab) {
      const ControlFlowOpcode opcode = cf.opcode();
      switch (opcode) {
        case ControlFlowOpcode::kLoopStart:
        case ControlFlowOpcode::kLoopEnd:
        case ControlFlowOpcode::kCondCall:
        case ControlFlowOpcode::kReturn:
        case ControlFlowOpcode::kCondJmp:
          loopy = true;
          break;
        default:
          break;
      }
      if (!ucode::IsControlFlowOpcodeExec(opcode)) {
        continue;
      }
      const bool conditional = opcode != ControlFlowOpcode::kExec &&
                               opcode != ControlFlowOpcode::kExecEnd;
      uint32_t sequence = cf.exec.sequence();
      for (uint32_t k = 0; k < cf.exec.count(); ++k, sequence >>= 2) {
        const uint32_t address = cf.exec.address() + k;
        if (address >= address_count) {
          continue;
        }
        const uint32_t* op_ptr = ucode.data() + address * 3u;
        if (sequence & 1u) {
          const auto& fetch_op =
              *reinterpret_cast<const ucode::FetchInstruction*>(op_ptr);
          const FetchOpcode fetch_opcode = fetch_op.opcode();
          if (fetch_opcode == FetchOpcode::kVertexFetch) {
            const ucode::VertexFetchInstruction& vfetch_op =
                fetch_op.vertex_fetch();
            ParsedVertexFetchInstruction vfetch{};
            if (ParseVertexFetchInstruction(vfetch_op, previous_vfetch_full,
                                            vfetch)) {
              previous_vfetch_full = vfetch_op;
            }
            ExecEntry entry;
            entry.address = address;
            entry.is_fetch = true;
            entry.may_skip = conditional || vfetch.is_predicated;
            entry.fetch_result = vfetch.result;
            entries.push_back(entry);
          } else if (HasFetchDestination(fetch_opcode)) {
            ParsedTextureFetchInstruction tfetch{};
            ParseTextureFetchInstruction(fetch_op.texture_fetch(), tfetch);
            ExecEntry entry;
            entry.address = address;
            entry.is_fetch = true;
            entry.may_skip = conditional || tfetch.is_predicated;
            entry.fetch_result = tfetch.result;
            entries.push_back(entry);
          }
          continue;
        }
        ExecEntry entry;
        entry.address = address;
        entry.is_fetch = false;
        ParseAluInstruction(
            *reinterpret_cast<const ucode::AluInstruction*>(op_ptr),
            shader.type(), entry.alu);
        entry.may_skip = conditional || entry.alu.is_predicated;
        entries.push_back(entry);
      }
    }
  }

  NonFiniteAnalyzer analyzer;
  const bool is_pixel_shader = shader.type() == xenos::ShaderType::kPixel;
  const uint32_t ps_interpolant_count =
      (shader.uses_register_dynamic_addressing() || !shader.is_ucode_analyzed())
          ? nonfinite::kMaxPsInterpolantRegisters
          : std::min<uint32_t>(nonfinite::kMaxPsInterpolantRegisters,
                               shader.register_static_address_bound());
  analyzer.state.InitializeForEntry(is_pixel_shader, ps_interpolant_count);

  if (loopy) {
    uint32_t iteration = 0u;
    for (;; ++iteration) {
      if (iteration == kMaxIterations) {
        return;
      }
      const NonFiniteAnalyzer before = analyzer;
      for (const ExecEntry& entry : entries) {
        analyzer.Step(entry, /*union_only=*/true);
      }
      if (analyzer == before) {
        break;
      }
    }
  }

  std::vector<bool> seen(address_count);
  for (const ExecEntry& entry : entries) {
    if (!entry.is_fetch) {
      const uint8_t bits = analyzer.Products(entry.alu);
      if (seen[entry.address]) {
        out[entry.address] |= bits;
      } else {
        out[entry.address] = bits;
        seen[entry.address] = true;
      }
    }
    if (!loopy) {
      analyzer.Step(entry, /*union_only=*/false);
    }
  }
}

}  // namespace gpu
}  // namespace xe
