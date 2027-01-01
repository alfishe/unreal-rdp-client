// SPDX-License-Identifier: GPL-3.0-or-later
// The CPU codecs a Windows server draws its surfaces with (planar, NSCodec,
// ClearCodec, RemoteFX Progressive) and the canvas they draw on.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "check.h"
#include "codec/canvas.h"
#include "codec/clear.h"
#include "codec/nscodec.h"
#include "codec/planar.h"
#include "codec/progressive.h"

using namespace urdpc;

namespace {

// a pixel as 0xAARRGGBB
uint32_t px(const Image& im, uint32_t x, uint32_t y)
{
    if (x >= im.width || y >= im.height)
        return 0xDEADBEEF;
    const uint8_t* p = im.row(y) + static_cast<size_t>(x) * 4;
    return static_cast<uint32_t>(p[3]) << 24 | p[2] << 16 | p[1] << 8 | p[0];
}

void set(Image& im, uint32_t x, uint32_t y, uint32_t argb)
{
    uint8_t* p = im.at(x, y);
    p[0] = static_cast<uint8_t>(argb);
    p[1] = static_cast<uint8_t>(argb >> 8);
    p[2] = static_cast<uint8_t>(argb >> 16);
    p[3] = static_cast<uint8_t>(argb >> 24);
}

// a deterministic pseudo random sequence
uint32_t next(uint32_t& s)
{
    s = s * 1664525u + 1013904223u;
    return s >> 8;
}

// ---- canvas ----

void test_canvas()
{
    Canvas c(8, 4);
    CHECK(px(c.image(), 7, 3) == 0xFF000000);  // black, opaque
    c.fill({6, 2, 20, 20}, 0x00ABCDEF);        // clipped
    CHECK(px(c.image(), 6, 2) == 0xFFABCDEF && px(c.image(), 7, 3) == 0xFFABCDEF && px(c.image(), 5, 2) == 0xFF000000);
    // a row of distinct pixels, moved right over itself by 2: as if through
    // a temporary
    for (uint32_t x = 0; x < 8; ++x)
        c.fill({static_cast<uint16_t>(x), 0, static_cast<uint16_t>(x + 1), 1}, x + 1);
    c.copy_from(c, {0, 0, 6, 1}, 2, 0);
    for (uint32_t x = 2; x < 8; ++x)
        CHECK(px(c.image(), x, 0) == (0xFF000000 | (x - 1)));
    // left by 2 back again
    c.copy_from(c, {2, 0, 8, 1}, 0, 0);
    for (uint32_t x = 0; x < 6; ++x)
        CHECK(px(c.image(), x, 0) == (0xFF000000 | (x + 1)));
    // rows moved down over themselves
    Canvas v(1, 4);
    for (uint32_t y = 0; y < 4; ++y)
        v.fill({0, static_cast<uint16_t>(y), 1, static_cast<uint16_t>(y + 1)}, y + 1);
    v.copy_from(v, {0, 0, 1, 3}, 0, 1);
    CHECK(px(v.image(), 0, 0) == 0xFF000001 && px(v.image(), 0, 1) == 0xFF000001 && px(v.image(), 0, 2) == 0xFF000002 &&
          px(v.image(), 0, 3) == 0xFF000003);
    // and up
    v.copy_from(v, {0, 1, 1, 4}, 0, 0);
    CHECK(px(v.image(), 0, 0) == 0xFF000001 && px(v.image(), 0, 1) == 0xFF000002 && px(v.image(), 0, 2) == 0xFF000003);
    // a copy clipped at the destination's edge
    Canvas d(4, 4);
    d.copy_from(c, {0, 0, 8, 1}, 2, 3);
    CHECK(px(d.image(), 2, 3) == 0xFF000001 && px(d.image(), 3, 3) == 0xFF000002);
    // read: clipped
    const Image r = c.read({6, 2, 10, 10});
    CHECK(r.width == 2 && r.height == 2 && px(r, 0, 0) == 0xFFABCDEF);
    CHECK(c.read({8, 0, 9, 1}).width == 0);
    // put: clipped to the canvas, and with clips only inside them
    Image im(3, 3);
    for (uint32_t y = 0; y < 3; ++y)
        for (uint32_t x = 0; x < 3; ++x)
            set(im, x, y, 0xFF110000 | (y * 3 + x));
    Canvas p(4, 4);
    p.put(im, 2, 2);
    CHECK(px(p.image(), 2, 2) == 0xFF110000 && px(p.image(), 3, 3) == 0xFF110004 && px(p.image(), 1, 1) == 0xFF000000);
    Canvas q(4, 4);
    const std::vector<GfxRect> clips{{0, 0, 2, 2}, {2, 2, 3, 3}};
    q.put(im, 1, 1, &clips);
    CHECK(px(q.image(), 1, 1) == 0xFF110000 && px(q.image(), 2, 2) == 0xFF110004);
    CHECK(px(q.image(), 2, 1) == 0xFF000000 && px(q.image(), 3, 3) == 0xFF000000 && px(q.image(), 0, 0) == 0xFF000000);
    // a clip larger than the image: the image only
    Canvas q2(6, 6);
    const std::vector<GfxRect> wide{{0, 0, 6, 6}};
    q2.put(im, 1, 1, &wide);
    CHECK(px(q2.image(), 3, 3) == 0xFF110008 && px(q2.image(), 4, 1) == 0xFF000000 &&
          px(q2.image(), 1, 4) == 0xFF000000 && px(q2.image(), 0, 0) == 0xFF000000);
}

// ---- planar ----

Bytes planar(uint8_t hdr, const std::vector<Bytes>& planes)
{
    Bytes out{hdr};
    for (const Bytes& p : planes)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

void test_planar()
{
    Image im;
    // raw, no alpha: R, G, B planes
    CHECK(decode_planar(planar(0x20, {{1, 2}, {3, 4}, {5, 6}}), 2, 1, &im));
    CHECK(px(im, 0, 0) == 0xFF010305 && px(im, 1, 0) == 0xFF020406);
    // raw with alpha first
    CHECK(decode_planar(planar(0x00, {{0x80, 0x00}, {1, 2}, {3, 4}, {5, 6}}), 2, 1, &im));
    CHECK(px(im, 0, 0) == 0x80010305 && px(im, 1, 0) == 0x00020406);
    CHECK(!decode_planar(planar(0x20, {{1, 2}, {3, 4}, {5}}), 2, 1, &im));  // short
    // RLE by hand, 20 x 2: the first row a raw 7 and a run of 19 (the
    // run nibble 1: 16 + the raw nibble); the second row deltas: +3 raw,
    // then runs of the same delta (4, and 15 of 0x0F)
    const Bytes rle1{0x10, 7, 0x31, 0x10, 6, 0x04, 0x0F};
    std::vector<uint8_t> flat(40, 0);
    const Bytes zeros = planar_rle_plane(flat.data(), 20, 2);
    CHECK(decode_planar(planar(0x30, {rle1, zeros, zeros}), 20, 2, &im));
    CHECK(px(im, 0, 0) == 0xFF070000 && px(im, 19, 0) == 0xFF070000);
    CHECK(px(im, 0, 1) == 0xFF0A0000 && px(im, 4, 1) == 0xFF0A0000 && px(im, 19, 1) == 0xFF0A0000);
    // a negative delta (odd values: -(v / 2 + 1)) and the 32 + raw run
    const Bytes rle2{0x10, 50, 0x02, 0x10, 5, 0x02};  // 33 x 2: 50s, then 50 - 3
    std::vector<uint8_t> flat33(66, 0);
    const Bytes z33 = planar_rle_plane(flat33.data(), 33, 2);
    CHECK(decode_planar(planar(0x30, {rle2, z33, z33}), 33, 2, &im));
    CHECK(px(im, 32, 0) == 0xFF320000 && px(im, 0, 1) == 0xFF2F0000 && px(im, 32, 1) == 0xFF2F0000);
    // a run beyond the row
    CHECK(!decode_planar(planar(0x30, {Bytes{0x10, 7, 0x41}, zeros, zeros}), 20, 2, &im));
    // the encoder's planes, alpha too, back
    uint32_t seed = 7;
    const uint32_t w = 37, h = 5;
    std::vector<uint8_t> pl[4];
    for (auto& v : pl) {
        v.resize(w * h);
        for (auto& b : v)
            b = static_cast<uint8_t>(next(seed));
    }
    std::vector<Bytes> enc;
    for (auto& v : pl)
        enc.push_back(planar_rle_plane(v.data(), w, h));
    CHECK(decode_planar(planar(0x10, enc), w, h, &im));
    bool same = true;
    for (uint32_t i = 0; i < w * h; ++i)
        same = same && px(im, i % w, i / w) == (static_cast<uint32_t>(pl[0][i]) << 24 | pl[1][i] << 16 |
                                                 pl[2][i] << 8 | pl[3][i]);
    CHECK(same);
    // YCoCg, color loss 1 (no shift): R = Y + Co - Cg, G = Y + Cg, B = Y - Co - Cg
    CHECK(decode_planar(planar(0x21, {{100}, {10}, {5}}), 1, 1, &im));
    CHECK(px(im, 0, 0) == 0xFF696955);
    // color loss 3: chroma shifted left by 2, as signed bytes
    CHECK(decode_planar(planar(0x23, {{100}, {0xFE}, {0x01}}), 1, 1, &im));  // Co -8, Cg 4
    CHECK(px(im, 0, 0) == 0xFF586868);
    // chroma subsampled: 3 x 3, chroma 2 x 2; (2, 2) takes chroma (1, 1)
    CHECK(decode_planar(planar(0x29, {Bytes(9, 100), {0, 0, 0, 10}, {0, 0, 0, 0}}), 3, 3, &im));
    CHECK(px(im, 2, 2) == 0xFF6E645A && px(im, 1, 1) == 0xFF646464 && px(im, 2, 0) == 0xFF646464);
    CHECK(!decode_planar(planar(0x28, {Bytes(9, 1), Bytes(4, 0), Bytes(4, 0)}), 3, 3, &im));  // subsampled RGB
}

// ---- NSCodec ----

Bytes ns_bitmap(const std::vector<Bytes>& planes, uint8_t cll, uint8_t css)
{
    Writer w;
    for (size_t i = 0; i < 4; ++i)
        w.u32le(i < planes.size() ? static_cast<uint32_t>(planes[i].size()) : 0);
    w.u8(cll);
    w.u8(css);
    w.u16le(0);
    for (const Bytes& p : planes)
        w.bytes(p);
    return w.take();
}

void test_nscodec()
{
    Image im(5, 3), out;
    uint32_t seed = 3;
    for (uint32_t y = 0; y < 3; ++y)
        for (uint32_t x = 0; x < 5; ++x) {
            const uint32_t g = next(seed) & 0xFF;
            set(im, x, y, 0x80000000 | g << 16 | g << 8 | g);  // grays: exact through YCoCg
        }
    CHECK(decode_nscodec(nscodec_encode_raw(im, 1), 5, 3, &out));
    CHECK(out.px == im.px);
    // colors within rounding
    Image col(2, 1);
    set(col, 0, 0, 0xFFC86432);
    set(col, 1, 0, 0xFF20F010);
    for (uint8_t cll : {1, 2, 3}) {
        CHECK(decode_nscodec(nscodec_encode_raw(col, cll), 2, 1, &out));
        bool near = out.px.size() == col.px.size();
        for (size_t i = 0; near && i < col.px.size(); ++i)
            near = std::abs(out.px[i] - col.px[i]) <= (2 << cll);
        CHECK(near);
    }
    // RLE planes: runs (a long one in the 32-bit form), the last 4 raw
    Bytes y(300, 50);
    y[0] = 1;
    y[299] = 9;
    Bytes co(300, 0), cg(300, 0);
    const Bytes ry = nscodec_rle(y), rco = nscodec_rle(co);
    CHECK(ry.size() < 20);
    CHECK(decode_nscodec(ns_bitmap({ry, rco, rco}, 1, 0), 30, 10, &out));  // no alpha: opaque
    CHECK(px(out, 0, 0) == 0xFF010101 && px(out, 1, 0) == 0xFF323232 && px(out, 29, 9) == 0xFF090909);
    // a run into the last four (raw) bytes
    CHECK(!decode_nscodec(ns_bitmap({Bytes{1, 1, 3, 0, 0, 0, 0}, Bytes(8, 0), Bytes(8, 0)}, 1, 0), 2, 4, &out));
    CHECK(decode_nscodec(ns_bitmap({Bytes{1, 1, 2, 0, 0, 0, 0}, Bytes(8, 0), Bytes(8, 0)}, 1, 0), 2, 4, &out));
    CHECK(px(out, 1, 1) == 0xFF010101 && px(out, 0, 2) == 0xFF000000);
    // subsampled: luma rows padded to 8, chroma 4 x 2; (2, 2) takes (1, 1)
    Bytes sy(8 * 3, 100), sco(4 * 2, 0), scg(4 * 2, 0);
    sco[4 + 1] = 10;
    CHECK(decode_nscodec(ns_bitmap({sy, sco, scg}, 1, 1), 3, 3, &out));
    CHECK(px(out, 2, 2) == 0xFF6E645A && px(out, 1, 1) == 0xFF646464);
    CHECK(!decode_nscodec(ns_bitmap({sy, sco, scg}, 0, 1), 3, 3, &out));  // color loss 0
    CHECK(!decode_nscodec(ns_bitmap({Bytes(25, 0), sco, scg}, 1, 1), 3, 3, &out));  // more than the plane
}

// ---- ClearCodec ----

// [MS-RDPEGFX] 4.1.1.1 examples 2-4 (also in FreeRDP's tests)
const uint8_t kClear2[] =
    "\x00\x0d\x00\x00\x00\x00\x00\x00\x00\x00\x82\x00\x00\x00\x00\x00"
    "\x00\x00\x4e\x00\x11\x00\x75\x00\x00\x00\x02\x0e\xff\xff\xff\x00"
    "\x00\x00\xdb\xff\xff\x00\x3a\x90\xff\xb6\x66\x66\xb6\xff\xb6\x66"
    "\x00\x90\xdb\xff\x00\x00\x3a\xdb\x90\x3a\x3a\x90\xdb\x66\x00\x00"
    "\xff\xff\xb6\x64\x64\x64\x11\x04\x11\x4c\x11\x4c\x11\x4c\x11\x4c"
    "\x11\x4c\x00\x47\x13\x00\x01\x01\x04\x00\x01\x00\x00\x47\x16\x00"
    "\x11\x02\x00\x47\x29\x00\x11\x01\x00\x49\x0a\x00\x01\x00\x04\x00"
    "\x01\x00\x00\x4a\x0a\x00\x09\x00\x01\x00\x00\x47\x05\x00\x01\x01"
    "\x1c\x00\x01\x00\x11\x4c\x11\x4c\x11\x4c\x00\x47\x0d\x4d\x00\x4d";
const uint8_t kClear3[] =
    "\x00\xdf\x0e\x00\x00\x00\x8b\x00\x00\x00\x00\x00\x00\x00\xfe\xfe"
    "\xfe\xff\x80\x05\xff\xff\xff\x40\xfe\xfe\xfe\x40\x00\x00\x3f\x00"
    "\x03\x00\x0b\x00\xfe\xfe\xfe\xc5\xd0\xc6\xd0\xc7\xd0\x68\xd4\x69"
    "\xd4\x6a\xd4\x6b\xd4\x6c\xd4\x6d\xd4\x1a\xd4\x1a\xd4\xa6\xd0\x6e"
    "\xd4\x6f\xd4\x70\xd4\x71\xd4\x72\xd4\x73\xd4\x74\xd4\x21\xd4\x22"
    "\xd4\x23\xd4\x24\xd4\x25\xd4\xd9\xd0\xda\xd0\xdb\xd0\xc5\xd0\xc5"
    "\xd0\xdc\xd0\xc2\xd0\x21\xd4\x22\xd4\x23\xd4\x24\xd4\x25\xd4\xc9"
    "\xd0\xca\xd0\x5a\xd4\x2b\xd1\x28\xd1\x2c\xd1\x75\xd4\x27\xd4\x28"
    "\xd4\x29\xd4\x2a\xd4\x1a\xd4\x1a\xd4\x1a\xd4\xb7\xd0\xb8\xd0\xb9"
    "\xd0\xba\xd0\xbb\xd0\xbc\xd0\xbd\xd0\xbe\xd0\xbf\xd0\xc0\xd0\xc1"
    "\xd0\xc2\xd0\xc3\xd0\xc4\xd0";
const uint8_t kClear4[] =
    "\x01\x0b\x78\x00\x00\x00\x00\x00\x46\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x06\x00\x00\x00\x0e\x00\x00\x00\x00\x00\x0f\xff\xff\xff"
    "\xff\xff\xff\xff\xff\xff\xb6\xff\xff\xff\xff\xff\xff\xff\xff\xff"
    "\xb6\x66\xff\xff\xff\xff\xff\xff\xff\xb6\x66\xdb\x90\x3a\xff\xff"
    "\xb6\xff\xff\xff\xff\xff\xff\xff\xff\xff\x46\x91\x47\x91\x48\x91"
    "\x49\x91\x4a\x91\x1b\x91";

ByteView view(const uint8_t* p, size_t n)
{
    return ByteView(p, n - 1);  // without the literal's NUL
}

// a ClearCodec bitmap from its layers
Bytes clear_bitmap(uint8_t flags, uint8_t seq, const Bytes& residual, const Bytes& bands, const Bytes& subs,
                   int glyph = -1)
{
    Writer w;
    w.u8(flags);
    w.u8(seq);
    if (glyph >= 0)
        w.u16le(static_cast<uint16_t>(glyph));
    w.u32le(static_cast<uint32_t>(residual.size()));
    w.u32le(static_cast<uint32_t>(bands.size()));
    w.u32le(static_cast<uint32_t>(subs.size()));
    w.bytes(residual);
    w.bytes(bands);
    w.bytes(subs);
    return w.take();
}

Bytes sub(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t id, const Bytes& bits)
{
    Writer s;
    s.u16le(x);
    s.u16le(y);
    s.u16le(w);
    s.u16le(h);
    s.u32le(static_cast<uint32_t>(bits.size()));
    s.u8(id);
    s.bytes(bits);
    return s.take();
}

void test_clear()
{
    std::string err;
    {
        // example 2: one RLEX subcodec over all of 78 x 17
        ClearDecoder d;
        Image im(78, 17);
        CHECK(d.decode(view(kClear2, sizeof kClear2), &im, &err));
        bool opaque = true;
        for (size_t i = 3; i < im.px.size(); i += 4)
            opaque = opaque && im.px[i] == 0xFF;
        CHECK(opaque);
    }
    {
        // example 3: residual runs (1408 fefefe, 64 white, 64 fefefe), then a
        // band over rows 3..11 from vbar caches filled before (empty here:
        // refused, the residual already drawn)
        ClearDecoder d;
        Image im(64, 24);
        const bool ok = d.decode(view(kClear3, sizeof kClear3), &im, &err);
        CHECK(px(im, 0, 0) == 0xFFFEFEFE && px(im, 63, 21) == 0xFFFEFEFE && px(im, 0, 22) == 0xFFFFFFFF &&
              px(im, 63, 22) == 0xFFFFFFFF && px(im, 0, 23) == 0xFFFEFEFE);
        CHECK(!ok && err.find("vbar") != std::string::npos);
    }
    {
        // example 4: a band (7 x 15, black background) whose first column is
        // a short vbar miss over all of it, the others from the vbar cache
        // filled before (refused here, the first column drawn)
        ClearDecoder d;
        Image im(7, 15);
        CHECK(!d.decode(view(kClear4, sizeof kClear4), &im, &err));
        CHECK(px(im, 0, 0) == 0xFFFFFFFF && px(im, 0, 3) == 0xFFFFFFB6 && px(im, 1, 0) == 0);
    }
    {
        // a glyph: drawn and kept in its slot, then a glyph hit gives the same
        // pixels (another shape of the same count too, not another count)
        ClearDecoder d;
        Image im(2, 2);
        CHECK(d.decode(clear_bitmap(0x01, 0x0b, {}, {}, sub(0, 0, 2, 2, 0, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}), 120),
                       &im, &err));
        CHECK(px(im, 1, 1) == 0xFF0C0B0A);
        Image again(2, 2);
        const uint8_t hit[] = {0x03, 0x0c, 0x78, 0x00};
        CHECK(d.decode(ByteView(hit, sizeof hit), &again, &err));
        CHECK(again.px == im.px);
        Image other(4, 1);
        const uint8_t hit2[] = {0x03, 0x0d, 0x78, 0x00};
        CHECK(d.decode(ByteView(hit2, sizeof hit2), &other, &err) && other.px == im.px);
        Image wrong(3, 1);
        const uint8_t hit3[] = {0x03, 0x0e, 0x78, 0x00};
        CHECK(!d.decode(ByteView(hit3, sizeof hit3), &wrong, &err));
        const uint8_t empty[] = {0x03, 0x0f, 0x79, 0x00};
        CHECK(!d.decode(ByteView(empty, sizeof empty), &again, &err));
        // a glyph larger than 1024 pixels
        Image big(33, 32);
        CHECK(!d.decode(clear_bitmap(0x01, 0x10, {}, {}, {}, 1), &big, &err));
        // the sequence numbers follow each other
        const uint8_t skip[] = {0x03, 0x12, 0x78, 0x00};
        CHECK(!d.decode(ByteView(skip, sizeof skip), &again, &err) && err.find("sequence") != std::string::npos);
    }
    {
        // bands by hand. The first bitmap: band 1 (x 0..1, y 0..3) two short
        // vbar misses, A (y 1..2) and B (y 0); band 2 (x 2) short vbar 1 (B)
        // at y 2; band 3 (x 3) vbar 0 (A's column); band 4 (x 4) vbar 2 (band
        // 2's column, its background)
        ClearDecoder d;
        auto band = [](uint16_t x0, uint16_t x1, uint16_t y0, uint16_t y1, uint32_t bkg, const Bytes& cols) {
            Writer b;
            b.u16le(x0);
            b.u16le(x1);
            b.u16le(y0);
            b.u16le(y1);
            b.u8(static_cast<uint8_t>(bkg));
            b.u8(static_cast<uint8_t>(bkg >> 8));
            b.u8(static_cast<uint8_t>(bkg >> 16));
            b.bytes(cols);
            return b.take();
        };
        auto cat = [](std::initializer_list<Bytes> parts) {
            Bytes out;
            for (const Bytes& p : parts)
                out.insert(out.end(), p.begin(), p.end());
            return out;
        };
        // a vbar header (little endian) and what follows it
        auto hdr = [](uint16_t h, Bytes rest = {}) {
            Bytes b{static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)};
            b.insert(b.end(), rest.begin(), rest.end());
            return b;
        };
        const Bytes bands = cat({band(0, 1, 0, 3, 0x302010,
                                      cat({hdr(1 | 3 << 8, {1, 2, 3, 4, 5, 6}), hdr(0 | 1 << 8, {0x0A, 0x0B, 0x0C})})),
                                 band(2, 2, 0, 3, 0x605040, hdr(0x4001, {2})),
                                 band(3, 3, 0, 3, 0x000000, hdr(0x8000)),
                                 band(4, 4, 0, 3, 0x000000, hdr(0x8002))});
        Image im(5, 4);
        CHECK(d.decode(clear_bitmap(0, 0, {}, bands, {}), &im, &err));
        CHECK(px(im, 0, 0) == 0xFF302010 && px(im, 0, 1) == 0xFF030201 && px(im, 0, 2) == 0xFF060504 &&
              px(im, 0, 3) == 0xFF302010);
        CHECK(px(im, 1, 0) == 0xFF0C0B0A && px(im, 1, 1) == 0xFF302010);
        CHECK(px(im, 2, 0) == 0xFF605040 && px(im, 2, 2) == 0xFF0C0B0A && px(im, 2, 3) == 0xFF605040);
        CHECK(px(im, 3, 1) == 0xFF030201 && px(im, 3, 3) == 0xFF302010);
        CHECK(px(im, 4, 2) == 0xFF0C0B0A && px(im, 4, 0) == 0xFF605040);
        // the cache reset flag starts the cursors over: the next misses go to
        // slots 0 again (a vbar hit on 0 is the new bar, 2 high; a short hit
        // on 0 the new short bar)
        const Bytes reset = cat({band(0, 0, 0, 1, 0, hdr(0 | 1 << 8, {9, 9, 9})),
                                 band(1, 1, 0, 1, 0, hdr(0x8000)),
                                 band(2, 2, 0, 1, 0, hdr(0x4000, {1}))});
        Image im2(3, 2);
        CHECK(d.decode(clear_bitmap(0x04, 1, {}, reset, {}), &im2, &err));
        CHECK(px(im2, 0, 0) == 0xFF090909 && px(im2, 1, 0) == 0xFF090909 && px(im2, 1, 1) == 0xFF000000 &&
              px(im2, 2, 1) == 0xFF090909 && px(im2, 2, 0) == 0xFF000000);
        // a vbar cache hit of another height
        Image im3(1, 1);
        CHECK(!d.decode(clear_bitmap(0, 2, {}, band(0, 0, 0, 0, 0, hdr(0x8002)), {}), &im3, &err));
        // a short bar ending past 31 (6 bits of y), and one ending before
        // it starts
        Image tall(1, 40);
        CHECK(d.decode(clear_bitmap(0, 3, {}, band(0, 0, 0, 39, 0, hdr(38 | 40 << 8, {7, 7, 7, 8, 8, 8})), {}),
                       &tall, &err));
        CHECK(px(tall, 0, 38) == 0xFF070707 && px(tall, 0, 39) == 0xFF080808 && px(tall, 0, 37) == 0xFF000000);
        CHECK(!d.decode(clear_bitmap(0, 4, {}, band(0, 0, 0, 3, 0, hdr(2 | 1 << 8)), {}), &im3, &err));
        // a band taller than 52
        Image taller(1, 60);
        CHECK(!d.decode(clear_bitmap(0, 5, {}, band(0, 0, 0, 52, 0, hdr(0)), {}), &taller, &err));
    }
    {
        // residual with the long run forms, then subcodecs on top: raw, RLEX,
        // NSCodec; outside them the residual
        ClearDecoder d;
        Writer r;
        r.u8(1);
        r.u8(2);
        r.u8(3);
        r.u8(0xFF);
        r.u16le(300);  // 300 of 03 02 01
        r.u8(4);
        r.u8(5);
        r.u8(6);
        r.u8(0xFF);
        r.u16le(0xFFFF);
        r.u32le(20 * 20 - 300);
        Bytes subs = sub(0, 0, 1, 1, 0, {0xAA, 0xBB, 0xCC});
        // RLEX 2 x 2: palette 3, a run of 1 of [0], then [0] [1] [2]
        const Bytes rlex{3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 0x0A, 1};
        const Bytes s2 = sub(2, 0, 2, 2, 2, rlex);
        subs.insert(subs.end(), s2.begin(), s2.end());
        Image gray(2, 2);
        for (uint32_t i = 0; i < 4; ++i)
            set(gray, i % 2, i / 2, 0xFF404040);
        const Bytes s3 = sub(5, 5, 2, 2, 1, nscodec_encode_raw(gray, 1));
        subs.insert(subs.end(), s3.begin(), s3.end());
        Image im(20, 20);
        CHECK(d.decode(clear_bitmap(0, 0, r.take(), {}, subs), &im, &err));
        CHECK(px(im, 0, 0) == 0xFFCCBBAA && px(im, 1, 0) == 0xFF030201 && px(im, 19, 14) == 0xFF030201 &&
              px(im, 0, 15) == 0xFF060504 && px(im, 19, 19) == 0xFF060504);
        CHECK(px(im, 2, 0) == 0xFF010101 && px(im, 3, 0) == 0xFF010101 && px(im, 2, 1) == 0xFF020202 &&
              px(im, 3, 1) == 0xFF030303);
        CHECK(px(im, 5, 5) == 0xFF404040 && px(im, 6, 6) == 0xFF404040);
        // residual runs beyond the bitmap, and short of it
        Image im2(2, 2);
        CHECK(!d.decode(clear_bitmap(0, 1, {1, 2, 3, 5}, {}, {}), &im2, &err) &&
              err.find("beyond") != std::string::npos);
        CHECK(!d.decode(clear_bitmap(0, 2, {1, 2, 3, 3}, {}, {}), &im2, &err) &&
              err.find("cover") != std::string::npos);
        // a subcodec beyond the bitmap
        CHECK(!d.decode(clear_bitmap(0, 3, {}, {}, sub(1, 1, 2, 2, 0, Bytes(12, 0))), &im2, &err) &&
              err.find("subcodec") != std::string::npos);
        // no residual: what was under it stays
        Image under(2, 1);
        set(under, 0, 0, 0xFF777777);
        set(under, 1, 0, 0xFF777777);
        CHECK(d.decode(clear_bitmap(0, 4, {}, {}, sub(1, 0, 1, 1, 0, {1, 2, 3})), &under, &err));
        CHECK(px(under, 0, 0) == 0xFF777777 && px(under, 1, 0) == 0xFF030201);
    }
}

// ---- RemoteFX Progressive ----

void test_rlgr()
{
    uint32_t seed = 11;
    std::vector<int16_t> in(4096, 0);
    for (size_t i = 0; i < in.size(); ++i) {
        const uint32_t r = next(seed);
        if (r % 4 == 0)
            in[i] = static_cast<int16_t>(static_cast<int>(next(seed) % 600) - 300);
        else if (r % 4 == 1 && i > 2000)
            in[i] = static_cast<int16_t>(static_cast<int>(next(seed) % 3) - 1);
    }
    in[4095] = 0;
    in[4094] = 0;
    const Bytes enc = rfx::rlgr1_encode(in.data(), in.size());
    std::vector<int16_t> out(4096, 7);
    CHECK(rfx::rlgr1_decode(enc, out.data(), out.size()));
    CHECK(out == in);
    // all zeros: little data, all zeros back; no data: zeros
    const std::vector<int16_t> z(4096, 0);
    const Bytes ze = rfx::rlgr1_encode(z.data(), z.size());
    CHECK(ze.size() < 8);
    std::fill(out.begin(), out.end(), 5);
    CHECK(rfx::rlgr1_decode(ze, out.data(), out.size()) && out == z);
    std::fill(out.begin(), out.end(), 5);
    CHECK(rfx::rlgr1_decode({}, out.data(), out.size()) && out == z);
}

void test_idwt()
{
    // a constant LL3 and nothing else: that constant everywhere, with and
    // without reduce extrapolate
    for (const bool ex : {true, false}) {
        std::vector<int16_t> c(4096, 0);
        const size_t ll = ex ? 4015 : 4032, n = ex ? 81 : 64;
        for (size_t i = 0; i < n; ++i)
            c[ll + i] = 640;
        rfx::idwt(c.data(), ex);
        bool flat = true;
        for (int16_t v : c)
            flat = flat && v == 640;
        CHECK(flat);
    }
    // pseudo random coefficients, moderate and over the full 16 bits (the
    // values saturate on the way): the output's FNV-1a against values
    // checked equal to FreeRDP's progressive_rfx_dwt_2d_decode_block
    for (const auto& [range, want] : {std::pair<int, uint32_t>{512, 0x041598ADu}, {65536, 0x0A9EDBEEu}}) {
        uint32_t seed = 21;
        std::vector<int16_t> c(4096);
        for (int16_t& v : c)
            v = static_cast<int16_t>(static_cast<int>(next(seed) % static_cast<uint32_t>(range)) - range / 2);
        rfx::idwt(c.data(), true);
        uint32_t h = 2166136261u;
        for (int16_t v : c) {
            h ^= static_cast<uint16_t>(v);
            h *= 16777619u;
        }
        CHECK(h == want);
    }
    // one high band coefficient changes pixels near it only
    std::vector<int16_t> c(4096, 0);
    c[0] = 64;  // HL1 (0, 0)
    rfx::idwt(c.data(), true);
    CHECK(c[0] != 0 || c[1] != 0);
    CHECK(c[63 * 64 + 63] == 0);
}

void test_ycbcr()
{
    std::vector<int16_t> y(4096, 0), cb(4096, 0), cr(4096, 0);
    y[1] = 4064;   // white
    y[2] = -4096;  // black
    cr[3] = 2000;  // red over gray
    cb[4] = 2000;  // blue over gray
    Image im(64, 64);
    rfx::ycbcr_to_bgra(y.data(), cb.data(), cr.data(), im.px.data(), 64 * 4);
    CHECK(px(im, 0, 0) == 0xFF808080 && px(im, 1, 0) == 0xFFFFFFFF && px(im, 2, 0) == 0xFF000000);
    // [MS-RDPRFX] 3.1.8.1.3's coefficients
    CHECK(px(im, 3, 0) == 0xFFD75380 && px(im, 4, 0) == 0xFF806AEE);
}

// the blocks of a progressive stream
void block(Writer& w, uint16_t type, const Bytes& body)
{
    w.u16le(type);
    w.u32le(static_cast<uint32_t>(body.size() + 6));
    w.bytes(body);
}

Bytes sync_and_context(bool diff)
{
    Writer w;
    Writer s;
    s.u32le(0xCACCACCA);
    s.u16le(0x0100);
    block(w, 0xCCC0, s.take());
    Writer c;
    c.u8(0);
    c.u16le(64);
    c.u8(diff ? 1 : 0);
    block(w, 0xCCC3, c.take());
    return w.take();
}

// quantization nibbles in the progressive order: LL3 HL3 LH3 HH3 HL2 LH2
// HH2 HL1 LH1 HH1, the low nibble first
Bytes quant(const std::array<uint8_t, 10>& q)
{
    Bytes b(5);
    for (size_t i = 0; i < 5; ++i)
        b[i] = static_cast<uint8_t>(q[2 * i] | q[2 * i + 1] << 4);
    return b;
}

struct Region
{
    std::vector<GfxRect> rects;  // x, y, w, h here
    std::vector<Bytes> quants;
    std::vector<Bytes> progs;  // quality + 3 quants
    bool extrapolate = true;
    std::vector<Bytes> tiles;
};

Bytes region(const Region& g)
{
    Writer b;
    Bytes tiles;
    for (const Bytes& t : g.tiles)
        tiles.insert(tiles.end(), t.begin(), t.end());
    b.u8(64);
    b.u16le(static_cast<uint16_t>(g.rects.size()));
    b.u8(static_cast<uint8_t>(g.quants.size()));
    b.u8(static_cast<uint8_t>(g.progs.size()));
    b.u8(g.extrapolate ? 1 : 0);
    b.u16le(static_cast<uint16_t>(g.tiles.size()));
    b.u32le(static_cast<uint32_t>(tiles.size()));
    for (const GfxRect& r : g.rects) {
        b.u16le(r.left);
        b.u16le(r.top);
        b.u16le(r.right);
        b.u16le(r.bottom);
    }
    for (const Bytes& q : g.quants)
        b.bytes(q);
    for (const Bytes& p : g.progs)
        b.bytes(p);
    b.bytes(tiles);
    Writer w;
    block(w, 0xCCC4, b.take());
    return w.take();
}

// a simple (0xCCC5) or first (0xCCC6) tile from three components' values
Bytes tile(uint16_t type, uint16_t xi, uint16_t yi, uint8_t q, uint8_t flags, uint8_t quality,
           const std::vector<int16_t>* comps[3])
{
    Writer t;
    t.u8(q);
    t.u8(q);
    t.u8(q);
    t.u16le(xi);
    t.u16le(yi);
    t.u8(flags);
    if (type == 0xCCC6)
        t.u8(quality);
    Bytes enc[3];
    for (int c = 0; c < 3; ++c)
        enc[c] = rfx::rlgr1_encode(comps[c]->data(), 4096);
    for (const Bytes& e : enc)
        t.u16le(static_cast<uint16_t>(e.size()));
    t.u16le(0);
    for (const Bytes& e : enc)
        t.bytes(e);
    Writer w;
    block(w, type, t.take());
    return w.take();
}

// an upgrade tile from each component's SRL and raw bits
Bytes upgrade(uint16_t xi, uint16_t yi, uint8_t q, uint8_t quality, const Bytes srl[3], const Bytes raw[3])
{
    Writer t;
    t.u8(q);
    t.u8(q);
    t.u8(q);
    t.u16le(xi);
    t.u16le(yi);
    t.u8(quality);
    for (int c = 0; c < 3; ++c) {
        t.u16le(static_cast<uint16_t>(srl[c].size()));
        t.u16le(static_cast<uint16_t>(raw[c].size()));
    }
    for (int c = 0; c < 3; ++c) {
        t.bytes(srl[c]);
        t.bytes(raw[c]);
    }
    Writer w;
    block(w, 0xCCC7, t.take());
    return w.take();
}

Bytes cat_bytes(Bytes a, const Bytes& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// bits, most significant first
class BitWriterT
{
public:
    void put(uint32_t v, unsigned n)
    {
        for (unsigned i = n; i-- > 0;) {
            if (n_ % 8 == 0)
                out_.push_back(0);
            if ((v >> i) & 1)
                out_.back() |= static_cast<uint8_t>(0x80 >> (n_ % 8));
            n_++;
        }
    }
    Bytes take()
    {
        out_.resize(out_.size() + 4, 0);  // zeros past the end: a run if read
        return std::move(out_);
    }

private:
    Bytes out_;
    size_t n_ = 0;
};

// SRL ([MS-RDPEGFX] 3.2.8.1.2.3) the way the decoder reads it: runs of
// zeros (a 0 bit: 2^k of them; a 1 bit, then k bits of fewer), then a value:
// its sign, its magnitude minus 1 in unary (no end bit at the largest)
class SrlWriter
{
public:
    void put(int v, unsigned nbits)
    {
        if (v == 0) {
            zeros_++;
            return;
        }
        while (zeros_ >= (1u << (kp_ / 8))) {
            w_.put(0, 1);
            zeros_ -= 1u << (kp_ / 8);
            kp_ = std::min(80, kp_ + 4);
        }
        w_.put(1, 1);
        w_.put(zeros_, static_cast<unsigned>(kp_ / 8));
        zeros_ = 0;
        w_.put(v < 0 ? 1 : 0, 1);
        kp_ = std::max(0, kp_ - 6);
        if (nbits > 1) {
            const uint32_t mag = static_cast<uint32_t>(v < 0 ? -v : v), max = (1u << nbits) - 1;
            for (uint32_t m = 1; m < mag; ++m)
                w_.put(0, 1);
            if (mag < max)
                w_.put(1, 1);
        }
    }
    Bytes take()
    {
        while (zeros_) {  // the trailing zeros
            const uint32_t n = std::min(zeros_, 1u << (kp_ / 8));
            w_.put(0, 1);
            zeros_ -= n;
            kp_ = std::min(80, kp_ + 4);
        }
        return w_.take();
    }

private:
    BitWriterT w_;
    int kp_ = 8;
    uint32_t zeros_ = 0;
};

// The expected tile: coefficients (dequantized) through the inverse DWT and
// the color conversion
Image expect(std::vector<int16_t> y, std::vector<int16_t> cb, std::vector<int16_t> cr, bool ex)
{
    rfx::idwt(y.data(), ex);
    rfx::idwt(cb.data(), ex);
    rfx::idwt(cr.data(), ex);
    Image im(64, 64);
    rfx::ycbcr_to_bgra(y.data(), cb.data(), cr.data(), im.px.data(), 64 * 4);
    return im;
}

bool same_tile(const Canvas& c, uint32_t x0, uint32_t y0, const Image& want)
{
    const Image got = c.read({static_cast<uint16_t>(x0), static_cast<uint16_t>(y0), static_cast<uint16_t>(x0 + 64),
                              static_cast<uint16_t>(y0 + 64)});
    return got.px == want.px;
}

void test_progressive()
{
    std::string err;
    const std::vector<int16_t> zero(4096, 0);
    // a gray tile (200) from LL3 alone, as differences: 72 then zeros, LL3's
    // quantizer 6 (shift 5): 72 << 5 = 2304 = 200 * 32 - 4096. The other
    // nibbles 15: the order matters
    for (const bool ex : {true, false}) {
        const size_t ll = ex ? 4015 : 4032;
        std::vector<int16_t> y(4096, 0);
        y[ll] = 72;
        const std::vector<int16_t>* comps[3] = {&y, &zero, &zero};
        Region g;
        g.extrapolate = ex;
        g.rects = {{0, 0, 96, 64}};  // x y w h: the first tile and half the second
        g.quants = {quant({6, 15, 15, 15, 15, 15, 15, 15, 15, 15})};
        g.tiles = {tile(0xCCC5, 0, 0, 0, 0, 0, comps), tile(0xCCC5, 1, 0, 0, 0, 0, comps)};
        Writer w;
        w.bytes(sync_and_context(false));
        block(w, 0xCCC1, Bytes(6, 0));
        w.bytes(region(g));
        block(w, 0xCCC2, Bytes(0));
        ProgressiveDecoder d;
        Canvas c(192, 64);
        std::vector<GfxRect> drawn;
        CHECK(d.decode(1, w.take(), &c, &err, &drawn));
        // what changed: the region's rectangles (l t r b)
        CHECK(drawn.size() == 1 && !drawn.empty() && drawn[0].left == 0 && drawn[0].top == 0 &&
              drawn[0].right == 96 && drawn[0].bottom == 64);
        CHECK(px(c.image(), 0, 0) == 0xFFC8C8C8 && px(c.image(), 63, 63) == 0xFFC8C8C8);
        CHECK(px(c.image(), 95, 10) == 0xFFC8C8C8 && px(c.image(), 96, 10) == 0xFF000000);  // clipped to the rect
        CHECK(px(c.image(), 150, 10) == 0xFF000000);
    }

    // first pass with a progressive quality, then two upgrades; each step
    // against the expected coefficients through the same transform.
    // Quantizers all 6; qualities: Y LL3 +2/+0/+0, HL3 +2/+1/+0, HL1 +3/+0/+0;
    // Cb LL3 +2/+2/+0, HL3 +1/+1/+0; Cr +0
    {
        const size_t ll = 4015, hl3 = 3807, hl1 = 0;
        auto prog = [](uint8_t quality, const std::array<uint8_t, 10>& yq, const std::array<uint8_t, 10>& cq) {
            Bytes p{quality};
            for (const Bytes& q : {quant(yq), quant(cq), quant({})})
                p.insert(p.end(), q.begin(), q.end());
            return p;
        };
        Region g;
        g.rects = {{0, 0, 64, 64}};
        g.quants = {quant({6, 6, 6, 6, 6, 6, 6, 6, 6, 6})};
        g.progs = {prog(0, {2, 2, 0, 0, 0, 0, 0, 3, 0, 0}, {2, 1, 0, 0, 0, 0, 0, 0, 0, 0}),
                   prog(1, {0, 1, 0, 0, 0, 0, 0, 0, 0, 0}, {2, 1, 0, 0, 0, 0, 0, 0, 0, 0}),
                   prog(2, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0})};
        auto with = [&](Bytes t) {
            Region r = g;
            r.tiles = {std::move(t)};
            return region(r);
        };
        // the first pass: Y LL3 17 (shift 7), HL3 (1) 1 and (2) -1 (shift
        // 7), HL1 nothing; Cb LL3 -3 (shift 7)
        std::vector<int16_t> y(4096, 0), cb(4096, 0);
        y[ll] = 17;
        y[hl3 + 1] = 1;
        y[hl3 + 2] = -1;
        cb[ll] = -3;
        const std::vector<int16_t>* comps[3] = {&y, &cb, &zero};
        const Bytes first = tile(0xCCC6, 0, 0, 0, 0, 0, comps);
        std::vector<int16_t> ey(4096, 0), ecb(4096, 0);
        for (size_t i = 0; i < 81; ++i) {
            ey[ll + i] = 17 << 7;
            ecb[ll + i] = static_cast<int16_t>(-3 * 128);
        }
        ey[hl3 + 1] = 1 << 7;
        ey[hl3 + 2] = -(1 << 7);
        ProgressiveDecoder d;
        Canvas c(64, 64);
        CHECK(d.decode(3, cat_bytes(sync_and_context(false), with(first)), &c, &err));
        CHECK(same_tile(c, 0, 0, expect(ey, ecb, zero, true)));

        // upgrade 1 (Y only): HL1 3 bits (shift 5), all zero so far: SRL;
        // HL3 1 bit (shift 6): (1) and (2) raw with their signs, the others
        // SRL, (0) +1; LL3 2 bits raw (shift 5), all 2
        uint32_t seed = 5;
        std::vector<int> hl1_vals(1023, 0);
        for (int& v : hl1_vals) {
            const uint32_t r = next(seed) % 16;
            v = r < 3 ? static_cast<int>(next(seed) % 7) + 1 : 0;  // up to the 3 bits' 7
            if (r == 1)
                v = -v;
        }
        hl1_vals[1022] = 0;
        std::vector<int> hl3_vals(70, 0);  // the 72 but (1) and (2)
        hl3_vals[0] = 1;
        hl3_vals[5] = -1;  // (7)
        SrlWriter sw;
        for (int v : hl1_vals)
            sw.put(v, 3);
        for (int v : hl3_vals)
            sw.put(v, 1);
        BitWriterT raw_y;
        raw_y.put(1, 1);  // HL3 (1): + 1
        raw_y.put(1, 1);  // HL3 (2): - 1 (its sign)
        for (int i = 0; i < 81; ++i)
            raw_y.put(2, 2);
        {
            const Bytes srl[3] = {sw.take(), {}, {}}, raw[3] = {raw_y.take(), {}, {}};
            CHECK(d.decode(3, with(upgrade(0, 0, 0, 1, srl, raw)), &c, &err));
        }
        for (size_t i = 0; i < 1023; ++i)
            ey[hl1 + i] = static_cast<int16_t>(hl1_vals[i] * 32);
        ey[hl3] = 1 << 6;
        ey[hl3 + 7] = -(1 << 6);
        ey[hl3 + 1] = static_cast<int16_t>(ey[hl3 + 1] + (1 << 6));
        ey[hl3 + 2] = static_cast<int16_t>(ey[hl3 + 2] - (1 << 6));
        for (size_t i = 0; i < 81; ++i)
            ey[ll + i] = static_cast<int16_t>(ey[ll + i] + (2 << 5));
        CHECK(same_tile(c, 0, 0, expect(ey, ecb, zero, true)));

        // to a coarser quality: refused
        {
            const Bytes none[3] = {{}, {}, {}};
            CHECK(!d.decode(3, with(upgrade(0, 0, 0, 0, none, none)), &c, &err) &&
                  err.find("coarser") != std::string::npos);
        }
        // upgrade 2: Y HL3 1 bit (shift 5): (0) and (7) are not zero now,
        // raw, as (1) and (2); Cb LL3 2 bits raw (1 each), HL3 1 bit by SRL (zeros)
        {
            BitWriterT ry, rc;
            ry.put(1, 1);  // (0)
            ry.put(1, 1);  // (1)
            ry.put(0, 1);  // (2)
            ry.put(1, 1);  // (7): negative
            for (int i = 0; i < 81; ++i)
                rc.put(1, 2);
            SrlWriter sy, sc;
            for (int i = 0; i < 68; ++i)
                sy.put(0, 1);
            for (int i = 0; i < 72; ++i)
                sc.put(0, 1);
            const Bytes srl[3] = {sy.take(), sc.take(), {}}, raw[3] = {ry.take(), rc.take(), {}};
            CHECK(d.decode(3, with(upgrade(0, 0, 0, 2, srl, raw)), &c, &err));
            ey[hl3] = static_cast<int16_t>(ey[hl3] + 32);
            ey[hl3 + 1] = static_cast<int16_t>(ey[hl3 + 1] + 32);
            ey[hl3 + 7] = static_cast<int16_t>(ey[hl3 + 7] - 32);
            for (size_t i = 0; i < 81; ++i)
                ecb[ll + i] = static_cast<int16_t>(ecb[ll + i] + 32);
            CHECK(same_tile(c, 0, 0, expect(ey, ecb, zero, true)));
        }
        // upgrade data short of its bits (another decoder at upgrade 1)
        {
            ProgressiveDecoder d2;
            Canvas c2(64, 64);
            CHECK(d2.decode(3, with(first), &c2, &err));
            const Bytes none[3] = {{}, {}, {}};
            CHECK(!d2.decode(3, with(upgrade(0, 0, 0, 1, none, none)), &c2, &err) &&
                  err.find("beyond") != std::string::npos);
        }
        // an upgrade of a tile never sent (another surface's tiles are its own)
        {
            const Bytes none[3] = {{}, {}, {}};
            Canvas c2(64, 64);
            CHECK(!d.decode(4, with(upgrade(0, 0, 0, 2, none, none)), &c2, &err) &&
                  err.find("never sent") != std::string::npos);
        }
    }

    // a tile sent as the difference to the one before (subband diff)
    {
        const size_t ll = 4015;
        std::vector<int16_t> y(4096, 0);
        y[ll] = 40;  // 40 << 5 = 1280
        const std::vector<int16_t>* comps[3] = {&y, &zero, &zero};
        Region g;
        g.rects = {{0, 0, 64, 64}};
        g.quants = {quant({6, 6, 6, 6, 6, 6, 6, 6, 6, 6})};
        g.tiles = {tile(0xCCC5, 0, 0, 0, 0, 0, comps)};
        ProgressiveDecoder d;
        Canvas c(64, 64);
        Writer w;
        w.bytes(sync_and_context(true));
        w.bytes(region(g));
        CHECK(d.decode(1, w.take(), &c, &err));
        g.tiles = {tile(0xCCC5, 0, 0, 0, 0x01, 0, comps)};  // + the same again
        CHECK(d.decode(1, region(g), &c, &err));
        CHECK(px(c.image(), 10, 10) == 0xFFD0D0D0);  // (2560 + 4096) / 32 = 208
        // what a tile costs: the coefficients (24 KB) and little more; at
        // 2560x1440 there are 920
        std::printf("progressive: %zu bytes a tile\n", d.bytes());
        CHECK(d.bytes() > 0 && d.bytes() <= 28 * 1024);
        // dropped: the next difference starts from zero
        d.drop(1);
        CHECK(d.bytes() == 0);
        CHECK(d.decode(1, region(g), &c, &err));
        CHECK(px(c.image(), 10, 10) == 0xFFA8A8A8);  // (1280 + 4096) / 32 = 168
    }

    // a tile's parts shown by several regions of a frame, sent with the first
    // only ([MS-RDPEGFX] 2.2.4.2.1.5; Windows does it on large desktops):
    // in the same bitmap and in the frame's next one, not in the next frame
    for (const bool ex : {true, false}) {
        std::vector<int16_t> y(4096, 0);
        y[ex ? 4015 : 4032] = 72;  // gray 200, as above
        const std::vector<int16_t>* comps[3] = {&y, &zero, &zero};
        Region first;
        first.extrapolate = ex;
        first.rects = {{0, 0, 16, 64}};
        first.quants = {quant({6, 15, 15, 15, 15, 15, 15, 15, 15, 15})};
        first.tiles = {tile(0xCCC5, 1, 0, 0, 0, 0, comps), tile(0xCCC5, 0, 0, 0, 0, 0, comps)};
        auto more = [&](GfxRect r) {
            Region g;
            g.extrapolate = !ex;  // the tile's own way counts
            g.rects = {r};
            return region(g);
        };
        ProgressiveDecoder d;
        Canvas c(192, 64);
        CHECK(d.decode(1, cat_bytes(sync_and_context(false), cat_bytes(region(first), more({16, 0, 16, 64}))), &c, &err));
        CHECK(px(c.image(), 15, 5) == 0xFFC8C8C8 && px(c.image(), 31, 63) == 0xFFC8C8C8);
        CHECK(px(c.image(), 32, 5) == 0xFF000000);
        std::vector<GfxRect> drawn;
        CHECK(d.decode(1, more({32, 8, 64, 8}), &c, &err, &drawn));  // over both tiles
        CHECK(px(c.image(), 32, 8) == 0xFFC8C8C8 && px(c.image(), 95, 15) == 0xFFC8C8C8);
        CHECK(px(c.image(), 32, 7) == 0xFF000000 && px(c.image(), 96, 8) == 0xFF000000);
        CHECK(drawn.size() == 1 && drawn[0].left == 32 && drawn[0].right == 96);
        d.end_frame();
        CHECK(d.decode(1, more({32, 32, 64, 8}), &c, &err));
        CHECK(px(c.image(), 40, 33) == 0xFF000000);  // an old tile is not drawn again
        d.drop(1);
        d.end_frame();
    }

    // malformed: a tile beyond the surface, a quantizer index out of range,
    // an unknown block, a bad sync
    {
        const std::vector<int16_t>* comps[3] = {&zero, &zero, &zero};
        Region g;
        g.rects = {{0, 0, 64, 64}};
        g.quants = {quant({6, 6, 6, 6, 6, 6, 6, 6, 6, 6})};
        g.tiles = {tile(0xCCC5, 1, 0, 0, 0, 0, comps)};
        ProgressiveDecoder d;
        Canvas c(64, 64);
        CHECK(!d.decode(1, region(g), &c, &err));
        g.tiles = {tile(0xCCC5, 0, 0, 1, 0, 0, comps)};
        CHECK(!d.decode(1, region(g), &c, &err));
        Writer u;
        block(u, 0xCCCF, {});
        CHECK(!d.decode(1, u.take(), &c, &err));
        Writer s;
        block(s, 0xCCC0, Bytes(6, 0));
        CHECK(!d.decode(1, s.take(), &c, &err));
        const uint8_t shortb[] = {0xC0, 0xCC, 0x02};
        CHECK(!d.decode(1, ByteView(shortb, sizeof shortb), &c, &err));
    }
}

}  // namespace

int main()
{
    test_canvas();
    test_planar();
    test_nscodec();
    test_clear();
    test_rlgr();
    test_idwt();
    test_ycbcr();
    test_progressive();
    return test::result();
}
