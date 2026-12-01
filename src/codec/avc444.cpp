// SPDX-License-Identifier: GPL-3.0-or-later
#include "codec/avc444.h"

#include <cstring>

namespace urdpc {

namespace {

inline uint8_t* at(const Planes& p, int i, uint32_t x, uint32_t y)
{
    return p.p[i] + static_cast<size_t>(y) * static_cast<size_t>(p.stride[i]) + x;
}
inline const uint8_t* at(const ConstPlanes& p, int i, uint32_t x, uint32_t y)
{
    return p.p[i] + static_cast<size_t>(y) * static_cast<size_t>(p.stride[i]) + x;
}

// v1: the 4:4:4 row (plane 1 U or 2 V, odd row) that aux Y row `r` holds
inline void v1_aux_row(uint32_t r, int* plane, uint32_t* row)
{
    const uint32_t k = r / 16, i = r % 16;
    *plane = i < 8 ? 1 : 2;
    *row = 2 * (8 * k + (i % 8)) + 1;
}

}  // namespace

void avc444_split(Avc444Version v, const ConstPlanes& src, uint32_t w, uint32_t h, const Planes& main,
                  const Planes& aux)
{
    // main: Y, and the 2x2 averages
    for (uint32_t y = 0; y < h; y++)
        std::memcpy(at(main, 0, 0, y), at(src, 0, 0, y), w);
    for (int c = 1; c < 3; c++)
        for (uint32_t y = 0; y < h / 2; y++)
            for (uint32_t x = 0; x < w / 2; x++) {
                const unsigned s = *at(src, c, 2 * x, 2 * y) + *at(src, c, 2 * x + 1, 2 * y) +
                                   *at(src, c, 2 * x, 2 * y + 1) + *at(src, c, 2 * x + 1, 2 * y + 1);
                *at(main, c, x, y) = static_cast<uint8_t>(s / 4);
            }
    if (v == Avc444Version::V1) {
        for (uint32_t r = 0; r < h; r++) {
            int plane;
            uint32_t row;
            v1_aux_row(r, &plane, &row);
            std::memcpy(at(aux, 0, 0, r), at(src, plane, 0, row), w);
        }
        for (int c = 1; c < 3; c++)
            for (uint32_t y = 0; y < h / 2; y++)
                for (uint32_t x = 0; x < w / 2; x++)
                    *at(aux, c, x, y) = *at(src, c, 2 * x + 1, 2 * y);
        return;
    }
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w / 2; x++) {
            *at(aux, 0, x, y) = *at(src, 1, 2 * x + 1, y);
            *at(aux, 0, w / 2 + x, y) = *at(src, 2, 2 * x + 1, y);
        }
    for (uint32_t y = 0; y < h / 2; y++)
        for (uint32_t x = 0; x < w / 4; x++) {
            *at(aux, 1, x, y) = *at(src, 1, 4 * x, 2 * y + 1);
            *at(aux, 1, w / 4 + x, y) = *at(src, 2, 4 * x, 2 * y + 1);
            *at(aux, 2, x, y) = *at(src, 1, 4 * x + 2, 2 * y + 1);
            *at(aux, 2, w / 4 + x, y) = *at(src, 2, 4 * x + 2, 2 * y + 1);
        }
}

void avc444_combine(Avc444Version v, const ConstPlanes& main, const ConstPlanes& aux, uint32_t w, uint32_t h,
                    bool reverse_filter, const Planes& dst)
{
    for (uint32_t y = 0; y < h; y++)
        std::memcpy(at(dst, 0, 0, y), at(main, 0, 0, y), w);
    // the three samples of each 2x2 the auxiliary view holds
    if (v == Avc444Version::V1) {
        for (uint32_t r = 0; r < h; r++) {
            int plane;
            uint32_t row;
            v1_aux_row(r, &plane, &row);
            std::memcpy(at(dst, plane, 0, row), at(aux, 0, 0, r), w);  // row < h: h is a multiple of 16
        }
        for (int c = 1; c < 3; c++)
            for (uint32_t y = 0; y < h / 2; y++)
                for (uint32_t x = 0; x < w / 2; x++)
                    *at(dst, c, 2 * x + 1, 2 * y) = *at(aux, c, x, y);
    } else {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w / 2; x++) {
                *at(dst, 1, 2 * x + 1, y) = *at(aux, 0, x, y);
                *at(dst, 2, 2 * x + 1, y) = *at(aux, 0, w / 2 + x, y);
            }
        for (uint32_t y = 0; y < h / 2; y++)
            for (uint32_t x = 0; x < w / 4; x++) {
                *at(dst, 1, 4 * x, 2 * y + 1) = *at(aux, 1, x, y);
                *at(dst, 2, 4 * x, 2 * y + 1) = *at(aux, 1, w / 4 + x, y);
                *at(dst, 1, 4 * x + 2, 2 * y + 1) = *at(aux, 2, x, y);
                *at(dst, 2, 4 * x + 2, 2 * y + 1) = *at(aux, 2, w / 4 + x, y);
            }
    }
    // the even/even sample: the main view's average, or reversed
    for (int c = 1; c < 3; c++)
        for (uint32_t y = 0; y < h / 2; y++)
            for (uint32_t x = 0; x < w / 2; x++) {
                const uint8_t a = *at(main, c, x, y);
                *at(dst, c, 2 * x, 2 * y) =
                    reverse_filter ? avc444_reverse(a, *at(dst, c, 2 * x + 1, 2 * y), *at(dst, c, 2 * x, 2 * y + 1),
                                                    *at(dst, c, 2 * x + 1, 2 * y + 1))
                                   : a;
            }
}

}  // namespace urdpc
