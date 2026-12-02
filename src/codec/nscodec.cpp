// SPDX-License-Identifier: GPL-3.0-or-later
// Parts follow FreeRDP's libfreerdp/codec/nsc.c (Apache-2.0,
// Copyright the FreeRDP contributors).
#include "codec/nscodec.h"

#include <algorithm>

namespace urdpc {
namespace {

uint8_t clamp8(int v) { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }

// [MS-RDPNSC] 3.1.8.1.2.1: runs of a value (two equal bytes, then the run's
// length minus 2 in a byte, or 0xFF and a 32-bit length), the last four
// bytes always raw.
bool rle(ByteView in, uint8_t* out, size_t size)
{
    if (size < 4)
        return in.size() == size && (std::copy(in.begin(), in.end(), out), true);
    size_t p = 0, o = 0;
    size_t left = size;
    while (left > 4) {
        if (p >= in.size())
            return false;
        const uint8_t v = in[p++];
        if (left == 5 || p >= in.size() || in[p] != v) {
            out[o++] = v;
            --left;
            continue;
        }
        ++p;  // the second byte of the pair
        if (p >= in.size())
            return false;
        size_t len;
        if (in[p] < 0xFF) {
            len = static_cast<size_t>(in[p++]) + 2;
        } else {
            if (in.size() - p < 5)
                return false;
            Reader r(in.subspan(p + 1, 4));
            len = r.u32le();
            p += 5;
        }
        if (len > left - 4 || len == 0)
            return false;
        std::fill(out + o, out + o + len, v);
        o += len;
        left -= len;
    }
    if (in.size() - p != 4)
        return false;
    std::copy(in.begin() + static_cast<std::ptrdiff_t>(p), in.end(), out + o);
    return true;
}

}  // namespace

bool decode_nscodec(ByteView data, uint32_t width, uint32_t height, Image* out)
{
    if (width == 0 || height == 0 || width > 8192 || height > 8192)
        return false;
    Reader r(data);
    uint32_t count[4];
    for (uint32_t& c : count)
        c = r.u32le();
    const uint8_t cll = r.u8();
    const uint8_t css = r.u8();
    r.skip(2);
    if (!r.ok() || cll < 1 || cll > 7 || css > 1)
        return false;
    // plane sizes ([MS-RDPNSC] 3.1.8.2): with subsampling luma rows are
    // padded to 8, chroma half of that across and half the rows (rounded up)
    const uint32_t lw = css ? (width + 7) / 8 * 8 : width;
    const uint32_t cw = css ? lw / 2 : width;
    const uint32_t ch = css ? (height + 1) / 2 : height;
    const size_t sizes[4] = {static_cast<size_t>(lw) * height, static_cast<size_t>(cw) * ch,
                             static_cast<size_t>(cw) * ch, static_cast<size_t>(width) * height};
    std::vector<uint8_t> planes[4];
    for (int i = 0; i < 4; ++i) {
        planes[i].resize(sizes[i]);
        if (i == 3 && count[i] == 0) {  // no alpha: opaque
            std::fill(planes[i].begin(), planes[i].end(), 0xFF);
            continue;
        }
        const ByteView in = r.bytes(count[i]);
        if (!r.ok())
            return false;
        if (count[i] == sizes[i])
            std::copy(in.begin(), in.end(), planes[i].begin());
        else if (count[i] > sizes[i] || !rle(in, planes[i].data(), sizes[i]))
            return false;
    }
    *out = Image(width, height);
    const int shift = cll - 1;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* yp = planes[0].data() + static_cast<size_t>(y) * lw;
        const size_t crow = static_cast<size_t>(css ? y / 2 : y) * cw;
        const uint8_t* cop = planes[1].data() + crow;
        const uint8_t* cgp = planes[2].data() + crow;
        const uint8_t* ap = planes[3].data() + static_cast<size_t>(y) * width;
        uint8_t* o = out->row(y);
        for (uint32_t x = 0; x < width; ++x, o += 4) {
            const uint32_t cx = css ? x / 2 : x;
            const int yy = yp[x];
            const int co = static_cast<int8_t>(static_cast<uint8_t>(cop[cx] << shift));
            const int cg = static_cast<int8_t>(static_cast<uint8_t>(cgp[cx] << shift));
            o[0] = clamp8(yy - co - cg);
            o[1] = clamp8(yy + cg);
            o[2] = clamp8(yy + co - cg);
            o[3] = ap[x];
        }
    }
    return true;
}

Bytes nscodec_rle(ByteView plane)
{
    Bytes out;
    if (plane.size() < 4)
        return Bytes(plane.begin(), plane.end());
    const size_t body = plane.size() - 4;
    for (size_t i = 0; i < body;) {
        size_t n = 1;
        while (i + n < body && plane[i + n] == plane[i])
            ++n;
        if (n >= 2) {
            out.push_back(plane[i]);
            out.push_back(plane[i]);
            if (n - 2 < 0xFF) {
                out.push_back(static_cast<uint8_t>(n - 2));
            } else {
                out.push_back(0xFF);
                Writer w;
                w.u32le(static_cast<uint32_t>(n));
                out.insert(out.end(), w.data().begin(), w.data().end());
            }
        } else {
            out.push_back(plane[i]);
        }
        i += n;
    }
    out.insert(out.end(), plane.end() - 4, plane.end());
    return out;
}

Bytes nscodec_encode_raw(const Image& im, uint8_t cll)
{
    const size_t n = static_cast<size_t>(im.width) * im.height;
    Bytes y(n), co(n), cg(n), a(n);
    for (size_t i = 0; i < n; ++i) {
        const int b = im.px[i * 4], g = im.px[i * 4 + 1], r = im.px[i * 4 + 2];
        y[i] = clamp8((r + 2 * g + b) / 4);
        co[i] = static_cast<uint8_t>(((r - b) / 2) >> (cll - 1));
        cg[i] = static_cast<uint8_t>(((2 * g - r - b) / 4) >> (cll - 1));
        a[i] = im.px[i * 4 + 3];
    }
    Writer w;
    for (int k = 0; k < 4; ++k)
        w.u32le(static_cast<uint32_t>(n));
    w.u8(cll);
    w.u8(0);
    w.u16le(0);
    w.bytes(y);
    w.bytes(co);
    w.bytes(cg);
    w.bytes(a);
    return w.take();
}

}  // namespace urdpc
