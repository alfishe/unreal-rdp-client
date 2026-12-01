// SPDX-License-Identifier: GPL-3.0-or-later
#include <tuple>

#include "check.h"
#include "proto/fastpath.h"

using namespace urdpc;

static Bytes fp_pdu(const std::vector<Bytes>& updates)
{
    Writer body;
    for (const auto& u : updates)
        body.bytes(u);
    Writer w;
    w.u8(0);
    const size_t total = body.size() + 3;
    w.u16be(static_cast<uint16_t>(total | 0x8000));
    w.bytes(body.data());
    return w.take();
}

static Bytes update(uint8_t code, uint8_t frag, ByteView data)
{
    Writer w;
    w.u8(static_cast<uint8_t>(code | frag << 4));
    w.u16le(static_cast<uint16_t>(data.size()));
    w.bytes(data);
    return w.take();
}

static void test_single_and_fragmented()
{
    FastPathParser p;
    std::vector<FastPathUpdate> out;
    const Bytes pos = {10, 0, 20, 0};
    CHECK(p.parse(fp_pdu({update(kFpUpdatePtrPosition, 0, pos), update(kFpUpdatePtrNull, 0, {})}), &out));
    CHECK_EQ(out.size(), 2u);
    CHECK(out.size() == 2 && out[0].code == kFpUpdatePtrPosition && out[0].data.size() == 4);

    out.clear();
    const Bytes a = {1, 2}, b = {3}, c = {4, 5};
    CHECK(p.parse(fp_pdu({update(kFpUpdatePointer, 2, a)}), &out));
    CHECK(out.empty());
    CHECK(p.parse(fp_pdu({update(kFpUpdatePointer, 3, b)}), &out));
    CHECK(p.parse(fp_pdu({update(kFpUpdatePointer, 1, c)}), &out));
    CHECK(out.size() == 1 && Bytes(out[0].data.begin(), out[0].data.end()) == (Bytes{1, 2, 3, 4, 5}));

    // NEXT without FIRST
    FastPathParser q;
    out.clear();
    CHECK(!q.parse(fp_pdu({update(kFpUpdatePointer, 3, b)}), &out));
    // code change inside a fragmented update
    FastPathParser s;
    CHECK(s.parse(fp_pdu({update(kFpUpdatePointer, 2, a)}), &out));
    CHECK(!s.parse(fp_pdu({update(kFpUpdateColor, 1, c)}), &out));
    // encrypted flag
    Bytes enc = fp_pdu({update(kFpUpdatePtrNull, 0, {})});
    enc[0] |= 0x80;
    FastPathParser t;
    CHECK(!t.parse(enc, &out));
    // length mismatch
    Bytes bad = fp_pdu({update(kFpUpdatePtrNull, 0, {})});
    bad.push_back(0);
    CHECK(!t.parse(bad, &out));
}

static void test_pointer_32bpp_alpha()
{
    // 2x2, BGRA bottom-up rows: bottom row first
    Writer xr;
    xr.u32le(0xFF0000FF);  // bottom-left: opaque blue
    xr.u32le(0x00000000);  // bottom-right: transparent
    xr.u32le(0x80404040);  // top-left: half alpha, premultiplied grey
    xr.u32le(0xFFFFFFFF);  // top-right: white
    Writer w;
    w.u16le(32);    // xorBpp
    w.u16le(3);     // cache index
    w.u16le(1);
    w.u16le(1);
    w.u16le(2);
    w.u16le(2);
    w.u16le(4);     // and mask: 2 rows x 2 bytes
    w.u16le(16);
    w.bytes(xr.data());
    w.zeros(4);
    const auto p = parse_new_pointer(w.data());
    CHECK(p && p->cache_index == 3 && p->width == 2 && p->xor_bpp == 32);
    std::vector<uint8_t> bgra;
    CHECK(p && decode_pointer(*p, &bgra));
    // top-down output: first the top row
    CHECK_BYTES(bgra, test::from_hex("40404080 ffffffff ff0000ff 00000000"));
}

static void test_pointer_24bpp_and_mask()
{
    // 2x1, 24 bpp, row padded to 6 bytes (already even); and mask row padded to 2 bytes
    Writer w;
    w.u16le(0);
    w.u16le(0);
    w.u16le(0);
    w.u16le(2);
    w.u16le(1);
    w.u16le(2);  // and length
    w.u16le(6);  // xor length
    w.bytes(test::from_hex("ff0000 000000"));  // blue, black
    w.bytes(test::from_hex("4000"));           // second pixel transparent
    const auto p = parse_color_pointer(w.data(), 24);
    std::vector<uint8_t> bgra;
    CHECK(p && decode_pointer(*p, &bgra));
    CHECK_BYTES(bgra, test::from_hex("ff0000ff 00000000"));
}

static void test_pointer_bad_masks()
{
    PointerShape p;
    p.width = 16;
    p.height = 16;
    p.xor_bpp = 32;
    const Bytes small(10, 0);
    p.xor_mask = small;
    std::vector<uint8_t> out;
    CHECK(!decode_pointer(p, &out));
    p.xor_bpp = 8;
    CHECK(!decode_pointer(p, &out));
    p.width = 500;
    CHECK(!decode_pointer(p, &out));
    // regression (fuzz_fastpath): 65535x65535 allocated 17 GB before the size check
    p.width = 65535;
    p.height = 65535;
    p.xor_bpp = 32;
    out.assign(10, 1);
    CHECK(!decode_pointer(p, &out));
    CHECK(out.empty());
}

static void test_input_pdu()
{
    std::vector<InputEvent> ev(2);
    ev[0].kind = InputEvent::Kind::Scancode;
    ev[0].code = 0x1E;
    ev[0].flags = kKbdRelease;
    ev[1].kind = InputEvent::Kind::Mouse;
    ev[1].pointer_flags = kPtrMove;
    ev[1].x = 0x102;
    ev[1].y = 0x304;
    CHECK_BYTES(fastpath_input_pdu(ev), test::from_hex("08 0b 01 1e 20 0008 0201 0403"));

    std::vector<InputEvent> many(20);
    for (auto& e : many) {
        e.kind = InputEvent::Kind::Unicode;
        e.code = 0x41;
    }
    const Bytes b = fastpath_input_pdu(many);
    CHECK_EQ(b[0], 0);  // numEvents does not fit in 4 bits: own byte after the length
    CHECK_EQ(b[1], b.size());  // short length form
    CHECK_EQ(b[2], 20);
    CHECK_EQ(b.size(), 3 + 20 * 3u);
}


static Bytes color_pointer(uint16_t w, uint16_t h, const Bytes& xr, const Bytes& an)
{
    Writer p;
    p.u16le(5);  // cache index
    p.u16le(1);  // hot x
    p.u16le(2);  // hot y
    p.u16le(w);
    p.u16le(h);
    p.u16le(static_cast<uint16_t>(an.size()));
    p.u16le(static_cast<uint16_t>(xr.size()));
    p.bytes(xr);
    p.bytes(an);
    return p.take();
}

static Bytes decode(const Bytes& wire, uint16_t bpp)
{
    const auto p = parse_color_pointer(wire, bpp);
    std::vector<uint8_t> out;
    CHECK(p && decode_pointer(*p, &out));
    return Bytes(out.begin(), out.end());
}

// Monochrome: top-down rows, AND/XOR combinations ([MS-RDPBCGR] 2.2.9.1.1.4.4)
static void test_pointer_1bpp()
{
    // 10x2: rows of 2 bytes (10 bits padded to 16)
    const Bytes xr = test::from_hex("5080 0000");
    const Bytes an = test::from_hex("3f40 ffff");
    CHECK_BYTES(decode(color_pointer(10, 2, xr, an), 1),
                test::from_hex("000000ff ffffffff 00000000 000000ff 00000000 00000000 00000000 00000000"
                               "ffffffff 00000000"
                               "00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000"
                               "00000000 00000000"));
    // 17 pixels wide: 3 bytes per row, padded to 4
    const Bytes x17 = test::from_hex("00008000");
    const Bytes a17 = test::from_hex("ffff7f00");
    const Bytes out = decode(color_pointer(17, 1, x17, a17), 1);
    CHECK(out.size() == 17 * 4 && out[16 * 4] == 0xFF && out[16 * 4 + 3] == 0xFF && out[0] == 0 && out[3] == 0);
}

// 16 bpp is RGB555 like in FreeRDP, bottom-up, bit 15 ignored.
static void test_pointer_16bpp()
{
    // 3x2, rows of 6 bytes; data rows are bottom-up
    const Bytes xr = test::from_hex("017e 017e 017e"   // bottom row
                                    "017e 0080 1f00"); // top row
    const Bytes an = test::from_hex("0000 6000");
    CHECK_BYTES(decode(color_pointer(3, 2, xr, an), 16),
                test::from_hex("0883ffff 00000000 000000ff"
                               "0883ffff 0883ffff 0883ffff"));
    // channel extraction on all three channels
    const Bytes one = test::from_hex("ff7f 0000");  // white, padded to 4 bytes
    CHECK_BYTES(decode(color_pointer(1, 1, one, {}), 16), test::from_hex("ffffffff"));
    const Bytes red = test::from_hex("007c 0000");
    CHECK_BYTES(decode(color_pointer(1, 1, red, {}), 16), test::from_hex("0000ffff"));
    const Bytes green = test::from_hex("e003 0000");
    CHECK_BYTES(decode(color_pointer(1, 1, green, {}), 16), test::from_hex("00ff00ff"));
}

static void test_pointer_24bpp_rows()
{
    // 3x2: 9 bytes per row padded to 10, bottom-up
    const Bytes xr = test::from_hex("010203 040506 070809 00"
                                    "0a0b0c 0d0e0f 101112 00");
    CHECK_BYTES(decode(color_pointer(3, 2, xr, {}), 24),
                test::from_hex("0a0b0cff 0d0e0fff 101112ff 010203ff 040506ff 070809ff"));
}

static void test_pointer_32bpp_masks()
{
    // no alpha in the data: the AND mask decides
    const Bytes xr = test::from_hex("00000000 0a141e00 05050500");
    const Bytes an = test::from_hex("a000");  // pixels 0 and 2
    CHECK_BYTES(decode(color_pointer(3, 1, xr, an), 32), test::from_hex("00000000 0a141eff 000000ff"));
    // alpha in the data: kept, the AND mask ignored, zero alpha clears the colour
    const Bytes xa = test::from_hex("ffffff00 40404080 102030ff");
    CHECK_BYTES(decode(color_pointer(3, 1, xa, an), 32), test::from_hex("00000000 40404080 102030ff"));
    // alpha found only in the last pixel of the last data row still counts
    const Bytes xl = test::from_hex("10203000 10203000 10203000 10203001");
    CHECK_BYTES(decode(color_pointer(2, 2, xl, {}), 32), test::from_hex("00000000 10203001 00000000 00000000"));
}

static void test_pointer_parsers()
{
    const Bytes xr(4, 0x11), an(2, 0x22);
    // POINTER_NEW: xorBpp first
    Writer n;
    n.u16le(24);
    n.bytes(color_pointer(1, 1, xr, an));
    auto p = parse_new_pointer(n.data());
    CHECK(p && p->xor_bpp == 24 && p->cache_index == 5 && p->hot_x == 1 && p->hot_y == 2 && p->width == 1 &&
          p->height == 1 && p->xor_mask.size() == 4 && p->and_mask.size() == 2 && p->xor_mask[0] == 0x11 &&
          p->and_mask[0] == 0x22);
    CHECK(!parse_new_pointer(test::from_hex("18")));
    // LARGE_POINTER: 32-bit mask lengths
    Writer l;
    l.u16le(32);
    l.u16le(7);
    l.u16le(3);
    l.u16le(4);
    l.u16le(200);
    l.u16le(100);
    l.u32le(2);
    l.u32le(4);
    l.bytes(xr);
    l.bytes(an);
    p = parse_large_pointer(l.data());
    CHECK(p && p->xor_bpp == 32 && p->cache_index == 7 && p->hot_x == 3 && p->hot_y == 4 && p->width == 200 &&
          p->height == 100 && p->xor_mask.size() == 4 && p->and_mask.size() == 2 && p->and_mask[1] == 0x22);
    Bytes cut = l.data();
    cut.pop_back();
    CHECK(!parse_large_pointer(cut));
    Bytes c2 = color_pointer(1, 1, xr, an);
    c2.pop_back();
    CHECK(!parse_color_pointer(c2, 24));
    // empty shape
    PointerShape e;
    std::vector<uint8_t> out(3, 1);
    e.xor_bpp = 32;
    CHECK(decode_pointer(e, &out) && out.empty());
    // and mask present but short
    const Bytes x4(4, 0);
    const auto s = parse_color_pointer(color_pointer(1, 2, test::from_hex("00000000 00000000"), Bytes(2, 0)), 32);
    CHECK(s && !decode_pointer(*s, &out));
    (void)x4;
}

// Every input event type ([MS-RDPBCGR] 2.2.8.1.2.2).
static void test_input_events_all()
{
    std::vector<InputEvent> ev(6);
    ev[0].kind = InputEvent::Kind::Scancode;
    ev[0].code = 0x4B;
    ev[0].flags = kKbdExtended | kKbdRelease | 0xE0;  // bits above the 5-bit field are dropped
    ev[1].kind = InputEvent::Kind::Unicode;
    ev[1].code = 0x20AC;
    ev[1].flags = kKbdRelease | kKbdExtended;  // only RELEASE applies to Unicode
    ev[2].kind = InputEvent::Kind::MouseX;
    ev[2].pointer_flags = kPtrXDown | kPtrXButton2;
    ev[2].x = 1;
    ev[2].y = 2;
    ev[3].kind = InputEvent::Kind::Sync;
    ev[3].flags = 0x05 | 0x20;  // scroll + caps lock; out of field bits dropped
    ev[4].kind = InputEvent::Kind::QoeTimestamp;
    ev[4].timestamp = 0x01020304;
    ev[5].kind = InputEvent::Kind::Mouse;
    ev[5].pointer_flags = kPtrWheel | kPtrWheelNegative | 0x88;
    ev[5].x = 0xFFFF;
    ev[5].y = 0;
    CHECK_BYTES(fastpath_input_pdu(ev), test::from_hex("18 1b"
                                                       "03 4b"
                                                       "81 ac20"
                                                       "40 0280 0100 0200"
                                                       "65"
                                                       "c0 04030201"
                                                       "20 8803 ffff 0000"));
}

static void test_input_header_boundaries()
{
    auto pdu = [](size_t n) {
        std::vector<InputEvent> ev(n);
        for (auto& e : ev) {
            e.kind = InputEvent::Kind::Sync;
            e.flags = 0;
        }
        return fastpath_input_pdu(ev);
    };
    // 15 events: count in the header byte
    Bytes b = pdu(15);
    CHECK_EQ(b[0], 15 << 2);
    CHECK_EQ(b[1], 2 + 15);
    // 16 events: count in its own byte
    b = pdu(16);
    CHECK_EQ(b[0], 0);
    CHECK_EQ(b[1], 3 + 16);
    CHECK_EQ(b[2], 16);
    // total 0x7F: one-byte length; 0x80: two-byte length (which itself counts)
    b = pdu(124);  // 3 + 124 = 127
    CHECK_EQ(b.size(), 127u);
    CHECK_EQ(b[1], 127);
    b = pdu(125);  // 3 + 125 + 1 = 129
    CHECK_EQ(b.size(), 129u);
    CHECK_EQ(b[1], 0x80);
    CHECK_EQ(b[2], 129);
    CHECK_EQ(b[3], 125);
    CHECK(pdu(0) == (Bytes{0, 2}));
    b = pdu(126);  // 3 + 126 + 1 = 130: even, so bit 0 of the length is visible
    CHECK(b[1] == 0x80 && b[2] == 130);
}

static void test_fastpath_header_variants()
{
    std::vector<FastPathUpdate> out;
    // long length form for a short PDU is valid
    {
        FastPathParser p;
        CHECK(p.parse(test::from_hex("00 8006 050000"), &out) && out.size() == 1 && out[0].code == kFpUpdatePtrNull);
    }
    // compression flags present but no PACKET_COMPRESSED: accepted
    {
        FastPathParser p;
        out.clear();
        CHECK(p.parse(test::from_hex("00 06 85 00 0000"), &out) && out.size() == 1);
        CHECK(!p.parse(test::from_hex("00 06 85 20 0000"), &out));
    }
    // reserved action bits
    {
        FastPathParser p;
        CHECK(!p.parse(test::from_hex("01 05 050000"), &out));
        CHECK(!p.parse(test::from_hex("02 05 050000"), &out));
        CHECK(p.parse(test::from_hex("40 05 050000"), &out));  // secFlags bit 6 alone: fine
    }
    // fragment total beyond the limit
    {
        FastPathParser p(4);
        CHECK(p.parse(test::from_hex("00 07 2b0200 0102"), &out));
        CHECK(p.parse(test::from_hex("00 07 3b0200 0304"), &out));  // exactly 4
        FastPathParser q(4);
        CHECK(q.parse(test::from_hex("00 07 2b0200 0102"), &out));
        CHECK(!q.parse(test::from_hex("00 08 3b0300 030405"), &out));
    }
    // a fragmented update finished with LAST stays valid after the next parse
    {
        FastPathParser p;
        out.clear();
        CHECK(p.parse(test::from_hex("00 07 2b0200 0102"), &out));
        CHECK(p.parse(test::from_hex("00 07 1b0200 0304"), &out));
        CHECK(out.size() == 1 && out[0].data.size() == 4 && out[0].data[3] == 4);
        // SINGLE inside a fragmented update
        CHECK(p.parse(test::from_hex("00 07 2b0200 0102"), &out));
        CHECK(!p.parse(test::from_hex("00 05 050000"), &out));
        FastPathParser q;
        CHECK(q.parse(test::from_hex("00 07 2b0200 0102"), &out));
        CHECK(!q.parse(test::from_hex("00 07 2b0200 0102"), &out));  // FIRST twice
    }
}


static void test_parser_flags_more()
{
    std::vector<FastPathUpdate> out;
    FastPathParser p;
    CHECK(!p.parse(test::from_hex("80 05 050000"), &out));       // encrypted
    CHECK(!p.parse(test::from_hex("00 06 050000"), &out));       // length mismatch
    CHECK(!p.parse(test::from_hex("00 06 05 0200 aa"), &out));   // update beyond the PDU
    out.clear();
    CHECK(p.parse(test::from_hex("00 05 45 0000"), &out) && out.size() == 1);  // bit 6 alone: no flags byte
    CHECK(p.parse(test::from_hex("00 06 85 01 0000"), &out));   // compression type without PACKET_COMPRESSED
    // fragment limit counts the bytes already collected
    FastPathParser q(4);
    CHECK(q.parse(test::from_hex("00 08 2b0300 010203"), &out));
    CHECK(!q.parse(test::from_hex("00 07 1b0200 0405"), &out));
}

static void test_pointer_more()
{
    std::vector<uint8_t> out;
    PointerShape s;
    s.xor_bpp = 32;
    // size limits: 384 is the maximum on either axis
    for (auto [w, h, ok] : {std::tuple{384, 1, true}, {1, 384, true}, {385, 1, false}, {1, 385, false}}) {
        s.width = static_cast<uint16_t>(w);
        s.height = static_cast<uint16_t>(h);
        const Bytes x(static_cast<size_t>(w) * h * 4, 0);
        s.xor_mask = x;
        s.and_mask = {};
        CHECK_EQ(decode_pointer(s, &out), ok);
    }
    // empty shape with an unusable depth is still an empty success
    s.width = 0;
    s.height = 5;
    s.xor_bpp = 8;
    s.xor_mask = {};
    CHECK(decode_pointer(s, &out) && out.empty());
    // 1 bpp, 16 wide, two rows: row stride 2 bytes
    {
        const Bytes o = decode(color_pointer(16, 2, test::from_hex("0100 8000"), test::from_hex("0000 0000")), 1);
        // row 0: only pixel 7 white; row 1: only pixel 0 white
        CHECK(o[0] == 0 && o[7 * 4] == 0xFF && o[16 * 4] == 0xFF && o[16 * 4 + 7 * 4] == 0);
    }
    // 1 bpp, 17 wide: 3 bytes per row, padded to 4
    {
        const Bytes o = decode(color_pointer(17, 2, test::from_hex("00008000 80000000"), test::from_hex("00000000 00000000")), 1);
        CHECK(o.size() == 17 * 2 * 4 && o[16 * 4] == 0xFF && o[17 * 4] == 0xFF && o[17 * 4 + 16 * 4] == 0);
    }
    // 32 bpp, 16 wide, two rows with an AND mask: AND stride 2 bytes
    {
        Bytes xr;
        for (int i = 0; i < 32; i++)
            xr.insert(xr.end(), {0x10, 0x10, 0x10, 0x00});
        const Bytes o = decode(color_pointer(16, 2, xr, test::from_hex("8000 0001")), 32);
        // data rows are bottom-up: AND row 0 belongs to the bottom row
        CHECK(o.size() == 128);
        if (o.size() == 128) {
            CHECK(o[0] == 0x10 && o[3] == 0xFF);                    // top left
            CHECK(o[15 * 4] == 0 && o[15 * 4 + 3] == 0xFF);         // top right: inverted, shown black
            CHECK(o[16 * 4] == 0 && o[16 * 4 + 3] == 0xFF);         // bottom left: inverted
            CHECK(o[16 * 4 + 7 * 4] == 0x10 && o[31 * 4] == 0x10);  // the rest untouched
        }
    }
    // alpha only in the very first pixel counts
    CHECK_BYTES(decode(color_pointer(2, 1, test::from_hex("10203040 10203000"), {}), 32),
                test::from_hex("10203040 00000000"));
    // AND bit over a colour with only green set: inverted, not transparent
    CHECK_BYTES(decode(color_pointer(1, 1, test::from_hex("00010000"), test::from_hex("8000")), 32),
                test::from_hex("000000ff"));
}

int main()
{
    test_single_and_fragmented();
    test_pointer_32bpp_alpha();
    test_pointer_24bpp_and_mask();
    test_pointer_bad_masks();
    test_input_pdu();
    test_pointer_1bpp();
    test_pointer_16bpp();
    test_pointer_24bpp_rows();
    test_pointer_32bpp_masks();
    test_pointer_parsers();
    test_input_events_all();
    test_input_header_boundaries();
    test_fastpath_header_variants();
    test_parser_flags_more();
    test_pointer_more();
    return test::result();
}
