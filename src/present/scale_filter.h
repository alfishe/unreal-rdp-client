// SPDX-License-Identifier: GPL-3.0-or-later
// How a picture's pixels are enlarged. One rule for
// every renderer: where in the picture, in its pixels, an output pixel reads,
// always with linear sampling. The shaders have the same function
// (shaders/present.frag, d3d11_draw.cpp, metal_draw_apple.mm).
//
//   Linear   between the pixels: smooth, soft when enlarged a lot
//   Nearest  at the middle of the nearest pixel: its own colour (luma and
//            chroma as shown 1:1), hard edges; at a scale that is not whole
//            some pixels are an output pixel wider than others
//   Sharp    as Nearest, but the output pixel on an edge between two pixels
//            mixes them by how much it covers of each: all look equally wide
//
// An axis that is not enlarged is always linear.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace urdpc {

enum class ScaleFilter : uint8_t { Linear, Nearest, Sharp };

// How steep the way from one pixel to the next is on an axis shown at
// `scale` output pixels a pixel: 1 is linear
inline constexpr float kNearestSteepness = 1e6f;
inline float filter_steepness(ScaleFilter f, float scale)
{
    if (f == ScaleFilter::Linear || !(scale > 1.0f + 1e-4f))
        return 1;
    return f == ScaleFilter::Nearest ? kNearestSteepness : scale;
}

// Where to read for the picture's coordinate `p` (pixels, 0.5 the first
// one's middle). The nearest pixel at an edge is always the one after it:
// p comes out of the interpolator a little off, to either side.
inline float filter_position(float p, float steepness)
{
    if (steepness <= 1)
        return p;
    if (steepness >= kNearestSteepness)
        return std::floor(p + 1e-3f) + 0.5f;
    const float edge = std::floor(p + 0.5f);
    return edge + std::clamp((p - edge) * steepness, -0.5f, 0.5f);
}

}  // namespace urdpc
