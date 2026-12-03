/*
 * unreal-rdp-client addition (not part of Mbed TLS): bulk AES-GCM on x86-64
 * with AES-NI and PCLMULQDQ, used by gcm.c's mbedtls_gcm_update().
 *
 * Mbed TLS encrypts one block at a time through the cipher layer and folds
 * each into GHASH with its own reduction: 160-250 MB/s on AES-NI CPUs. This
 * runs eight counter blocks through the AES rounds together and folds eight
 * ciphertext blocks into GHASH with H^8..H^1 and one reduction.
 *
 * SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
 */
#ifndef URDPC_GCM_X86_BULK_H
#define URDPC_GCM_X86_BULK_H

#include <stddef.h>

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC) && \
    (defined(_MSC_VER) || defined(__GNUC__) || defined(__clang__))
#define URDPC_GCM_X86_BULK
#endif

#if defined(URDPC_GCM_X86_BULK)

/* The CPU has AES-NI, PCLMULQDQ and SSSE3. */
int urdpc_gcm_x86_bulk_supported(void);

/* Whole groups of 128 bytes of `len`: counter mode with the AES-NI round
 * keys rk[0..nr] (Mbed TLS's AES-NI key schedule) from the counter block y
 * (incremented before each block, as gcm.c does), GHASH folding into ghash
 * with h (both big-endian bytes, as in mbedtls_gcm_context). `in` and `out`
 * may be the same. Returns the bytes done (a multiple of 128). */
size_t urdpc_gcm_x86_bulk(const unsigned char *rk, int nr, const unsigned char h[16], unsigned char y[16],
                          unsigned char ghash[16], int decrypt, const unsigned char *in, unsigned char *out,
                          size_t len);

#endif

#endif
