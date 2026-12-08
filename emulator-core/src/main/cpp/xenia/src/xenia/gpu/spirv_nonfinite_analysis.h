/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 *                                                                            *
 * Adapted from XDroid360 (TheCafeGuy/XDroid360, commit f5c2ef55f,            *
 * BSD-3-Clause): translation-time static fixpoint +/-Inf/NaN taint analysis  *
 * for Shader Model 3 multiplication ("0 * anything = 0").                    *
 ******************************************************************************
 */

#ifndef XENIA_GPU_SPIRV_NONFINITE_ANALYSIS_H_
#define XENIA_GPU_SPIRV_NONFINITE_ANALYSIS_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace xe {
namespace gpu {

class Shader;

// 2-bit abstract domain per register component (total order, join = max):
//   kBounded (0): proven finite with |x| <= 1.0 (e.g. literal 0/1 swizzles,
//                 _sat via GLSLstd450NClamp [0,1], comparisons 0/1, frc of
//                 finite inputs, sin/cos of bounded inputs). Closed under mul
//                 (|a*b| <= 1.0); single add/sub/mad/dp*/cube of kBounded
//                 inputs cannot overflow IEEE-754 float32 and yields
//                 kFiniteUnbounded.
//   kFiniteUnbounded (1): proven finite (not +-Inf / NaN), arbitrary magnitude
//                         up to FLT_MAX. Safe as a product operand with 0
//                         (0 * finite == 0 in IEEE-754), but arithmetic ops
//                         that can overflow (mul, mad, add, sub, dp*, cube,
//                         exp) promote to kMayBeNonFinite.
//   kMayBeNonFinite (2): may hold +-Inf or NaN (PS interpolant inputs r0..r15,
//                        tfetch/vfetch outputs, unvalidated float constants cN,
//                        transcendentals, and potentially overflowing ALU ops).
enum class NonFiniteClass : uint8_t {
  kBounded = 0,
  kFiniteUnbounded = 1,
  kMayBeNonFinite = 2,
};

namespace nonfinite {

constexpr uint32_t kMaxTempRegisters = 64u;
constexpr uint32_t kMaxPsInterpolantRegisters = 16u;
constexpr uint8_t kAllComponentsBounded = 0x00u;
constexpr uint8_t kAllComponentsFiniteUnbounded = 0x55u;
constexpr uint8_t kAllComponentsMayBeNonFinite = 0xAAu;

inline constexpr NonFiniteClass Join(NonFiniteClass a, NonFiniteClass b) {
  return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
}

inline constexpr NonFiniteClass Join3(NonFiniteClass a, NonFiniteClass b,
                                      NonFiniteClass c) {
  return Join(Join(a, b), c);
}

inline constexpr bool MayBeNonFinite(NonFiniteClass c) {
  return c == NonFiniteClass::kMayBeNonFinite;
}

// |a| <= 1 and |b| <= 1 => |a * b| <= 1 (closed under arbitrary chaining).
// Otherwise finite values can overflow to +-Inf or non-finite values propagate.
inline constexpr NonFiniteClass EvalMul(NonFiniteClass a, NonFiniteClass b) {
  return (a == NonFiniteClass::kBounded && b == NonFiniteClass::kBounded)
             ? NonFiniteClass::kBounded
             : NonFiniteClass::kMayBeNonFinite;
}

// |a| <= 1 and |b| <= 1 => |a +- b| <= 2 (finite, but not <= 1 so chained or
// looped additions such as `r = r + r` soundly escalate to kMayBeNonFinite).
inline constexpr NonFiniteClass EvalAddOrSub(NonFiniteClass a,
                                             NonFiniteClass b) {
  return (a == NonFiniteClass::kBounded && b == NonFiniteClass::kBounded)
             ? NonFiniteClass::kFiniteUnbounded
             : NonFiniteClass::kMayBeNonFinite;
}

// |a|, |b|, |c| <= 1 => |a * b + c| <= 2 (finite, unbounded for chaining).
inline constexpr NonFiniteClass EvalMad(NonFiniteClass a, NonFiniteClass b,
                                        NonFiniteClass c) {
  return (a == NonFiniteClass::kBounded && b == NonFiniteClass::kBounded &&
          c == NonFiniteClass::kBounded)
             ? NonFiniteClass::kFiniteUnbounded
             : NonFiniteClass::kMayBeNonFinite;
}

// dp3/dp4/dp2add of |x| <= 1 terms yield |sum| <= 4 (finite, unbounded).
inline constexpr NonFiniteClass EvalDot(NonFiniteClass joined_operands) {
  return joined_operands == NonFiniteClass::kBounded
             ? NonFiniteClass::kFiniteUnbounded
             : NonFiniteClass::kMayBeNonFinite;
}

// cube outputs ma = 2 * major and face ID in [0, 5].
inline constexpr NonFiniteClass EvalCube(NonFiniteClass a, NonFiniteClass b) {
  return (a == NonFiniteClass::kBounded && b == NonFiniteClass::kBounded)
             ? NonFiniteClass::kFiniteUnbounded
             : NonFiniteClass::kMayBeNonFinite;
}

// frc(+-Inf) = NaN; finite inputs map into [0, 1) (kBounded).
inline constexpr NonFiniteClass EvalFrc(NonFiniteClass a) {
  return MayBeNonFinite(a) ? NonFiniteClass::kMayBeNonFinite
                           : NonFiniteClass::kBounded;
}

// sin/cos via GLSLstd450Sin/Cos only guarantee finite range reduction on
// bounded arguments; mobile SFUs can produce NaN near |x| ~ FLT_MAX.
inline constexpr NonFiniteClass EvalTrig(NonFiniteClass a) {
  return a == NonFiniteClass::kBounded ? NonFiniteClass::kBounded
                                       : NonFiniteClass::kMayBeNonFinite;
}

// floor/trunc preserve finiteness and keep [-1, 1] within {-1, 0, 1}.
inline constexpr NonFiniteClass EvalFloorOrTrunc(NonFiniteClass a) {
  return a;
}

// 2^x for |x| <= 1 is in [0.5, 2.0] (finite, unbounded); larger x overflows.
inline constexpr NonFiniteClass EvalExp(NonFiniteClass a) {
  return a == NonFiniteClass::kBounded ? NonFiniteClass::kFiniteUnbounded
                                       : NonFiniteClass::kMayBeNonFinite;
}

// Guest float constant registers cN are populated at draw time and may contain
// +-Inf or NaN unless the caller explicitly guarantees finite constants (in
// which case they are still unbounded so c0 * c1 models overflow).
inline constexpr NonFiniteClass EvalConstantFloat(
    bool assume_constants_finite = false) {
  return assume_constants_finite ? NonFiniteClass::kFiniteUnbounded
                                 : NonFiniteClass::kMayBeNonFinite;
}

// Unspecialized texture/vertex fetches (HDR FP16, 7e3, R32F, depth, float VB)
// may produce +-Inf or NaN.
inline constexpr NonFiniteClass EvalFetch() {
  return NonFiniteClass::kMayBeNonFinite;
}

// Compact 2-bit-per-component register state (64 bytes for 64 vec4 temps).
struct DomainState {
  std::array<uint8_t, kMaxTempRegisters> temps{};
  // Previous scalar result (`ps`), stored BEFORE result.is_clamped NClamp!
  NonFiniteClass prev = NonFiniteClass::kBounded;
  // Upper bound of all dynamically addressed (relative) writes.
  NonFiniteClass relative = NonFiniteClass::kBounded;

  bool operator==(const DomainState& other) const {
    return temps == other.temps && prev == other.prev &&
           relative == other.relative;
  }

  NonFiniteClass GetTempComp(uint32_t reg, uint32_t comp) const {
    const uint8_t raw = (temps[reg & 63u] >> ((comp & 3u) * 2u)) & 0x3u;
    return raw >= 2u ? NonFiniteClass::kMayBeNonFinite
                     : static_cast<NonFiniteClass>(raw);
  }

  void SetTempComp(uint32_t reg, uint32_t comp, NonFiniteClass value) {
    const uint32_t shift = (comp & 3u) * 2u;
    uint8_t& packed = temps[reg & 63u];
    packed = static_cast<uint8_t>((packed & ~(0x3u << shift)) |
                                  ((static_cast<uint8_t>(value) & 0x3u)
                                   << shift));
  }

  void JoinTempComp(uint32_t reg, uint32_t comp, NonFiniteClass value) {
    SetTempComp(reg, comp, Join(GetTempComp(reg, comp), value));
  }

  // Initializes shader entry registers:
  // - Pixel shader: interpolants r0..r(ps_interpolant_count-1) (up to r15)
  //   may arrive non-finite from degenerate triangles / VS RTZ overflow.
  // - Vertex shader (including Xenos tessellation domain shaders such as
  //   kQuadDomainCPIndexed / kTriangleDomain*, which run as kVertex):
  //   r0.x holds the vertex index and r0.xyz / r1.xyz receive finite
  //   control-point and patch indices whose magnitude may exceed 1.0
  //   (kFiniteUnbounded); vertex attributes arrive via vfetch.
  void InitializeForEntry(bool is_pixel_shader,
                          uint32_t ps_interpolant_count =
                              kMaxPsInterpolantRegisters) {
    temps.fill(kAllComponentsBounded);
    prev = NonFiniteClass::kBounded;
    relative = NonFiniteClass::kBounded;
    if (is_pixel_shader) {
      const uint32_t count =
          std::min<uint32_t>(ps_interpolant_count, kMaxPsInterpolantRegisters);
      for (uint32_t r = 0; r < count; ++r) {
        temps[r] = kAllComponentsMayBeNonFinite;
      }
    } else {
      temps[0] = kAllComponentsFiniteUnbounded;
      temps[1] = kAllComponentsFiniteUnbounded;
    }
  }

  // Writes a 4-component value using Xenos SwizzleSource encoding (0..3=xyzw,
  // 4=0, 5=1). When |is_clamped| (_sat, emitted as GLSLstd450NClamp(v, 0, 1))
  // is true, all written components become kBounded (NClamp clears +-Inf/NaN).
  void WriteComponents(uint32_t storage_index, bool is_absolute,
                       uint32_t write_mask, bool is_clamped,
                       const uint8_t swizzle_sources[4],
                       const std::array<NonFiniteClass, 4>& values,
                       bool union_only) {
    const uint32_t mask = write_mask & 0xFu;
    if (!mask) {
      return;
    }
    auto resolve_dst_comp = [&](uint32_t dst_c) -> NonFiniteClass {
      const uint8_t src = swizzle_sources[dst_c];
      if (src >= 4u) {
        // SwizzleSource::k0 / k1 -> exact finite literal 0.0 / 1.0.
        return NonFiniteClass::kBounded;
      }
      if (is_clamped) {
        // GLSLstd450NClamp(value, 0.0, 1.0) eliminates +-Inf and NaN.
        return NonFiniteClass::kBounded;
      }
      return values[src];
    };
    if (!is_absolute) {
      for (uint32_t dst_c = 0; dst_c < 4u; ++dst_c) {
        if (!(mask & (1u << dst_c))) {
          continue;
        }
        const NonFiniteClass wc = resolve_dst_comp(dst_c);
        relative = Join(relative, wc);
        if (wc != NonFiniteClass::kBounded) {
          for (uint32_t r = 0; r < kMaxTempRegisters; ++r) {
            JoinTempComp(r, dst_c, wc);
          }
        }
      }
      return;
    }
    const uint32_t reg = storage_index & 63u;
    for (uint32_t dst_c = 0; dst_c < 4u; ++dst_c) {
      if (!(mask & (1u << dst_c))) {
        continue;
      }
      const NonFiniteClass wc = resolve_dst_comp(dst_c);
      if (union_only) {
        JoinTempComp(reg, dst_c, wc);
      } else {
        SetTempComp(reg, dst_c, wc);
      }
    }
  }

  // Reads the joined class across |comps| (bitmask over logical xyzw) for an
  // operand where |swizzle_sources[i]| encodes SwizzleSource (0..3=xyzw,
  // 4=0, 5=1).
  NonFiniteClass ReadOperand(bool is_register, bool is_constant_float,
                             uint32_t storage_index, bool is_absolute,
                             const uint8_t swizzle_sources[4], uint32_t comps,
                             bool assume_constants_finite = false) const {
    uint32_t source_mask = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
      if (!(comps & (1u << i))) {
        continue;
      }
      const uint8_t src = swizzle_sources[i];
      if (src < 4u) {
        source_mask |= 1u << src;
      }
    }
    if (!source_mask) {
      // Every requested component is literal 0.0 or 1.0 (SwizzleSource k0/k1).
      return NonFiniteClass::kBounded;
    }
    if (is_constant_float) {
      return EvalConstantFloat(assume_constants_finite);
    }
    if (!is_register) {
      return NonFiniteClass::kMayBeNonFinite;
    }
    if (!is_absolute) {
      NonFiniteClass acc = relative;
      for (uint32_t r = 0; r < kMaxTempRegisters; ++r) {
        for (uint32_t src_c = 0; src_c < 4u; ++src_c) {
          if (source_mask & (1u << src_c)) {
            acc = Join(acc, GetTempComp(r, src_c));
            if (acc == NonFiniteClass::kMayBeNonFinite) {
              return acc;
            }
          }
        }
      }
      return acc;
    }
    const uint32_t reg = storage_index & 63u;
    NonFiniteClass acc = NonFiniteClass::kBounded;
    for (uint32_t src_c = 0; src_c < 4u; ++src_c) {
      if (source_mask & (1u << src_c)) {
        acc = Join(acc, GetTempComp(reg, src_c));
      }
    }
    return acc;
  }
};

}  // namespace nonfinite

// Analyzes which multiplication operands in |shader| may hold +-Inf or NaN.
// Populates |out| indexed by guest ALU instruction address (ucode_dwords / 3):
//   bit 0: vector product operand 0 may be non-finite
//   bit 1: vector product operand 1 may be non-finite
//   bit 2: scalar product operand 0 may be non-finite
//   bit 3: scalar product operand 1 may be non-finite
// Where both operands of a product are proven finite (bits == 0), native IEEE
// OpFMul can be emitted without the Shader Model 3 zero-select; where only one
// operand may be non-finite, only the finite operand needs to be tested for 0.
void AnalyzeShaderNonFiniteOperands(const Shader& shader,
                                    std::vector<uint8_t>& out);

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_SPIRV_NONFINITE_ANALYSIS_H_
