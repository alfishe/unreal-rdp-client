// SPDX-License-Identifier: GPL-3.0-or-later
// The SIMD routines added to OpenH264 (3rdparty/openh264/codec/decoder/
// core/src/urdpc_simd.cpp) against OpenH264's C routines: the same bytes for
// any input, typical and extreme (H.264 decoding is exact), and nothing
// written outside the block. Rewritten routines against OpenH264 2.7.0's own
// (copied here as the reference): the deblocking strengths across
// macroblock edges. The chroma motion compensation of the SIMD builds
// against the C one, at every fraction and at whole-pixel positions away from
// the picture's corner (those copy). The bit readers' leading zero counts
// (dec_golomb.h, one instruction now) against OpenH264's tables.
#include <cstdint>
#include <cstring>
#include <random>

#include "check.h"
// OpenH264's internals (the test has its include directories)
#include "cpu.h"
#include "cpu_core.h"
#include "deblocking.h"
#include "dec_golomb.h"
#include "mc.h"

namespace WelsDec {
void IdctResAddPred8x8_c(uint8_t* pPred, const int32_t kiStride, int16_t* pRs);
void IdctResAddPred8x8_sse2(uint8_t* pPred, const int32_t kiStride, int16_t* pRs);
void IdctResAddPred8x8_neon(uint8_t* pPred, const int32_t kiStride, int16_t* pRs);
}  // namespace WelsDec

namespace WelsDec {
namespace reference {
// OpenH264 2.7.0, codec/decoder/core/src/deblocking.cpp (BSD-2-Clause,
// 3rdparty/openh264/LICENSE), unchanged
#define MB_BS_MV(pRefPic0, pRefPic1, iMotionVector, iMbXy, iMbBn, iIndex, iNeighIndex) \
(\
    ( pRefPic0 != pRefPic1) ||\
    ( WELS_ABS( iMotionVector[iMbXy][iIndex][0] - iMotionVector[iMbBn][iNeighIndex][0] ) >= 4 ) ||\
    ( WELS_ABS( iMotionVector[iMbXy][iIndex][1] - iMotionVector[iMbBn][iNeighIndex][1] ) >= 4 )\
)

static const uint8_t g_kuiTableBIdx[2][8] = {
  {
    0,  4,  8,  12,
    3,  7,  11, 15
  },

  {
    0,  1,  2,  3,
    12, 13, 14, 15
  },
};

static const uint8_t g_kuiTableB8x8Idx[2][16] = {
  {
    0,  1,  4,  5,  8,  9,  12, 13,   // 0   1 |  2  3
    2,  3,  6,  7, 10, 11,  14, 15    // 4   5 |  6  7
  },                                  // ------------
  // 8   9 | 10 11
  {
    // 12 13 | 14 15
    0,  1,  4,  5,  2,  3,  6,  7,
    8,  9,  12, 13, 10, 11, 14, 15
  },
};
uint32_t RefBsMarginal (PDeblockingFilter  pFilter, PDqLayer pCurDqLayer, int32_t iEdge,
                                        int32_t iNeighMb, int32_t iMbXy) {
  int32_t i, j;
  uint32_t uiBSx4;
  uint8_t* pBS = (uint8_t*) (&uiBSx4);
  const uint8_t* pBIdx      = &g_kuiTableBIdx[iEdge][0];
  const uint8_t* pBnIdx     = &g_kuiTableBIdx[iEdge][4];
  const uint8_t* pB8x8Idx   = &g_kuiTableB8x8Idx[iEdge][0];
  const uint8_t* pBn8x8Idx  = &g_kuiTableB8x8Idx[iEdge][8];
  int8_t (*iRefIdx)[MB_BLOCK4x4_NUM] = pCurDqLayer->pDec != NULL ? pCurDqLayer->pDec->pRefIndex[LIST_0] :
                                       pCurDqLayer->pRefIndex[LIST_0];

  if (pCurDqLayer->pTransformSize8x8Flag[iMbXy] && pCurDqLayer->pTransformSize8x8Flag[iNeighMb]) {
    for (i = 0; i < 2; i++) {
      uint8_t uiNzc = 0;
      for (j = 0; uiNzc == 0 && j < 4; j++) {
        uiNzc |= (GetPNzc (pCurDqLayer, iMbXy)[* (pB8x8Idx + j)] | GetPNzc (pCurDqLayer, iNeighMb)[* (pBn8x8Idx + j)]);
      }
      if (uiNzc) {
        pBS[i << 1] = pBS[1 + (i << 1)] = 2;
      } else {
        PPicture ref0, ref1;
        ref0 = (iRefIdx[iMbXy][*pB8x8Idx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iMbXy][*pB8x8Idx]] : NULL;
        ref1 = (iRefIdx[iNeighMb][*pBn8x8Idx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iNeighMb][*pBn8x8Idx]] :
               NULL;
        pBS[i << 1] = pBS[1 + (i << 1)] = MB_BS_MV (ref0, ref1, pCurDqLayer->pDec->pMv[LIST_0], iMbXy, iNeighMb,
                                          *pB8x8Idx, *pBn8x8Idx);
      }
      pB8x8Idx += 4;
      pBn8x8Idx += 4;
    }
  } else if (pCurDqLayer->pTransformSize8x8Flag[iMbXy]) {
    for (i = 0; i < 2; i++) {
      uint8_t uiNzc = 0;
      for (j = 0; uiNzc == 0 && j < 4; j++) {
        uiNzc |= GetPNzc (pCurDqLayer, iMbXy)[* (pB8x8Idx + j)];
      }
      for (j = 0; j < 2; j++) {
        if (uiNzc | GetPNzc (pCurDqLayer, iNeighMb)[*pBnIdx]) {
          pBS[j + (i << 1)] = 2;
        } else {
          PPicture ref0, ref1;
          ref0 = (iRefIdx[iMbXy][*pB8x8Idx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iMbXy][*pB8x8Idx]] : NULL;
          ref1 = (iRefIdx[iNeighMb][*pBnIdx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iNeighMb][*pBnIdx]] : NULL;
          pBS[j + (i << 1)] = MB_BS_MV (ref0, ref1,
                                        (pCurDqLayer->pDec != NULL ? pCurDqLayer->pDec->pMv[LIST_0] : pCurDqLayer->pMv[LIST_0]), iMbXy, iNeighMb, *pB8x8Idx,
                                        *pBnIdx);
        }
        pBnIdx++;
      }
      pB8x8Idx += 4;
    }
  } else if (pCurDqLayer->pTransformSize8x8Flag[iNeighMb]) {
    for (i = 0; i < 2; i++) {
      uint8_t uiNzc = 0;
      for (j = 0; uiNzc == 0 && j < 4; j++) {
        uiNzc |= GetPNzc (pCurDqLayer, iNeighMb)[* (pBn8x8Idx + j)];
      }
      for (j = 0; j < 2; j++) {
        if (uiNzc | GetPNzc (pCurDqLayer, iMbXy)[*pBIdx]) {
          pBS[j + (i << 1)] = 2;
        } else {
          PPicture ref0, ref1;
          ref0 = (iRefIdx[iMbXy][*pBIdx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iMbXy][*pBIdx]] : NULL;
          ref1 = (iRefIdx[iNeighMb][*pBn8x8Idx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iNeighMb][*pBn8x8Idx]] :
                 NULL;
          pBS[j + (i << 1)] = MB_BS_MV (ref0, ref1,
                                        (pCurDqLayer->pDec != NULL ? pCurDqLayer->pDec->pMv[LIST_0] : pCurDqLayer->pMv[LIST_0]), iMbXy, iNeighMb, *pBIdx,
                                        *pBn8x8Idx);
        }
        pBIdx++;
      }
      pBn8x8Idx += 4;
    }
  } else {
    // only 4x4 transform
    for (i = 0; i < 4; i++) {
      if (GetPNzc (pCurDqLayer, iMbXy)[*pBIdx] | GetPNzc (pCurDqLayer, iNeighMb)[*pBnIdx]) {
        pBS[i] = 2;
      } else {
        PPicture ref0, ref1;
        ref0 = (iRefIdx[iMbXy][*pBIdx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iMbXy][*pBIdx]] : NULL;
        ref1 = (iRefIdx[iNeighMb][*pBnIdx] > REF_NOT_IN_LIST) ? pFilter->pRefPics[LIST_0][iRefIdx[iNeighMb][*pBnIdx]] : NULL;
        pBS[i] = MB_BS_MV (ref0, ref1, (pCurDqLayer->pDec != NULL ? pCurDqLayer->pDec->pMv[LIST_0] : pCurDqLayer->pMv[LIST_0]),
                           iMbXy, iNeighMb, *pBIdx, *pBnIdx);
      }
      pBIdx++;
      pBnIdx++;
    }
  }

  return uiBSx4;
}
}  // namespace reference
}  // namespace WelsDec

namespace {

// Two macroblocks (the current one and its left or top neighbour) with
// random coefficients, reference indices, vectors and transform sizes,
// biased to the common case (no coefficients, the same reference and
// vector) and to its near misses; reference lists with the same picture at
// two indices; the layer's own arrays or the picture's (pDec).
int compare_bs(int rounds)
{
    using namespace WelsDec;
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> pct(0, 99), mvd(-6, 6), refd(-2, 3), nzd(1, 16);
    SPicture pics[4] = {};
    PPicture list[4] = {&pics[0], &pics[1], &pics[1], &pics[2]};  // index 1 and 2: the same picture
    int8_t nzc[2][24];
    int8_t refs[2][MB_BLOCK4x4_NUM];
    int16_t mvs[2][MB_BLOCK4x4_NUM][MV_A];
    bool t8[2];
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        const int style = r % 5;
        for (int m = 0; m < 2; m++) {
            const int8_t ref0 = static_cast<int8_t>(refd(rng));
            const int16_t mx = static_cast<int16_t>(mvd(rng) * 8), my = static_cast<int16_t>(mvd(rng) * 8);
            for (int b = 0; b < 24; b++)
                nzc[m][b] = static_cast<int8_t>(style == 0 || pct(rng) < 92 ? 0 : nzd(rng));
            for (int b = 0; b < MB_BLOCK4x4_NUM; b++) {
                // per 8x8 (as P slices have it) or per 4x4
                refs[m][b] = style == 1 ? static_cast<int8_t>(refd(rng)) : ref0;
                mvs[m][b][0] = mx;
                mvs[m][b][1] = my;
                if (style >= 2 && pct(rng) < 25) {
                    mvs[m][b][0] = static_cast<int16_t>(mx + mvd(rng));  // within 4 or not
                    mvs[m][b][1] = static_cast<int16_t>(my + (pct(rng) < 50 ? 0 : mvd(rng)));
                }
                if (style == 3 && pct(rng) < 20)
                    refs[m][b] = static_cast<int8_t>(refd(rng));
            }
            t8[m] = pct(rng) < (style == 4 ? 60 : 20);
        }
        if (pct(rng) < 50) {  // the neighbour the same as the current one: the fast cases
            std::memcpy(refs[0], refs[1], sizeof refs[0]);
            std::memcpy(mvs[0], mvs[1], sizeof mvs[0]);
        }
        SDqLayer layer = {};
        SPicture dec = {};
        const bool use_dec = r % 2 == 0;
        if (use_dec) {
            dec.pNzc = nzc;
            dec.pRefIndex[LIST_0] = refs;
            dec.pMv[LIST_0] = mvs;
            layer.pDec = &dec;
        } else {
            layer.pNzc = nzc;
            layer.pRefIndex[LIST_0] = refs;
            layer.pMv[LIST_0] = mvs;
        }
        if (!use_dec && t8[0] && t8[1])
            t8[0] = false;  // OpenH264 reads pDec there without checking (the decoder always has one)
        layer.pTransformSize8x8Flag = t8;
        SDeblockingFilter filter = {};
        // indices -2..3: REF_NOT_IN_LIST (-1) and below mean none, 0..3 the list
        filter.pRefPics[LIST_0] = list;
        for (int edge = 0; edge < 2; edge++) {
            const uint32_t want = reference::RefBsMarginal(&filter, &layer, edge, 0, 1);
            const uint32_t got = DeblockingBsMarginalMBAvcbase(&filter, &layer, edge, 0, 1);
            if (want != got && bad++ < 3)
                std::fprintf(stderr, "bs differs, round %d edge %d: %08x, want %08x\n", r, edge, got, want);
        }
    }
    return bad;
}

using Idct8x8 = void (*)(uint8_t*, const int32_t, int16_t*);

// coefficients: 0 typical (small, mostly zero), 1 any int16, 2 the extremes
// only, 3 one large DC
void fill(std::mt19937& rng, int kind, int16_t* c)
{
    std::uniform_int_distribution<int> any(-32768, 32767), modest(-600, 600), pct(0, 99);
    for (int i = 0; i < 64; i++) {
        switch (kind) {
        case 0:
            c[i] = static_cast<int16_t>(pct(rng) < 70 ? 0 : modest(rng));
            break;
        case 1:
            c[i] = static_cast<int16_t>(any(rng));
            break;
        case 2:
            c[i] = static_cast<int16_t>(pct(rng) < 50 ? -32768 : 32767);
            break;
        default:
            c[i] = static_cast<int16_t>(i == 0 ? any(rng) : 0);
        }
    }
}

int compare(Idct8x8 simd, int rounds)
{
    std::mt19937 rng(20261126);
    std::uniform_int_distribution<int> byte(0, 255);
    int bad = 0;
    constexpr int kStride = 40;  // wider than the block: the rest must stay
    for (int r = 0; r < rounds; r++) {
        alignas(16) int16_t coef[64], c1[64], c2[64];
        fill(rng, r % 4, coef);
        uint8_t a[kStride * 10], b[kStride * 10];
        for (auto& v : a)
            v = static_cast<uint8_t>(byte(rng));
        if (r % 7 == 0)  // flat predictions at the clip edges
            std::memset(a, r % 14 ? 255 : 0, sizeof a);
        std::memcpy(b, a, sizeof a);
        std::memcpy(c1, coef, sizeof coef);
        std::memcpy(c2, coef, sizeof coef);
        // the block one row and 3 bytes in (unaligned)
        WelsDec::IdctResAddPred8x8_c(a + kStride + 3, kStride, c1);
        simd(b + kStride + 3, kStride, c2);
        if (std::memcmp(a, b, sizeof a) != 0) {
            if (bad++ < 3)
                std::fprintf(stderr, "8x8 idct differs, round %d (kind %d)\n", r, r % 4);
        }
    }
    return bad;
}

// pMcChromaFunc as the decoder calls it (rec_mb.cpp, BaseMC): the source
// moved by the whole pixels of position + vector (1/8 pixel), the fraction
// left in the vector
int compare_chroma(const SMcFunc& simd, int rounds)
{
    SMcFunc c{};
    WelsCommon::InitMcFunc(&c, 0);
    std::mt19937 rng(20261127);
    std::uniform_int_distribution<int> byte(0, 255);
    std::uniform_int_distribution<int> pos(0, 8 * 40);
    constexpr int kStride = 64, kRows = 64, kDst = 16;
    static const int kSizes[][2] = {{8, 8}, {8, 4}, {4, 8}, {4, 4}, {4, 2}, {2, 4}, {2, 2}};
    uint8_t src[kStride * kRows];
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        for (auto& v : src)
            v = static_cast<uint8_t>(byte(rng));
        // every other round a whole-pixel position (the copy)
        const int mx = r % 2 ? pos(rng) & ~7 : pos(rng), my = r % 2 ? pos(rng) & ~7 : pos(rng);
        const int* wh = kSizes[r % 7];
        const uint8_t* s = src + (mx >> 3) + (my >> 3) * kStride;
        uint8_t a[kDst * kDst], b[kDst * kDst];
        std::memset(a, 0x5a, sizeof a);
        std::memset(b, 0x5a, sizeof b);
        c.pMcChromaFunc(s, kStride, a, kDst, static_cast<int16_t>(mx), static_cast<int16_t>(my), wh[0], wh[1]);
        simd.pMcChromaFunc(s, kStride, b, kDst, static_cast<int16_t>(mx), static_cast<int16_t>(my), wh[0], wh[1]);
        if (std::memcmp(a, b, sizeof a) != 0 && bad++ < 3)
            std::fprintf(stderr, "chroma mc differs: %dx%d at %d,%d (1/8 pixel)\n", wh[0], wh[1], mx, my);
    }
    return bad;
}

// OpenH264 2.7.0's GetPrefixBits and GetLeadingZeroBits (dec_golomb.h)
uint32_t prefix_bits_ref(uint32_t v)
{
    static const uint32_t kTable[16] = {0, 0, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3};
    uint32_t n = 0;
    if (v & 0xffff0000) {
        v >>= 16;
        n += 16;
    }
    if (v & 0xff00) {
        v >>= 8;
        n += 8;
    }
    if (v & 0xf0) {
        v >>= 4;
        n += 4;
    }
    return 32 - (n + kTable[v]);
}

int32_t leading_zeros_ref(uint32_t v)
{
    for (int k = 8; k <= 32; k += 8) {
        const uint32_t top = k == 32 ? v : v >> (32 - k);
        if (top)
            return WelsDec::g_kuiLeadingZeroTable[top] + k - 8;
    }
    return -1;
}

int compare_bit_counts()
{
    std::mt19937 rng(20261128);
    int bad = 0;
    auto one = [&](uint32_t v) {
        if (WelsDec::GetPrefixBits(v) != prefix_bits_ref(v) || WelsDec::GetLeadingZeroBits(v) != leading_zeros_ref(v))
            if (bad++ < 3)
                std::fprintf(stderr, "bit counts differ for %08x\n", v);
    };
    one(0);
    for (int b = 0; b < 32; b++) {  // every top bit, with the rest empty, full and random
        one(1u << b);
        one((1u << b) | ((1u << b) - 1));
        one((1u << b) | (static_cast<uint32_t>(rng()) & ((1u << b) - 1)));
    }
    for (int r = 0; r < 1000000; r++)
        one(static_cast<uint32_t>(rng()) >> (r % 32));
    return bad;
}

}  // namespace

int main()
{
    int tested = 0;
#if defined(URDPC_OPENH264_SSE2)
    CHECK_EQ(compare(WelsDec::IdctResAddPred8x8_sse2, 400000), 0);
    tested++;
#endif
#if defined(URDPC_OPENH264_NEON)
    CHECK_EQ(compare(WelsDec::IdctResAddPred8x8_neon, 400000), 0);
    tested++;
#endif
#if defined(URDPC_OPENH264_NEON) || defined(URDPC_OPENH264_SSE2)
    {
        SMcFunc simd{};
        WelsCommon::InitMcFunc(&simd, WelsCPUFeatureDetect(nullptr));
        CHECK_EQ(compare_chroma(simd, 200000), 0);
        tested++;
    }
#endif
    CHECK_EQ(compare_bs(2000000), 0);
    CHECK_EQ(compare_bit_counts(), 0);
    std::printf("SIMD routines compared: %d\n", tested);
    return test::result();
}
