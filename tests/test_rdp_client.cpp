// SPDX-License-Identifier: GPL-3.0-or-later
// Drives the client state machine through a full connection against a
// scripted server, feeding bytes whole or one at a time.
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

#include "proto/refresh_channel.h"
#include "proto/vsync_channel.h"
#include "check.h"
#include "client/rdp_client.h"
#include "fake_credssp.h"
#include "fake_server.h"

using namespace urdpc;

namespace {

constexpr uint16_t kUser = 1007;
constexpr uint16_t kIo = 1003;
constexpr uint16_t kDrdynvc = 1004;
constexpr uint32_t kShare = 0x103EA;
constexpr uint8_t kGfxId = 3;

struct Events : ClientEvents
{
    bool active = false;
    uint16_t width = 0;
    uint16_t height = 0;
    GfxCapSet caps;
    std::vector<uint32_t> ended;
    bool auto_ack = true;
    std::vector<std::string> logs;
    std::vector<std::string> calls;  // graphics callbacks, one line each
    std::vector<PointerEvent> pointers;
    void on_log(const std::string& m) override { logs.push_back(m); }
    void on_active(uint16_t w, uint16_t h) override
    {
        active = true;
        width = w;
        height = h;
    }
    void on_gfx_caps(const GfxCapSet& c) override { caps = c; }
    bool on_end_frame(uint32_t id) override
    {
        ended.push_back(id);
        return auto_ack;
    }
    void call(const std::string& c) { calls.push_back(c); }
    static std::string n(uint64_t v) { return std::to_string(v); }
    void on_reset_graphics(const GfxResetGraphics& v) override
    {
        call("reset " + n(v.width) + "x" + n(v.height) + " " + n(v.monitors.size()));
    }
    void on_create_surface(const GfxCreateSurface& v) override
    {
        call("create " + n(v.surface) + " " + n(v.width) + "x" + n(v.height));
    }
    void on_delete_surface(uint16_t v) override { call("delete " + n(v)); }
    void on_map_surface(const GfxMapSurfaceToOutput& v) override
    {
        call("map " + n(v.surface) + " " + n(v.x) + "," + n(v.y));
    }
    void on_map_surface_scaled(const GfxMapSurfaceToScaledOutput& v) override
    {
        call("map-scaled " + n(v.surface) + " " + n(v.target_width) + "x" + n(v.target_height));
    }
    void on_start_frame(const GfxFrameMarker& v) override { call("start " + n(v.frame_id)); }
    void on_wire_to_surface1(const GfxWireToSurface1& v) override
    {
        call("wts1 " + n(v.surface) + " " + n(v.codec) + " " + n(v.bitmap.size()));
    }
    void on_wire_to_surface2(const GfxWireToSurface2& v) override
    {
        call("wts2 " + n(v.surface) + " " + n(v.context) + " " + n(v.bitmap.size()));
    }
    void on_delete_encoding_context(uint16_t s, uint32_t c) override { call("del-ctx " + n(s) + " " + n(c)); }
    void on_solid_fill(const GfxSolidFill& v) override { call("fill " + n(v.surface) + " " + n(v.rects.size())); }
    void on_surface_to_surface(const GfxSurfaceToSurface& v) override
    {
        call("s2s " + n(v.src) + ">" + n(v.dst) + " " + n(v.points.size()));
    }
    void on_surface_to_cache(const GfxSurfaceToCache& v) override
    {
        call("s2c " + n(v.surface) + " " + n(v.slot) + " " + n(v.key));
    }
    void on_cache_to_surface(const GfxCacheToSurface& v) override
    {
        call("c2s " + n(v.slot) + ">" + n(v.surface) + " " + n(v.points.size()));
    }
    void on_evict_cache_entry(uint16_t v) override { call("evict " + n(v)); }
    void on_pointer(const PointerEvent& p) override { pointers.push_back(p); }
    std::vector<DispCaps> disp;
    void on_display_control(const DispCaps& c) override { disp.push_back(c); }
};

struct Harness
{
    Events ev;
    RdpClient client;
    bool bytewise;

    explicit Harness(bool byte_by_byte, ClientConfig cfg = {})
        : client(cfg, &ev), bytewise(byte_by_byte)
    {
    }

    bool feed(ByteView b)
    {
        if (!bytewise)
            return client.receive(b);
        for (size_t i = 0; i < b.size(); i++)
            if (!client.receive(b.subspan(i, 1)))
                return false;
        return true;
    }
    std::vector<Bytes> out() { return fake::frames(client.take_output()); }

    bool feed_io(ByteView pdu) { return feed(fake::send_data_indication(kIo, pdu)); }
    bool feed_dvc(ByteView msg) { return feed(fake::send_data_indication(kDrdynvc, fake::channel_message(msg))); }
    bool feed_gfx(const std::vector<Bytes>& pdus)
    {
        Writer m;
        m.u8(0x30);  // DATA, 1-byte channel id
        m.u8(kGfxId);
        m.u8(0xE0);  // ZGFX single segment
        m.u8(0x04);  // not compressed
        for (const auto& p : pdus)
            m.bytes(p);
        return feed_dvc(m.data());
    }

    // Messages the client sent on drdynvc, as DVC PDUs.
    std::vector<Bytes> dvc_out()
    {
        std::vector<Bytes> r;
        for (const auto& f : out()) {
            const auto sd = fake::parse_send_data_request(f);
            if (!sd || sd->channel != kDrdynvc)
                continue;
            const auto p = fake::channel_payload(sd->data);
            if (p)
                r.push_back(*p);
        }
        return r;
    }

    void connect(const fake::ServerBlocks& sb = {}, bool finish = true, uint16_t w = 1280, uint16_t h = 720)
    {
        client.start();
        auto o = out();
        CHECK_EQ(o.size(), 1u);
        CHECK(o.size() == 1 && o[0][5] == 0xE0);  // connection request
        CHECK(feed(fake::connection_confirm(kProtocolSsl)));
        CHECK(client.wants_tls());
        client.tls_established();
        o = out();
        CHECK(o.size() == 1 && o[0].size() > 300);  // MCS connect initial
        CHECK(feed(urdpc::x224_data(fake::connect_response_payload(fake::server_blocks(sb)))));
        CHECK(client.state() == RdpClient::State::WaitAttachUser);
        CHECK_EQ(out().size(), 2u);  // erect domain + attach user
        CHECK(feed(fake::attach_user_confirm(kUser)));
        std::vector<uint16_t> join = {kUser, sb.io};
        join.insert(join.end(), sb.channels.begin(), sb.channels.end());
        for (uint16_t ch : join) {
            o = out();
            CHECK(o.size() == 1 && o[0] == urdpc::x224_data(mcs_channel_join_request(kUser, ch)));
            CHECK(feed(fake::channel_join_confirm(kUser, ch)));
        }
        o = out();
        CHECK(o.size() == 1);  // client info
        CHECK(client.state() == RdpClient::State::WaitLicense);
        CHECK(feed_io(fake::license_valid_client()));
        CHECK(feed_io(fake::demand_active(kShare, w, h)));
        o = out();
        CHECK_EQ(o.size(), 5u);  // confirm active, synchronize, 2x control, font list
        CHECK(client.state() == RdpClient::State::Finalizing);
        if (!finish)
            return;
        CHECK(feed_io(fake::font_map(kShare)));
        CHECK(client.state() == RdpClient::State::Active);
        CHECK(ev.active);
    }

    void open_gfx()
    {
        CHECK(feed_dvc(test::from_hex("50000200 0000 0000 0000 0000")));
        auto d = dvc_out();
        CHECK(d.size() == 1 && d[0] == test::from_hex("50000200"));
        Writer create;
        create.u8(0x10);
        create.u8(kGfxId);
        create.bytes(kGfxChannelName, std::strlen(kGfxChannelName) + 1);
        CHECK(feed_dvc(create.data()));
        d = dvc_out();
        CHECK_EQ(d.size(), 2u);  // create response, caps advertise
        if (d.size() == 2) {
            CHECK(d[0] == test::from_hex("10 03 00000000"));
            CHECK(d[1][0] == 0x30 && d[1][1] == kGfxId && d[1][2] == kGfxCapsAdvertise);
        }
        CHECK(feed_gfx({fake::gfx_pdu(kGfxCapsConfirm, test::from_hex("0107 0a00 04000000 00000000"))}));
        CHECK(ev.caps.version == kGfxCapVersion107);
    }
};

void test_full_connection(bool bytewise)
{
    Harness h(bytewise);
    h.connect();
    h.open_gfx();
    // one frame: start, end -> one acknowledgement with the frame id
    CHECK(h.feed_gfx({fake::gfx_pdu(kGfxStartFrame, test::from_hex("00000000 2a000000")),
                      fake::gfx_pdu(kGfxEndFrame, test::from_hex("2a000000"))}));
    CHECK(h.ev.ended == std::vector<uint32_t>{42});
    const auto d = h.dvc_out();
    CHECK(d.size() == 1);
    if (d.size() == 1) {
        const Bytes want = gfx_frame_acknowledge(0, 42, 1);
        CHECK(Bytes(d[0].begin() + 2, d[0].end()) == want);
    }
    CHECK_EQ(h.client.frames_decoded(), 1u);
}

void test_manual_ack()
{
    Harness h(false);
    h.ev.auto_ack = false;
    h.connect();
    h.open_gfx();
    CHECK(h.feed_gfx({fake::gfx_pdu(kGfxStartFrame, test::from_hex("00000000 01000000")),
                      fake::gfx_pdu(kGfxEndFrame, test::from_hex("01000000"))}));
    CHECK(h.dvc_out().empty());
    h.client.ack_frame(1, 2);
    const auto d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) == gfx_frame_acknowledge(2, 1, 1));
    h.client.suspend_frame_acks();
    const auto s = h.dvc_out();
    CHECK(s.size() == 1 &&
          Bytes(s[0].begin() + 2, s[0].end()) == gfx_frame_acknowledge(kSuspendFrameAcknowledgement, 0, 1));
}

void test_refusals()
{
    {
        Harness h(false);
        h.client.start();
        h.out();
        CHECK(!h.feed(fake::connection_confirm(kProtocolRdp)));  // no TLS: refused
        CHECK(h.client.state() == RdpClient::State::Failed);
    }
    {
        Harness h(false);
        h.client.start();
        h.out();
        h.feed(fake::connection_confirm(kProtocolSsl));
        h.client.tls_established();
        h.out();
        fake::ServerBlocks sb;
        sb.encryption_method = 1;
        sb.encryption_level = 1;
        CHECK(!h.feed(urdpc::x224_data(fake::connect_response_payload(fake::server_blocks(sb)))));
    }
    {
        Harness h(false);
        h.connect();
        h.open_gfx();
        // compressed ZGFX with a match into empty history
        Writer m;
        m.u8(0x30);
        m.u8(kGfxId);
        m.bytes(test::from_hex("e0 24 88 00"));
        CHECK(!h.feed_dvc(m.data()));
    }
    {
        // fast-path before activation
        Harness h(false);
        h.client.start();
        CHECK(!h.feed(test::from_hex("0003 00")));
    }
    {
        // disconnect provider ultimatum closes cleanly
        Harness h(false);
        h.connect();
        CHECK(!h.feed(urdpc::x224_data(test::from_hex("2180"))));
        CHECK(h.client.state() == RdpClient::State::Closed);
    }
}

// Garbage after a valid connection never crashes and leaves a defined state.
void test_garbage_after_active()
{
    for (uint32_t seed = 1; seed < 200; seed++) {
        Harness h(false);
        h.connect();
        h.open_gfx();
        Bytes g = test::random_bytes(64 + seed, seed);
        g[0] = seed % 2 ? 0x03 : 0x00;
        h.client.receive(g);
        CHECK(h.client.state() == RdpClient::State::Active || h.client.state() == RdpClient::State::Failed ||
              h.client.state() == RdpClient::State::Closed);
    }
}


bool has_log(const Events& ev, const std::string& part)
{
    for (const auto& l : ev.logs)
        if (l.find(part) != std::string::npos)
            return true;
    return false;
}

// One fast-path output PDU with a single update.
Bytes fp_update(uint8_t code, ByteView data)
{
    const size_t total = 1 + 2 + 3 + data.size();
    Writer w;
    w.u8(0);
    w.u16be(static_cast<uint16_t>(total | 0x8000));
    w.u8(code);
    w.u16le(static_cast<uint16_t>(data.size()));
    w.bytes(data);
    return w.take();
}

Bytes slow_pointer(uint16_t type, ByteView data)
{
    Writer w;
    w.u16le(type);
    w.u16le(0);
    w.bytes(data);
    return fake::share_data(kShare, kData2Pointer, w.data());
}

// TS_COLORPOINTERATTRIBUTE body, 24 bpp
Bytes color_pointer(uint16_t index, uint16_t w, uint16_t h, uint16_t hx, uint16_t hy, uint8_t fill)
{
    const size_t stride = (w * 3u + 1) & ~1u;
    const size_t and_stride = ((w + 15) / 16) * 2u;
    Writer p;
    p.u16le(index);
    p.u16le(hx);
    p.u16le(hy);
    p.u16le(w);
    p.u16le(h);
    p.u16le(static_cast<uint16_t>(and_stride * h));
    p.u16le(static_cast<uint16_t>(stride * h));
    p.bytes(Bytes(stride * h, fill));
    p.bytes(Bytes(and_stride * h, 0));
    return p.take();
}

Bytes new_pointer(uint16_t index, uint8_t fill)
{
    Writer p;
    p.u16le(24);
    p.bytes(color_pointer(index, 2, 2, 0, 0, fill));
    return p.take();
}

void test_pointers()
{
    Harness h(false);
    h.connect();
    auto& p = h.ev.pointers;
    // fast path: hidden, default, position
    CHECK(h.feed(fp_update(kFpUpdatePtrNull, {})));
    CHECK(h.feed(fp_update(kFpUpdatePtrDefault, {})));
    CHECK(h.feed(fp_update(kFpUpdatePtrPosition, test::from_hex("0a00 1400"))));
    CHECK(h.feed(fp_update(kFpUpdatePtrPosition, test::from_hex("0a00 14"))));  // short: dropped
    CHECK_EQ(p.size(), 3u);
    if (p.size() == 3) {
        CHECK(p[0].kind == PointerEvent::Kind::Hidden);
        CHECK(p[1].kind == PointerEvent::Kind::Default);
        CHECK(p[2].kind == PointerEvent::Kind::Position && p[2].x == 10 && p[2].y == 20);
    }
    // colour pointer: the hot spot is clamped into the shape
    p.clear();
    CHECK(h.feed(fp_update(kFpUpdateColor, color_pointer(5, 2, 3, 7, 9, 0x40))));
    CHECK(h.feed(fp_update(kFpUpdateColor, color_pointer(6, 4, 4, 2, 1, 0x40))));
    CHECK(h.feed(fp_update(kFpUpdateColor, color_pointer(7, 0, 0, 3, 3, 0x40))));
    CHECK_EQ(p.size(), 3u);
    if (p.size() == 3) {
        CHECK(p[0].kind == PointerEvent::Kind::Shape && p[0].width == 2 && p[0].height == 3);
        CHECK(p[0].hot_x == 1 && p[0].hot_y == 2);
        CHECK(p[0].bgra.size() == 2 * 3 * 4 && p[0].bgra[0] == 0x40 && p[0].bgra[3] == 0xFF);
        CHECK(p[1].hot_x == 2 && p[1].hot_y == 1);
        CHECK(p[2].hot_x == 0 && p[2].hot_y == 0 && p[2].bgra.empty());
    }
    // cached: replays the shape; unknown index logged
    p.clear();
    CHECK(h.feed(fp_update(kFpUpdateCached, test::from_hex("0500"))));
    CHECK(h.feed(fp_update(kFpUpdateCached, test::from_hex("6300"))));
    CHECK(h.feed(fp_update(kFpUpdateCached, test::from_hex("05"))));
    CHECK(p.size() == 1 && p[0].kind == PointerEvent::Kind::Shape && p[0].width == 2 && p[0].hot_y == 2);
    CHECK(has_log(h.ev, "cached pointer 99 unknown"));
    // malformed shape: ignored, the session goes on
    p.clear();
    Bytes bad = color_pointer(8, 2, 2, 0, 0, 1);
    bad.pop_back();
    CHECK(h.feed(fp_update(kFpUpdateColor, bad)));
    CHECK(p.empty() && has_log(h.ev, "malformed pointer shape"));
    // new and large pointers
    CHECK(h.feed(fp_update(kFpUpdatePointer, new_pointer(9, 0x11))));
    Writer l;
    l.u16le(32);
    l.u16le(10);
    l.u16le(0);
    l.u16le(0);
    l.u16le(1);
    l.u16le(1);
    l.u32le(2);
    l.u32le(4);
    l.bytes(test::from_hex("01020300 0000"));
    CHECK(h.feed(fp_update(kFpUpdateLargePointer, l.data())));
    CHECK(p.size() == 2 && p[0].bgra[0] == 0x11 && p[1].width == 1 && p[1].bgra.size() == 4);
    CHECK(h.client.state() == RdpClient::State::Active);
}

void test_pointer_cache_limit()
{
    Harness h(false);
    h.connect();
    auto& p = h.ev.pointers;
    for (uint16_t i = 0; i < 64; i++)
        CHECK(h.feed(fp_update(kFpUpdatePointer, new_pointer(i, static_cast<uint8_t>(i)))));
    CHECK(h.feed(fp_update(kFpUpdatePointer, new_pointer(100, 0xAA))));  // cache full: shown, not kept
    CHECK(h.feed(fp_update(kFpUpdatePointer, new_pointer(3, 0xBB))));    // replacing is fine
    p.clear();
    CHECK(h.feed(fp_update(kFpUpdateCached, test::from_hex("6400"))));
    CHECK(h.feed(fp_update(kFpUpdateCached, test::from_hex("0300"))));
    CHECK(h.feed(fp_update(kFpUpdateCached, test::from_hex("3f00"))));
    CHECK(p.size() == 2 && p[0].bgra[0] == 0xBB && p[1].bgra[0] == 63);
}

void test_slow_path_pointers()
{
    Harness h(false);
    h.connect();
    auto& p = h.ev.pointers;
    CHECK(h.feed_io(slow_pointer(1, test::from_hex("00000000"))));  // SYSPTR_NULL
    CHECK(h.feed_io(slow_pointer(1, test::from_hex("007f0000"))));  // SYSPTR_DEFAULT
    CHECK(h.feed_io(slow_pointer(3, test::from_hex("0300 0400"))));
    CHECK(h.feed_io(slow_pointer(6, color_pointer(1, 2, 2, 0, 0, 0x20))));
    CHECK(h.feed_io(slow_pointer(8, new_pointer(2, 0x30))));
    CHECK(h.feed_io(slow_pointer(7, test::from_hex("0100"))));
    Writer l;
    l.u16le(32);
    l.u16le(4);
    l.zeros(4);
    l.u16le(1);
    l.u16le(1);
    l.u32le(2);
    l.u32le(4);
    l.bytes(test::from_hex("05060700 0000"));
    CHECK(h.feed_io(slow_pointer(9, l.data())));
    CHECK(h.feed_io(slow_pointer(5, test::from_hex("0000"))));  // unknown type: ignored
    CHECK_EQ(p.size(), 7u);
    if (p.size() == 7) {
        CHECK(p[0].kind == PointerEvent::Kind::Hidden);
        CHECK(p[1].kind == PointerEvent::Kind::Default);
        CHECK(p[2].kind == PointerEvent::Kind::Position && p[2].x == 3 && p[2].y == 4);
        CHECK(p[3].kind == PointerEvent::Kind::Shape && p[3].bgra[0] == 0x20);
        CHECK(p[4].bgra[0] == 0x30);
        CHECK(p[5].bgra[0] == 0x20);
        CHECK(p[6].width == 1 && p[6].bgra[0] == 5);
    }
    CHECK(h.client.state() == RdpClient::State::Active);
    {
        Harness g(false);
        g.connect();
        CHECK(!g.feed_io(slow_pointer(1, test::from_hex("0000"))));
        CHECK(has_log(g.ev, "malformed system pointer"));
    }
    {
        Harness g(false);
        g.connect();
        CHECK(!g.feed_io(fake::share_data(kShare, kData2Pointer, test::from_hex("0100"))));
        CHECK(has_log(g.ev, "malformed pointer PDU"));
    }
}

struct GfxCase
{
    uint16_t cmd;
    const char* body;
    const char* call;
};

void test_gfx_dispatch()
{
    const GfxCase cases[] = {
        {kGfxResetGraphics, "00050000 d0020000 01000000 00000000 00000000 ff040000 cf020000 01000000",
         "reset 1280x720 1"},
        {kGfxCreateSurface, "0100 8007 3804 20", "create 1 1920x1080"},
        {kGfxDeleteSurface, "0200", "delete 2"},
        {kGfxMapSurfaceToOutput, "0100 0000 10000000 20000000", "map 1 16,32"},
        {kGfxMapSurfaceToScaledOutput, "0100 0000 10000000 20000000 00050000 d0020000", "map-scaled 1 1280x720"},
        {kGfxStartFrame, "00000000 07000000", "start 7"},
        {kGfxWireToSurface1, "0100 0b00 20 0000 0000 4000 4000 02000000 aabb", "wts1 1 11 2"},
        {kGfxWireToSurface2, "0100 0900 05000000 20 03000000 aabbcc", "wts2 1 5 3"},
        {kGfxDeleteEncodingContext, "0100 05000000", "del-ctx 1 5"},
        {kGfxSolidFill, "0100 ff000000 0100 0000 0000 1000 1000", "fill 1 1"},
        {kGfxSurfaceToSurface, "0100 0200 0000 0000 1000 1000 0100 2000 2000", "s2s 1>2 1"},
        {kGfxSurfaceToCache, "0100 01000000 02000000 0300 0000 0000 1000 1000", "s2c 1 3 8589934593"},
        {kGfxCacheToSurface, "0300 0100 0200 1000 1000 2000 2000", "c2s 3>1 2"},
        {kGfxEvictCacheEntry, "0300", "evict 3"},
    };
    for (const auto& c : cases) {
        {
            Harness h(false);
            h.connect();
            h.open_gfx();
            CHECK(h.feed_gfx({fake::gfx_pdu(c.cmd, test::from_hex(c.body))}));
            if (!(h.ev.calls.size() == 1 && h.ev.calls[0] == c.call)) {
                std::fprintf(stderr, "gfx 0x%02x: want \"%s\", got %zu call(s) %s\n", c.cmd, c.call,
                             h.ev.calls.size(), h.ev.calls.empty() ? "" : h.ev.calls[0].c_str());
                CHECK(false);
            }
            CHECK(h.client.state() == RdpClient::State::Active);
        }
        {
            // one byte short: the pipeline fails and nothing is reported
            Harness h(false);
            h.connect();
            h.open_gfx();
            Bytes b = test::from_hex(c.body);
            b.pop_back();
            CHECK(!h.feed_gfx({fake::gfx_pdu(c.cmd, b)}));
            CHECK(h.ev.calls.empty());
            CHECK(h.client.state() == RdpClient::State::Failed);
        }
    }
    // short caps confirm and end frame fail too
    for (uint16_t cmd : {kGfxCapsConfirm, kGfxEndFrame}) {
        Harness h(false);
        h.connect();
        h.open_gfx();
        CHECK(!h.feed_gfx({fake::gfx_pdu(cmd, test::from_hex("0100"))}));
    }
    // PDUs for features we do not use, and unknown ones, are skipped
    {
        Harness h(false);
        h.connect();
        h.open_gfx();
        CHECK(h.feed_gfx({fake::gfx_pdu(kGfxCacheImportReply, test::from_hex("0000")),
                          fake::gfx_pdu(kGfxMapSurfaceToWindow, {}), fake::gfx_pdu(kGfxMapSurfaceToScaledWindow, {}),
                          fake::gfx_pdu(0x77, {}), fake::gfx_pdu(kGfxDeleteSurface, test::from_hex("0400"))}));
        CHECK(h.ev.calls == std::vector<std::string>{"delete 4"});
        CHECK(has_log(h.ev, "ignored graphics PDU 119"));
    }
}

void test_suspend_and_resume_acks()
{
    Harness h(false);
    h.client.suspend_frame_acks();  // nothing open yet: no-op
    h.client.ack_frame(1);
    CHECK(h.out().empty());
    h.connect();
    h.open_gfx();
    auto frame = [&](uint32_t id) {
        Writer e;
        e.u32le(id);
        return h.feed_gfx({fake::gfx_pdu(kGfxEndFrame, e.data())});
    };
    h.client.suspend_frame_acks();
    h.client.suspend_frame_acks();  // once only
    auto d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) ==
                               gfx_frame_acknowledge(kSuspendFrameAcknowledgement, 0, 0));
    CHECK(frame(1));
    CHECK(h.dvc_out().empty());  // not acknowledged while suspended
    h.client.ack_frame(1);       // resumes
    d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) == gfx_frame_acknowledge(0, 1, 1));
    CHECK(frame(2));
    d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) == gfx_frame_acknowledge(0, 2, 2));
}

// A frame decoded after End Frame (the session's finishing thread):
// ack_decoded() acknowledges it as returning true from on_end_frame() would,
// and not while acknowledgements are suspended (it does not resume them,
// as ack_frame() does)
void test_ack_decoded()
{
    Harness h(false);
    h.connect();
    h.open_gfx();
    h.ev.auto_ack = false;
    auto frame = [&](uint32_t id) {
        Writer e;
        e.u32le(id);
        return h.feed_gfx({fake::gfx_pdu(kGfxEndFrame, e.data())});
    };
    CHECK(frame(1));
    CHECK(h.dvc_out().empty());  // not yet decoded
    h.client.ack_decoded(1);
    auto d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) == gfx_frame_acknowledge(0, 1, 1));
    h.client.suspend_frame_acks();
    h.dvc_out();
    CHECK(frame(2));
    h.client.ack_decoded(2);
    CHECK(h.dvc_out().empty());  // suspended: not acknowledged, not resumed
    CHECK(frame(3));
    h.client.ack_decoded(3);
    CHECK(h.dvc_out().empty());
}

// totalFramesDecoded counts the frames decoded, not the End Frames taken:
// with frames ended ahead of the decoding it must not run ahead of the
// acknowledgements (Windows 10 failed its graphics pipeline, error info
// 0x112F, when the client decoded more slowly than End Frames came)
void test_total_decoded_follows_decoding()
{
    Harness h(false);
    h.connect();
    h.open_gfx();
    h.ev.auto_ack = false;
    auto frame = [&](uint32_t id) {
        Writer e;
        e.u32le(id);
        return h.feed_gfx({fake::gfx_pdu(kGfxEndFrame, e.data())});
    };
    CHECK(frame(1));
    CHECK(frame(2));
    CHECK(frame(3));
    CHECK_EQ(h.client.frames_decoded(), 0u);
    h.client.ack_decoded(1);
    auto d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) == gfx_frame_acknowledge(0, 1, 1));
    // decoded while suspended: counted, not acknowledged
    h.client.suspend_frame_acks();
    d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) ==
                               gfx_frame_acknowledge(kSuspendFrameAcknowledgement, 0, 1));
    h.client.ack_decoded(2);
    CHECK(h.dvc_out().empty());
    CHECK_EQ(h.client.frames_decoded(), 2u);
    // acknowledged when shown (ack_on_present): the same count
    h.client.ack_frame(3);
    d = h.dvc_out();
    CHECK(d.size() == 1 && Bytes(d[0].begin() + 2, d[0].end()) == gfx_frame_acknowledge(0, 3, 3));
}

// RDPGFX QoE frame acknowledgements: when Start Frame was taken, Start to
// End Frame, End Frame to on screen; only for the versions that allow them
void test_qoe()
{
    uint64_t t = 0;
    auto make = [&](uint32_t version, bool qoe = true) {
        ClientConfig cfg;
        cfg.qoe = qoe;
        cfg.now_ms = [&t] { return t; };
        auto h = std::make_unique<Harness>(false, cfg);
        h->connect();
        h->open_gfx();
        if (version) {
            Writer c;
            c.u32le(version);
            c.u32le(4);
            c.u32le(0);
            CHECK(h->feed_gfx({fake::gfx_pdu(kGfxCapsConfirm, c.data())}));
        }
        return h;
    };
    auto start = [](Harness& h, uint32_t id) {
        Writer b;
        b.u32le(0);
        b.u32le(id);
        return h.feed_gfx({fake::gfx_pdu(kGfxStartFrame, b.data())});
    };
    auto end = [](Harness& h, uint32_t id) {
        Writer b;
        b.u32le(id);
        return h.feed_gfx({fake::gfx_pdu(kGfxEndFrame, b.data())});
    };
    auto body = [](const Bytes& d) { return Bytes(d.begin() + 2, d.end()); };

    {
        // the values, after the frame's acknowledgement
        auto h = make(kGfxCapVersion107);
        CHECK(h->client.qoe_active());
        t = 1000;
        CHECK(start(*h, 5));
        t = 1012;
        CHECK(end(*h, 5));
        auto d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_frame_acknowledge(0, 5, 1));
        h->client.frame_rendered(5, 1030);
        d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_qoe_frame_acknowledge(5, 1000, 12, 18));
        h->client.frame_rendered(5, 1040);  // once
        CHECK(h->dvc_out().empty());
        h->client.frame_rendered(77, 1040);  // never seen
        CHECK(h->dvc_out().empty());
    }
    {
        // no graphics pipeline yet
        ClientConfig cfg;
        Harness h(false, cfg);
        h.connect();
        CHECK(!h.client.qoe_active());
        h.client.frame_rendered(1, 1);
        CHECK(h.dvc_out().empty());
    }
    // the versions: 10 and 10.2 to 10.7 only
    for (const uint32_t v : std::initializer_list<uint32_t>{kGfxCapVersion10, kGfxCapVersion102, kGfxCapVersion103, kGfxCapVersion104,
                             kGfxCapVersion105, kGfxCapVersion106, kGfxCapVersion107}) {
        auto h = make(v);
        CHECK(h->client.qoe_active());
    }
    for (const uint32_t v : std::initializer_list<uint32_t>{kGfxCapVersion8, kGfxCapVersion81, kGfxCapVersion101, 0x000A0800u, 0x000B0000u}) {
        auto h = make(v);
        CHECK(!h->client.qoe_active());
        t = 10;
        CHECK(start(*h, 1));
        CHECK(end(*h, 1));
        (void)h->dvc_out();
        h->client.frame_rendered(1, 20);
        CHECK(h->dvc_out().empty());
    }
    {
        // switched off
        auto h = make(kGfxCapVersion107, false);
        CHECK(!h->client.qoe_active());
        CHECK(start(*h, 1));
        CHECK(end(*h, 1));
        (void)h->dvc_out();
        h->client.frame_rendered(1, 20);
        CHECK(h->dvc_out().empty());
    }
    {
        // frames replaced before they were shown get none; not ended: none
        auto h = make(kGfxCapVersion107);
        t = 100;
        for (uint32_t id = 1; id <= 3; id++)
            CHECK(start(*h, id) && end(*h, id));
        CHECK(start(*h, 4));
        (void)h->dvc_out();
        h->client.frame_rendered(4, 200);  // not ended yet
        CHECK(h->dvc_out().empty());
        h->client.frame_rendered(2, 200);
        auto d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_qoe_frame_acknowledge(2, 100, 0, 100));
        h->client.frame_rendered(1, 210);  // replaced by 2
        CHECK(h->dvc_out().empty());
        h->client.frame_rendered(3, 210);
        CHECK(h->dvc_out().size() == 1);
    }
    {
        // over 65 s, a clock going back: 0; the timestamp wraps at 32 bits
        auto h = make(kGfxCapVersion107);
        t = (1ull << 32) + 7;
        CHECK(start(*h, 1));
        t += 70000;
        CHECK(end(*h, 1));
        (void)h->dvc_out();
        h->client.frame_rendered(1, t - 5);
        auto d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_qoe_frame_acknowledge(1, 7, 0, 0));
        t = 500;
        CHECK(start(*h, 2));
        t = 565535;
        CHECK(end(*h, 2));
        (void)h->dvc_out();
        h->client.frame_rendered(2, t + 65535);
        d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_qoe_frame_acknowledge(2, 500, 0, 65535));
    }
    {
        // a bounded number waits: the oldest go
        auto h = make(kGfxCapVersion107);
        for (uint32_t id = 1; id <= 70; id++)
            CHECK(start(*h, id) && end(*h, id));
        (void)h->dvc_out();
        h->client.frame_rendered(6, 1);
        CHECK(h->dvc_out().empty());
        h->client.frame_rendered(7, 1);
        CHECK(h->dvc_out().size() == 1);
        h->client.frame_rendered(70, 1);
        CHECK(h->dvc_out().size() == 1);
    }
    {
        // frames that overlap: each End Frame finds its own Start Frame
        auto h = make(kGfxCapVersion107);
        t = 100;
        CHECK(start(*h, 1));
        t = 110;
        CHECK(start(*h, 2));
        t = 130;
        CHECK(end(*h, 1));
        t = 150;
        CHECK(end(*h, 2));
        (void)h->dvc_out();
        h->client.frame_rendered(1, 160);
        auto d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_qoe_frame_acknowledge(1, 100, 30, 30));
        h->client.frame_rendered(2, 170);
        d = h->dvc_out();
        CHECK(d.size() == 1 && body(d[0]) == gfx_qoe_frame_acknowledge(2, 110, 40, 20));
    }
    {
        // the channel closed: none; opened again: none until confirmed
        auto h = make(kGfxCapVersion107);
        CHECK(start(*h, 1) && end(*h, 1));
        Writer close;
        close.u8(0x40);
        close.u8(kGfxId);
        CHECK(h->feed_dvc(close.data()));
        CHECK(!h->client.qoe_active());
        (void)h->dvc_out();
        h->client.frame_rendered(1, 1);
        CHECK(h->dvc_out().empty());
        Writer create;
        create.u8(0x10);
        create.u8(kGfxId);
        create.bytes(kGfxChannelName, std::strlen(kGfxChannelName) + 1);
        CHECK(h->feed_dvc(create.data()));
        CHECK(!h->client.qoe_active());
        (void)h->dvc_out();
        h->client.frame_rendered(1, 1);
        CHECK(h->dvc_out().empty());
    }
    {
        // a new caps confirm forgets the frames
        auto h = make(kGfxCapVersion107);
        CHECK(start(*h, 1) && end(*h, 1));
        Writer c;
        c.u32le(kGfxCapVersion107);
        c.u32le(4);
        c.u32le(0);
        CHECK(h->feed_gfx({fake::gfx_pdu(kGfxCapsConfirm, c.data())}));
        (void)h->dvc_out();
        h->client.frame_rendered(1, 1);
        CHECK(h->dvc_out().empty());
    }
}

void test_dynamic_channels()
{
    Harness h(false);
    h.connect();
    h.open_gfx();
    auto create = [&](uint8_t id, const char* name) {
        Writer c;
        c.u8(0x10);
        c.u8(id);
        c.bytes(name, std::strlen(name) + 1);
        return h.feed_dvc(c.data());
    };
    // a second graphics channel and unknown channels are refused
    CHECK(create(4, kGfxChannelName));
    CHECK(create(5, "Other"));
    auto d = h.dvc_out();
    CHECK(d.size() == 2 && d[0].size() == 6 && d[0][1] == 4 && d[0][2] != 0 && d[1][1] == 5 && d[1][2] != 0);
    CHECK(has_log(h.ev, "refused dynamic channel Other"));
    // data and close for another channel leave the pipeline alone
    CHECK(h.feed_dvc(test::from_hex("30 05 ffff")));
    CHECK(h.feed_dvc(test::from_hex("40 05")));
    h.dvc_out();
    CHECK(h.feed_gfx({fake::gfx_pdu(kGfxEndFrame, test::from_hex("01000000"))}));
    CHECK_EQ(h.dvc_out().size(), 1u);
    // closing the pipeline: later data is ignored, a new one can open
    CHECK(h.feed_dvc(test::from_hex("40 03")));
    h.dvc_out();
    CHECK(h.feed_gfx({fake::gfx_pdu(kGfxEndFrame, test::from_hex("02000000"))}));
    CHECK(h.ev.ended.size() == 1 && h.dvc_out().empty());
    h.client.ack_frame(9);
    h.client.suspend_frame_acks();
    CHECK(h.dvc_out().empty());
    CHECK(create(6, kGfxChannelName));
    d = h.dvc_out();
    CHECK(d.size() == 2 && d[0] == test::from_hex("10 06 00000000") && d[1][1] == 6 && d[1][2] == kGfxCapsAdvertise);
    CHECK(h.client.state() == RdpClient::State::Active);
}

// The channel PDU header's flags: FIRST and LAST only. The channels are
// declared without CHANNEL_OPTION_SHOW_PROTOCOL; with CHANNEL_FLAG_SHOW_PROTOCOL
// on its PDUs Windows passed the header to drdynvc as data and ignored every
// dynamic channel message (no graphics, a black session).
void test_channel_pdu_flags()
{
    Harness h(false);
    h.connect();
    CHECK(h.feed_dvc(test::from_hex("50000200 0000 0000 0000 0000")));  // DVC caps: the client answers
    const auto frames = h.out();
    CHECK_EQ(frames.size(), 1u);
    for (const auto& f : frames) {
        const auto sd = fake::parse_send_data_request(f);
        CHECK(sd && sd->channel == kDrdynvc && sd->data.size() >= 8);
        if (!sd || sd->data.size() < 8)
            continue;
        Reader r(sd->data);
        CHECK_EQ(r.u32le(), sd->data.size() - 8);
        CHECK_EQ(r.u32le(), 0x03u);  // CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST
    }
}

void test_static_channels()
{
    {
        // data on a channel we did not ask for is ignored
        Harness h(false);
        fake::ServerBlocks sb;
        sb.channels = {1004, 1005};
        h.connect(sb);
        CHECK(h.feed(fake::send_data_indication(1005, fake::channel_message(test::from_hex("50000200")))));
        CHECK(h.out().empty() && h.client.state() == RdpClient::State::Active);
    }
    {
        // no drdynvc at all: channel 0 is not it
        Harness h(false);
        fake::ServerBlocks sb;
        sb.channels = {};
        h.connect(sb);
        CHECK(h.feed(fake::send_data_indication(0, fake::channel_message(test::from_hex("50000200")))));
        CHECK(h.out().empty() && h.client.state() == RdpClient::State::Active);
    }
}

// the refresh asked for: one more static channel, "urhz" and the rate,
// joined like the others and never used; none without it, none out of range
void test_refresh_channel()
{
    CHECK(urdpc::refresh_channel_name(60) == "urhz60");
    CHECK(urdpc::refresh_channel_name(999) == "urhz999");
    CHECK(urdpc::refresh_channel_name(1) == "urhz1");
    CHECK(urdpc::refresh_channel_name(0).empty());
    CHECK(urdpc::refresh_channel_name(1000).empty());
    auto initial_has = [](uint32_t hz, const char* name) {
        ClientConfig cfg;
        cfg.refresh_hz = hz;
        Harness h(false, cfg);
        h.client.start();
        (void)h.out();
        h.feed(fake::connection_confirm(kProtocolSsl));
        h.client.tls_established();
        const auto o = h.out();
        if (o.size() != 1)
            return false;
        const std::string all(o[0].begin(), o[0].end());
        return all.find(std::string(name) + '\0') != std::string::npos;
    };
    CHECK(initial_has(144, "urhz144"));
    CHECK(initial_has(144, "urvsync"));
    CHECK(!initial_has(0, "urvsync"));
    CHECK(!initial_has(0, "urhz"));
    CHECK(!initial_has(1000, "urhz"));
    // with it the connection runs as before: one more channel to join
    ClientConfig cfg;
    cfg.refresh_hz = 60;
    Harness h(false, cfg);
    fake::ServerBlocks sb;
    sb.channels = {1004, 1005};
    h.connect(sb);
    CHECK(h.client.state() == RdpClient::State::Active);
}

// no channel names a quality profile (the server has none; --quality only
// changes what is offered, app/quality.h): the initial request names no
// "urq" channel
void test_no_quality_channel()
{
    ClientConfig cfg;
    Harness h(false, cfg);
    h.client.start();
    (void)h.out();
    h.feed(fake::connection_confirm(kProtocolSsl));
    h.client.tls_established();
    const auto o = h.out();
    CHECK(o.size() == 1);
    if (o.size() == 1) {
        const std::string all(o[0].begin(), o[0].end());
        CHECK(all.find("urq") == std::string::npos);
    }
}

// with the refresh: "urvsync" too; a shift goes there only once the server
// said hello on it (a standard server gives every channel asked for an id)
void test_vsync_channel()
{
    CHECK(urdpc::vsync_shift_message(-2500) == test::from_hex("010000003cf6ffff"));
    const Bytes m = urdpc::vsync_shift_message(1234);
    CHECK(urdpc::parse_vsync_shift(m.data(), m.size()) == 1234);
    CHECK(!urdpc::parse_vsync_shift(m.data(), 7));
    const Bytes v2 = test::from_hex("0200000000000000");
    CHECK(!urdpc::parse_vsync_shift(v2.data(), v2.size()));

    ClientConfig cfg;
    cfg.refresh_hz = 60;
    cfg.clipboard = false;
    Harness h(false, cfg);
    fake::ServerBlocks sb;
    sb.channels = {1004, 1005, 1006};  // drdynvc, urhz60, urvsync
    h.connect(sb);
    CHECK(h.client.state() == RdpClient::State::Active);
    auto sent_on = [&](uint16_t ch) {
        std::vector<Bytes> got;
        for (const Bytes& f : h.out())
            if (auto s = fake::parse_send_data_request(f); s && s->channel == ch)
                if (auto p = fake::channel_payload(s->data))
                    got.push_back(*p);
        return got;
    };
    h.client.send_vsync_shift(-2500);
    CHECK(sent_on(1006).empty());  // no hello yet
    CHECK(!h.client.vsync_ready());
    const Bytes bad = test::from_hex("09000000");
    CHECK(h.feed(fake::send_data_indication(1006, fake::channel_message(bad))));
    CHECK(!h.client.vsync_ready());
    CHECK(h.feed(fake::send_data_indication(1006, fake::channel_message(urdpc::vsync_shift_message(0)))));
    CHECK(h.client.vsync_ready());
    h.client.send_vsync_shift(-2500);
    const auto got = sent_on(1006);
    CHECK(got.size() == 1 && got[0] == urdpc::vsync_shift_message(-2500));
    CHECK_EQ(h.client.vsync_shifts_sent(), 1u);
    // no refresh asked: no channel, nothing sent
    Harness plain(false);
    plain.connect();
    plain.client.send_vsync_shift(100);
    CHECK_EQ(plain.client.vsync_shifts_sent(), 0u);
}

// with sound: device redirection's channel too, before "rdpsnd" (Windows
// sends sound only then; regression: a Windows session had none), and the
// server's announce on it answered there; without sound neither
void test_rdpdr_with_sound()
{
    auto names = [](bool audio) {
        ClientConfig cfg;
        cfg.audio = audio;
        Harness h(false, cfg);
        h.client.start();
        (void)h.out();
        h.feed(fake::connection_confirm(kProtocolSsl));
        h.client.tls_established();
        const auto o = h.out();
        return o.size() == 1 ? std::string(o[0].begin(), o[0].end()) : std::string();
    };
    const std::string with = names(true), without = names(false);
    CHECK(with.find(std::string("rdpdr") + '\0') != std::string::npos);
    CHECK(with.find("rdpdr") < with.find("rdpsnd"));
    CHECK(without.find("rdpdr") == std::string::npos && without.find("rdpsnd") == std::string::npos);

    ClientConfig cfg;
    cfg.audio = true;
    Harness h(false, cfg);
    fake::ServerBlocks sb;
    sb.channels = {1004, 1005, 1006, 1007};  // drdynvc, rdpdr, rdpsnd, cliprdr
    h.connect(sb);
    CHECK(h.client.state() == RdpClient::State::Active);
    CHECK(h.feed(fake::send_data_indication(1005, fake::channel_message(test::from_hex("72446e4901000c0002000000")))));
    std::vector<Bytes> got;
    for (const Bytes& f : h.out())
        if (auto sd = fake::parse_send_data_request(f); sd && sd->channel == 1005)
            if (auto p = fake::channel_payload(sd->data))
                got.push_back(*p);
    CHECK(got.size() == 2 && got[0] == test::from_hex("7244434301000c0002000000"));
    // a broken message: the channel goes quiet, the connection stays
    CHECK(h.feed(fake::send_data_indication(1005, fake::channel_message(test::from_hex("7244")))));
    CHECK(h.client.state() == RdpClient::State::Active);
}

void test_share_data_types()
{
    Harness h(false);
    h.connect();
    for (int t : std::initializer_list<int>{kData2Synchronize, kData2Control, kData2SaveSessionInfo,
                                            kData2SetKeyboardIndicators, kData2StatusInfo, kData2MonitorLayout,
                                            kData2ShutdownDenied, 99})
        CHECK(h.feed_io(fake::share_data(kShare, static_cast<uint8_t>(t), test::from_hex("00000000"))));
    CHECK(has_log(h.ev, "ignored share data PDU type 99"));
    CHECK(h.feed_io(fake::share_control(0x9, test::from_hex("00000000"))));
    CHECK(has_log(h.ev, "ignored share control PDU type 9"));
    // compression type bits without PACKET_COMPRESSED are fine
    Bytes c = fake::share_data(kShare, kData2Synchronize, test::from_hex("01000000"));
    c[15] = 0x01;
    CHECK(h.feed_io(c));
    CHECK(h.client.state() == RdpClient::State::Active);
    // error info is reported, and again with the disconnect
    CHECK(h.feed_io(fake::share_data(kShare, kData2SetErrorInfo, test::from_hex("3412ab00"))));
    CHECK(has_log(h.ev, "server error info 0x00ab1234"));
    CHECK(!h.feed(urdpc::x224_data(test::from_hex("2180"))));
    CHECK(has_log(h.ev, "error info 0x00ab1234)"));
    {
        // logged off on the server: said so, and a clean close
        Harness g(false);
        g.connect();
        CHECK(g.feed_io(fake::share_data(kShare, kData2SetErrorInfo, test::from_hex("0c000000"))));
        CHECK(has_log(g.ev, "server error info 0x0000000c (the user logged off on the server)"));
        CHECK(!g.feed(urdpc::x224_data(test::from_hex("2180"))));
        CHECK(g.client.state() == RdpClient::State::Closed);
        CHECK(g.client.server_error_info() == 0x0000000C);
    }
    {
        Harness g(false);
        g.connect();
        c[15] = 0x20;
        CHECK(!g.feed_io(c));
        CHECK(g.client.error().find("compressed share data") != std::string::npos);
    }
    {
        Harness g(false);
        g.connect();
        CHECK(!g.feed_io(fake::share_control(kPduServerRedirect, test::from_hex("00000000"))));
    }
}

void test_input_and_output_control()
{
    Harness h(false);
    std::vector<InputEvent> ev(300);
    for (auto& e : ev)
        e.kind = InputEvent::Kind::Sync;
    h.client.send_input(ev);  // not active: dropped
    h.client.refresh(100, 50);
    h.client.set_output(false);
    CHECK(h.client.take_output().empty());
    h.connect();
    h.client.send_input({});
    CHECK(h.client.take_output().empty());
    h.client.send_input(ev);
    const Bytes o = h.client.take_output();
    // 255 events, then 45
    CHECK_EQ(o.size(), 259u + 48u);
    if (o.size() == 307) {
        CHECK(o[0] == 0 && o[1] == 0x81 && o[2] == 0x03 && o[3] == 255);
        CHECK(o[259] == 0 && o[260] == 48 && o[261] == 45);
    }
    auto share_sent = [&](const Bytes& want) {
        const auto f = h.out();
        const auto sd = f.size() == 1 ? fake::parse_send_data_request(f[0]) : std::nullopt;
        return sd && sd->channel == kIo && Bytes(sd->data.begin(), sd->data.end()) == want;
    };
    h.client.refresh(0, 50);
    h.client.refresh(100, 0);
    CHECK(h.out().empty());
    h.client.refresh(100, 50);
    CHECK(share_sent(refresh_rect_pdu(kShare, kUser, 0, 0, 99, 49)));
    h.client.set_output(false);
    CHECK(share_sent(suppress_output_pdu(kShare, kUser, false, 1280, 720)));
}

void test_receive_buffering()
{
    Harness h(false);
    h.connect();
    // several frames in one read, the last one split
    Bytes a = fp_update(kFpUpdatePtrPosition, test::from_hex("0100 0100"));
    Bytes b = fp_update(kFpUpdatePtrPosition, test::from_hex("0200 0200"));
    Bytes all = a;
    all.insert(all.end(), b.begin(), b.end());
    all.insert(all.end(), a.begin(), a.begin() + 4);
    CHECK(h.feed(all));
    CHECK_EQ(h.ev.pointers.size(), 2u);
    CHECK(h.feed(ByteView(a).subspan(4)));
    CHECK(h.ev.pointers.size() == 3 && h.ev.pointers[2].x == 1);
    // more than 64 KiB consumed with a partial frame left over
    h.ev.pointers.clear();
    Bytes big;
    for (uint16_t i = 0; i < 7000; i++) {
        Writer pos;
        pos.u16le(i);
        pos.u16le(0);
        const Bytes f = fp_update(kFpUpdatePtrPosition, pos.data());
        big.insert(big.end(), f.begin(), f.end());
    }
    big.insert(big.end(), b.begin(), b.begin() + 3);
    CHECK(h.feed(big));
    CHECK(h.feed(ByteView(b).subspan(3)));
    CHECK(h.feed(a));
    CHECK_EQ(h.ev.pointers.size(), 7002u);
    if (h.ev.pointers.size() == 7002)
        CHECK(h.ev.pointers[6999].x == 6999 && h.ev.pointers[7000].x == 2 && h.ev.pointers[7001].x == 1);
    // after a failure nothing more is accepted
    CHECK(!h.feed(test::from_hex("0005 ffff ff")));
    CHECK(!h.feed(a));
    CHECK(h.ev.pointers.size() == 7002);
}

void test_fastpath_states()
{
    {
        // finalizing: fast-path is allowed already
        Harness h(false);
        h.connect({}, false);
        CHECK(h.feed(fp_update(kFpUpdatePtrPosition, test::from_hex("0100 0100"))));
        CHECK_EQ(h.ev.pointers.size(), 1u);
    }
    {
        // after deactivate all: allowed while waiting for reactivation
        Harness h(false);
        h.connect();
        CHECK(h.feed_io(fake::share_control(kPduDeactivateAll, test::from_hex("ea030100 0100 00"))));
        CHECK(h.client.state() == RdpClient::State::WaitDemandActive);
        CHECK(h.feed(fp_update(kFpUpdatePtrPosition, test::from_hex("0100 0100"))));
        CHECK_EQ(h.ev.pointers.size(), 1u);
        CHECK(h.feed(fp_update(kFpUpdateSynchronize, {})));
        CHECK(h.feed(fp_update(kFpUpdateSurfCmds, {})));
        CHECK(has_log(h.ev, "ignored fast-path update 4"));
        // reactivation with only one dimension keeps the size
        CHECK(h.feed_io(fake::demand_active(kShare, 1024, 0)));
        h.out();
        CHECK(h.feed_io(fake::font_map(kShare)));
        CHECK(h.ev.width == 1280 && h.ev.height == 720);
    }
    {
        Harness h(false);
        h.connect({}, true, 0, 768);
        CHECK(h.ev.width == 1920 && h.ev.height == 1080);
    }
    {
        Harness h(false);
        h.client.start();
        h.out();
        h.feed(fake::connection_confirm(kProtocolSsl));
        h.client.tls_established();
        CHECK(!h.feed(fp_update(kFpUpdatePtrNull, {})));
    }
}

void test_x224_disconnect()
{
    // Disconnect Request, with and without the reference fields; the class
    // nibble is ignored
    for (const char* dr : {"03000006 0180", "0300000b 06800000 000000", "0300000b 06810000 000000"}) {
        Harness h(false);
        h.connect();
        CHECK(!h.feed(test::from_hex(dr)));
        CHECK(h.client.state() == RdpClient::State::Closed);
        CHECK(has_log(h.ev, "X.224 disconnect"));
    }
    // other TPDUs fail
    for (const char* t : {"0300000b 06e00000 000000", "0300000b 06700000 000000", "03000005 00"}) {
        Harness h(false);
        h.connect();
        CHECK(!h.feed(test::from_hex(t)));
        CHECK(h.client.state() == RdpClient::State::Failed);
    }
}

void test_connection_errors()
{
    auto upto_response = [](Harness& h) {
        h.client.start();
        h.out();
        h.feed(fake::connection_confirm(kProtocolSsl));
        h.client.tls_established();
        h.out();
    };
    for (int which = 0; which < 2; which++) {
        Harness h(false);
        upto_response(h);
        fake::ServerBlocks sb;
        (which ? sb.encryption_level : sb.encryption_method) = 2;
        CHECK(!h.feed(urdpc::x224_data(fake::connect_response_payload(fake::server_blocks(sb)))));
        CHECK(h.client.error().find("standard security") != std::string::npos);
    }
    {
        // drdynvc is found by name even with more server channels than requested
        Harness h(false);
        fake::ServerBlocks sb;
        sb.channels = {1004, 1009};
        h.connect(sb);
        h.open_gfx();
    }
    auto upto_join = [&](Harness& h) {
        upto_response(h);
        h.feed(urdpc::x224_data(fake::connect_response_payload(fake::server_blocks({}))));
        h.out();
    };
    {
        Harness h(false);
        upto_join(h);
        CHECK(!h.feed(fake::channel_join_confirm(kUser, kUser)));  // before attach user
        CHECK(h.client.error().find("unexpected channel join") != std::string::npos);
    }
    {
        Harness h(false);
        upto_join(h);
        h.feed(fake::attach_user_confirm(kUser));
        CHECK(!h.feed(fake::channel_join_confirm(kUser, kIo)));  // wrong order
        CHECK(h.client.error().find("refused for 1007") != std::string::npos);
    }
    {
        Harness h(false);
        upto_join(h);
        h.feed(fake::attach_user_confirm(kUser));
        CHECK(!h.feed(fake::channel_join_confirm(kUser, kUser, 1)));
    }
    {
        // a join confirm after all channels are joined
        Harness h(false);
        h.connect();
        CHECK(!h.feed(fake::channel_join_confirm(kUser, kIo)));
    }
}

void test_trace()
{
    ClientConfig cfg;
    cfg.trace = true;
    Harness h(false, cfg);
    h.connect();
    h.client.take_output();
    const size_t n = h.ev.logs.size();
    h.client.take_output();  // empty: no line
    CHECK_EQ(h.ev.logs.size(), n);
    CHECK(h.feed(test::from_hex("00 05 06 0000")));
    CHECK(h.ev.logs.back() == "<< 5: 00 05 06 00 00");
    h.client.send_input({InputEvent{}});
    h.client.take_output();
    CHECK(h.ev.logs.back() == ">> 4: 04 04 00 00");
    // 256 bytes are shown whole, longer frames cut
    for (size_t len : {256u, 257u}) {
        Writer f;
        f.u8(0);
        f.u16be(static_cast<uint16_t>(len | 0x8000));
        f.u8(kFpUpdateSynchronize);
        f.u16le(static_cast<uint16_t>(len - 6));
        f.bytes(Bytes(len - 7, 0xA5));
        f.u8(0x5A);
        CHECK(h.feed(f.data()));
        const std::string& l = h.ev.logs.back();
        const std::string head = "<< " + std::to_string(len) + ": 00 " + (len == 256 ? "81 00" : "81 01") + " 03";
        CHECK(l.compare(0, head.size(), head) == 0);
        CHECK_EQ(l.size(), head.size() - 12 + 256 * 3 + (len == 256 ? 0 : 4));
        CHECK(len == 256 ? l.substr(l.size() - 3) == " 5a" : l.substr(l.size() - 7) == " a5 ...");
    }
    // no trace: no lines
    Harness q(false);
    q.connect();
    for (const auto& l : q.ev.logs)
        CHECK(l.compare(0, 3, "<< ") != 0 && l.compare(0, 3, ">> ") != 0);
}


void test_more_edges()
{
    {
        // a drdynvc message in two static channel chunks
        Harness h(false);
        h.connect();
        const Bytes caps = test::from_hex("50000200 0000 0000 0000 0000");
        Writer a, b;
        a.u32le(static_cast<uint32_t>(caps.size()));
        a.u32le(0x01);  // FIRST
        a.bytes(ByteView(caps).subspan(0, 4));
        b.u32le(static_cast<uint32_t>(caps.size()));
        b.u32le(0x02);  // LAST
        b.bytes(ByteView(caps).subspan(4));
        CHECK(h.feed(fake::send_data_indication(kDrdynvc, a.data())));
        CHECK(h.dvc_out().empty());
        CHECK(h.feed(fake::send_data_indication(kDrdynvc, b.data())));
        const auto d = h.dvc_out();
        CHECK(d.size() == 1 && d[0] == test::from_hex("50000200"));
        CHECK(has_log(h.ev, "session active 1280x720"));
    }
    {
        // a graphics PDU with a length below its header
        Harness h(false);
        h.connect();
        h.open_gfx();
        CHECK(!h.feed_gfx({test::from_hex("0a00 0000 04000000")}));
        CHECK(h.client.state() == RdpClient::State::Failed);
    }
    {
        // exactly 255 input events: one PDU
        Harness h(false);
        h.connect();
        std::vector<InputEvent> ev(255);
        for (auto& e : ev)
            e.kind = InputEvent::Kind::Sync;
        h.client.send_input(ev);
        CHECK_EQ(h.client.take_output().size(), 259u);
    }
    {
        // nothing is accepted once closed
        Harness h(false);
        h.connect();
        CHECK(!h.feed(urdpc::x224_data(test::from_hex("2180"))));
        CHECK(!h.feed(fp_update(kFpUpdatePtrNull, {})));
        CHECK(h.ev.pointers.empty() && h.client.state() == RdpClient::State::Closed);
    }
    {
        Harness h(false);
        h.connect();
        CHECK(h.feed_io(fake::share_control(kPduDeactivateAll, test::from_hex("ea030100 0100 00"))));
        CHECK(has_log(h.ev, "deactivate all"));
    }
}

}  // namespace

static bool contains(ByteView hay, ByteView needle)
{
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

void test_display_control()
{
    ClientConfig cfg;
    cfg.desktop_scale = 150;
    cfg.device_scale = 140;
    Harness h(false, cfg);
    h.connect();
    h.open_gfx();
    // nothing to talk to yet
    CHECK(!h.client.can_change_layout());
    CHECK(!h.client.request_size(1024, 768));
    CHECK(h.dvc_out().empty());
    Writer c;
    c.u8(0x10);
    c.u8(7);
    c.bytes(kDispChannelName, std::strlen(kDispChannelName) + 1);
    CHECK(h.feed_dvc(c.data()));
    auto d = h.dvc_out();
    CHECK(d.size() == 1 && d[0] == test::from_hex("10 07 00000000"));
    // open, but no capabilities yet
    CHECK(!h.client.request_size(1024, 768));
    CHECK(h.dvc_out().empty());
    // unknown and malformed messages are ignored, the channel stays
    CHECK(h.feed_dvc(test::from_hex("30 07 02000000 10000000 28000000 00000000")));
    CHECK(h.feed_dvc(test::from_hex("30 07 0500")));
    CHECK(has_log(h.ev, "ignored display control message of 16 bytes"));
    CHECK(h.ev.disp.empty() && !h.client.can_change_layout());
    // capabilities: one monitor up to 2048 x 2048
    CHECK(h.feed_dvc(test::from_hex("30 07 05000000 14000000 01000000 00080000 00080000")));
    CHECK(h.ev.disp.size() == 1 && h.ev.disp[0].max_monitors == 1 && h.ev.disp[0].max_area_factor_a == 2048);
    CHECK(h.client.can_change_layout());
    CHECK(has_log(h.ev, "display control: up to 1 monitor(s), 2048x2048"));
    // a resize: one primary monitor, odd width made even, scale from the config
    CHECK(h.client.request_size(1025, 777));
    d = h.dvc_out();
    DispMonitor m;
    m.flags = kDispMonitorPrimary;
    m.width = 1024;
    m.height = 777;
    m.desktop_scale = 150;
    m.device_scale = 140;
    Bytes want = {0x30, 7};
    const Bytes pdu = disp_monitor_layout_pdu({m});
    want.insert(want.end(), pdu.begin(), pdu.end());
    CHECK(d.size() == 1 && d[0] == want);
    // beyond the server limits: nothing is sent
    CHECK(!h.client.request_size(4096, 2048));
    DispMonitor two = m;
    two.left = 1024;
    CHECK(!h.client.request_layout({m, two}));
    CHECK(h.dvc_out().empty());
    // the server answers with a graphics reset; refresh and suppress output
    // use the new size
    CHECK(h.feed_gfx({fake::gfx_pdu(kGfxResetGraphics,
                                    test::from_hex("00040000 09030000 01000000 00000000 00000000 ff030000 08030000 01000000"))}));
    CHECK(h.ev.calls.back() == "reset 1024x777 1");
    h.client.set_output(true);
    CHECK(contains(h.client.take_output(), suppress_output_pdu(kShare, kUser, true, 1024, 777)));
    // a reset without a size keeps the old one
    CHECK(h.feed_gfx({fake::gfx_pdu(kGfxResetGraphics, test::from_hex("00000000 00000000 00000000"))}));
    h.client.set_output(true);
    CHECK(contains(h.client.take_output(), suppress_output_pdu(kShare, kUser, true, 1024, 777)));
    // a second display control channel is refused
    Writer c2;
    c2.u8(0x10);
    c2.u8(8);
    c2.bytes(kDispChannelName, std::strlen(kDispChannelName) + 1);
    CHECK(h.feed_dvc(c2.data()));
    d = h.dvc_out();
    CHECK(d.size() == 1 && d[0].size() == 6 && d[0][1] == 8 && d[0][2] != 0);
    // closing the channel ends it
    CHECK(h.feed_dvc(test::from_hex("40 07")));
    h.dvc_out();
    CHECK(!h.client.can_change_layout());
    CHECK(!h.client.request_size(1024, 768));
    CHECK(h.dvc_out().empty());
    // and it can open again, needing new capabilities
    CHECK(h.feed_dvc(c2.data()));
    d = h.dvc_out();
    CHECK(d.size() == 1 && d[0] == test::from_hex("10 08 00000000"));
    CHECK(!h.client.can_change_layout());
    CHECK(h.feed_dvc(test::from_hex("30 08 05000000 14000000 01000000 00080000 00080000")));
    CHECK(h.client.request_size(800, 600));
    d = h.dvc_out();
    CHECK(d.size() == 1 && d[0][1] == 8);
    // not while the session is not active
    CHECK(h.feed_io(fake::share_control(kPduDeactivateAll, test::from_hex("ea030100 0100 00"))));
    CHECK(!h.client.request_size(800, 600));
    CHECK(h.client.state() != RdpClient::State::Failed);
}

void test_avc420_only_caps()
{
    ClientConfig cfg;
    cfg.avc444 = false;
    Harness h(false, cfg);
    h.connect();
    CHECK(h.feed_dvc(test::from_hex("50000200 0000 0000 0000 0000")));
    h.dvc_out();
    Writer create;
    create.u8(0x10);
    create.u8(kGfxId);
    create.bytes(kGfxChannelName, std::strlen(kGfxChannelName) + 1);
    CHECK(h.feed_dvc(create.data()));
    const auto d = h.dvc_out();
    Bytes want = {0x30, kGfxId};
    const Bytes caps = gfx_caps_advertise(default_gfx_caps(true, false));
    want.insert(want.end(), caps.begin(), caps.end());
    CHECK(d.size() == 2 && d[1] == want);
}

// Network level authentication: the protocols offered, CredSSP over TLS
// (raw TSRequests, not TPKT), HYBRID_EX's Early User Authorization Result,
// then the MCS connect initial; and the ways it fails.
static uint32_t requested_protocols(const Bytes& cr) { return cr.size() >= 4 ? Reader(ByteView(cr).subspan(cr.size() - 4)).u32le() : 0; }

static ClientConfig nla_config(const std::string& password)
{
    ClientConfig cfg;
    cfg.user = "User";
    cfg.password = password;
    cfg.host = "srv";
    auto n = std::make_shared<uint8_t>(0);
    cfg.random = [n](uint8_t* p, size_t k) {
        for (size_t i = 0; i < k; ++i)
            p[i] = (*n)++;
    };
    return cfg;
}

// up to the first TSRequest; returns the client's NEGOTIATE message
static Bytes nla_start(Harness& h, uint32_t selected)
{
    h.client.start();
    auto o = h.out();
    CHECK(o.size() == 1 && requested_protocols(o[0]) == (kProtocolSsl | kProtocolHybrid | kProtocolHybridEx));
    CHECK(h.feed(fake::connection_confirm(selected)));
    CHECK(h.client.wants_tls());
    fake::CredSspServer srv;
    h.client.tls_established(srv.public_key, Bytes(32, 0xAB));
    CHECK(h.client.state() == RdpClient::State::WaitCredssp);
    return h.client.take_output();
}

static void nla_run(bool bytewise, uint32_t selected, const std::string& server_password, uint32_t early_result)
{
    Harness h(bytewise, nla_config("Password"));
    fake::CredSspServer srv;
    srv.password = server_password;
    const auto chal = srv.on_negotiate(nla_start(h, selected));
    CHECK(chal.has_value());
    if (!chal)
        return;
    CHECK(h.feed(*chal));
    const Bytes m3 = h.client.take_output();
    bool accepted = false;
    const Bytes answer = srv.on_authenticate(m3, &accepted);
    CHECK_EQ(accepted, server_password == "Password");
    if (!accepted) {
        CHECK(!h.feed(answer));
        CHECK(h.client.state() == RdpClient::State::Failed);
        CHECK(h.client.error().find("wrong user name or password") != std::string::npos);
        // a login the form may ask again for
        CHECK(h.client.credentials_refused());
        return;
    }
    CHECK(h.feed(answer));
    CHECK(!h.client.credentials_refused());
    // the credentials, and with HYBRID the MCS connect initial right behind them
    Bytes sent = h.client.take_output();
    const auto len = CredSspClient::message_length(sent);
    CHECK(len && *len > 0 && *len <= sent.size());
    if (!len || *len == 0 || *len > sent.size())
        return;
    CHECK(srv.on_credentials(ByteView(sent).subspan(0, *len)));
    const Bytes rest(sent.begin() + static_cast<std::ptrdiff_t>(*len), sent.end());
    CHECK(srv.credentials && *srv.credentials == encode_ts_password_credentials("", "User", "Password"));
    if (selected == kProtocolHybridEx) {
        CHECK(h.client.state() == RdpClient::State::WaitEarlyAuth);
        CHECK(rest.empty());  // nothing before the result
        Writer r;
        r.u32le(early_result);
        const bool ok = h.feed(r.data());
        if (early_result != 0) {
            CHECK(!ok);
            CHECK(h.client.state() == RdpClient::State::Failed);
            CHECK(h.client.error().find("access denied") != std::string::npos);
            // the password was right: the user is not let in at all
            CHECK(!h.client.credentials_refused());
            return;
        }
        CHECK(ok);
    }
    // then the connection goes on as with plain TLS: MCS connect initial
    Bytes after = rest;
    const Bytes more = h.client.take_output();
    after.insert(after.end(), more.begin(), more.end());
    const auto o = fake::frames(after);
    CHECK(o.size() == 1 && o[0].size() > 300);
    CHECK(h.client.state() == RdpClient::State::WaitConnectResponse);
    CHECK(h.feed(urdpc::x224_data(fake::connect_response_payload(fake::server_blocks({})))));
    CHECK(h.client.state() == RdpClient::State::WaitAttachUser);
}

void test_nla()
{
    for (bool bytewise : {false, true}) {
        nla_run(bytewise, kProtocolHybrid, "Password", 0);
        nla_run(bytewise, kProtocolHybridEx, "Password", 0);
        nla_run(bytewise, kProtocolHybridEx, "Password", 5);
        nla_run(bytewise, kProtocolHybrid, "Other", 0);
    }
    {
        // no password: only TLS is offered, and a server that insists on NLA is refused in words
        Harness h(false);
        h.client.start();
        auto o = h.out();
        CHECK(o.size() == 1 && requested_protocols(o[0]) == kProtocolSsl);
        CHECK(!h.feed(fake::connection_confirm(kProtocolHybrid)));
        CHECK(h.client.error().find("password") != std::string::npos);
    }
    {
        // NLA switched off (A/B): only TLS even with a password
        ClientConfig cfg = nla_config("Password");
        cfg.nla = false;
        Harness h(false, cfg);
        h.client.start();
        auto o = h.out();
        CHECK(o.size() == 1 && requested_protocols(o[0]) == kProtocolSsl);
    }
    {
        // with a password the server may still pick plain TLS
        Harness h(false, nla_config("Password"));
        h.client.start();
        h.out();
        CHECK(h.feed(fake::connection_confirm(kProtocolSsl)));
        h.client.tls_established();
        const auto o = h.out();
        CHECK(o.size() == 1 && o[0].size() > 300);
    }
    {
        // RDSTLS (not offered) is refused
        Harness h(false, nla_config("Password"));
        h.client.start();
        h.out();
        CHECK(!h.feed(fake::connection_confirm(kProtocolRdstls)));
    }
    {
        // garbage instead of a TSRequest
        Harness h(false, nla_config("Password"));
        nla_start(h, kProtocolHybrid);
        CHECK(!h.feed(test::from_hex("0300000b")));
        CHECK(h.client.state() == RdpClient::State::Failed);
    }
    {
        // a TSRequest that comes in pieces waits for the rest
        Harness h(false, nla_config("Password"));
        fake::CredSspServer srv;
        const auto chal = srv.on_negotiate(nla_start(h, kProtocolHybrid));
        CHECK(chal && chal->size() > 10);
        if (chal) {
            CHECK(h.feed(ByteView(*chal).subspan(0, 10)));
            CHECK(h.client.take_output().empty());
            CHECK(h.feed(ByteView(*chal).subspan(10)));
            CHECK(!h.client.take_output().empty());
        }
    }
}

int main()
{
    test_full_connection(false);
    test_full_connection(true);
    test_manual_ack();
    test_refusals();
    test_garbage_after_active();
    test_pointers();
    test_pointer_cache_limit();
    test_slow_path_pointers();
    test_gfx_dispatch();
    test_suspend_and_resume_acks();
    test_ack_decoded();
    test_total_decoded_follows_decoding();
    test_qoe();
    test_dynamic_channels();
    test_refresh_channel();
    test_no_quality_channel();
    test_vsync_channel();
    test_rdpdr_with_sound();
    test_display_control();
    test_avc420_only_caps();
    test_static_channels();
    test_share_data_types();
    test_input_and_output_control();
    test_receive_buffering();
    test_fastpath_states();
    test_x224_disconnect();
    test_connection_errors();
    test_trace();
    test_more_edges();
    test_nla();
    test_channel_pdu_flags();
    return test::result();
}
