// SHA-1 block function for Mbed TLS (MBEDTLS_SHA1_PROCESS_ALT): the ARMv8
// SHA1 instructions when the CPU has them, checked at run time because the
// build baseline is plain ARMv8.0, and a portable C version otherwise.
//
// Mbed TLS 3.6 only accelerates SHA-256 on ARMv8; SHA-1 is what the XEX loader
// hashes every compressed block and image page with, and what the
// XeCryptSha* exports use.
//
// Ported from dfdx047/Xenolith (24ad8d49c) with C11 _Atomic relaxed capability
// caching (Guard D6) to avoid C11/TSan data races.

#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include "mbedtls/sha1.h"

#include <stdint.h>
#include <string.h>

#if defined(MBEDTLS_SHA1_PROCESS_ALT)

#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__))
#define XENIA_SHA1_ARMV8 1
#include <arm_neon.h>
#include <stdatomic.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif
#ifndef HWCAP_SHA1
#define HWCAP_SHA1 (1 << 5)
#endif
#endif

static uint32_t xenia_sha1_load_be32(const unsigned char* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t xenia_sha1_rol(uint32_t x, int n) {
  return (x << n) | (x >> (32 - n));
}

// FIPS 180-4 section 6.1.2, with a 16-word rolling message schedule.
static void xenia_sha1_block_c(uint32_t state[5], const unsigned char* data) {
  uint32_t w[16];
  for (int i = 0; i < 16; ++i) {
    w[i] = xenia_sha1_load_be32(data + i * 4);
  }
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3],
           e = state[4];
  for (int t = 0; t < 80; ++t) {
    uint32_t wt;
    if (t < 16) {
      wt = w[t];
    } else {
      wt = xenia_sha1_rol(
          w[(t - 3) & 15] ^ w[(t - 8) & 15] ^ w[(t - 14) & 15] ^ w[t & 15],
          1);
      w[t & 15] = wt;
    }
    uint32_t f, k;
    if (t < 20) {
      f = (b & c) | (~b & d);
      k = 0x5A827999;
    } else if (t < 40) {
      f = b ^ c ^ d;
      k = 0x6ED9EBA1;
    } else if (t < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8F1BBCDC;
    } else {
      f = b ^ c ^ d;
      k = 0xCA62C1D6;
    }
    uint32_t temp = xenia_sha1_rol(a, 5) + f + e + k + wt;
    e = d;
    d = c;
    c = xenia_sha1_rol(b, 30);
    b = a;
    a = temp;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
}

#if defined(XENIA_SHA1_ARMV8)

// 20 groups of 4 rounds, written out (a loop over the groups kept the message
// blocks in memory and branched on the round function, at a third of the
// speed). Group g uses message block g % 4 and then turns it into block g + 4
// (SHA1SU0 + SHA1SU1). C, P and M are the choose, parity and majority rounds.
#define XENIA_SHA1_GROUP(op, k, e_in, e_out, m)    \
  e_out = vsha1h_u32(vgetq_lane_u32(abcd, 0));    \
  abcd = vsha1##op##q_u32(abcd, e_in, vaddq_u32(m, k))
#define XENIA_SHA1_SCHEDULE(m0, m1, m2, m3) \
  m0 = vsha1su1q_u32(vsha1su0q_u32(m0, m1, m2), m3)

#if defined(__clang__)
__attribute__((target("sha2")))
#else
__attribute__((target("+crypto")))
#endif
static void xenia_sha1_block_armv8(uint32_t state[5],
                                   const unsigned char* data) {
  const uint32x4_t k0 = vdupq_n_u32(0x5A827999);
  const uint32x4_t k1 = vdupq_n_u32(0x6ED9EBA1);
  const uint32x4_t k2 = vdupq_n_u32(0x8F1BBCDC);
  const uint32x4_t k3 = vdupq_n_u32(0xCA62C1D6);
  uint32x4_t abcd = vld1q_u32(state);
  const uint32x4_t abcd_saved = abcd;
  uint32_t e0 = state[4], e1;
  uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data)));
  uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16)));
  uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 32)));
  uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 48)));

  XENIA_SHA1_GROUP(c, k0, e0, e1, m0);  // Rounds 0-3.
  XENIA_SHA1_SCHEDULE(m0, m1, m2, m3);
  XENIA_SHA1_GROUP(c, k0, e1, e0, m1);
  XENIA_SHA1_SCHEDULE(m1, m2, m3, m0);
  XENIA_SHA1_GROUP(c, k0, e0, e1, m2);
  XENIA_SHA1_SCHEDULE(m2, m3, m0, m1);
  XENIA_SHA1_GROUP(c, k0, e1, e0, m3);
  XENIA_SHA1_SCHEDULE(m3, m0, m1, m2);
  XENIA_SHA1_GROUP(c, k0, e0, e1, m0);  // Rounds 16-19.
  XENIA_SHA1_SCHEDULE(m0, m1, m2, m3);

  XENIA_SHA1_GROUP(p, k1, e1, e0, m1);  // Rounds 20-23.
  XENIA_SHA1_SCHEDULE(m1, m2, m3, m0);
  XENIA_SHA1_GROUP(p, k1, e0, e1, m2);
  XENIA_SHA1_SCHEDULE(m2, m3, m0, m1);
  XENIA_SHA1_GROUP(p, k1, e1, e0, m3);
  XENIA_SHA1_SCHEDULE(m3, m0, m1, m2);
  XENIA_SHA1_GROUP(p, k1, e0, e1, m0);
  XENIA_SHA1_SCHEDULE(m0, m1, m2, m3);
  XENIA_SHA1_GROUP(p, k1, e1, e0, m1);  // Rounds 36-39.
  XENIA_SHA1_SCHEDULE(m1, m2, m3, m0);

  XENIA_SHA1_GROUP(m, k2, e0, e1, m2);  // Rounds 40-43.
  XENIA_SHA1_SCHEDULE(m2, m3, m0, m1);
  XENIA_SHA1_GROUP(m, k2, e1, e0, m3);
  XENIA_SHA1_SCHEDULE(m3, m0, m1, m2);
  XENIA_SHA1_GROUP(m, k2, e0, e1, m0);
  XENIA_SHA1_SCHEDULE(m0, m1, m2, m3);
  XENIA_SHA1_GROUP(m, k2, e1, e0, m1);
  XENIA_SHA1_SCHEDULE(m1, m2, m3, m0);
  XENIA_SHA1_GROUP(m, k2, e0, e1, m2);  // Rounds 56-59.
  XENIA_SHA1_SCHEDULE(m2, m3, m0, m1);

  XENIA_SHA1_GROUP(p, k3, e1, e0, m3);  // Rounds 60-63, the last schedule.
  XENIA_SHA1_SCHEDULE(m3, m0, m1, m2);
  XENIA_SHA1_GROUP(p, k3, e0, e1, m0);
  XENIA_SHA1_GROUP(p, k3, e1, e0, m1);
  XENIA_SHA1_GROUP(p, k3, e0, e1, m2);
  XENIA_SHA1_GROUP(p, k3, e1, e0, m3);  // Rounds 76-79.

  vst1q_u32(state, vaddq_u32(abcd, abcd_saved));
  state[4] += e0;
}

#undef XENIA_SHA1_SCHEDULE
#undef XENIA_SHA1_GROUP

// -1 until checked. Atomic relaxed access avoids C11/TSan data races when
// multiple threads probe HWCAP_SHA1 concurrently.
static _Atomic signed char xenia_sha1_has_armv8 = -1;

static int xenia_sha1_detect_armv8(void) {
  int has = 0;
#if defined(__linux__)
  has = (getauxval(AT_HWCAP) & HWCAP_SHA1) != 0;
#endif
  atomic_store_explicit(&xenia_sha1_has_armv8, (signed char)has,
                        memory_order_relaxed);
  return has;
}

#endif  // XENIA_SHA1_ARMV8

int mbedtls_internal_sha1_process(mbedtls_sha1_context* ctx,
                                  const unsigned char data[64]) {
#if defined(XENIA_SHA1_ARMV8)
  int has = (int)atomic_load_explicit(&xenia_sha1_has_armv8,
                                      memory_order_relaxed);
  if (has < 0) {
    has = xenia_sha1_detect_armv8();
  }
  if (has) {
    xenia_sha1_block_armv8(ctx->MBEDTLS_PRIVATE(state), data);
    return 0;
  }
#endif
  xenia_sha1_block_c(ctx->MBEDTLS_PRIVATE(state), data);
  return 0;
}

#endif  // MBEDTLS_SHA1_PROCESS_ALT
