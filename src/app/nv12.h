// SPDX-License-Identifier: GPL-3.0-or-later
// NV12 (the hardware decoders' pictures: luma, then U and V interleaved)
// into I420 (U and V planes apart), as SdlPresenter and the CPU AVC444
// combiner take pictures in memory.
#pragma once

#include <cstddef>
#include <cstdint>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace urdpc {

// NV12's interleaved chroma into I420's two planes
inline void split_chroma(const uint8_t* uv, uint8_t* u, uint8_t* v, size_t n)
{
    size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
    const __m128i low = _mm_set1_epi16(0x00ff);
    for (; i + 16 <= n; i += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + 2 * i));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + 2 * i + 16));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(u + i),
                         _mm_packus_epi16(_mm_and_si128(a, low), _mm_and_si128(b, low)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + i), _mm_packus_epi16(_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8)));
    }
#endif
    for (; i < n; ++i) {
        u[i] = uv[2 * i];
        v[i] = uv[2 * i + 1];
    }
}

}  // namespace urdpc
