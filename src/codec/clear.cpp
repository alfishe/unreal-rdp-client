// SPDX-License-Identifier: GPL-3.0-or-later
// Parts follow FreeRDP's libfreerdp/codec/clear.c (Apache-2.0,
// Copyright the FreeRDP contributors).
#include "codec/clear.h"

#include <optional>

#include "codec/nscodec.h"

namespace urdpc {
namespace {

enum : uint8_t {
    kGlyphIndex = 0x01,
    kGlyphHit = 0x02,
    kCacheReset = 0x04,
};

struct Bgr
{
    uint8_t b = 0, g = 0, r = 0;
};

void put(uint8_t* p, Bgr c)
{
    p[0] = c.b;
    p[1] = c.g;
    p[2] = c.r;
    p[3] = 0xFF;
}

Bgr bgr(Reader& r)
{
    Bgr c;
    c.b = r.u8();
    c.g = r.u8();
    c.r = r.u8();
    return c;
}

// runLengthFactor1, then 2 and 4 byte forms ([MS-RDPEGFX] 2.2.4.1.1.1.1)
uint32_t run_length(Reader& r)
{
    uint32_t n = r.u8();
    if (n < 0xFF)
        return n;
    n = r.u16le();
    if (n < 0xFFFF)
        return n;
    return r.u32le();
}

}  // namespace

struct ClearDecoder::Caches
{
    std::vector<std::optional<Image>> glyphs = std::vector<std::optional<Image>>(kGlyphSlots);
    std::vector<std::vector<Bgr>> vbars = std::vector<std::vector<Bgr>>(kVBarSlots);
    std::vector<std::vector<Bgr>> short_vbars = std::vector<std::vector<Bgr>>(kShortVBarSlots);
    size_t vbar_cursor = 0;
    size_t short_cursor = 0;
    bool have_seq = false;
    uint8_t seq = 0;
};

ClearDecoder::ClearDecoder() : c_(std::make_unique<Caches>()) {}
ClearDecoder::~ClearDecoder() = default;

bool ClearDecoder::decode(ByteView data, Image* io, std::string* err)
{
    const uint32_t width = io->width, height = io->height;
    auto bad = [&](const char* why) {
        *err = std::string("ClearCodec: ") + why;
        return false;
    };
    if (width == 0 || height == 0 || width > 0xFFFF || height > 0xFFFF)
        return bad("bad size");
    Reader r(data);
    const uint8_t flags = r.u8();
    const uint8_t seq = r.u8();
    if (!r.ok())
        return bad("short header");
    if (c_->have_seq && seq != static_cast<uint8_t>(c_->seq + 1))
        return bad("sequence number out of order");
    c_->have_seq = true;
    c_->seq = seq;
    if (flags & kCacheReset) {
        c_->vbar_cursor = 0;
        c_->short_cursor = 0;
    }
    std::optional<uint16_t> glyph;
    if (flags & kGlyphIndex) {
        glyph = r.u16le();
        if (!r.ok() || *glyph >= kGlyphSlots)
            return bad("bad glyph index");
        if (static_cast<uint64_t>(width) * height > 1024)
            return bad("glyph larger than 1024 pixels");
    }
    if (flags & kGlyphHit) {
        if (!glyph)
            return bad("glyph hit without an index");
        const auto& g = c_->glyphs[*glyph];
        if (!g || static_cast<uint64_t>(g->width) * g->height != static_cast<uint64_t>(width) * height)
            return bad("glyph hit on an empty or different slot");
        // the cached pixels in this bitmap's shape (the same count)
        io->px = g->px;
        return true;
    }
    const uint32_t residual_len = r.u32le();
    const uint32_t bands_len = r.u32le();
    const uint32_t sub_len = r.u32le();
    if (!r.ok())
        return bad("short composite header");
    const ByteView residual = r.bytes(residual_len);
    const ByteView bands = r.bytes(bands_len);
    const ByteView subs = r.bytes(sub_len);
    if (!r.ok() || !r.empty())
        return bad("layer lengths do not match the data");
    Image& im = *io;
    const uint64_t total = static_cast<uint64_t>(width) * height;

    // residual: runs of colors over all pixels, in rows
    if (!residual.empty()) {
        Reader rr(residual);
        uint64_t done = 0;
        while (!rr.empty()) {
            const Bgr c = bgr(rr);
            const uint32_t n = run_length(rr);
            if (!rr.ok() || n > total - done)
                return bad("residual runs beyond the bitmap");
            uint8_t* p = im.px.data() + done * 4;
            for (uint32_t i = 0; i < n; ++i, p += 4)
                put(p, c);
            done += n;
        }
        if (done != total)
            return bad("residual runs do not cover the bitmap");
    }

    // bands of vertical bars
    Reader br(bands);
    while (!br.empty()) {
        const uint16_t x0 = br.u16le(), x1 = br.u16le(), y0 = br.u16le(), y1 = br.u16le();
        const Bgr bkg = bgr(br);
        if (!br.ok() || x1 < x0 || y1 < y0)
            return bad("bad band");
        const uint32_t h = static_cast<uint32_t>(y1) - y0 + 1;
        if (h > 52)
            return bad("band taller than 52");
        for (uint32_t x = x0; x <= x1; ++x) {
            const uint16_t hdr = br.u16le();
            if (!br.ok())
                return bad("short band");
            const std::vector<Bgr>* bar = nullptr;
            if (hdr & 0x8000) {  // VBAR_CACHE_HIT
                bar = &c_->vbars[hdr & 0x7FFF];
                if (bar->size() != h)
                    return bad("cached vbar of another height");
            } else {
                uint32_t y_on;
                const std::vector<Bgr>* shortbar;
                if (hdr & 0x4000) {  // SHORT_VBAR_CACHE_HIT
                    const size_t i = hdr & 0x3FFF;
                    y_on = br.u8();
                    shortbar = &c_->short_vbars[i];
                } else {  // SHORT_VBAR_CACHE_MISS: its pixels follow
                    y_on = hdr & 0xFF;
                    const uint32_t y_off = (hdr >> 8) & 0x3F;
                    if (y_off < y_on)
                        return bad("short vbar ends before it starts");
                    std::vector<Bgr>& s = c_->short_vbars[c_->short_cursor];
                    s.resize(y_off - y_on);
                    for (Bgr& p : s)
                        p = bgr(br);
                    c_->short_cursor = (c_->short_cursor + 1) % kShortVBarSlots;
                    shortbar = &s;
                }
                if (!br.ok() || y_on + shortbar->size() > h)
                    return bad("short vbar beyond its band");
                std::vector<Bgr>& v = c_->vbars[c_->vbar_cursor];
                v.assign(h, bkg);
                std::copy(shortbar->begin(), shortbar->end(), v.begin() + y_on);
                c_->vbar_cursor = (c_->vbar_cursor + 1) % kVBarSlots;
                bar = &v;
            }
            if (x >= width)
                continue;  // beyond the bitmap: cached, not drawn
            for (uint32_t k = 0; k < h && y0 + k < height; ++k)
                put(im.at(x, y0 + k), (*bar)[k]);
        }
    }

    // subcodec rectangles
    Reader sr(subs);
    while (!sr.empty()) {
        const uint16_t sx = sr.u16le(), sy = sr.u16le(), sw = sr.u16le(), sh = sr.u16le();
        const uint32_t len = sr.u32le();
        const uint8_t id = sr.u8();
        const ByteView bits = sr.bytes(len);
        if (!sr.ok())
            return bad("short subcodec");
        if (sw == 0 || sh == 0 || static_cast<uint32_t>(sx) + sw > width || static_cast<uint32_t>(sy) + sh > height)
            return bad("subcodec rectangle beyond the bitmap");
        Image part;
        if (id == 0) {  // raw B G R
            if (bits.size() != static_cast<size_t>(sw) * sh * 3)
                return bad("raw subcodec size");
            part = Image(sw, sh);
            for (size_t i = 0, n = static_cast<size_t>(sw) * sh; i < n; ++i)
                put(part.px.data() + i * 4, {bits[i * 3], bits[i * 3 + 1], bits[i * 3 + 2]});
        } else if (id == 1) {
            if (!decode_nscodec(bits, sw, sh, &part))
                return bad("NSCodec subcodec");
            for (size_t i = 3; i < part.px.size(); i += 4)
                part.px[i] = 0xFF;
        } else if (id == 2) {  // RLEX
            Reader xr(bits);
            const uint8_t n = xr.u8();
            if (!xr.ok() || n == 0 || n > 127)
                return bad("RLEX palette");
            std::vector<Bgr> pal(n);
            for (Bgr& c : pal)
                c = bgr(xr);
            unsigned nbits = 1;
            while ((1u << nbits) < n)
                ++nbits;
            part = Image(sw, sh);
            const uint64_t want = static_cast<uint64_t>(sw) * sh;
            uint64_t done = 0;
            while (done < want) {
                const uint8_t b = xr.u8();
                const uint32_t stop = b & ((1u << nbits) - 1);
                const uint32_t depth = b >> nbits;
                const uint32_t run = run_length(xr);
                if (!xr.ok() || stop >= n || depth > stop)
                    return bad("RLEX segment");
                const uint32_t start = stop - depth;
                if (static_cast<uint64_t>(run) + depth + 1 > want - done)
                    return bad("RLEX beyond the rectangle");
                uint8_t* p = part.px.data() + done * 4;
                for (uint32_t i = 0; i < run; ++i, p += 4)
                    put(p, pal[start]);
                for (uint32_t i = start; i <= stop; ++i, p += 4)
                    put(p, pal[i]);
                done += run + depth + 1;
            }
            if (!xr.empty())
                return bad("RLEX data after the rectangle");
        } else {
            return bad("unknown subcodec");
        }
        for (uint32_t y = 0; y < sh; ++y)
            std::memcpy(im.at(sx, sy + y), part.row(y), static_cast<size_t>(sw) * 4);
    }

    if (glyph)
        c_->glyphs[*glyph] = im;
    return true;
}

}  // namespace urdpc
