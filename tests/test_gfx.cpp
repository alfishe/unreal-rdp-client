// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "fake_server.h"
#include "proto/gfx.h"

using namespace urdpc;

static void test_split()
{
    Bytes data = fake::gfx_pdu(kGfxStartFrame, test::from_hex("01000000 05000000"));
    const Bytes e = fake::gfx_pdu(kGfxEndFrame, test::from_hex("05000000"));
    data.insert(data.end(), e.begin(), e.end());
    std::vector<GfxPdu> pdus;
    CHECK(split_gfx_pdus(data, &pdus));
    CHECK_EQ(pdus.size(), 2u);
    const auto s = parse_start_frame(pdus[0].body);
    CHECK(s && s->timestamp == 1 && s->frame_id == 5);
    const auto f = parse_end_frame(pdus[1].body);
    CHECK(f && f->frame_id == 5);
    // pduLength shorter than the header, or past the end
    CHECK(!split_gfx_pdus(test::from_hex("0b000000 04000000"), &pdus));
    CHECK(!split_gfx_pdus(test::from_hex("0b000000 10000000 00"), &pdus));
    CHECK(!split_gfx_pdus(test::from_hex("0b00"), &pdus));
}

static Bytes avc420_bitmap(const std::vector<GfxRect>& rects, ByteView h264)
{
    Writer w;
    w.u32le(static_cast<uint32_t>(rects.size()));
    for (const auto& r : rects) {
        w.u16le(r.left);
        w.u16le(r.top);
        w.u16le(r.right);
        w.u16le(r.bottom);
    }
    for (size_t i = 0; i < rects.size(); i++) {
        w.u8(22);
        w.u8(100);
    }
    w.bytes(h264);
    return w.take();
}

static void test_avc420()
{
    const Bytes h264 = test::from_hex("00000001 67 42");
    const Bytes bm = avc420_bitmap({{0, 0, 64, 64}, {64, 0, 128, 16}}, h264);
    const auto a = parse_avc420(bm);
    CHECK(a && a->regions.size() == 2 && a->regions[1].rect.right == 128 && a->regions[0].qp == 22);
    CHECK(a && Bytes(a->bitstream.begin(), a->bitstream.end()) == h264);
    // inverted rectangle
    CHECK(!parse_avc420(avc420_bitmap({{10, 0, 5, 5}}, h264)));
    // region count beyond the data
    CHECK(!parse_avc420(test::from_hex("ffffff7f 00")));
    for (size_t n = 0; n < bm.size() - h264.size(); n++)
        CHECK(!parse_avc420(ByteView(bm.data(), n)));
}

static void test_avc444()
{
    const Bytes s1 = avc420_bitmap({{0, 0, 16, 16}}, test::from_hex("00000001 65"));
    const Bytes s2 = avc420_bitmap({{0, 0, 16, 16}}, test::from_hex("00000001 41"));
    Writer w;
    w.u32le(static_cast<uint32_t>(s1.size()));  // LC = 0: both streams
    w.bytes(s1);
    w.bytes(s2);
    auto a = parse_avc444(w.data());
    CHECK(a && a->lc == 0 && a->stream2.has_value());
    Writer l;
    l.u32le(static_cast<uint32_t>(s1.size()) | 1u << 30);  // luma only
    l.bytes(s1);
    a = parse_avc444(l.data());
    CHECK(a && a->lc == 1 && !a->stream2);
    Writer bad;
    bad.u32le(3u << 30);
    bad.bytes(s1);
    CHECK(!parse_avc444(bad.data()));
}

static void test_surface_commands()
{
    const auto cs = parse_create_surface(test::from_hex("0100 8007 3804 20"));
    CHECK(cs && cs->surface == 1 && cs->width == 1920 && cs->height == 1080 && cs->pixel_format == 0x20);
    const auto m = parse_map_surface_to_output(test::from_hex("0100 0000 80070000 00000000"));
    CHECK(m && m->surface == 1 && m->x == 1920 && m->y == 0);
    const auto w = parse_wire_to_surface1(test::from_hex("0100 0b00 20 0000 0000 4000 4000 02000000 aabb"));
    CHECK(w && w->codec == kCodecAvc420 && w->dest.right == 64 && w->bitmap.size() == 2);
    const auto sf = parse_solid_fill(test::from_hex("0100 ff000000 0100 0000 0000 1000 1000"));
    CHECK(sf && sf->rects.size() == 1 && sf->rects[0].bottom == 16);
    CHECK(!parse_solid_fill(test::from_hex("0100 ff000000 0200 0000 0000 1000 1000")));
    const auto cc = parse_caps_confirm(test::from_hex("0107 0a00 04000000 20000000"));
    CHECK(cc && cc->version == kGfxCapVersion107 && cc->flags == kGfxCapsAvcDisabled);
}

static void test_reset_graphics()
{
    Writer w;
    w.u32le(3840);
    w.u32le(1080);
    w.u32le(2);
    for (int i = 0; i < 2; i++) {
        w.u32le(static_cast<uint32_t>(i * 1920));
        w.u32le(0);
        w.u32le(static_cast<uint32_t>(i * 1920 + 1919));
        w.u32le(1079);
        w.u32le(i == 0 ? 1 : 0);
    }
    w.zeros(340 - w.size());
    auto r = parse_reset_graphics(w.data());
    CHECK(r && r->width == 3840 && r->monitors.size() == 2 && r->monitors[1].left == 1920);
    Bytes bad = w.data();
    bad[8] = 17;  // more than 16 monitors
    CHECK(!parse_reset_graphics(bad));
}

static void test_client_pdus()
{
    CHECK_BYTES(gfx_frame_acknowledge(0, 7, 7), test::from_hex("0d00 0000 14000000 00000000 07000000 07000000"));
    const Bytes caps = gfx_caps_advertise({{kGfxCapVersion8, 0}, {kGfxCapVersion101, 0}});
    // 8.0 carries 4 bytes of flags, 10.1 carries 16 reserved bytes
    CHECK_BYTES(caps, test::from_hex("1200 0000 2e000000 0200"
                                     "04000800 04000000 00000000"
                                     "00010a00 10000000 00000000000000000000000000000000"));
    const auto d = default_gfx_caps(true);
    CHECK(!d.empty() && d.front().version == kGfxCapVersion107);
    bool has81 = false;
    for (const auto& c : d)
        if (c.version == kGfxCapVersion81)
            has81 = (c.flags & kGfxCapsAvc420Enabled) != 0;
    CHECK(has81);
    for (const auto& c : default_gfx_caps(false))
        CHECK(c.version < kGfxCapVersion10 ? !(c.flags & kGfxCapsAvc420Enabled)
                                           : (c.version == kGfxCapVersion101 || (c.flags & kGfxCapsAvcDisabled)));
}


static void test_points_and_rects()
{
    // empty rectangles are valid, inverted ones are not
    auto s = parse_surface_to_surface(test::from_hex("0100 0200 1000 2000 1000 2000 0200 0100 0200 0300 0400"));
    CHECK(s && s->rect.left == 16 && s->rect.bottom == 32 && s->points.size() == 2);
    if (s && s->points.size() == 2)
        CHECK(s->points[0].first == 1 && s->points[0].second == 2 && s->points[1].first == 3 &&
              s->points[1].second == 4);
    CHECK(!parse_surface_to_surface(test::from_hex("0100 0200 1100 0000 1000 1000 0000")));
    CHECK(!parse_surface_to_surface(test::from_hex("0100 0200 0000 1100 1000 1000 0000")));
    CHECK(!parse_surface_to_surface(test::from_hex("0100 0200 0000 0000 1000 1000 0200 0100 0200 0300")));
    CHECK(!parse_surface_to_surface(test::from_hex("0100 0200 0000 0000 1000")));
    // cache to surface with no points, and with too few
    auto c = parse_cache_to_surface(test::from_hex("0500 0100 0000"));
    CHECK(c && c->slot == 5 && c->surface == 1 && c->points.empty());
    CHECK(!parse_cache_to_surface(test::from_hex("0500 0100 0100 0100")));
    CHECK(!parse_cache_to_surface(test::from_hex("0500 0100")));
    // surface to cache: 64-bit key, low half first
    auto k = parse_surface_to_cache(test::from_hex("0100 08070605 04030201 0900 0000 0000 0100 0100"));
    CHECK(k && k->key == 0x0102030405060708ull && k->slot == 9 && k->rect.right == 1);
    CHECK(!parse_surface_to_cache(test::from_hex("0100 08070605 04030201 0900 0200 0000 0100 0100")));
    CHECK(!parse_surface_to_cache(test::from_hex("0100 08070605 04030201 0900 0000")));
    // solid fill: every rectangle read
    auto f = parse_solid_fill(test::from_hex("0100 ff000000 0200 0000 0000 1000 1000 2000 2000 3000 3000"));
    CHECK(f && f->rects.size() == 2 && f->rects[1].left == 32 && f->rects[1].bottom == 48);
    CHECK(!parse_solid_fill(test::from_hex("0100 ff000000 0200 0000 0000 1000 1000 2000 2000 3000")));
    // wire to surface 1 with an inverted rectangle
    CHECK(!parse_wire_to_surface1(test::from_hex("0100 0b00 20 4100 0000 4000 4000 00000000")));
}

static void test_limits()
{
    std::vector<GfxPdu> pdus;
    // a PDU with only the header is valid, shorter lengths are not
    CHECK(split_gfx_pdus(test::from_hex("0a00 0000 08000000"), &pdus) && pdus.size() == 1 && pdus[0].body.empty());
    CHECK(!split_gfx_pdus(test::from_hex("0a00 0000 07000000"), &pdus));
    // reset graphics with 16 monitors is the maximum
    Writer w;
    w.u32le(1920);
    w.u32le(1080);
    w.u32le(16);
    w.zeros(16 * 20);
    CHECK(parse_reset_graphics(w.data()) && parse_reset_graphics(w.data())->monitors.size() == 16);
    Bytes r = w.data();
    r[8] = 17;
    r.resize(r.size() + 20);
    CHECK(!parse_reset_graphics(r));
    CHECK(!parse_reset_graphics(test::from_hex("80070000 38040000")));
    // AVC420: region count exactly matching the data, with an empty bitstream
    auto a = parse_avc420(test::from_hex("01000000 0000 0000 1000 1000 16 64"));
    CHECK(a && a->regions.size() == 1 && a->regions[0].qp == 0x16 && a->regions[0].quality == 0x64 &&
          a->bitstream.empty());
    CHECK(!parse_avc420(test::from_hex("02000000 0000 0000 1000 1000 16 64 0000 0000 1000 10")));
    CHECK(!parse_avc420(test::from_hex("01000000 1100 0000 1000 1000 16 64")));
    CHECK(!parse_avc420(test::from_hex("010000")));
    // AVC444: LC 3 is reserved; a bad first stream fails
    const Bytes s1 = test::from_hex("01000000 0000 0000 1000 1000 16 64 aa");
    Writer g;
    g.u32le(static_cast<uint32_t>(s1.size()) | 1u << 30);
    g.bytes(s1);
    CHECK(parse_avc444(g.data()));
    Bytes l3 = g.data();
    l3[3] |= 0xC0;
    CHECK(!parse_avc444(l3));
    Bytes bad = g.data();
    bad[4] = 9;  // region count beyond the stream
    CHECK(!parse_avc444(bad));
    CHECK(!parse_avc444(test::from_hex("0500")));
    // caps confirm: the data must be there
    CHECK(!parse_caps_confirm(test::from_hex("0107 0a00 08000000 00000000")));
    auto cc = parse_caps_confirm(test::from_hex("0107 0a00 00000000"));
    CHECK(cc && cc->version == kGfxCapVersion107 && cc->flags == 0);
}

static void test_other_client_pdus()
{
    CHECK_BYTES(gfx_qoe_frame_acknowledge(7, 0x01020304, 5, 6),
                test::from_hex("1600 0000 14000000 07000000 04030201 0500 0600"));
    CHECK_BYTES(gfx_cache_import_offer_empty(), test::from_hex("1000 0000 0a000000 0000"));
    // the whole default list, newest first
    const auto on = default_gfx_caps(true);
    const auto off = default_gfx_caps(false);
    const uint32_t versions[] = {kGfxCapVersion107, kGfxCapVersion106, kGfxCapVersion105, kGfxCapVersion104,
                                 kGfxCapVersion103, kGfxCapVersion102, kGfxCapVersion101, kGfxCapVersion10,
                                 kGfxCapVersion81,  kGfxCapVersion8};
    CHECK(on.size() == 10 && off.size() == 10);
    // AVC420 only: 8.1 with AVC420, 8.0; AVC444 off without AVC changes nothing
    const auto only420 = default_gfx_caps(true, false);
    CHECK(only420.size() == 2 && only420[0].version == kGfxCapVersion81 && only420[0].flags == kGfxCapsAvc420Enabled &&
          only420[1].version == kGfxCapVersion8 && only420[1].flags == 0);
    const auto none = default_gfx_caps(false, false);
    CHECK(none.size() == off.size());
    for (size_t i = 0; i < none.size() && i < off.size(); i++)
        CHECK(none[i].version == off[i].version && none[i].flags == off[i].flags);
    for (size_t i = 0; i < 10 && i < on.size() && i < off.size(); i++) {
        CHECK(on[i].version == versions[i] && off[i].version == versions[i]);
        const bool v10 = versions[i] >= kGfxCapVersion10 && versions[i] != kGfxCapVersion101;
        CHECK_EQ(on[i].flags, versions[i] == kGfxCapVersion81 ? uint32_t{kGfxCapsAvc420Enabled} : 0u);
        CHECK_EQ(off[i].flags, v10 ? uint32_t{kGfxCapsAvcDisabled} : 0u);
    }
}

int main()
{
    test_split();
    test_avc420();
    test_avc444();
    test_surface_commands();
    test_reset_graphics();
    test_client_pdus();
    test_points_and_rects();
    test_limits();
    test_other_client_pdus();
    return test::result();
}
