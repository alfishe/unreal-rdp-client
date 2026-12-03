/*
 * unreal-rdp-client addition (not part of Mbed TLS): see gcm_x86_bulk.h.
 * The GHASH steps follow Mbed TLS's aesni.c ([CLMUL-WP]: Intel's Carry-Less
 * Multiplication white paper, algorithms 1 and 5), applied once per eight
 * products: shifting and reducing are linear, so the sum of the unreduced
 * products reduces to the sum of the reduced ones.
 *
 * SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
 */
#include "gcm_x86_bulk.h"

#if defined(URDPC_GCM_X86_BULK)

#include <stdint.h>

#include "mbedtls/platform_util.h"

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define URDPC_TARGET
#else
#include <cpuid.h>
#define URDPC_TARGET __attribute__((target("aes,pclmul,ssse3,sse2")))
#endif
#include <immintrin.h>

int urdpc_gcm_x86_bulk_supported(void)
{
    static volatile int done = 0;
    static volatile int ok = 0;
    if (!done) {
        unsigned int c;
#if defined(_MSC_VER) && !defined(__clang__)
        int info[4];
        __cpuid(info, 1);
        c = (unsigned int) info[2];
#else
        unsigned int a, b, d;
        if (!__get_cpuid(1, &a, &b, &c, &d)) {
            c = 0;
        }
#endif
        /* ECX: AES 25, PCLMULQDQ 1, SSSE3 9 */
        ok = (c & (1u << 25)) && (c & (1u << 1)) && (c & (1u << 9));
        done = 1;
    }
    return ok;
}

/* the 256-bit product a * b, accumulated: lo, hi and the middle terms */
URDPC_TARGET static inline void mul_acc(__m128i a, __m128i b, __m128i *lo, __m128i *hi, __m128i *mid)
{
    *lo = _mm_xor_si128(*lo, _mm_clmulepi64_si128(a, b, 0x00));
    *hi = _mm_xor_si128(*hi, _mm_clmulepi64_si128(a, b, 0x11));
    *mid = _mm_xor_si128(*mid, _mm_xor_si128(_mm_clmulepi64_si128(a, b, 0x10), _mm_clmulepi64_si128(a, b, 0x01)));
}

/* the accumulated product, shifted for the bit order and reduced modulo
 * x^128 + x^7 + x^2 + x + 1 (aesni.c's gcm_shift, gcm_reduce, gcm_mix) */
URDPC_TARGET static inline __m128i reduce(__m128i lo, __m128i hi, __m128i mid)
{
    __m128i cc = _mm_xor_si128(lo, _mm_slli_si128(mid, 8));
    __m128i dd = _mm_xor_si128(hi, _mm_srli_si128(mid, 8));

    __m128i cc_lo = _mm_slli_epi64(cc, 1);
    __m128i dd_lo = _mm_slli_epi64(dd, 1);
    __m128i cc_hi = _mm_srli_epi64(cc, 63);
    __m128i dd_hi = _mm_srli_epi64(dd, 63);
    __m128i carry = _mm_srli_si128(cc_hi, 8);
    cc_hi = _mm_slli_si128(cc_hi, 8);
    dd_hi = _mm_slli_si128(dd_hi, 8);
    cc = _mm_or_si128(cc_lo, cc_hi);
    dd = _mm_or_si128(_mm_or_si128(dd_lo, dd_hi), carry);

    __m128i a = _mm_slli_epi64(cc, 63);
    __m128i b = _mm_slli_epi64(cc, 62);
    __m128i c = _mm_slli_epi64(cc, 57);
    __m128i dx = _mm_xor_si128(_mm_slli_si128(_mm_xor_si128(_mm_xor_si128(a, b), c), 8), cc);

    __m128i e = _mm_srli_epi64(dx, 1);
    __m128i f = _mm_srli_epi64(dx, 2);
    __m128i g = _mm_srli_epi64(dx, 7);
    __m128i eh = _mm_slli_epi64(dx, 63);
    __m128i fh = _mm_slli_epi64(dx, 62);
    __m128i gh = _mm_slli_epi64(dx, 57);
    __m128i hh = _mm_srli_si128(_mm_xor_si128(_mm_xor_si128(eh, fh), gh), 8);
    __m128i xh = _mm_xor_si128(_mm_xor_si128(_mm_xor_si128(_mm_xor_si128(e, f), g), hh), dx);
    return _mm_xor_si128(xh, dd);
}

URDPC_TARGET static inline __m128i mul(__m128i a, __m128i b)
{
    __m128i lo = _mm_setzero_si128(), hi = _mm_setzero_si128(), mid = _mm_setzero_si128();
    mul_acc(a, b, &lo, &hi, &mid);
    return reduce(lo, hi, mid);
}

URDPC_TARGET size_t urdpc_gcm_x86_bulk(const unsigned char *rk, int nr, const unsigned char h[16], unsigned char y[16],
                                       unsigned char ghash[16], int decrypt, const unsigned char *in,
                                       unsigned char *out, size_t len)
{
    const size_t groups = len / 128;
    if (groups == 0 || nr < 10 || nr > 14) {
        return 0;
    }
    const __m128i bswap = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    const __m128i one = _mm_set_epi32(0, 0, 0, 1);
    __m128i k[15];
    for (int r = 0; r <= nr; r++) {
        k[r] = _mm_loadu_si128((const __m128i *) (rk + 16 * r));
    }
    /* powers of H, byte reversed as aesni.c multiplies: hp[i] = H^(i+1) */
    __m128i hp[8];
    hp[0] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *) h), bswap);
    for (int i = 1; i < 8; i++) {
        hp[i] = mul(hp[i - 1], hp[0]);
    }
    __m128i x = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *) ghash), bswap);
    __m128i ctr = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *) y), bswap); /* counter in lane 0 */

    __m128i b[8], d[8];
    for (size_t g = 0; g < groups; g++) {
        for (int i = 0; i < 8; i++) {
            ctr = _mm_add_epi32(ctr, one); /* the low 32 bits wrap, as gcm_incr */
            b[i] = _mm_xor_si128(_mm_shuffle_epi8(ctr, bswap), k[0]);
        }
        for (int r = 1; r < nr; r++) {
            for (int i = 0; i < 8; i++) {
                b[i] = _mm_aesenc_si128(b[i], k[r]);
            }
        }
        for (int i = 0; i < 8; i++) {
            b[i] = _mm_aesenclast_si128(b[i], k[nr]);
        }
        /* all of the group read before any of it is written: in == out works */
        for (int i = 0; i < 8; i++) {
            d[i] = _mm_loadu_si128((const __m128i *) (in + 16 * i));
        }
        for (int i = 0; i < 8; i++) {
            const __m128i o = _mm_xor_si128(d[i], b[i]);
            _mm_storeu_si128((__m128i *) (out + 16 * i), o);
            if (!decrypt) {
                d[i] = o; /* GHASH takes the ciphertext */
            }
        }
        __m128i lo = _mm_setzero_si128(), hi = _mm_setzero_si128(), mid = _mm_setzero_si128();
        mul_acc(_mm_xor_si128(_mm_shuffle_epi8(d[0], bswap), x), hp[7], &lo, &hi, &mid);
        for (int i = 1; i < 8; i++) {
            mul_acc(_mm_shuffle_epi8(d[i], bswap), hp[7 - i], &lo, &hi, &mid);
        }
        x = reduce(lo, hi, mid);
        in += 128;
        out += 128;
    }
    _mm_storeu_si128((__m128i *) y, _mm_shuffle_epi8(ctr, bswap));
    _mm_storeu_si128((__m128i *) ghash, _mm_shuffle_epi8(x, bswap));
    /* no key material left on the stack */
    mbedtls_platform_zeroize(k, sizeof(k));
    mbedtls_platform_zeroize(hp, sizeof(hp));
    mbedtls_platform_zeroize(b, sizeof(b));
    mbedtls_platform_zeroize(d, sizeof(d));
    return groups * 128;
}

#endif
