// Mbed TLS modules xenia builds. Each one needs its library/*.c file listed in
// the mbedtls target in third_party/CMakeLists.txt.
#ifndef XENIA_MBEDTLS_CONFIG_H_
#define XENIA_MBEDTLS_CONFIG_H_

#define MBEDTLS_AES_C
// The AES tables as constant data. Otherwise aes.c fills them on the first key
// setup behind a plain flag, which another thread can see set before the tables
// (ARM64 orders neither), and the XeCryptAesEcb/Cbc exports can run on a guest
// state no key setup in this process ever built them for.
#define MBEDTLS_AES_ROM_TABLES
// AES with the ARMv8 Cryptographic Extension (AESE/AESD), picked at run time
// by getauxval(HWCAP_AES) inside aesce.c; the tables stay as the fallback. The
// round keys keep the table layout at the start of the buffer (rk_offset is
// only non-zero for VIA Padlock and AES-NI), which xecrypt_aes.h relies on.
#define MBEDTLS_AESCE_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_DES_C
#define MBEDTLS_DHM_C
#define MBEDTLS_MD5_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
// sha1_armv8.c: the ARMv8 SHA1 instructions behind getauxval(HWCAP_SHA1),
// portable C otherwise.
#define MBEDTLS_SHA1_PROCESS_ALT
#define MBEDTLS_SHA256_C
// The ARMv8 SHA256 instructions behind getauxval(HWCAP_SHA2).
#define MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT
#define MBEDTLS_SHA512_C

#endif  // XENIA_MBEDTLS_CONFIG_H_
