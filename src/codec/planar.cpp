// SPDX-License-Identifier: GPL-3.0-or-later
// Parts follow FreeRDP's libfreerdp/codec/planar.c (Apache-2.0,
// Copyright the FreeRDP contributors).
#include "codec/planar.h"

#include <algorithm>

namespace urdpc {
namespace {

enum : uint8_t {
    kCllMask = 0x07,
    kChromaSubsampling = 0x08,
    kRle = 0x10,
    kNoAlpha = 0x20,
};

uint8_t clamp8(int v) { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }

// One RLE plane ([MS-RDPEGDI] 2.2.2.5.1.1) into out (w x h); advances *pos.
bool rle_plane(ByteView in, size_t* pos, uint8_t* out, uint32_t w, uint32_t h)
{
    size_t p = *pos;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = out + static_cast<size_t>(y) * w;
        const uint8_t* above = y ? row - w : nullptr;
        int last = 0;  // the last value (first row) or delta (the others)
        uint32_t x = 0;
        while (x < w) {
            if (p >= in.size())
                return false;
            const uint8_t control = in[p++];
            uint32_t run = control & 0x0F;
            uint32_t raw = control >> 4;
            if (run == 1) {
                run = raw + 16;
                raw = 0;
            } else if (run == 2) {
                run = raw + 32;
                raw = 0;
            }
            if (x + raw + run > w || raw > in.size() - p)
                return false;
            for (uint32_t i = 0; i < raw; ++i, ++x) {
                const uint8_t v = in[p++];
                if (!above) {
                    last = v;
                    row[x] = v;
                } else {
                    last = (v & 1) ? -((v >> 1) + 1) : (v >> 1);
                    row[x] = static_cast<uint8_t>(above[x] + last);
                }
            }
            for (uint32_t i = 0; i < run; ++i, ++x)
                row[x] = above ? static_cast<uint8_t>(above[x] + last) : static_cast<uint8_t>(last);
        }
    }
    *pos = p;
    return true;
}

}  // namespace

bool decode_planar(ByteView data, uint32_t width, uint32_t height, Image* out)
{
    if (data.empty() || width == 0 || height == 0 || width > 8192 || height > 8192)
        return false;
    const uint8_t hdr = data[0];
    const uint32_t cll = hdr & kCllMask;
    const bool cs = (hdr & kChromaSubsampling) != 0;
    const bool rle = (hdr & kRle) != 0;
    const bool alpha = !(hdr & kNoAlpha);
    if (cs && cll == 0)
        return false;  // subsampling only with YCoCg
    const uint32_t cw = cs ? (width + 1) / 2 : width;
    const uint32_t ch = cs ? (height + 1) / 2 : height;
    const size_t full = static_cast<size_t>(width) * height;
    const size_t sub = static_cast<size_t>(cw) * ch;
    std::vector<uint8_t> a(alpha ? full : 0), p1(full), p2(sub), p3(sub);
    size_t pos = 1;
    if (rle) {
        if ((alpha && !rle_plane(data, &pos, a.data(), width, height)) ||
            !rle_plane(data, &pos, p1.data(), width, height) || !rle_plane(data, &pos, p2.data(), cw, ch) ||
            !rle_plane(data, &pos, p3.data(), cw, ch))
            return false;
    } else {
        const size_t need = (alpha ? full : 0) + full + 2 * sub;
        if (data.size() - 1 < need)
            return false;
        auto take = [&](std::vector<uint8_t>& v) {
            std::copy(data.begin() + static_cast<std::ptrdiff_t>(pos),
                      data.begin() + static_cast<std::ptrdiff_t>(pos + v.size()), v.begin());
            pos += v.size();
        };
        if (alpha)
            take(a);
        take(p1);
        take(p2);
        take(p3);
    }
    *out = Image(width, height);
    const int shift = cll ? static_cast<int>(cll) - 1 : 0;
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* o = out->row(y);
        for (uint32_t x = 0; x < width; ++x, o += 4) {
            const size_t i = static_cast<size_t>(y) * width + x;
            const size_t j = cs ? static_cast<size_t>(y / 2) * cw + x / 2 : i;
            if (cll == 0) {
                o[0] = p3[j];  // planes: red, green, blue
                o[1] = p2[j];
                o[2] = p1[i];
            } else {
                // YCoCg: the chroma planes lost `cll` bits, scaled back and halved
                const int yy = p1[i];
                const int co = static_cast<int8_t>(static_cast<uint8_t>(p2[j] << shift));
                const int cg = static_cast<int8_t>(static_cast<uint8_t>(p3[j] << shift));
                o[0] = clamp8(yy - co - cg);
                o[1] = clamp8(yy + cg);
                o[2] = clamp8(yy + co - cg);
            }
            o[3] = alpha ? a[i] : 0xFF;
        }
    }
    return true;
}

Bytes planar_rle_plane(const uint8_t* plane, uint32_t width, uint32_t height)
{
    Bytes out;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = plane + static_cast<size_t>(y) * width;
        const uint8_t* above = y ? row - width : nullptr;
        // raw values only, at most 15 a control byte (a run of 0)
        std::vector<uint8_t> vals(width);
        for (uint32_t x = 0; x < width; ++x) {
            if (!above) {
                vals[x] = row[x];
            } else {
                const int d = static_cast<int8_t>(static_cast<uint8_t>(row[x] - above[x]));
                vals[x] = static_cast<uint8_t>(d >= 0 ? d << 1 : ((-d - 1) << 1) | 1);
            }
        }
        for (uint32_t x = 0; x < width;) {
            const uint32_t n = std::min<uint32_t>(15, width - x);
            out.push_back(static_cast<uint8_t>(n << 4));
            out.insert(out.end(), vals.begin() + x, vals.begin() + x + n);
            x += n;
        }
    }
    return out;
}

}  // namespace urdpc
