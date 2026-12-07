// Host unit + TSan + source-contract test for Xenolith Lote 2 Item B4:
// - Mbed TLS ARMv8 Crypto (AESCE, SHA-256, SHA-1) with C11 _Atomic relaxed
//   HWCAP caching (Guard D6: zero volatile/non-atomic data races).
// - RtlComputeCrc32 hardware acceleration (xe::arm64::Crc32Ieee) behind
//   function-scoped target("crc") + runtime AT_HWCAP check (Guard D3: never
//   add +crc to global -march=armv8-a in CMakeLists.txt).

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "xenia/base/arm64_simd.h"
#include "xenia/kernel/xboxkrnl/xecrypt_aes.h"
#include "third_party/mbedtls/include/mbedtls/sha1.h"
#include "third_party/mbedtls/include/mbedtls/sha256.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* msg) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_failures;
  }
}

std::string ReadAll(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::fprintf(stderr, "FAIL: could not open %s\n", path.c_str());
    ++g_failures;
    return {};
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// Independent bit-by-bit IEEE 802.3 CRC-32 reference (reflected 0xEDB88320).
uint32_t ReferenceCrc32Bitwise(uint32_t seed, const uint8_t* data,
                               size_t length) {
  if (!length) {
    return seed;
  }
  uint32_t crc = ~seed;
  for (size_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

void TestCrc32VectorsAndParity() {
  // Standard IEEE 802.3 / RFC 1952 check value ("123456789" -> 0xCBF43926).
  const uint8_t check_vec[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  uint32_t got_check = xe::arm64::Crc32Ieee(0u, check_vec, sizeof(check_vec));
  Check(got_check == 0xCBF43926u, "Crc32Ieee(\"123456789\") == 0xCBF43926");
  Check(xe::arm64::Crc32IeeeTable(0u, check_vec, sizeof(check_vec)) ==
            0xCBF43926u,
        "Crc32IeeeTable(\"123456789\") == 0xCBF43926");

  // Empty buffer returns seed verbatim without dereferencing data.
  Check(xe::arm64::Crc32Ieee(0u, nullptr, 0) == 0u, "Crc32Ieee empty seed 0");
  Check(xe::arm64::Crc32Ieee(0xDEADBEEFu, nullptr, 0) == 0xDEADBEEFu,
        "Crc32Ieee empty non-zero seed");
  Check(xe::arm64::Crc32Ieee(0xFFFFFFFFu, nullptr, 0) == 0xFFFFFFFFu,
        "Crc32Ieee empty 0xFFFFFFFF seed");

  // Deterministic pseudo-random buffer large enough for unaligned offsets 0..15.
  constexpr size_t kMaxLen = 4097;
  std::vector<uint8_t> buf(kMaxLen + 32);
  uint32_t state = 0x9E3779B9u;
  for (size_t i = 0; i < buf.size(); ++i) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    buf[i] = static_cast<uint8_t>(state & 0xFFu);
  }

  const uint32_t seeds[] = {0u, 1u, 0x12345678u, 0xDEADBEEFu, 0xFFFFFFFFu};

  // Exhaustive parity for lengths 0..257 across all 16 alignments.
  for (size_t offset = 0; offset < 16; ++offset) {
    for (size_t len = 0; len <= 257; ++len) {
      uint32_t seed = seeds[(offset + len) % 5];
      uint32_t expected = ReferenceCrc32Bitwise(seed, buf.data() + offset, len);
      uint32_t actual = xe::arm64::Crc32Ieee(seed, buf.data() + offset, len);
      if (actual != expected) {
        std::fprintf(stderr,
                     "FAIL: Crc32Ieee mismatch at offset=%zu len=%zu seed=%08X "
                     "expected=%08X actual=%08X\n",
                     offset, len, seed, expected, actual);
        ++g_failures;
        return;
      }
    }
  }

  // Larger sizes around page boundaries and unaligned tails.
  const size_t large_lens[] = {511,  512,  513,  1023, 1024, 1025,
                               2047, 2048, 2049, 4095, 4096, 4097};
  for (size_t offset : {size_t{0}, size_t{1}, size_t{3}, size_t{7}, size_t{15}}) {
    for (size_t len : large_lens) {
      for (uint32_t seed : seeds) {
        uint32_t expected =
            ReferenceCrc32Bitwise(seed, buf.data() + offset, len);
        uint32_t actual = xe::arm64::Crc32Ieee(seed, buf.data() + offset, len);
        if (actual != expected) {
          std::fprintf(stderr,
                       "FAIL: large Crc32Ieee mismatch offset=%zu len=%zu\n",
                       offset, len);
          ++g_failures;
          return;
        }
      }
    }
  }

  // Incremental chaining identity: Crc(Crc(seed, A), B) == Crc(seed, A || B).
  for (uint32_t seed : seeds) {
    constexpr size_t kChainLen = 193;
    uint32_t full = xe::arm64::Crc32Ieee(seed, buf.data() + 5, kChainLen);
    for (size_t split = 0; split <= kChainLen; ++split) {
      uint32_t part1 = xe::arm64::Crc32Ieee(seed, buf.data() + 5, split);
      uint32_t combined = xe::arm64::Crc32Ieee(
          part1, buf.data() + 5 + split, kChainLen - split);
      if (combined != full) {
        std::fprintf(stderr, "FAIL: Crc32Ieee chaining split=%zu\n", split);
        ++g_failures;
        return;
      }
    }
  }
}

void TestMbedTlsCryptoVectors() {
  // FIPS 180-4 SHA-1 vectors (exercises sha1_armv8.c mbedtls_internal_sha1_process).
  {
    const uint8_t expected_empty[20] = {
        0xda, 0x39, 0xa3, 0xee, 0x5e, 0x6b, 0x4b, 0x0d, 0x32, 0x55,
        0xbf, 0xef, 0x95, 0x60, 0x18, 0x90, 0xaf, 0xd8, 0x07, 0x09};
    uint8_t digest[20] = {};
    Check(mbedtls_sha1(nullptr, 0, digest) == 0, "mbedtls_sha1 empty rc");
    Check(std::memcmp(digest, expected_empty, 20) == 0,
          "mbedtls_sha1 empty digest matches FIPS 180-4");
  }
  {
    const unsigned char msg[] = "abc";
    const uint8_t expected_abc[20] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
        0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
    uint8_t digest[20] = {};
    Check(mbedtls_sha1(msg, 3, digest) == 0, "mbedtls_sha1 abc rc");
    Check(std::memcmp(digest, expected_abc, 20) == 0,
          "mbedtls_sha1 \"abc\" matches FIPS 180-4");
  }
  {
    // Multi-block NIST vector:
    // "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"
    const unsigned char msg[] =
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const uint8_t expected[20] = {
        0x84, 0x98, 0x3e, 0x44, 0x1c, 0x3b, 0xd2, 0x6e, 0xba, 0xae,
        0x4a, 0xa1, 0xf9, 0x51, 0x29, 0xe5, 0xe5, 0x46, 0x70, 0xf1};
    uint8_t digest[20] = {};
    Check(mbedtls_sha1(msg, 56, digest) == 0, "mbedtls_sha1 2-block rc");
    Check(std::memcmp(digest, expected, 20) == 0,
          "mbedtls_sha1 2-block matches FIPS 180-4");
  }
  {
    // 1,000,000 repetitions of 'a' (exercises multi-block streaming).
    std::vector<unsigned char> million_a(1000000, 'a');
    const uint8_t expected[20] = {
        0x34, 0xaa, 0x97, 0x3c, 0xd4, 0xc4, 0xda, 0xa4, 0xf6, 0x1e,
        0xeb, 0x2b, 0xdb, 0xad, 0x27, 0x31, 0x65, 0x34, 0x01, 0x6f};
    uint8_t digest[20] = {};
    Check(mbedtls_sha1(million_a.data(), million_a.size(), digest) == 0,
          "mbedtls_sha1 1M 'a' rc");
    Check(std::memcmp(digest, expected, 20) == 0,
          "mbedtls_sha1 1M 'a' matches FIPS 180-4");
  }

  // FIPS 180-4 SHA-256 vector.
  {
    const unsigned char msg[] = "abc";
    const uint8_t expected[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
        0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
        0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    uint8_t digest[32] = {};
    Check(mbedtls_sha256(msg, 3, digest, 0) == 0, "mbedtls_sha256 abc rc");
    Check(std::memcmp(digest, expected, 32) == 0,
          "mbedtls_sha256 \"abc\" matches FIPS 180-4");
  }

  // FIPS 197 Appendix B AES-128 ECB + XeCryptAes* round-key layout check.
  {
    const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                             0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    const uint8_t pt[16] = {0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d,
                            0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07, 0x34};
    const uint8_t ct_expected[16] = {0x39, 0x25, 0x84, 0x1d, 0x02, 0xdc,
                                     0x09, 0xfb, 0xdc, 0x11, 0x85, 0x97,
                                     0x19, 0x6a, 0x0b, 0x32};
    xe::kernel::xboxkrnl::XECRYPT_AES_STATE state = {};
    xe::kernel::xboxkrnl::XeCryptAesKey(&state, key);
    uint8_t ct[16] = {};
    uint8_t rt[16] = {};
    xe::kernel::xboxkrnl::XeCryptAesEcb(&state, pt, ct, true);
    Check(std::memcmp(ct, ct_expected, 16) == 0,
          "XeCryptAesEcb encrypt matches FIPS 197 Appendix B");
    xe::kernel::xboxkrnl::XeCryptAesEcb(&state, ct, rt, false);
    Check(std::memcmp(rt, pt, 16) == 0,
          "XeCryptAesEcb decrypt round-trips plaintext");
  }
}

void TestConcurrentCryptoAndCrc32() {
  // Stress concurrent calls across 4 threads to verify zero TSan data races
  // in HWCAP caching / ROM tables / CRC32 dispatch.
  std::vector<std::thread> threads;
  constexpr int kThreads = 4;
  constexpr int kIters = 200;
  std::array<bool, kThreads> ok{};

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([t, &ok]() {
      const uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                               0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
      const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                              0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
      const uint8_t ct_ref[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b,
                                  0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80,
                                  0x70, 0xb4, 0xc5, 0x5a};
      const uint8_t sha1_ref[20] = {
          0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
          0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
      const uint8_t sha256_ref[32] = {
          0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
          0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
          0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
      const unsigned char abc[3] = {'a', 'b', 'c'};
      const uint8_t check_vec[9] = {'1', '2', '3', '4', '5',
                                    '6', '7', '8', '9'};
      bool local_ok = true;
      for (int i = 0; i < kIters; ++i) {
        uint8_t s1[20], s256[32], ct[16], rt[16];
        if (mbedtls_sha1(abc, 3, s1) != 0 ||
            std::memcmp(s1, sha1_ref, 20) != 0) {
          local_ok = false;
          break;
        }
        if (mbedtls_sha256(abc, 3, s256, 0) != 0 ||
            std::memcmp(s256, sha256_ref, 32) != 0) {
          local_ok = false;
          break;
        }
        xe::kernel::xboxkrnl::XECRYPT_AES_STATE st = {};
        xe::kernel::xboxkrnl::XeCryptAesKey(&st, key);
        xe::kernel::xboxkrnl::XeCryptAesEcb(&st, pt, ct, true);
        xe::kernel::xboxkrnl::XeCryptAesEcb(&st, ct, rt, false);
        if (std::memcmp(ct, ct_ref, 16) != 0 || std::memcmp(rt, pt, 16) != 0) {
          local_ok = false;
          break;
        }
        if (xe::arm64::Crc32Ieee(0u, check_vec, 9) != 0xCBF43926u) {
          local_ok = false;
          break;
        }
      }
      ok[static_cast<size_t>(t)] = local_ok;
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  for (int t = 0; t < kThreads; ++t) {
    Check(ok[static_cast<size_t>(t)], "concurrent crypto+crc32 worker passed");
  }
}

void TestSourceContracts(const std::string& cpp_root) {
  // Guard D3: global CMakeLists.txt MUST NOT enable +crc or armv8.1-a globally.
  std::string top_cmake = ReadAll(cpp_root + "/CMakeLists.txt");
  Check(top_cmake.find("-march=armv8-a") != std::string::npos,
        "CMakeLists.txt keeps -march=armv8-a baseline");
  Check(top_cmake.find("+crc") == std::string::npos,
        "Guard D3: CMakeLists.txt has NO global +crc flag");
  Check(top_cmake.find("armv8.1-a") == std::string::npos,
        "Guard D3: CMakeLists.txt has NO global armv8.1-a flag");

  // Guard D3 + D6 in arm64_simd.h.
  std::string simd_h = ReadAll(cpp_root + "/xenia/src/xenia/base/arm64_simd.h");
  Check(simd_h.find("target(\"crc\")") != std::string::npos,
        "Guard D3: arm64_simd.h uses function-scoped target(\"crc\")");
  Check(simd_h.find("getauxval(AT_HWCAP)") != std::string::npos &&
            simd_h.find("1ul << 7") != std::string::npos,
        "Guard D3: arm64_simd.h checks runtime AT_HWCAP & (1ul << 7)");
  Check(simd_h.find("std::atomic<int8_t>") != std::string::npos &&
            simd_h.find("memory_order_relaxed") != std::string::npos,
        "Guard D6: HasArm64Crc32 caches capability atomically");
  Check(simd_h.find("Crc32IeeeTable") != std::string::npos,
        "Guard D3: arm64_simd.h keeps portable table fallback");

  // Guard D6 in sha1_armv8.c: _Atomic signed char, ZERO volatile signed char.
  std::string sha1_c =
      ReadAll(cpp_root + "/xenia/third_party/mbedtls-xenia/sha1_armv8.c");
  Check(sha1_c.find("volatile signed char") == std::string::npos,
        "Guard D6: sha1_armv8.c does NOT use volatile signed char");
  Check(sha1_c.find("static _Atomic signed char xenia_sha1_has_armv8") !=
            std::string::npos,
        "Guard D6: sha1_armv8.c uses _Atomic signed char");
  Check(sha1_c.find("atomic_load_explicit") != std::string::npos &&
            sha1_c.find("atomic_store_explicit") != std::string::npos &&
            sha1_c.find("memory_order_relaxed") != std::string::npos,
        "Guard D6: sha1_armv8.c uses relaxed C11 atomic load/store");

  // Guard D6 in aesce.c & aesce.h.
  std::string aesce_c =
      ReadAll(cpp_root + "/xenia/third_party/mbedtls/library/aesce.c");
  std::string aesce_h =
      ReadAll(cpp_root + "/xenia/third_party/mbedtls/library/aesce.h");
  Check(aesce_c.find("_Atomic signed char mbedtls_aesce_has_support_result") !=
            std::string::npos,
        "Guard D6: aesce.c uses _Atomic signed char");
  Check(aesce_c.find("atomic_store_explicit") != std::string::npos,
        "Guard D6: aesce.c stores HWCAP result atomically");
  Check(aesce_h.find("extern _Atomic signed char mbedtls_aesce_has_support_result") !=
            std::string::npos &&
            aesce_h.find("atomic_load_explicit") != std::string::npos,
        "Guard D6: aesce.h loads HWCAP result atomically");

  // Guard D6 in sha256.c.
  std::string sha256_c =
      ReadAll(cpp_root + "/xenia/third_party/mbedtls/library/sha256.c");
  Check(sha256_c.find("static _Atomic signed char cached = -1;") !=
            std::string::npos &&
            sha256_c.find("atomic_load_explicit(&cached, memory_order_relaxed)") !=
                std::string::npos &&
            sha256_c.find("atomic_store_explicit(&cached, supported, memory_order_relaxed)") !=
                std::string::npos,
        "Guard D6: sha256.c caches SHA256 HWCAP with single _Atomic flag");

  // Mbed TLS config & CMake & xecrypt_aes.h & xboxkrnl_rtl.cc wiring.
  std::string cfg = ReadAll(
      cpp_root + "/xenia/third_party/mbedtls-xenia/xenia_mbedtls_config.h");
  Check(cfg.find("#define MBEDTLS_AESCE_C") != std::string::npos,
        "xenia_mbedtls_config.h enables MBEDTLS_AESCE_C");
  Check(cfg.find("#define MBEDTLS_SHA1_PROCESS_ALT") != std::string::npos,
        "xenia_mbedtls_config.h enables MBEDTLS_SHA1_PROCESS_ALT");
  Check(cfg.find("#define MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT") !=
            std::string::npos,
        "xenia_mbedtls_config.h enables MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT");

  std::string tp_cmake =
      ReadAll(cpp_root + "/xenia/third_party/CMakeLists.txt");
  Check(tp_cmake.find("mbedtls/library/aesce.c") != std::string::npos &&
            tp_cmake.find("mbedtls-xenia/sha1_armv8.c") != std::string::npos,
        "third_party/CMakeLists.txt compiles aesce.c and sha1_armv8.c");

  std::string xecrypt_aes = ReadAll(
      cpp_root + "/xenia/src/xenia/kernel/xboxkrnl/xecrypt_aes.h");
  Check(xecrypt_aes.find("defined(MBEDTLS_AESCE_C)") == std::string::npos,
        "xecrypt_aes.h allows MBEDTLS_AESCE_C");
  Check(xecrypt_aes.find("#if defined(MBEDTLS_AESNI_C) || defined(MBEDTLS_PADLOCK_C)") !=
            std::string::npos,
        "xecrypt_aes.h keeps AES-NI/Padlock offset guard");

  std::string rtl_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xboxkrnl/xboxkrnl_rtl.cc");
  Check(rtl_cc.find("xe::arm64::Crc32Ieee") != std::string::npos,
        "xboxkrnl_rtl.cc delegates RtlComputeCrc32 to xe::arm64::Crc32Ieee");
}

}  // namespace

int main(int argc, char** argv) {
  TestCrc32VectorsAndParity();
  TestMbedTlsCryptoVectors();
  TestConcurrentCryptoAndCrc32();
  if (argc >= 2) {
    TestSourceContracts(argv[1]);
  }
  if (g_failures > 0) {
    std::fprintf(stderr, "xenolith_crypto_crc32_test: %d failure(s)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_crypto_crc32_test: PASS\n");
  return 0;
}
