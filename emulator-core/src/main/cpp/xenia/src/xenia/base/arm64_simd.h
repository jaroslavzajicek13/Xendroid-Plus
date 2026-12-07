/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_ARM64_SIMD_H_
#define XENIA_BASE_ARM64_SIMD_H_

// Small AArch64 AdvSIMD helpers shared by the byte-swapping copies and index
// buffer scanners. Ported from dfdx047/Xenolith (1249a40d0), intentionally
// restricted to baseline ARMv8.0-A AdvSIMD (<arm_neon.h>) without assuming
// optional ISA extensions such as CRC32 (Guard D3).
//
// Portable scalar fallbacks are provided on non-ARM64 hosts so host unit tests
// can exercise the exact same API contracts alongside x86-64 SIMD paths.
//
// The byte-swapping copies load a block before storing it, so dst == src (an
// in-place swap) is safe; a partial overlap is not, as with memcpy.

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "xenia/base/byte_order.h"
#include "xenia/base/platform.h"

#if XE_ARCH_ARM64
#include <arm_neon.h>
#endif

namespace xe {
namespace arm64 {

// How many elements FindFirstEqualU16 checks one by one before switching to
// vectors. A reset index search restarts after every hit, and triangle fan or
// quad segments are often a handful of indices: there the predicted scalar loop
// runs ahead, while each vector step waits on load, compare, narrow and the
// move to a general register (measured: 0.8x the scalar loop on Oryon for
// 5-index segments without this head). For masked 32-bit indices the vector
// search lost on short segments even with the head, so it stays scalar.
constexpr size_t kFindFirstScalarHead = 8;

#if XE_ARCH_ARM64

// Reverses the bytes inside every kElementSize-byte element.
template <size_t kElementSize>
XE_FORCEINLINE inline uint8x16_t SwapBytes(uint8x16_t v) {
  static_assert(kElementSize == 2 || kElementSize == 4 || kElementSize == 8);
  if constexpr (kElementSize == 2) {
    return vrev16q_u8(v);
  } else if constexpr (kElementSize == 4) {
    return vrev32q_u8(v);
  } else {
    return vrev64q_u8(v);
  }
}

template <size_t kElementSize>
XE_FORCEINLINE inline uint8x8_t SwapBytes(uint8x8_t v) {
  static_assert(kElementSize == 2 || kElementSize == 4 || kElementSize == 8);
  if constexpr (kElementSize == 2) {
    return vrev16_u8(v);
  } else if constexpr (kElementSize == 4) {
    return vrev32_u8(v);
  } else {
    return vrev64_u8(v);
  }
}

// Copies count elements of kElementSize bytes, reversing the bytes of each.
// 64 bytes per iteration as two LDP/STP Q pairs (on Oryon a third faster than
// LD1/ST1 of four registers, the same elsewhere), then the remainder (under 64
// bytes) one power of two at a time without a loop: 32, 16, 8, 4 and 2 bytes.
// Most calls (PM4 register writes) are small, so the 64-byte loop is laid out
// as the unlikely path.
template <size_t kElementSize>
XE_FORCEINLINE inline void CopyAndSwap(void* dst_ptr, const void* src_ptr,
                                       size_t count) {
  static_assert(kElementSize == 2 || kElementSize == 4 || kElementSize == 8);
  auto dst = static_cast<uint8_t*>(dst_ptr);
  auto src = static_cast<const uint8_t*>(src_ptr);
  size_t bytes = count * kElementSize;
  if (XE_UNLIKELY(bytes >= 64)) {
    do {
      uint8x16_t v0 = vld1q_u8(src);
      uint8x16_t v1 = vld1q_u8(src + 16);
      uint8x16_t v2 = vld1q_u8(src + 32);
      uint8x16_t v3 = vld1q_u8(src + 48);
      vst1q_u8(dst, SwapBytes<kElementSize>(v0));
      vst1q_u8(dst + 16, SwapBytes<kElementSize>(v1));
      vst1q_u8(dst + 32, SwapBytes<kElementSize>(v2));
      vst1q_u8(dst + 48, SwapBytes<kElementSize>(v3));
      src += 64;
      dst += 64;
      bytes -= 64;
    } while (bytes >= 64);
  }
  if (bytes & 32) {
    uint8x16_t v0 = vld1q_u8(src);
    uint8x16_t v1 = vld1q_u8(src + 16);
    vst1q_u8(dst, SwapBytes<kElementSize>(v0));
    vst1q_u8(dst + 16, SwapBytes<kElementSize>(v1));
    src += 32;
    dst += 32;
  }
  if (bytes & 16) {
    vst1q_u8(dst, SwapBytes<kElementSize>(vld1q_u8(src)));
    src += 16;
    dst += 16;
  }
  if (bytes & 8) {
    vst1_u8(dst, SwapBytes<kElementSize>(vld1_u8(src)));
    src += 8;
    dst += 8;
  }
  if constexpr (kElementSize <= 4) {
    if (bytes & 4) {
      uint32_t v;
      std::memcpy(&v, src, sizeof(v));
      v = XENIA_BASE_BYTE_SWAP_32(v);
      if constexpr (kElementSize == 2) {
        v = (v >> 16) | (v << 16);  // REV16
      }
      std::memcpy(dst, &v, sizeof(v));
      src += 4;
      dst += 4;
    }
  }
  if constexpr (kElementSize == 2) {
    if (bytes & 2) {
      uint16_t v;
      std::memcpy(&v, src, sizeof(v));
      v = XENIA_BASE_BYTE_SWAP_16(v);
      std::memcpy(dst, &v, sizeof(v));
    }
  }
}

// Packs a comparison result (all-zeros or all-ones lanes) into 64 bits with
// SHRN #4: 4 bits per byte, so 8 bits per 16-bit lane and 16 per 32-bit lane.
// Cheaper than UMAXV/SQXTN to test, and ctz gives the first set lane.
XE_FORCEINLINE inline uint64_t NarrowMask(uint16x8_t eq) {
  return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq, 4)), 0);
}

// Index of the first element in [0, count) equal to value, or count.
inline size_t FindFirstEqualU16(const uint16_t* p, size_t count,
                                uint16_t value) {
  size_t i = 0;
  size_t head = count < kFindFirstScalarHead ? count : kFindFirstScalarHead;
  for (; i < head; ++i) {
    if (p[i] == value) {
      return i;
    }
  }
  const uint16x8_t value_v = vdupq_n_u16(value);
  for (; i + 8 <= count; i += 8) {
    uint64_t mask = NarrowMask(vceqq_u16(vld1q_u16(p + i), value_v));
    if (mask) {
      return i + (size_t(__builtin_ctzll(mask)) >> 3);
    }
  }
  for (; i < count; ++i) {
    if (p[i] == value) {
      return i;
    }
  }
  return count;
}

// Whether any of count elements equals value. 64 bytes per test.
inline bool AnyEqualU16(const uint16_t* p, size_t count, uint16_t value) {
  const uint16x8_t value_v = vdupq_n_u16(value);
  for (; count >= 32; count -= 32, p += 32) {
    uint16x8x4_t v = vld1q_u16_x4(p);
    uint16x8_t eq = vorrq_u16(
        vorrq_u16(vceqq_u16(v.val[0], value_v), vceqq_u16(v.val[1], value_v)),
        vorrq_u16(vceqq_u16(v.val[2], value_v), vceqq_u16(v.val[3], value_v)));
    if (NarrowMask(eq)) {
      return true;
    }
  }
  return FindFirstEqualU16(p, count, value) != count;
}

// Whether any of count elements has (element & mask) == value. 64 bytes per
// test.
inline bool AnyEqualMaskedU32(const uint32_t* p, size_t count, uint32_t value,
                              uint32_t mask) {
  const uint32x4_t value_v = vdupq_n_u32(value);
  const uint32x4_t mask_v = vdupq_n_u32(mask);
  for (; count >= 16; count -= 16, p += 16) {
    uint32x4x4_t v = vld1q_u32_x4(p);
    uint32x4_t eq = vorrq_u32(
        vorrq_u32(vceqq_u32(vandq_u32(v.val[0], mask_v), value_v),
                  vceqq_u32(vandq_u32(v.val[1], mask_v), value_v)),
        vorrq_u32(vceqq_u32(vandq_u32(v.val[2], mask_v), value_v),
                  vceqq_u32(vandq_u32(v.val[3], mask_v), value_v)));
    if (NarrowMask(vreinterpretq_u16_u32(eq))) {
      return true;
    }
  }
  for (; count; --count, ++p) {
    if ((*p & mask) == value) {
      return true;
    }
  }
  return false;
}

#else

// Portable scalar fallbacks matching the exact AArch64 AdvSIMD contracts for
// non-ARM64 builds and host-side unit tests.
template <size_t kElementSize>
XE_FORCEINLINE inline void CopyAndSwap(void* dst_ptr, const void* src_ptr,
                                       size_t count) {
  static_assert(kElementSize == 2 || kElementSize == 4 || kElementSize == 8);
  auto dst = static_cast<uint8_t*>(dst_ptr);
  auto src = static_cast<const uint8_t*>(src_ptr);
  for (size_t i = 0; i < count; ++i) {
    if constexpr (kElementSize == 2) {
      uint16_t v;
      std::memcpy(&v, src + i * 2, sizeof(v));
      v = xe::byte_swap(v);
      std::memcpy(dst + i * 2, &v, sizeof(v));
    } else if constexpr (kElementSize == 4) {
      uint32_t v;
      std::memcpy(&v, src + i * 4, sizeof(v));
      v = xe::byte_swap(v);
      std::memcpy(dst + i * 4, &v, sizeof(v));
    } else {
      uint64_t v;
      std::memcpy(&v, src + i * 8, sizeof(v));
      v = xe::byte_swap(v);
      std::memcpy(dst + i * 8, &v, sizeof(v));
    }
  }
}

inline size_t FindFirstEqualU16(const uint16_t* p, size_t count,
                                uint16_t value) {
  for (size_t i = 0; i < count; ++i) {
    if (p[i] == value) {
      return i;
    }
  }
  return count;
}

inline bool AnyEqualU16(const uint16_t* p, size_t count, uint16_t value) {
  return FindFirstEqualU16(p, count, value) != count;
}

inline bool AnyEqualMaskedU32(const uint32_t* p, size_t count, uint32_t value,
                              uint32_t mask) {
  for (size_t i = 0; i < count; ++i) {
    if ((p[i] & mask) == value) {
      return true;
    }
  }
  return false;
}

#endif  // XE_ARCH_ARM64

}  // namespace arm64
}  // namespace xe

#endif  // XENIA_BASE_ARM64_SIMD_H_
