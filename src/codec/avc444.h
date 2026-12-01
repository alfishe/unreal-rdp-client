// SPDX-License-Identifier: GPL-3.0-or-later
// AVC444 and AVC444v2 ([MS-RDPEGFX] 3.3.8.3.2, 3.3.8.3.3): a 4:4:4 picture
// sent as two 4:2:0 H.264 views of the same size (aligned to 16). The main
// view is the picture as AVC420 would send it: Y, and U and V averaged over
// 2x2 pixels. The auxiliary view holds the other three chroma samples of
// each 2x2, laid out differently by the two versions (W, H: the aligned size):
//
//   v1  aux Y   row r of every 16: r < 8 the odd row 2(8k+r)+1 of U, else
//               that of V (k the group of 16)
//       aux U   U(2x+1, 2y)       aux V   V(2x+1, 2y)
//   v2  aux Y   left half U(2x+1, y), right half (from W/2) V(2x+1, y)
//       aux U   left quarter U(4x, 2y+1), from W/4 V(4x, 2y+1)
//       aux V   left quarter U(4x+2, 2y+1), from W/4 V(4x+2, 2y+1)
//
// Back to 4:4:4 the even/even sample is the main view's average, or with
// the reverse filter 4a - b - c - d of the average and the three others,
// used only where it changes the value by 30 or more (the spec's cutoff;
// optional, SHOULD).
//
// This is the reference on the CPU: the tests and tools take it; the
// client combines on the GPU (and checks against this), the server splits
// on the GPU.
#pragma once

#include <cstdint>

namespace urdpc {

enum class Avc444Version { V1, V2 };

// 8-bit planes: Y, U, V
struct Planes
{
    uint8_t* p[3] = {};
    int stride[3] = {};
};
struct ConstPlanes
{
    const uint8_t* p[3] = {};
    int stride[3] = {};
    ConstPlanes() = default;
    ConstPlanes(const Planes& o)  // NOLINT: a view of the same planes
    {
        for (int i = 0; i < 3; i++)
            p[i] = o.p[i], stride[i] = o.stride[i];
    }
};

// `src` 4:4:4 of `w` x `h` (both multiples of 16) into the main and the
// auxiliary 4:2:0 views of the same size.
void avc444_split(Avc444Version v, const ConstPlanes& src, uint32_t w, uint32_t h, const Planes& main,
                  const Planes& aux);

// The two views back to 4:4:4.
void avc444_combine(Avc444Version v, const ConstPlanes& main, const ConstPlanes& aux, uint32_t w, uint32_t h,
                    bool reverse_filter, const Planes& dst);

// the reverse filter of one even/even sample: `avg` the main view's, b c d
// the three other samples of its 2x2
inline uint8_t avc444_reverse(uint8_t avg, uint8_t b, uint8_t c, uint8_t d)
{
    int r = 4 * avg - b - c - d;
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    const int diff = r > avg ? r - avg : avg - r;
    return diff < 30 ? avg : static_cast<uint8_t>(r);
}

}  // namespace urdpc
