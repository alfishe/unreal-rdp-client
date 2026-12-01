// SPDX-License-Identifier: GPL-3.0-or-later
// A 4:4:4 source for the AVC444 test streams (tests/data/avc444): screen
// content with the chroma detail 4:2:0 loses (one and two pixel coloured
// strokes, red on blue, coloured checkers) next to smooth gradients, and it
// scrolls two pixels a frame so the streams have motion. Made from code,
// so the tests recompute the source instead of storing it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace urdpc {

// R'G'B' of a pixel of frame `f`
inline void avc444_pattern_rgb(uint32_t x, uint32_t y, uint32_t f, uint8_t rgb[3])
{
    const uint32_t sx = x + 2 * f;  // scrolls left
    const uint32_t band = y / 40;
    uint8_t r, g, b;
    switch (band % 6) {
    case 0:  // gradients
        r = static_cast<uint8_t>(sx * 255 / 400 % 256), g = static_cast<uint8_t>(y * 6), b = static_cast<uint8_t>(255 - r);
        break;
    case 1:  // one pixel red and blue columns
        r = sx % 2 ? 255 : 0, g = 0, b = sx % 2 ? 0 : 255;
        break;
    case 2:  // "glyphs": strokes of 1 and 2 pixels, red on blue and yellow on purple
    {
        const bool stroke = (sx % 7 == 0) || (sx % 11 < 2) || (y % 9 == 0 && sx % 5 < 3);
        const bool left = sx % 160 < 80;
        if (left)
            r = stroke ? 230 : 20, g = stroke ? 20 : 30, b = stroke ? 30 : 200;
        else
            r = stroke ? 250 : 120, g = stroke ? 230 : 20, b = stroke ? 0 : 140;
        break;
    }
    case 3:  // coloured checkers, one pixel
        r = (sx + y) % 2 ? 0 : 255, g = (sx + y) % 2 ? 255 : 0, b = 64;
        break;
    case 4:  // one pixel rows of cyan and magenta
        r = y % 2 ? 0 : 255, g = y % 2 ? 255 : 0, b = 255;
        break;
    default:  // grey text on white: no chroma
    {
        const bool stroke = (sx % 6 == 0) || (y % 7 == 0 && sx % 4 < 2);
        r = g = b = stroke ? 40 : 245;
        break;
    }
    }
    rgb[0] = r, rgb[1] = g, rgb[2] = b;
}

// full range BT.709 Y'CbCr, as AVC444 sends it
inline void avc444_pattern_yuv(uint32_t x, uint32_t y, uint32_t f, uint8_t yuv[3])
{
    uint8_t c[3];
    avc444_pattern_rgb(x, y, f, c);
    const double r = c[0], g = c[1], b = c[2];
    const double yy = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    const double cb = (b - yy) / 1.8556 + 128, cr = (r - yy) / 1.5748 + 128;
    yuv[0] = static_cast<uint8_t>(std::clamp(std::lround(yy), 0L, 255L));
    yuv[1] = static_cast<uint8_t>(std::clamp(std::lround(cb), 0L, 255L));
    yuv[2] = static_cast<uint8_t>(std::clamp(std::lround(cr), 0L, 255L));
}

}  // namespace urdpc
