/*!
 * urdpc (local change, not in OpenH264 2.7.0): SIMD versions of decoder
 * routines that OpenH264 has in C only on x86-64 and arm64, written with
 * intrinsics. Each gives exactly what the C routine gives (tests/
 * test_openh264_simd.cpp compares them on random and extreme input).
 *
 *   IdctResAddPred8x8_sse2 / _neon: the 8x8 inverse transform added to the
 *   prediction (High profile 8x8 transforms; 6 % of a 4K desktop stream).
 *
 * The C routine works on int16_t values: every sum is stored to int16_t,
 * so 16-bit lanes that wrap give the same values. Its last step,
 * (32 + x) >> 6, is done in int; ((x >> 1) + 16) >> 5 is the same number
 * and cannot overflow 16 bits.
 */
#include "decode_mb_aux.h"

#if defined(X86_ASM) && (defined(__SSE2__) || defined(_M_X64) || defined(__x86_64__))
#include <emmintrin.h>
#define URDPC_SSE2 1
#endif
#if defined(HAVE_NEON_AARCH64) && defined(__aarch64__)
#include <arm_neon.h>
#define URDPC_NEON 1
#endif

namespace WelsDec {

namespace {

// One pass of the 1-D 8-point inverse transform on eight vectors p[0..7]
// (each lane its own row or column), as IdctResAddPred8x8_c has it.
template <typename V, typename Add, typename Sub, typename Sra1, typename Sra2>
inline void Idct8Pass (V p[8], Add add, Sub sub, Sra1 sra1, Sra2 sra2) {
  const V a0 = add (p[0], p[4]);
  const V a1 = sub (p[0], p[4]);
  const V a2 = sub (p[6], sra1 (p[2]));
  const V a3 = add (p[2], sra1 (p[6]));
  const V b0 = add (a0, a3);
  const V b2 = sub (a1, a2);
  const V b4 = add (a1, a2);
  const V b6 = sub (a0, a3);
  // -p3 + p5 - p7 - (p7 >> 1), p1 + p7 - p3 - (p3 >> 1),
  // -p1 + p7 + p5 + (p5 >> 1), p3 + p5 + p1 + (p1 >> 1)
  const V c0 = sub (sub (sub (p[5], p[3]), p[7]), sra1 (p[7]));
  const V c1 = sub (sub (add (p[1], p[7]), p[3]), sra1 (p[3]));
  const V c2 = add (add (sub (p[7], p[1]), p[5]), sra1 (p[5]));
  const V c3 = add (add (add (p[3], p[5]), p[1]), sra1 (p[1]));
  const V b1 = add (c0, sra2 (c3));
  const V b3 = add (c1, sra2 (c2));
  const V b5 = sub (c2, sra2 (c1));
  const V b7 = sub (c3, sra2 (c0));
  p[0] = add (b0, b7);
  p[1] = sub (b2, b5);
  p[2] = add (b4, b3);
  p[3] = add (b6, b1);
  p[4] = sub (b6, b1);
  p[5] = sub (b4, b3);
  p[6] = add (b2, b5);
  p[7] = sub (b0, b7);
}

#if defined(URDPC_SSE2)
inline void Transpose8x8 (__m128i r[8]) {
  const __m128i t0 = _mm_unpacklo_epi16 (r[0], r[1]);
  const __m128i t1 = _mm_unpackhi_epi16 (r[0], r[1]);
  const __m128i t2 = _mm_unpacklo_epi16 (r[2], r[3]);
  const __m128i t3 = _mm_unpackhi_epi16 (r[2], r[3]);
  const __m128i t4 = _mm_unpacklo_epi16 (r[4], r[5]);
  const __m128i t5 = _mm_unpackhi_epi16 (r[4], r[5]);
  const __m128i t6 = _mm_unpacklo_epi16 (r[6], r[7]);
  const __m128i t7 = _mm_unpackhi_epi16 (r[6], r[7]);
  const __m128i u0 = _mm_unpacklo_epi32 (t0, t2);
  const __m128i u1 = _mm_unpackhi_epi32 (t0, t2);
  const __m128i u2 = _mm_unpacklo_epi32 (t1, t3);
  const __m128i u3 = _mm_unpackhi_epi32 (t1, t3);
  const __m128i u4 = _mm_unpacklo_epi32 (t4, t6);
  const __m128i u5 = _mm_unpackhi_epi32 (t4, t6);
  const __m128i u6 = _mm_unpacklo_epi32 (t5, t7);
  const __m128i u7 = _mm_unpackhi_epi32 (t5, t7);
  r[0] = _mm_unpacklo_epi64 (u0, u4);
  r[1] = _mm_unpackhi_epi64 (u0, u4);
  r[2] = _mm_unpacklo_epi64 (u1, u5);
  r[3] = _mm_unpackhi_epi64 (u1, u5);
  r[4] = _mm_unpacklo_epi64 (u2, u6);
  r[5] = _mm_unpackhi_epi64 (u2, u6);
  r[6] = _mm_unpacklo_epi64 (u3, u7);
  r[7] = _mm_unpackhi_epi64 (u3, u7);
}
#endif

#if defined(URDPC_NEON)
inline void Transpose8x8 (int16x8_t r[8]) {
  const int16x8_t t0 = vtrn1q_s16 (r[0], r[1]), t1 = vtrn2q_s16 (r[0], r[1]);
  const int16x8_t t2 = vtrn1q_s16 (r[2], r[3]), t3 = vtrn2q_s16 (r[2], r[3]);
  const int16x8_t t4 = vtrn1q_s16 (r[4], r[5]), t5 = vtrn2q_s16 (r[4], r[5]);
  const int16x8_t t6 = vtrn1q_s16 (r[6], r[7]), t7 = vtrn2q_s16 (r[6], r[7]);
  const int32x4_t u0 = vtrn1q_s32 (vreinterpretq_s32_s16 (t0), vreinterpretq_s32_s16 (t2));
  const int32x4_t u2 = vtrn2q_s32 (vreinterpretq_s32_s16 (t0), vreinterpretq_s32_s16 (t2));
  const int32x4_t u1 = vtrn1q_s32 (vreinterpretq_s32_s16 (t1), vreinterpretq_s32_s16 (t3));
  const int32x4_t u3 = vtrn2q_s32 (vreinterpretq_s32_s16 (t1), vreinterpretq_s32_s16 (t3));
  const int32x4_t u4 = vtrn1q_s32 (vreinterpretq_s32_s16 (t4), vreinterpretq_s32_s16 (t6));
  const int32x4_t u6 = vtrn2q_s32 (vreinterpretq_s32_s16 (t4), vreinterpretq_s32_s16 (t6));
  const int32x4_t u5 = vtrn1q_s32 (vreinterpretq_s32_s16 (t5), vreinterpretq_s32_s16 (t7));
  const int32x4_t u7 = vtrn2q_s32 (vreinterpretq_s32_s16 (t5), vreinterpretq_s32_s16 (t7));
  const int64x2_t v0 = vreinterpretq_s64_s32 (u0), v1 = vreinterpretq_s64_s32 (u1);
  const int64x2_t v2 = vreinterpretq_s64_s32 (u2), v3 = vreinterpretq_s64_s32 (u3);
  const int64x2_t v4 = vreinterpretq_s64_s32 (u4), v5 = vreinterpretq_s64_s32 (u5);
  const int64x2_t v6 = vreinterpretq_s64_s32 (u6), v7 = vreinterpretq_s64_s32 (u7);
  r[0] = vreinterpretq_s16_s64 (vtrn1q_s64 (v0, v4));
  r[4] = vreinterpretq_s16_s64 (vtrn2q_s64 (v0, v4));
  r[1] = vreinterpretq_s16_s64 (vtrn1q_s64 (v1, v5));
  r[5] = vreinterpretq_s16_s64 (vtrn2q_s64 (v1, v5));
  r[2] = vreinterpretq_s16_s64 (vtrn1q_s64 (v2, v6));
  r[6] = vreinterpretq_s16_s64 (vtrn2q_s64 (v2, v6));
  r[3] = vreinterpretq_s16_s64 (vtrn1q_s64 (v3, v7));
  r[7] = vreinterpretq_s16_s64 (vtrn2q_s64 (v3, v7));
}
#endif

}  // namespace

#if defined(URDPC_SSE2)
void IdctResAddPred8x8_sse2 (uint8_t* pPred, const int32_t kiStride, int16_t* pRs) {
  __m128i r[8];
  for (int i = 0; i < 8; i++)
    r[i] = _mm_loadu_si128 (reinterpret_cast<const __m128i*> (pRs + 8 * i));
  auto add = [] (__m128i x, __m128i y) { return _mm_add_epi16 (x, y); };
  auto sub = [] (__m128i x, __m128i y) { return _mm_sub_epi16 (x, y); };
  auto sra1 = [] (__m128i x) { return _mm_srai_epi16 (x, 1); };
  auto sra2 = [] (__m128i x) { return _mm_srai_epi16 (x, 2); };
  // rows: lanes are rows, registers columns
  Transpose8x8 (r);
  Idct8Pass (r, add, sub, sra1, sra2);
  // columns: back to registers as rows
  Transpose8x8 (r);
  Idct8Pass (r, add, sub, sra1, sra2);
  const __m128i k16 = _mm_set1_epi16 (16);
  const __m128i zero = _mm_setzero_si128 ();
  for (int i = 0; i < 8; i++) {
    uint8_t* d = pPred + i * kiStride;
    const __m128i res = _mm_srai_epi16 (_mm_add_epi16 (_mm_srai_epi16 (r[i], 1), k16), 5);
    const __m128i pred = _mm_unpacklo_epi8 (_mm_loadl_epi64 (reinterpret_cast<const __m128i*> (d)), zero);
    _mm_storel_epi64 (reinterpret_cast<__m128i*> (d), _mm_packus_epi16 (_mm_add_epi16 (pred, res), zero));
  }
}
#endif

#if defined(URDPC_NEON)
void IdctResAddPred8x8_neon (uint8_t* pPred, const int32_t kiStride, int16_t* pRs) {
  int16x8_t r[8];
  for (int i = 0; i < 8; i++)
    r[i] = vld1q_s16 (pRs + 8 * i);
  auto add = [] (int16x8_t x, int16x8_t y) { return vaddq_s16 (x, y); };
  auto sub = [] (int16x8_t x, int16x8_t y) { return vsubq_s16 (x, y); };
  auto sra1 = [] (int16x8_t x) { return vshrq_n_s16 (x, 1); };
  auto sra2 = [] (int16x8_t x) { return vshrq_n_s16 (x, 2); };
  Transpose8x8 (r);
  Idct8Pass (r, add, sub, sra1, sra2);
  Transpose8x8 (r);
  Idct8Pass (r, add, sub, sra1, sra2);
  const int16x8_t k16 = vdupq_n_s16 (16);
  for (int i = 0; i < 8; i++) {
    uint8_t* d = pPred + i * kiStride;
    const int16x8_t res = vshrq_n_s16 (vaddq_s16 (vshrq_n_s16 (r[i], 1), k16), 5);
    const int16x8_t pred = vreinterpretq_s16_u16 (vmovl_u8 (vld1_u8 (d)));
    vst1_u8 (d, vqmovun_s16 (vaddq_s16 (pred, res)));
  }
}
#endif

}  // namespace WelsDec
