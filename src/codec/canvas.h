// SPDX-License-Identifier: GPL-3.0-or-later
// Pixels of the graphics pipeline's surfaces when a server draws them with
// more than video ([MS-RDPEGFX]: solid fills, copies, the bitmap cache and
// the CPU codecs). B G R A bytes, rows top down, no padding.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "proto/gfx.h"

namespace urdpc {

struct Image
{
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> px;  // width * height * 4

    Image() = default;
    Image(uint32_t w, uint32_t h) : width(w), height(h), px(static_cast<size_t>(w) * h * 4, 0) {}
    uint8_t* row(uint32_t y) { return px.data() + static_cast<size_t>(y) * width * 4; }
    const uint8_t* row(uint32_t y) const { return px.data() + static_cast<size_t>(y) * width * 4; }
    uint8_t* at(uint32_t x, uint32_t y) { return row(y) + static_cast<size_t>(x) * 4; }
};

// A surface's pixels. Every operation clips to the surface; rectangles are
// [left, right) x [top, bottom).
class Canvas
{
public:
    Canvas() = default;
    Canvas(uint32_t w, uint32_t h) : img_(w, h)
    {
        for (size_t i = 3; i < img_.px.size(); i += 4)
            img_.px[i] = 0xFF;
    }
    uint32_t width() const { return img_.width; }
    uint32_t height() const { return img_.height; }
    const Image& image() const { return img_; }

    // a rectangle clipped to the surface; false when nothing is left
    bool clip(GfxRect& r) const
    {
        r.right = static_cast<uint16_t>(std::min<uint32_t>(r.right, img_.width));
        r.bottom = static_cast<uint16_t>(std::min<uint32_t>(r.bottom, img_.height));
        return r.left < r.right && r.top < r.bottom;
    }

    // solid fill: B G R from the color, opaque
    void fill(GfxRect r, uint32_t bgra)
    {
        if (!clip(r))
            return;
        const uint8_t c[4] = {static_cast<uint8_t>(bgra), static_cast<uint8_t>(bgra >> 8),
                              static_cast<uint8_t>(bgra >> 16), 0xFF};
        for (uint32_t y = r.top; y < r.bottom; ++y) {
            uint8_t* p = img_.at(r.left, y);
            for (uint32_t x = r.left; x < r.right; ++x, p += 4)
                std::memcpy(p, c, 4);
        }
    }

    // `src`'s rectangle r to (x, y) here; src may be this canvas (the
    // rectangles may overlap: copied as if through a temporary)
    void copy_from(const Canvas& src, GfxRect r, uint32_t x, uint32_t y)
    {
        if (!src.clip(r))
            return;
        uint32_t w = r.right - r.left, h = r.bottom - r.top;
        if (x >= img_.width || y >= img_.height)
            return;
        w = std::min(w, img_.width - x);
        h = std::min(h, img_.height - y);
        const bool down = &src == this && y > r.top;  // rows from the bottom when moving down
        for (uint32_t k = 0; k < h; ++k) {
            const uint32_t i = down ? h - 1 - k : k;
            std::memmove(img_.at(x, y + i), src.img_.row(r.top + i) + static_cast<size_t>(r.left) * 4,
                         static_cast<size_t>(w) * 4);
        }
    }

    // the pixels of a rectangle (clipped)
    Image read(GfxRect r) const
    {
        if (!clip(r))
            return {};
        Image out(r.right - r.left, r.bottom - r.top);
        for (uint32_t y = 0; y < out.height; ++y)
            std::memcpy(out.row(y), img_.row(r.top + y) + static_cast<size_t>(r.left) * 4,
                        static_cast<size_t>(out.width) * 4);
        return out;
    }

    // an image at (x, y); with `clips` only inside them (else all of it)
    void put(const Image& im, uint32_t x, uint32_t y, const std::vector<GfxRect>* clips = nullptr)
    {
        GfxRect all{static_cast<uint16_t>(std::min<uint32_t>(x, 0xFFFF)),
                    static_cast<uint16_t>(std::min<uint32_t>(y, 0xFFFF)),
                    static_cast<uint16_t>(std::min<uint32_t>(x + im.width, 0xFFFF)),
                    static_cast<uint16_t>(std::min<uint32_t>(y + im.height, 0xFFFF))};
        auto one = [&](GfxRect r) {
            r.left = std::max(r.left, all.left);
            r.top = std::max(r.top, all.top);
            r.right = std::min(r.right, all.right);
            r.bottom = std::min(r.bottom, all.bottom);
            if (!clip(r))
                return;
            for (uint32_t yy = r.top; yy < r.bottom; ++yy)
                std::memcpy(img_.at(r.left, yy), im.row(yy - y) + static_cast<size_t>(r.left - x) * 4,
                            static_cast<size_t>(r.right - r.left) * 4);
        };
        if (!clips) {
            one(all);
            return;
        }
        for (const GfxRect& c : *clips)
            one(c);
    }

    uint8_t* row(uint32_t y) { return img_.row(y); }

private:
    Image img_;
};

}  // namespace urdpc
