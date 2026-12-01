// SPDX-License-Identifier: GPL-3.0-or-later
// Y'CbCr to R'G'B' as the presenters do it: rgb = matrix * (yuv + offset),
// values 0..1. The Metal shader takes it as is (a float3x3 is three float4
// columns in Metal's constant memory); the tests convert with it on the CPU
// to check what the window server draws.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace urdpc {

struct YuvConvert
{
    float m[3][4];  // columns: Y, Cb, Cr
    float offset[4];

    static YuvConvert make(bool bt601, bool full)
    {
        // Kr, Kb of the matrix; the range scales luma and chroma
        const float kr = bt601 ? 0.299f : 0.2126f;
        const float kb = bt601 ? 0.114f : 0.0722f;
        const float kg = 1 - kr - kb;
        const float ys = full ? 1.0f : 255.0f / 219;
        const float cs = full ? 1.0f : 255.0f / 224;
        YuvConvert c{};
        c.m[0][0] = ys, c.m[0][1] = ys, c.m[0][2] = ys;
        c.m[1][0] = 0, c.m[1][1] = -cs * 2 * (1 - kb) * kb / kg, c.m[1][2] = cs * 2 * (1 - kb);
        c.m[2][0] = cs * 2 * (1 - kr), c.m[2][1] = -cs * 2 * (1 - kr) * kr / kg, c.m[2][2] = 0;
        c.offset[0] = full ? 0 : -16.0f / 255;
        c.offset[1] = -128.0f / 255;
        c.offset[2] = -128.0f / 255;
        return c;
    }

    // 8-bit values to 8-bit R'G'B' (rounded, clamped)
    void to_rgb(uint8_t y, uint8_t cb, uint8_t cr, uint8_t rgb[3]) const
    {
        const float v[3] = {y / 255.0f + offset[0], cb / 255.0f + offset[1], cr / 255.0f + offset[2]};
        for (int i = 0; i < 3; i++) {
            const float o = m[0][i] * v[0] + m[1][i] * v[1] + m[2][i] * v[2];
            rgb[i] = static_cast<uint8_t>(std::lround(std::clamp(o, 0.0f, 1.0f) * 255));
        }
    }
};

}  // namespace urdpc
