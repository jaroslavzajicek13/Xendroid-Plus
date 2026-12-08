// Host unit test for v0.5.1 Xenolith Lote 1 — A8 (Base SIMD & GPU Hot-Path):
//   - xe::bit_range::AnySetInRange (dfdx047/Xenolith 620dcf597)
//   - xe::arm64::CopyAndSwap<2/4/8>, FindFirstEqualU16, AnyEqualU16,
//     AnyEqualMaskedU32 (dfdx047/Xenolith 1249a40d0, e4e7bf341)
//   - Guard D3 (no unconditional CRC32 / +crc requirement in arm64_simd.h)
//   - Guard D4 (x86-64/AMD64 and generic branches intact in memory.cc and
//     primitive_processor.cc)

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "xenia/base/arm64_simd.h"

// Legacy xenia/base/math.h (pulled in by bit_range.h for NextUnsetRange) has
// static XE_FORCEINLINE helpers and float/uint32 type-punning that trip GCC's
// strict -Werror at -O1/-O2; silence only around that upstream include.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#endif
#include "xenia/base/bit_range.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT(expr) Expect((expr), #expr, __LINE__)

std::string ReadText(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    std::fprintf(stderr, "FAIL: unable to open %s\n", path.c_str());
    ++g_failures;
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

template <typename Block>
void TestAnySetInRangeForBlockType() {
  constexpr size_t kBlockBits = sizeof(Block) * CHAR_BIT;
  constexpr size_t kTotalBits = 256;
  constexpr size_t kNumBlocks = kTotalBits / kBlockBits;

  // Empty range must always return false even when all bits are set.
  Block all_ones[kNumBlocks];
  for (size_t i = 0; i < kNumBlocks; ++i) {
    all_ones[i] = static_cast<Block>(~Block(0));
  }
  for (size_t pos = 0; pos <= kTotalBits; ++pos) {
    EXPECT(!xe::bit_range::AnySetInRange(all_ones, pos, 0));
  }

  // All-zero bitset must always return false.
  Block all_zeros[kNumBlocks] = {};
  for (size_t start = 0; start < kTotalBits; start += 7) {
    for (size_t len = 1; start + len <= kTotalBits; len += 13) {
      EXPECT(!xe::bit_range::AnySetInRange(all_zeros, start, len));
    }
  }

  // Single set bit at every position [0, 255].
  for (size_t bit = 0; bit < kTotalBits; ++bit) {
    Block bits[kNumBlocks] = {};
    bits[bit / kBlockBits] = static_cast<Block>(Block(1) << (bit % kBlockBits));

    // Exact 1-bit probes around `bit`.
    EXPECT(xe::bit_range::AnySetInRange(bits, bit, 1));
    if (bit > 0) {
      EXPECT(!xe::bit_range::AnySetInRange(bits, bit - 1, 1));
      EXPECT(!xe::bit_range::AnySetInRange(bits, 0, bit));
      EXPECT(xe::bit_range::AnySetInRange(bits, 0, bit + 1));
    }
    if (bit + 1 < kTotalBits) {
      EXPECT(!xe::bit_range::AnySetInRange(bits, bit + 1, 1));
      EXPECT(!xe::bit_range::AnySetInRange(bits, bit + 1,
                                           kTotalBits - (bit + 1)));
      EXPECT(xe::bit_range::AnySetInRange(bits, bit, kTotalBits - bit));
    }

    // Cross-word ranges spanning 1, 2, 3+ blocks.
    const size_t starts[] = {
        0,
        1,
        kBlockBits - 1,
        kBlockBits,
        kBlockBits + 1,
        (bit >= 3) ? (bit - 3) : 0,
        bit,
        (bit + 1 < kTotalBits) ? (bit + 1) : (kTotalBits - 1),
    };
    const size_t lengths[] = {1, 2, 4, kBlockBits - 1, kBlockBits,
                              kBlockBits + 1, kBlockBits * 2 + 3,
                              kTotalBits};
    for (size_t s : starts) {
      for (size_t raw_len : lengths) {
        size_t len = std::min(raw_len, kTotalBits - s);
        bool expected = (len > 0) && (bit >= s) && (bit < s + len);
        bool actual = xe::bit_range::AnySetInRange(bits, s, len);
        EXPECT(actual == expected);
      }
    }
  }
}

void TestWriteShaderConstantsMapParity() {
  // Compare the legacy bit-by-bit scan against AnySetInRange for
  // WriteShaderConstantsFromMem across representative vertex + pixel ranges.
  uint64_t vertex_map[4] = {
      UINT64_C(0x8000000000000001),
      UINT64_C(0x0000000100000000),
      UINT64_C(0x0000000000000000),
      UINT64_C(0x4000000000000002),
  };
  uint64_t pixel_map[4] = {
      UINT64_C(0x0000000000000010),
      UINT64_C(0x0000000000000000),
      UINT64_C(0x8000000000000000),
      UINT64_C(0x0000000000000001),
  };

  constexpr uint32_t kBaseReg = 0x0400;  // Arbitrary 4-aligned constant base.
  const uint32_t reg_offsets[] = {
      0, 1, 3, 4, 252, 255, 256, 257, 512, 1020, 1023, 1024, 1025, 1040, 2044};
  const uint32_t reg_counts[] = {1, 2, 4, 5, 16, 64, 256, 512, 1024};

  for (uint32_t off : reg_offsets) {
    for (uint32_t cnt : reg_counts) {
      if (off + cnt > 2048) {
        continue;
      }
      uint32_t start_index = kBaseReg + off;
      uint32_t map_index = (start_index - kBaseReg) >> 2;
      uint32_t end_map_index = (start_index + cnt + 3 - kBaseReg) >> 2;

      // Legacy vertex check.
      bool legacy_v = false;
      uint32_t vertex_end = std::min(end_map_index, UINT32_C(256));
      for (uint32_t i = map_index; i < vertex_end; ++i) {
        if (vertex_map[i >> 6] & (UINT64_C(1) << (i & 63))) {
          legacy_v = true;
          break;
        }
      }
      bool fast_v =
          map_index < vertex_end &&
          xe::bit_range::AnySetInRange(vertex_map, map_index,
                                       vertex_end - map_index);
      EXPECT(fast_v == legacy_v);

      // Legacy pixel check.
      bool legacy_p = false;
      if (end_map_index > 256) {
        for (uint32_t i = std::max(map_index, UINT32_C(256));
             i < end_map_index; ++i) {
          uint32_t pixel_index = i - 256;
          if (pixel_map[pixel_index >> 6] &
              (UINT64_C(1) << (pixel_index & 63))) {
            legacy_p = true;
            break;
          }
        }
      }
      bool fast_p = false;
      if (end_map_index > 256) {
        uint32_t pixel_first = std::max(map_index, UINT32_C(256)) - 256;
        fast_p = xe::bit_range::AnySetInRange(
            pixel_map, pixel_first, end_map_index - 256 - pixel_first);
      }
      EXPECT(fast_p == legacy_p);
    }
  }
}

template <size_t kElemSize>
void TestCopyAndSwapElementSize() {
  constexpr uint8_t kSentinel = 0xA5;
  constexpr size_t kGuard = 16;
  constexpr size_t kMaxCount = 80;

  for (size_t src_align_off = 0; src_align_off < 8; src_align_off += 3) {
    for (size_t dst_align_off = 0; dst_align_off < 8; dst_align_off += 5) {
      for (size_t count = 0; count <= kMaxCount; ++count) {
        const size_t bytes = count * kElemSize;
        std::vector<uint8_t> src_buf(kGuard + src_align_off + bytes + kGuard,
                                     kSentinel);
        std::vector<uint8_t> dst_buf(kGuard + dst_align_off + bytes + kGuard,
                                     kSentinel);
        std::vector<uint8_t> expected(bytes, 0);

        uint8_t* src = src_buf.data() + kGuard + src_align_off;
        uint8_t* dst = dst_buf.data() + kGuard + dst_align_off;
        for (size_t b = 0; b < bytes; ++b) {
          src[b] = static_cast<uint8_t>((b * 37u + count * 13u + 17u) & 0xFFu);
        }
        for (size_t elem = 0; elem < count; ++elem) {
          for (size_t k = 0; k < kElemSize; ++k) {
            expected[elem * kElemSize + k] =
                src[elem * kElemSize + (kElemSize - 1 - k)];
          }
        }

        xe::arm64::CopyAndSwap<kElemSize>(dst, src, count);

        // Verify exact swapped bytes.
        if (bytes > 0) {
          EXPECT(std::memcmp(dst, expected.data(), bytes) == 0);
        }
        // Verify sentinel bytes before and after dst are untouched.
        for (size_t i = 0; i < kGuard + dst_align_off; ++i) {
          EXPECT(dst_buf[i] == kSentinel);
        }
        for (size_t i = kGuard + dst_align_off + bytes; i < dst_buf.size();
             ++i) {
          EXPECT(dst_buf[i] == kSentinel);
        }

        // Verify in-place (dst == src) double-swap round-trip.
        std::vector<uint8_t> inplace_buf = src_buf;
        uint8_t* inplace = inplace_buf.data() + kGuard + src_align_off;
        xe::arm64::CopyAndSwap<kElemSize>(inplace, inplace, count);
        if (bytes > 0) {
          EXPECT(std::memcmp(inplace, expected.data(), bytes) == 0);
        }
        xe::arm64::CopyAndSwap<kElemSize>(inplace, inplace, count);
        if (bytes > 0) {
          EXPECT(std::memcmp(inplace, src, bytes) == 0);
        }
      }
    }
  }
}

void TestIndexScanners() {
  EXPECT(xe::arm64::kFindFirstScalarHead == 8);

  // 16-bit FindFirstEqualU16 and AnyEqualU16 across scalar-head, vector,
  // 64-byte unrolled, and tail lengths (plus unaligned base offset).
  const uint16_t kNeedle16 = 0xFFFFu;
  const size_t counts16[] = {0, 1, 2, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 73};
  for (size_t base_offset = 0; base_offset < 2; ++base_offset) {
    for (size_t count : counts16) {
      std::vector<uint16_t> buf(count + base_offset + 4, 0x1234u);
      uint16_t* p = buf.data() + base_offset;

      // No match.
      EXPECT(xe::arm64::FindFirstEqualU16(p, count, kNeedle16) == count);
      EXPECT(!xe::arm64::AnyEqualU16(p, count, kNeedle16));

      // Single match at every possible index.
      for (size_t pos = 0; pos < count; ++pos) {
        std::fill(p, p + count, static_cast<uint16_t>(pos ^ 0x5A5Au));
        if ((pos ^ 0x5A5Au) == kNeedle16) {
          std::fill(p, p + count, uint16_t(0x1111u));
        }
        p[pos] = kNeedle16;
        EXPECT(xe::arm64::FindFirstEqualU16(p, count, kNeedle16) == pos);
        EXPECT(xe::arm64::AnyEqualU16(p, count, kNeedle16));

        // Duplicate later match must still return the FIRST occurrence.
        if (pos + 5 < count) {
          p[pos + 5] = kNeedle16;
          EXPECT(xe::arm64::FindFirstEqualU16(p, count, kNeedle16) == pos);
        }
      }
    }
  }

  // 32-bit masked AnyEqualMaskedU32 (both LE 0x00FFFFFF and BE 0xFFFFFF00).
  const uint32_t masks[] = {UINT32_C(0x00FFFFFF), UINT32_C(0xFFFFFF00)};
  const uint32_t needles[] = {UINT32_C(0x00FFFFFF), UINT32_C(0xFFFFFF00)};
  const size_t counts32[] = {0, 1, 3, 4, 15, 16, 17, 31, 32, 37};
  for (size_t mode = 0; mode < 2; ++mode) {
    const uint32_t mask = masks[mode];
    const uint32_t needle = needles[mode];
    const uint32_t noise_mask = ~mask;
    for (size_t count : counts32) {
      std::vector<uint32_t> buf(count + 2, UINT32_C(0x12345678));
      uint32_t* p = buf.data() + 1;  // Unaligned to 16 bytes.

      // Noise in masked-off bits alone must NOT match.
      for (size_t i = 0; i < count; ++i) {
        p[i] = noise_mask | (UINT32_C(0x00123400) & mask);
      }
      EXPECT(!xe::arm64::AnyEqualMaskedU32(p, count, needle, mask));

      // Masked match at each position (with arbitrary noise in ignored bits).
      for (size_t pos = 0; pos < count; ++pos) {
        for (size_t i = 0; i < count; ++i) {
          p[i] = UINT32_C(0x00112200) & mask;
        }
        p[pos] = (static_cast<uint32_t>(pos * 0x13u) & noise_mask) | needle;
        EXPECT(xe::arm64::AnyEqualMaskedU32(p, count, needle, mask));
      }
    }
  }
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string bit_range_h =
      ReadText(cpp_root + "/xenia/src/xenia/base/bit_range.h");
  const std::string arm64_simd_h =
      ReadText(cpp_root + "/xenia/src/xenia/base/arm64_simd.h");
  const std::string memory_cc =
      ReadText(cpp_root + "/xenia/src/xenia/base/memory.cc");
  const std::string prim_cc =
      ReadText(cpp_root + "/xenia/src/xenia/gpu/primitive_processor.cc");
  const std::string vk_cp_cc =
      ReadText(cpp_root +
               "/xenia/src/xenia/gpu/vulkan/vulkan_command_processor.cc");

  // bit_range::AnySetInRange present and wired in WriteShaderConstantsFromMem.
  EXPECT(bit_range_h.find("bool AnySetInRange(") != std::string::npos);
  EXPECT(vk_cp_cc.find("#include \"xenia/base/bit_range.h\"") !=
         std::string::npos);
  size_t write_const_pos =
      vk_cp_cc.find("VulkanCommandProcessor::WriteShaderConstantsFromMem(");
  EXPECT(write_const_pos != std::string::npos);
  if (write_const_pos != std::string::npos) {
    size_t next_fn =
        vk_cp_cc.find("VulkanCommandProcessor::WriteBoolLoopFromMem(",
                      write_const_pos);
    EXPECT(next_fn != std::string::npos);
    std::string fn = vk_cp_cc.substr(write_const_pos, next_fn - write_const_pos);
    EXPECT(fn.find("xe::bit_range::AnySetInRange("
                   "current_float_constant_map_vertex_") != std::string::npos);
    EXPECT(fn.find("xe::bit_range::AnySetInRange("
                   "current_float_constant_map_pixel_") != std::string::npos);
  }

  // Guard D3: arm64_simd.h keeps baseline ARMv8.0-A AdvSIMD for copies and
  // scanners, and gates optional CRC32 (B4) behind runtime AT_HWCAP +
  // function-scoped target("crc") with a portable table fallback.
  EXPECT(arm64_simd_h.find("vrev16q_u8") != std::string::npos);
  EXPECT(arm64_simd_h.find("vrev32q_u8") != std::string::npos);
  EXPECT(arm64_simd_h.find("vrev64q_u8") != std::string::npos);
  EXPECT(arm64_simd_h.find("vshrn_n_u16") != std::string::npos);
  EXPECT(arm64_simd_h.find("vld1q_u16_x4") != std::string::npos);
  EXPECT(arm64_simd_h.find("vld1q_u32_x4") != std::string::npos);
  EXPECT(arm64_simd_h.find("__crc32") == std::string::npos);
  EXPECT(arm64_simd_h.find("target(\"crc\")") != std::string::npos);
  EXPECT(arm64_simd_h.find("getauxval(AT_HWCAP)") != std::string::npos);
  EXPECT(arm64_simd_h.find("Crc32IeeeTable") != std::string::npos);

  // Guard D4: memory.cc keeps AMD64 + generic branches intact and wires ARM64
  // to arm64::CopyAndSwap<2/4/8>.
  EXPECT(memory_cc.find("#if XE_ARCH_AMD64") != std::string::npos);
  EXPECT(memory_cc.find("_mm_shuffle_epi8") != std::string::npos);
  EXPECT(memory_cc.find("_mm256_shuffle_epi8") != std::string::npos);
  EXPECT(memory_cc.find("#include \"xenia/base/arm64_simd.h\"") !=
         std::string::npos);
  EXPECT(memory_cc.find("arm64::CopyAndSwap<2>(") != std::string::npos);
  EXPECT(memory_cc.find("arm64::CopyAndSwap<4>(") != std::string::npos);
  EXPECT(memory_cc.find("arm64::CopyAndSwap<8>(") != std::string::npos);

  // Guard D4: primitive_processor.cc keeps AMD64 SIMD paths intact and wires
  // ARM64 to 64 B/iter scanners + CopyAndSwap<2>.
  EXPECT(prim_cc.find("#if XE_ARCH_AMD64") != std::string::npos);
  EXPECT(prim_cc.find("_mm_cmpeq_epi16") != std::string::npos);
  EXPECT(prim_cc.find("_mm_cmpeq_epi32") != std::string::npos);
  EXPECT(prim_cc.find("_mm_shuffle_epi8") != std::string::npos);
  EXPECT(prim_cc.find("#include \"xenia/base/arm64_simd.h\"") !=
         std::string::npos);
  EXPECT(prim_cc.find("xe::arm64::AnyEqualU16(") != std::string::npos);
  EXPECT(prim_cc.find("xe::arm64::AnyEqualMaskedU32(") != std::string::npos);
  EXPECT(prim_cc.find("xe::arm64::FindFirstEqualU16(") != std::string::npos);
  EXPECT(prim_cc.find("xe::arm64::CopyAndSwap<2>(") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestAnySetInRangeForBlockType<uint64_t>();
  TestAnySetInRangeForBlockType<uint32_t>();
  TestAnySetInRangeForBlockType<uint8_t>();
  TestWriteShaderConstantsMapParity();
  TestCopyAndSwapElementSize<2>();
  TestCopyAndSwapElementSize<4>();
  TestCopyAndSwapElementSize<8>();
  TestIndexScanners();

  if (argc >= 2) {
    TestSourceContracts(argv[1]);
  } else {
    std::fprintf(stderr, "FAIL: missing cpp_root argv[1]\n");
    ++g_failures;
  }

  if (g_failures != 0) {
    std::fprintf(stderr, "xenolith_simd_bitrange_test: %d failure(s)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_simd_bitrange_test: PASS\n");
  return 0;
}
