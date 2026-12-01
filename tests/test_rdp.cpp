// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "fake_server.h"
#include "proto/rdp.h"

using namespace urdpc;

static void test_client_info()
{
    ClientInfo ci;
    ci.user = "user";
    ci.password = "pw";
    const Bytes b = client_info_pdu(ci);
    Reader r(b);
    CHECK_EQ(r.u16le(), 0x0040);
    r.u16le();
    r.u32le();
    const uint32_t flags = r.u32le();
    CHECK(flags & 0x8);  // autologon with a password
    CHECK(flags & 0x10); // unicode
    CHECK_EQ(r.u16le(), 0);  // domain
    CHECK_EQ(r.u16le(), 8);  // "user" in UTF-16 without the terminator
    CHECK_EQ(r.u16le(), 4);
    r.u16le();
    r.u16le();
    r.u16le();  // empty domain: terminator only
    const ByteView user = r.bytes(10);
    CHECK_BYTES(user, test::from_hex("75007300650072000000"));
}

static void test_license()
{
    CHECK(parse_license_pdu(fake::license_valid_client()) == LicenseResult::Valid);
    Bytes req = fake::license_valid_client();
    req[4] = 0x01;  // LICENSE_REQUEST
    uint8_t type = 0;
    CHECK(parse_license_pdu(req, &type) == LicenseResult::Unsupported && type == 1);
    Bytes nohdr = fake::license_valid_client();
    nohdr[0] = 0;  // no SEC_LICENSE_PKT
    CHECK(parse_license_pdu(nohdr) == LicenseResult::Invalid);
    CHECK(parse_license_pdu(test::from_hex("8000")) == LicenseResult::Invalid);
}

static void test_demand_active()
{
    const Bytes pdu = fake::demand_active(0x1234, 3840, 2160);
    Reader r(pdu);
    ShareControl sc;
    CHECK(parse_share_control(r, &sc));
    CHECK_EQ(sc.type, kPduDemandActive);
    const auto d = parse_demand_active(sc.body);
    CHECK(d.has_value());
    if (d) {
        CHECK_EQ(d->share_id, 0x1234u);
        CHECK_EQ(d->desktop_width, 3840);
        CHECK_EQ(d->desktop_height, 2160);
        CHECK_EQ(d->vc_chunk_size, 1600u);
        CHECK(d->general_extra_flags & 1);
    }
    for (size_t n = 0; n < sc.body.size() - 4; n++)  // sessionId is optional
        CHECK(!parse_demand_active(sc.body.subspan(0, n)));
}

static void test_confirm_active()
{
    DemandActive d;
    d.share_id = 0x10203;
    ClientCapabilities cc;
    const Bytes pdu = confirm_active_pdu(d, 1007, cc);
    Reader r(pdu);
    CHECK_EQ(r.u16le(), pdu.size());
    CHECK_EQ(r.u16le(), 0x13);
    CHECK_EQ(r.u16le(), 1007);
    CHECK_EQ(r.u32le(), 0x10203u);
    CHECK_EQ(r.u16le(), 0x03EA);
    const uint16_t src = r.u16le();
    const uint16_t caps_len = r.u16le();
    r.skip(src);
    CHECK_EQ(caps_len, r.remaining());
    const uint16_t n = r.u16le();
    r.u16le();
    uint16_t seen = 0;
    while (r.ok() && !r.empty()) {
        r.u16le();
        const uint16_t len = r.u16le();
        CHECK(len >= 4);
        r.skip(len - 4u);
        seen++;
    }
    CHECK(r.ok());
    CHECK_EQ(seen, n);
}

// [MS-RDPBCGR] 4.1.13: Client Synchronize PDU body layout
static void test_finalization_pdus()
{
    const Bytes s = synchronize_pdu(0x103ea, 1007, 1002);
    CHECK_BYTES(s, test::from_hex("16001700ef03ea030100000108001f0000000100ea03"));
    const Bytes f = font_list_pdu(0x103ea, 1007);
    CHECK_BYTES(Bytes(f.end() - 8, f.end()), test::from_hex("0000000003003200"));
}

static void test_channel_chunks()
{
    const Bytes msg = test::random_bytes(4000, 7);
    const auto chunks = channel_chunks(msg, 1600);
    CHECK_EQ(chunks.size(), 3u);
    ChannelAssembler a;
    ByteView out;
    CHECK(a.push(chunks[0], &out) == ChannelAssembler::Result::Incomplete);
    CHECK(a.push(chunks[1], &out) == ChannelAssembler::Result::Incomplete);
    CHECK(a.push(chunks[2], &out) == ChannelAssembler::Result::Complete);
    CHECK(Bytes(out.begin(), out.end()) == msg);
    // a middle chunk without a first one
    ChannelAssembler b;
    CHECK(b.push(chunks[1], &out) == ChannelAssembler::Result::Error);
    // a chunk overflowing the announced length
    ChannelAssembler c;
    CHECK(c.push(chunks[0], &out) == ChannelAssembler::Result::Incomplete);
    CHECK(c.push(chunks[0], &out) == ChannelAssembler::Result::Incomplete);  // restarts
    Bytes big = chunks[1];
    big.insert(big.end(), 2000, 0);
    CHECK(c.push(big, &out) == ChannelAssembler::Result::Error);
    // empty message
    const auto e = channel_chunks({}, 1600);
    CHECK_EQ(e.size(), 1u);
    ChannelAssembler d;
    CHECK(d.push(e[0], &out) == ChannelAssembler::Result::Complete && out.empty());
    // limit
    ChannelAssembler small(100);
    CHECK(small.push(chunks[0], &out) == ChannelAssembler::Result::Error);
}


static std::string u16hex(const char* ascii)
{
    std::string h;
    char b[8];
    for (const char* c = ascii; *c; c++) {
        std::snprintf(b, sizeof(b), "%02x00", static_cast<unsigned char>(*c));
        h += b;
    }
    return h + "0000";
}

static std::string zeros_hex(size_t n) { return std::string(2 * n, '0'); }

// Every field of the Client Info PDU, laid out from [MS-RDPBCGR] 2.2.1.11.
static void test_client_info_all_fields()
{
    ClientInfo ci;
    ci.domain = "d";
    ci.user = "u";
    ci.password = "p";
    std::string want = "4000 0000"            // SEC_INFO_PKT
                       "00000000"             // CodePage
                       "7b010b00"             // MOUSE DISABLECTRLALTDEL AUTOLOGON UNICODE MAXIMIZESHELL
                                              // LOGONNOTIFY ENABLEWINDOWSKEY LOGONERRORS MOUSE_HAS_WHEEL
                                              // NOAUDIOPLAYBACK
                       "0200 0200 0200 0000 0000";
    want += u16hex("d") + u16hex("u") + u16hex("p") + u16hex("") + u16hex("");
    want += "0200 1000" + u16hex("0.0.0.0");  // AF_INET, cbClientAddress
    want += "4000" + u16hex("C:\\Windows\\System32\\mstscax.dll");
    want += zeros_hex(172);                    // TS_TIME_ZONE_INFORMATION
    want += "00000000"                         // clientSessionId
            "80000000"                         // PERF_ENABLE_FONT_SMOOTHING
            "0000 0000 0000 0000"              // no auto-reconnect cookie, reserved, no DST key name
            "0100";                            // dynamicDaylightTimeDisabled
    CHECK_BYTES(client_info_pdu(ci), test::from_hex(want.c_str()));
    // no password: no AUTOLOGON
    ci.password.clear();
    const Bytes np = client_info_pdu(ci);
    CHECK(np.size() > 12 && np[8] == 0x73);
    ci.password = "p";
    ci.autologon = false;
    CHECK(client_info_pdu(ci)[8] == 0x73);
}

// Every capability set of the Confirm Active PDU, field by field
// ([MS-RDPBCGR] 2.2.7).
static void test_confirm_active_all_fields()
{
    DemandActive d;
    d.share_id = 0x000103EA;
    ClientCapabilities cc;
    cc.width = 1280;
    cc.height = 720;
    cc.keyboard_layout = 0x407;
    cc.multifrag_max = 0x00123456;
    cc.vc_chunk_size = 1600;
    const Bytes pdu = confirm_active_pdu(d, 1007, cc);

    const std::pair<uint16_t, std::string> sets[] = {
        {1, "0000 0000 0002 0000 0000 1d04 0000 0000 0000 01 01"},  // general: FASTPATH_OUTPUT LONG_CREDENTIALS
                                                                    // AUTORECONNECT SALTED_CHECKSUM NO_BITMAP_COMPR_HDR
        {2, "2000 0100 0100 0100 0005 d002 0000 0100 0100 00 08 0100 0000"},  // bitmap 32 bpp, 1280x720
        {3, zeros_hex(16) + "00000000 0100 1400 0000 0100 0000 0a00" + zeros_hex(32) +
                "0000 0000 00000000 00000000 0000 0000 0000 0000"},  // order: no orders
        {8, "0100 1900 1900"},                                       // pointer: color, 25 + 25
        {13, "3501 0000 07040000 04000000 00000000 0c000000" + zeros_hex(64)},  // input
        {15, "00000000"},                                            // brush
        {16, zeros_hex(40) + "00000000 0000 0000"},                  // glyph cache: none
        {17, "00000000 0000 0000"},                                  // offscreen cache: none
        {20, "00000000 40060000"},                                   // virtual channel: no compression, 1600
        {12, "0000 0000"},                                           // sound
        {5, "0000 0000 0200 0200"},                                  // control: never
        {7, zeros_hex(8)},                                           // window activation
        {9, "0000 0000"},                                            // share
        {14, "0100 0000"},                                           // font: FONTLIST
        {26, "56341200"},                                            // multifragment update
        {27, "0300"},                                                // large pointer 96 and 384
        {28, "52000000 00000000"},                                   // surface commands
    };
    Writer caps;
    for (const auto& [type, body] : sets) {
        const Bytes b = test::from_hex(body.c_str());
        caps.u16le(type);
        caps.u16le(static_cast<uint16_t>(b.size() + 4));
        caps.bytes(b);
    }
    Writer want;
    want.u16le(static_cast<uint16_t>(6 + 4 + 2 + 2 + 2 + 6 + 4 + caps.size()));
    want.u16le(0x0013);  // PDUTYPE_CONFIRMACTIVEPDU, version 1
    want.u16le(1007);
    want.u32le(0x000103EA);
    want.u16le(0x03EA);
    want.u16le(6);
    want.u16le(static_cast<uint16_t>(caps.size() + 4));
    want.bytes("URDPC", 6);
    want.u16le(static_cast<uint16_t>(std::size(sets)));
    want.u16le(0);
    want.bytes(caps.data());
    CHECK_BYTES(pdu, want.data());
}

// Share data, control, refresh and suppress PDUs ([MS-RDPBCGR] 2.2.8.1.1.1.2,
// 2.2.1.15, 2.2.11.2, 2.2.11.3).
static void test_share_data_pdus()
{
    CHECK_BYTES(control_pdu(0x103ea, 1007, 4),  // cooperate
                test::from_hex("1a00 1700 ef03 ea030100 00 01 0c00 14 00 0000 0400 0000 00000000"));
    CHECK_BYTES(control_pdu(0x103ea, 1007, 1),  // request control
                test::from_hex("1a00 1700 ef03 ea030100 00 01 0c00 14 00 0000 0100 0000 00000000"));
    CHECK_BYTES(refresh_rect_pdu(0x103ea, 1007, 0, 0, 1279, 719),
                test::from_hex("1e00 1700 ef03 ea030100 00 01 1000 21 00 0000 01 000000 0000 0000 ff04 cf02"));
    CHECK_BYTES(suppress_output_pdu(0x103ea, 1007, true, 1280, 720),
                test::from_hex("1e00 1700 ef03 ea030100 00 01 1000 23 00 0000 01 000000 0000 0000 ff04 cf02"));
    CHECK_BYTES(suppress_output_pdu(0x103ea, 1007, false, 1280, 720),
                test::from_hex("1600 1700 ef03 ea030100 00 01 0800 23 00 0000 00 000000"));
    // generic: uncompressedLength counts the body plus 4
    const Bytes body = {9, 8, 7};
    CHECK_BYTES(share_data_pdu(0x11223344, 1010, 0x99, body),
                test::from_hex("1500 1700 f203 44332211 00 01 0700 99 00 0000 090807"));
}

static void test_share_control_parse()
{
    // flow PDU: 8 bytes, skipped as type 0
    const Bytes flow = test::from_hex("0080 4100 0000 0000");
    Reader r(flow);
    ShareControl sc;
    CHECK(parse_share_control(r, &sc) && sc.type == 0 && r.empty());
    // header shorter than itself
    const Bytes bad = test::from_hex("0500 1100 ea03");
    Reader rb(bad);
    CHECK(!parse_share_control(rb, &sc));
    const Bytes six = test::from_hex("0600 1700 ea03");
    Reader r6(six);
    CHECK(parse_share_control(r6, &sc) && sc.type == 7 && sc.source == 0x3ea && sc.body.empty());
    // body past the end
    const Bytes trunc = test::from_hex("0800 1700 ea03 00");
    Reader rt(trunc);
    CHECK(!parse_share_control(rt, &sc));
    // share data header fields
    ShareData sd;
    CHECK(parse_share_data(test::from_hex("44332211 00 01 0800 28 20 0400 aabbccdd"), &sd));
    CHECK(sd.share_id == 0x11223344 && sd.type2 == 0x28 && sd.compression == 0x20 && sd.body.size() == 4);
    CHECK(!parse_share_data(test::from_hex("44332211 00 01 0800 28 20 04"), &sd));
}

// Demand Active capability fields the client uses.
static void test_demand_active_fields()
{
    Writer caps;
    auto cap = [&](uint16_t type, const char* body) {
        const Bytes b = test::from_hex(body);
        caps.u16le(type);
        caps.u16le(static_cast<uint16_t>(b.size() + 4));
        caps.bytes(b);
    };
    cap(1, "0100 0300 0002 0000 0000 0504 0000 0000 0000 01 01");
    cap(2, "2000 0100 0100 0100 000f 7008 0000 0100 0100 00 00 0100 0000");
    cap(8, "0100 1400 1500");
    cap(13, "3500 0000");
    cap(20, "00000000 40060000");
    cap(26, "00008000");
    cap(27, "0100");
    cap(28, "52000000 00000000");
    cap(30, "");
    cap(99, "0102");  // unknown: skipped
    Writer b;
    b.u32le(0x55);
    b.u16le(4);
    b.u16le(static_cast<uint16_t>(caps.size() + 4));
    b.bytes("RDP", 4);
    b.u16le(10);
    b.u16le(0);
    b.bytes(caps.data());
    const auto d = parse_demand_active(b.data());
    CHECK(d.has_value());
    if (d) {
        CHECK_EQ(d->share_id, 0x55u);
        CHECK_EQ(d->general_extra_flags, 0x0405);
        CHECK_EQ(d->desktop_width, 3840);
        CHECK_EQ(d->desktop_height, 2160);
        CHECK_EQ(d->pointer_cache_size, 0x15);  // pointerCacheSize wins over colorPointerCacheSize
        CHECK_EQ(d->input_flags, 0x35);
        CHECK_EQ(d->vc_chunk_size, 1600u);
        CHECK_EQ(d->multifrag_max, 0x800000u);
        CHECK_EQ(d->large_pointer_flags, 1);
        CHECK_EQ(d->surface_cmd_flags, 0x52u);
        CHECK(d->has_frame_ack);
        CHECK_EQ(d->capability_types.size(), 10u);
    }
    // a short pointer set: colorPointerCacheSize only
    Writer c2;
    c2.u16le(8);
    c2.u16le(8);
    c2.bytes(test::from_hex("0100 1400"));
    Writer b2;
    b2.u32le(1);
    b2.u16le(0);
    b2.u16le(static_cast<uint16_t>(c2.size() + 4));
    b2.u16le(1);
    b2.u16le(0);
    b2.bytes(c2.data());
    const auto d2 = parse_demand_active(b2.data());
    CHECK(d2 && d2->pointer_cache_size == 0x14);
    // capability length below its header
    Bytes bad = b2.data();
    bad[14] = 3;
    CHECK(!parse_demand_active(bad));
    // capability running past the combined length
    bad = b2.data();
    bad[14] = 0x20;
    CHECK(!parse_demand_active(bad));
}


static Bytes license(uint8_t type, uint16_t size, const char* rest)
{
    Writer w;
    w.u16le(0x0080);  // SEC_LICENSE_PKT
    w.u16le(0);
    w.u8(type);
    w.u8(0x03);
    w.u16le(size);
    w.bytes(test::from_hex(rest));
    return w.take();
}

static void test_license_edges()
{
    uint8_t t = 0;
    CHECK(parse_license_pdu(license(0xFF, 16, "07000000 02000000 0000 0000"), &t) == LicenseResult::Valid);
    CHECK(t == 0xFF);
    CHECK(parse_license_pdu(license(0xFF, 16, "07000000 03000000 0000 0000")) == LicenseResult::Unsupported);
    CHECK(parse_license_pdu(license(0xFF, 16, "08000000 02000000 0000 0000")) == LicenseResult::Unsupported);
    CHECK(parse_license_pdu(license(0x01, 4, "")) == LicenseResult::Unsupported);
    CHECK(parse_license_pdu(license(0x01, 3, "")) == LicenseResult::Invalid);
    CHECK(parse_license_pdu(license(0x01, 9, "0000")) == LicenseResult::Invalid);  // longer than the data
    CHECK(parse_license_pdu(license(0xFF, 8, "07000000")) == LicenseResult::Invalid);
    Bytes nolic = license(0xFF, 16, "07000000 02000000 0000 0000");
    nolic[0] = 0;
    CHECK(parse_license_pdu(nolic) == LicenseResult::Invalid);
}

static void test_share_control_short()
{
    const Bytes one = test::from_hex("06");
    Reader r(one);
    ShareControl sc;
    CHECK(!parse_share_control(r, &sc));
    const Bytes flow = test::from_hex("0080 0000 0000 0000");
    Reader f(flow);
    CHECK(parse_share_control(f, &sc) && sc.type == 0 && f.empty());
}

static Bytes demand_with(const Bytes& caps, uint16_t ncaps, uint16_t caps_len_adjust = 0)
{
    Writer b;
    b.u32le(0x103EA);
    b.u16le(4);
    b.u16le(static_cast<uint16_t>(caps.size() + 4 + caps_len_adjust));
    b.bytes("RDP", 4);
    b.u16le(ncaps);
    b.u16le(0);
    b.bytes(caps);
    b.u32le(0);
    return b.take();
}

static void test_demand_active_edges()
{
    // virtual channel capability: chunk size present, and absent
    auto d = parse_demand_active(demand_with(test::from_hex("1400 0c00 00000000 88130000"), 1));
    CHECK(d && d->vc_chunk_size == 5000);
    d = parse_demand_active(demand_with(test::from_hex("1400 0800 00000000"), 1));
    CHECK(d && d->vc_chunk_size == 1600);  // default kept
    // a capability longer than the set, or a count beyond the data
    CHECK(!parse_demand_active(demand_with(test::from_hex("1400 1000 00000000 88130000"), 1)));
    CHECK(!parse_demand_active(demand_with(test::from_hex("1400 0c00 00000000 88130000"), 2)));
    CHECK(!parse_demand_active(demand_with(test::from_hex("1400 0300"), 1)));
    // caps length beyond the PDU
    CHECK(!parse_demand_active(demand_with(test::from_hex("1400 0800 00000000"), 1, 8)));
}

static void test_suppress_allow()
{
    // allowDisplayUpdates = 1 carries the rectangle
    const Bytes s = suppress_output_pdu(0x103EA, 1007, true, 1920, 1080);
    CHECK_BYTES(Bytes(s.end() - 12, s.end()), test::from_hex("01000000 0000 0000 7f07 3704"));
}

static void test_channel_chunks_and_assembly()
{
    const Bytes msg(3300, 0x5A);
    auto c = channel_chunks(msg, 0);  // default chunk size 1600
    CHECK(c.size() == 3 && c[0].size() == 1608 && c[2].size() == 8 + 100);
    c = channel_chunks(msg, 1650);
    CHECK(c.size() == 2 && c[0].size() == 1658);
    ChannelAssembler a(8);
    ByteView m;
    auto chunk = [](uint32_t len, uint32_t flags, const char* data) {
        Writer w;
        w.u32le(len);
        w.u32le(flags);
        w.bytes(test::from_hex(data));
        return w.take();
    };
    // the limit is inclusive
    CHECK(a.push(chunk(8, 1, "0102"), &m) == ChannelAssembler::Result::Incomplete);
    CHECK(a.push(chunk(9, 1, "0102"), &m) == ChannelAssembler::Result::Error);
    // a new first chunk restarts the message
    CHECK(a.push(chunk(4, 1, "aabb"), &m) == ChannelAssembler::Result::Incomplete);
    CHECK(a.push(chunk(4, 1, "ccdd"), &m) == ChannelAssembler::Result::Incomplete);
    CHECK(a.push(chunk(4, 2, "eeff"), &m) == ChannelAssembler::Result::Complete);
    CHECK(Bytes(m.begin(), m.end()) == test::from_hex("ccddeeff"));
    // continuation without a start, even with a matching length
    CHECK(a.push(chunk(4, 2, "eeff"), &m) == ChannelAssembler::Result::Error);
    ChannelAssembler z;
    CHECK(z.push(chunk(0, 0, ""), &m) == ChannelAssembler::Result::Error);
    // continuation with another total length
    CHECK(a.push(chunk(4, 1, "aabb"), &m) == ChannelAssembler::Result::Incomplete);
    CHECK(a.push(chunk(5, 2, "ccdd"), &m) == ChannelAssembler::Result::Error);
}


static void test_font_list()
{
    // [MS-RDPBCGR] 2.2.1.18: numberFonts 0, totalNumFonts 0, FONTLIST_FIRST|LAST, entrySize 0x32
    const Bytes f = font_list_pdu(0x103EA, 1007);
    CHECK_BYTES(Bytes(f.end() - 8, f.end()), test::from_hex("0000 0000 0300 3200"));
    CHECK_EQ(f.size(), control_pdu(0x103EA, 1007, kCtrlCooperate).size());  // also an 8-byte body
}

void test_error_info_text()
{
    CHECK(urdpc::error_info_text(0x0000000C) == "the user logged off on the server");
    CHECK(urdpc::error_info_text(0x00000005) == "another connection took over the session");
    CHECK(urdpc::error_info_text(0).empty());
    CHECK(urdpc::error_info_text(0x00ab1234).empty());
}

int main()
{
    test_error_info_text();
    test_client_info();
    test_license();
    test_demand_active();
    test_confirm_active();
    test_finalization_pdus();
    test_channel_chunks();
    test_client_info_all_fields();
    test_confirm_active_all_fields();
    test_share_data_pdus();
    test_share_control_parse();
    test_demand_active_fields();
    test_license_edges();
    test_share_control_short();
    test_demand_active_edges();
    test_suppress_allow();
    test_channel_chunks_and_assembly();
    test_font_list();
    return test::result();
}
