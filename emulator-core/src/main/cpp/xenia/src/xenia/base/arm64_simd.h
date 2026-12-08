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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "xenia/base/byte_order.h"
#include "xenia/base/platform.h"

#if XE_ARCH_ARM64
#include <arm_neon.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif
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

// Portable IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320) lookup table
// used on non-ARM64 hosts and as runtime fallback on ARMv8.0 CPUs without
// HWCAP_CRC32 (Guard D3: never require global -march=armv8-a+crc).
inline uint32_t Crc32IeeeTable(uint32_t seed, const uint8_t* data,
                               size_t length) {
  static constexpr uint32_t kCrc32IeeeTable[256] = {
      0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u,
      0x706AF48Fu, 0xE963A535u, 0x9E6495A3u, 0x0EDB8832u, 0x79DCB8A4u,
      0xE0D5E91Eu, 0x97D2D988u, 0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u,
      0x90BF1D91u, 0x1DB71064u, 0x6AB020F2u, 0xF3B97148u, 0x84BE41DEu,
      0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u, 0x136C9856u,
      0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u,
      0xFA0F3D63u, 0x8D080DF5u, 0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u,
      0xA2677172u, 0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu,
      0x35B5A8FAu, 0x42B2986Cu, 0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u,
      0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u, 0x26D930ACu, 0x51DE003Au,
      0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u, 0xCFBA9599u,
      0xB8BDA50Fu, 0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u,
      0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du, 0x76DC4190u,
      0x01DB7106u, 0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu,
      0x9FBFE4A5u, 0xE8B8D433u, 0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu,
      0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du, 0x91646C97u, 0xE6635C01u,
      0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu, 0x6C0695EDu,
      0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u, 0x65B0D9C6u, 0x12B7E950u,
      0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u,
      0xFBD44C65u, 0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u,
      0x4ADFA541u, 0x3DD895D7u, 0xA4D1C46Du, 0xD3D6F4FBu, 0x4369E96Au,
      0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u, 0x44042D73u, 0x33031DE5u,
      0xAA0A4C5Fu, 0xDD0D7CC9u, 0x5005713Cu, 0x270241AAu, 0xBE0B1010u,
      0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
      0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u,
      0x2EB40D81u, 0xB7BD5C3Bu, 0xC0BA6CADu, 0xEDB88320u, 0x9ABFB3B6u,
      0x03B6E20Cu, 0x74B1D29Au, 0xEAD54739u, 0x9DD277AFu, 0x04DB2615u,
      0x73DC1683u, 0xE3630B12u, 0x94643B84u, 0x0D6D6A3Eu, 0x7A6A5AA8u,
      0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u, 0xF00F9344u,
      0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu,
      0x196C3671u, 0x6E6B06E7u, 0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au,
      0x67DD4ACCu, 0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u,
      0xD6D6A3E8u, 0xA1D1937Eu, 0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u,
      0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu, 0xD80D2BDAu, 0xAF0A1B4Cu,
      0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u, 0x316E8EEFu,
      0x4669BE79u, 0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u,
      0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu, 0xC5BA3BBEu,
      0xB2BD0B28u, 0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u,
      0x2CD99E8Bu, 0x5BDEAE1Du, 0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu,
      0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu, 0x72076785u, 0x05005713u,
      0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u, 0x92D28E9Bu,
      0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u, 0x86D3D2D4u, 0xF1D4E242u,
      0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u,
      0x18B74777u, 0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu,
      0x8F659EFFu, 0xF862AE69u, 0x616BFFD3u, 0x166CCF45u, 0xA00AE278u,
      0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u, 0xA7672661u, 0xD06016F7u,
      0x4969474Du, 0x3E6E77DBu, 0xAED16A4Au, 0xD9D65ADCu, 0x40DF0B66u,
      0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
      0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u,
      0xCDD70693u, 0x54DE5729u, 0x23D967BFu, 0xB3667A2Eu, 0xC4614AB8u,
      0x5D681B02u, 0x2A6F2B94u, 0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu,
      0x2D02EF8Du,
  };
  uint32_t hash = ~seed;
  for (size_t i = 0; i < length; ++i) {
    hash = kCrc32IeeeTable[data[i] ^ (hash & 0xFFu)] ^ (hash >> 8);
  }
  return ~hash;
}

#if XE_ARCH_ARM64 && (defined(__clang__) || defined(__GNUC__))

// Runtime check for ARMv8 optional CRC32 extension (HWCAP_CRC32 = 1ul << 7).
// Cached atomically with relaxed ordering (Guard D6).
inline bool HasArm64Crc32() {
  static std::atomic<int8_t> cached{-1};
  int8_t supported = cached.load(std::memory_order_relaxed);
  if (XE_UNLIKELY(supported < 0)) {
#if defined(__linux__)
    constexpr unsigned long kHwcapCrc32 = 1ul << 7;
    supported = (getauxval(AT_HWCAP) & kHwcapCrc32) != 0 ? 1 : 0;
#else
    supported = 0;
#endif
    cached.store(supported, std::memory_order_relaxed);
  }
  return supported != 0;
}

// Function-scoped CRC32 hardware path (Guard D3: keeps the TU baseline at
// plain -march=armv8-a and prevents CRC32 instruction hoisting outside
// HasArm64Crc32() via noinline). Ported from dfdx047/Xenolith (868f4a650).
#if defined(__clang__)
__attribute__((noinline, target("crc")))
#else
__attribute__((noinline, target("+crc")))
#endif
inline uint32_t Crc32IeeeArm64Hw(uint32_t seed, const uint8_t* data,
                                 size_t length) {
  uint32_t crc = ~seed;
  while (length >= 8) {
    uint64_t v;
    std::memcpy(&v, data, sizeof(v));
#if defined(__clang__)
    crc = __builtin_arm_crc32d(crc, v);
#else
    crc = __builtin_aarch64_crc32x(crc, v);
#endif
    data += 8;
    length -= 8;
  }
  if (length & 4) {
    uint32_t v;
    std::memcpy(&v, data, sizeof(v));
#if defined(__clang__)
    crc = __builtin_arm_crc32w(crc, v);
#else
    crc = __builtin_aarch64_crc32w(crc, v);
#endif
    data += 4;
  }
  if (length & 2) {
    uint16_t v;
    std::memcpy(&v, data, sizeof(v));
#if defined(__clang__)
    crc = __builtin_arm_crc32h(crc, v);
#else
    crc = __builtin_aarch64_crc32h(crc, v);
#endif
    data += 2;
  }
  if (length & 1) {
#if defined(__clang__)
    crc = __builtin_arm_crc32b(crc, *data);
#else
    crc = __builtin_aarch64_crc32b(crc, *data);
#endif
  }
  return ~crc;
}

#endif  // XE_ARCH_ARM64 && (clang || gcc)

// Standard CRC-32 (IEEE 802.3, reflected 0xEDB88320). Uses ARMv8 CRC32
// instructions when detected at runtime via HWCAP_CRC32, and falls back to
// Crc32IeeeTable otherwise.
inline uint32_t Crc32Ieee(uint32_t seed, const uint8_t* data, size_t length) {
  if (!length) {
    return seed;
  }
#if XE_ARCH_ARM64 && (defined(__clang__) || defined(__GNUC__))
  if (HasArm64Crc32()) {
    return Crc32IeeeArm64Hw(seed, data, length);
  }
#endif
  return Crc32IeeeTable(seed, data, length);
}

}  // namespace arm64
}  // namespace xe

#endif  // XENIA_BASE_ARM64_SIMD_H_
