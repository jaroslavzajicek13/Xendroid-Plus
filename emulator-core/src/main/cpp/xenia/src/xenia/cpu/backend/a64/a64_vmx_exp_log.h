/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_CPU_BACKEND_A64_A64_VMX_EXP_LOG_H_
#define XENIA_CPU_BACKEND_A64_A64_VMX_EXP_LOG_H_

#include <cmath>
#include <cstdint>
#include <cstring>

namespace xe {
namespace cpu {
namespace backend {
namespace a64 {

// Shared polynomial coefficients and constants for the A64 VMX vexptefp/vlogefp
// shared leaf helpers (ported from dfdx047/Xenolith c30f17bc8).
//
// Each pair of float32 lanes is widened to float64, range-reduced, evaluated
// with a Horner polynomial (error < 1e-14 for exp2, < 1e-12 for log2), and
// narrowed once under VMX FPCR (FZ=1, RN=nearest, DN=0).

inline constexpr double kVmxPow2MaxInput = 130.0;
inline constexpr double kVmxPow2MinInput = -160.0;

// Taylor coefficients for 2^f on |f| <= 1/2: (ln 2)^k / k!, degree 11.
inline constexpr double kVmxPow2Coeffs[12] = {
    1.0,
    0.6931471805599453,
    0.2402265069591007,
    0.055504108664821576,
    0.009618129107628477,
    0.0013333558146428441,
    0.00015403530393381606,
    1.5252733804059838e-05,
    1.3215486790144305e-06,
    1.0178086009239696e-07,
    7.054911620801121e-09,
    4.44553827187081e-10,
};

// Bit offset of sqrt(1/2) in IEEE-754 float64 for log2 range reduction
// x = 2^k * m with m in [sqrt(1/2), sqrt(2)).
inline constexpr uint64_t kVmxLog2ReduceOffset = 0x3FE6A09E667F3BCDull;

// Odd atanh series scaled by 2 / ln(2): (2 / ln 2) / (2k + 1), degree 6 in t^2.
inline constexpr double kVmxLog2Coeffs[7] = {
    2.8853900817779268,
    0.9617966939259756,
    0.5770780163555853,
    0.4121985831111324,
    0.3205988979753252,
    0.2623081892525388,
    0.22195308321368667,
};

// Reference model matching the exact A64 leaf helper instruction sequence
// (including VMX FZ denormal flush and NaN quieting) for host unit tests.
inline uint32_t FlushFloat32DenormalVmx(uint32_t bits) {
  if ((bits & 0x7F800000u) == 0u) {
    return bits & 0x80000000u;
  }
  return bits;
}

inline uint32_t EmulateVmxPow2PolyLaneBits(uint32_t in_bits) {
  // Under FPCR.FZ=1, ARM64 fcvtl flushes float32 denormal inputs to +-0 before
  // widening, and fmin/fmax propagate NaN (quieting an sNaN, preserving
  // payload when FPCR.DN=0).
  const uint32_t flushed_in = FlushFloat32DenormalVmx(in_bits);
  if (((flushed_in & 0x7F800000u) == 0x7F800000u) &&
      ((flushed_in & 0x007FFFFFu) != 0u)) {
    return flushed_in | 0x00400000u;
  }
  float f_in = 0.0f;
  std::memcpy(&f_in, &flushed_in, sizeof(f_in));
  double x = static_cast<double>(f_in);
  if (x > kVmxPow2MaxInput) {
    x = kVmxPow2MaxInput;
  }
  if (x < kVmxPow2MinInput) {
    x = kVmxPow2MinInput;
  }
  // ARM64 frintn = round to nearest, ties to even.
  const double n_dbl = std::rint(x);
  const double f = x - n_dbl;
  const int64_t n = static_cast<int64_t>(n_dbl);

  double acc = kVmxPow2Coeffs[11];
  for (int k = 10; k >= 0; --k) {
    acc = std::fma(acc, f, kVmxPow2Coeffs[k]);
  }
  uint64_t acc_bits = 0;
  std::memcpy(&acc_bits, &acc, sizeof(acc_bits));
  acc_bits += static_cast<uint64_t>(n) << 52;
  double res_d = 0.0;
  std::memcpy(&res_d, &acc_bits, sizeof(res_d));
  float res_f = static_cast<float>(res_d);
  uint32_t out_bits = 0;
  std::memcpy(&out_bits, &res_f, sizeof(out_bits));
  return FlushFloat32DenormalVmx(out_bits);
}

inline uint32_t EmulateVmxLog2PolyLaneBits(uint32_t in_bits) {
  // Compute polynomial path for positive normal inputs.
  uint32_t out_bits = 0;
  if ((in_bits & 0x80000000u) == 0u && (in_bits & 0x7F800000u) != 0u &&
      (in_bits & 0x7F800000u) != 0x7F800000u) {
    float f_in = 0.0f;
    std::memcpy(&f_in, &in_bits, sizeof(f_in));
    const double xd = static_cast<double>(f_in);
    uint64_t xb = 0;
    std::memcpy(&xb, &xd, sizeof(xb));
    const uint64_t diff_u = xb - kVmxLog2ReduceOffset;
    const uint64_t exp_shift = (diff_u >> 52) << 52;
    const uint64_t mb = xb - exp_shift;
    double m = 0.0;
    std::memcpy(&m, &mb, sizeof(m));
    const double t = (m - 1.0) / (m + 1.0);
    const double t2 = t * t;
    double p = kVmxLog2Coeffs[6];
    for (int k = 5; k >= 0; --k) {
      p = std::fma(p, t2, kVmxLog2Coeffs[k]);
    }
    const int64_t k_exp = static_cast<int64_t>(diff_u) >> 52;
    const double res_d = std::fma(t, p, static_cast<double>(k_exp));
    const float res_f = static_cast<float>(res_d);
    std::memcpy(&out_bits, &res_f, sizeof(out_bits));
    out_bits = FlushFloat32DenormalVmx(out_bits);
  }

  // Exact fixup priority matching EmitVmxLog2Helper (later fixup wins):
  // 1. Negative (bit 31 set) -> default QNaN (0x7FC00000)
  if ((static_cast<int32_t>(in_bits)) < 0) {
    out_bits = 0x7FC00000u;
  }
  // 2. Zero or denormal (exponent == 0, FZ) -> -inf (0xFF800000)
  if ((in_bits & 0x7F800000u) == 0u) {
    out_bits = 0xFF800000u;
  }
  // 3. +inf (0x7F800000) -> +inf (0x7F800000)
  if (in_bits == 0x7F800000u) {
    out_bits = 0x7F800000u;
  }
  // 4. NaN ((in_bits << 1) > 0xFF000000u) -> input quieted (bit 22 set)
  if ((in_bits << 1) > 0xFF000000u) {
    out_bits = in_bits | 0x00400000u;
  }
  return out_bits;
}

}  // namespace a64
}  // namespace backend
}  // namespace cpu
}  // namespace xe

#endif  // XENIA_CPU_BACKEND_A64_A64_VMX_EXP_LOG_H_
