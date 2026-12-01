// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>

#include "check.h"
#include "fake_server.h"
#include "proto/mcs.h"

using namespace urdpc;

// [MS-RDPBCGR] 4.1.5 - 4.1.8
static void test_domain_pdus_spec_examples()
{
    CHECK_BYTES(x224_data(mcs_erect_domain_request()), test::from_hex("0300000c02f0800401000100"));
    CHECK_BYTES(x224_data(mcs_attach_user_request()), test::from_hex("0300000802f08028"));
    CHECK_BYTES(x224_data(mcs_channel_join_request(1007, 1007)), test::from_hex("0300000c02f08038000603ef"));

    auto p = parse_mcs_domain_pdu(test::from_hex("2e000006"));
    CHECK(p && p->type == McsPduType::AttachUserConfirm && p->result == 0 && p->initiator == 1007);
    p = parse_mcs_domain_pdu(test::from_hex("3e00000603ef03ef"));
    CHECK(p && p->type == McsPduType::ChannelJoinConfirm && p->requested == 1007 && p->channel == 1007);
    p = parse_mcs_domain_pdu(test::from_hex("3e000006"));  // truncated
    CHECK(!p);
}

static void test_send_data()
{
    const Bytes data(300, 0xAB);
    const Bytes pdu = mcs_send_data_request(1007, 1003, data);
    CHECK_BYTES(Bytes(pdu.begin(), pdu.begin() + 8), test::from_hex("64000603eb70812c"));
    CHECK_EQ(pdu.size(), 8 + data.size());

    // indication with a short length
    const Bytes sdi = test::from_hex("68000103eb7003010203");
    const auto p = parse_mcs_domain_pdu(sdi);  // data views into sdi
    CHECK(p && p->type == McsPduType::SendDataIndication && p->channel == 1003 && p->initiator == 1002);
    CHECK(p && p->data.size() == 3 && p->data[2] == 3);
    // declared length beyond the data
    CHECK(!parse_mcs_domain_pdu(test::from_hex("68000103eb7004010203")));
    // fragmented PER length form is refused
    CHECK(!parse_mcs_domain_pdu(test::from_hex("68000103eb70c0010203")));
}

static void test_disconnect_reason()
{
    // rn-user-requested (3): 6 bits of choice 8, then 011
    const auto p = parse_mcs_domain_pdu(test::from_hex("2180"));
    CHECK(p && p->type == McsPduType::DisconnectProviderUltimatum && p->reason == 3);
}

// [MS-RDPBCGR] 4.1.3: the GCC header in front of 284 bytes of client data
static void test_gcc_request_header()
{
    const Bytes data(284, 0);
    const Bytes g = gcc_conference_create_request(data);
    CHECK_BYTES(Bytes(g.begin(), g.begin() + 23),
                test::from_hex("000500147c0001812a000800100001c0004475636181" "1c"));
    CHECK_EQ(g.size(), 23 + 284);
}

static void test_client_data_blocks()
{
    ClientCoreSettings s;
    s.width = 3840;
    s.height = 2160;
    s.selected_protocol = 1;
    s.channels = {"drdynvc", "averylongname"};
    const Bytes b = gcc_client_data(s);
    Reader r(b);
    std::vector<uint16_t> types;
    while (r.ok() && !r.empty()) {
        const uint16_t t = r.u16le();
        const uint16_t len = r.u16le();
        Reader blk = r.sub(len - 4u);
        types.push_back(t);
        if (t == 0xC001) {
            CHECK_EQ(len, 234);
            blk.u32le();
            CHECK_EQ(blk.u16le(), 3840);
            CHECK_EQ(blk.u16le(), 2160);
            blk.skip(212 - 8 - 4);  // up to serverSelectedProtocol
            CHECK_EQ(blk.u32le(), 1u);
        }
        if (t == 0xC003) {
            CHECK_EQ(blk.u32le(), 2u);
            const ByteView n1 = blk.bytes(8);
            CHECK(std::string(reinterpret_cast<const char*>(n1.data())) == "drdynvc");
            blk.u32le();
            const ByteView n2 = blk.bytes(8);
            CHECK(n2[7] == 0);  // names are cut to 7 characters plus NUL
        }
    }
    CHECK(r.ok());
    CHECK(types == (std::vector<uint16_t>{0xC001, 0xC002, 0xC003, 0xC004}));
}

static void test_connect_response()
{
    fake::ServerBlocks sb;
    sb.channels = {1004, 1005, 1006};
    const Bytes payload = fake::connect_response_payload(fake::server_blocks(sb));
    const auto s = parse_mcs_connect_response(payload);
    CHECK(s.has_value());
    if (s) {
        CHECK_EQ(s->io_channel, 1003);
        CHECK(s->channel_ids == (std::vector<uint16_t>{1004, 1005, 1006}));
        CHECK_EQ(s->requested_protocols, 1u);
    }
    // every truncation fails cleanly
    for (size_t n = 0; n < payload.size(); n++)
        CHECK(!parse_mcs_connect_response(ByteView(payload.data(), n)));
    // a failed result
    Bytes bad = payload;
    for (size_t i = 0; i + 2 < bad.size(); i++)
        if (bad[i] == 0x0A && bad[i + 1] == 0x01) {
            bad[i + 2] = 1;
            break;
        }
    CHECK(!parse_mcs_connect_response(bad));
}

// Captured from a FreeRDP 3 server: blocks in the order core, net, security.
static void test_connect_response_freerdp()
{
    const Bytes payload = test::from_hex(
        "7f 66 62 0a 01 00 02 01 00 30 1a 02 01 22 02 01 03 02 01 00 02 01 01 02 01 00 02 01 01 02 03 00 ff f8"
        "02 01 02 04 3e 00 05 00 14 7c 00 01 2a 14 76 0a 01 01 00 01 c0 00 4d 63 44 6e 28 01 0c 10 00 04 00 08"
        "00 01 00 00 00 02 00 00 00 03 0c 0c 00 eb 03 01 00 ec 03 00 00 02 0c 0c 00 00 00 00 00 00 00 00 00");
    const auto s = parse_mcs_connect_response(payload);
    CHECK(s.has_value());
    if (s) {
        CHECK_EQ(s->io_channel, 1003);
        CHECK(s->channel_ids == std::vector<uint16_t>{1004});
        CHECK_EQ(s->early_flags, 2u);
    }
}

static void test_connect_initial_structure()
{
    const Bytes ci = mcs_connect_initial(Bytes(400, 0x55));
    CHECK(ci[0] == 0x7F && ci[1] == 0x65 && ci[2] == 0x82);
    CHECK_EQ(static_cast<size_t>(ci[3] << 8 | ci[4]), ci.size() - 5);
    // the user data octet string ends the PDU
    CHECK(ci[ci.size() - 400 - 4] == 0x04 && ci[ci.size() - 400 - 3] == 0x82);
}


static std::string zeros_hex(size_t n) { return std::string(2 * n, '0'); }

// Client data blocks field by field ([MS-RDPBCGR] 2.2.1.3.2 - 2.2.1.3.5).
static void test_client_data_all_fields()
{
    ClientCoreSettings s;
    s.width = 1280;
    s.height = 720;
    s.keyboard_layout = 0x407;
    s.client_build = 0x1234;
    s.client_name = "host";
    s.keyboard_type = 7;
    s.keyboard_subtype = 2;
    s.keyboard_function_keys = 13;
    s.selected_protocol = 1;
    s.connection_type = 6;
    s.physical_width_mm = 600;
    s.physical_height_mm = 340;
    s.desktop_scale = 150;
    s.device_scale = 140;
    s.channels = {"drdynvc", "cliprdr"};
    std::string core = "01c0 ea00"     // CS_CORE, 234 bytes
                       "04000800"      // version 8.4
                       "0005 d002"     // 1280x720
                       "01ca"          // colorDepth RNS_UD_COLOR_8BPP
                       "03aa"          // SASSequence RNS_UD_SAS_DEL
                       "07040000"      // keyboardLayout
                       "34120000"      // clientBuild
                       "68006f0073007400" + zeros_hex(24) +  // clientName "host", 32 bytes
                       "07000000 02000000 0d000000" + zeros_hex(64) +  // keyboard, imeFileName
                       "01ca"          // postBeta2ColorDepth
                       "0100"          // clientProductId
                       "00000000"      // serialNumber
                       "1800"          // highColorDepth 24
                       "0f00"          // supportedColorDepths 24 16 15 32
                       "6f03" +        // earlyCapabilityFlags: ERRINFO WANT_32BPP STATUSINFO STRONG_KEYS
                                       // VALID_CONNECTION_TYPE MONITOR_LAYOUT DYNVC_GFX DYNAMIC_TIME_ZONE
                       zeros_hex(64) + // clientDigProductId
                       "06 00"         // connectionType LAN, pad
                       "01000000"      // serverSelectedProtocol
                       "58020000 54010000"  // physical size
                       "0000"          // landscape
                       "96000000 8c000000";  // scale factors
    std::string security = "02c0 0c00 00000000 00000000";
    std::string net = "03c0 2000 02000000"
                      "647264796e766300 000000c0"   // drdynvc: INITIALIZED ENCRYPT_RDP
                      "636c697072647200 000000c0";
    std::string cluster = "04c0 0c00 0d000000 00000000";  // REDIRECTION_SUPPORTED, version 4
    CHECK_BYTES(gcc_client_data(s), test::from_hex((core + security + net + cluster).c_str()));
    // no channels: no CS_NET
    s.channels.clear();
    CHECK_BYTES(gcc_client_data(s), test::from_hex((core + security + cluster).c_str()));
}

// The whole MCS Connect Initial, decoded with a minimal BER reader written
// here ([MS-RDPBCGR] 2.2.1.3, T.125).
struct Ber
{
    Reader r;
    explicit Ber(ByteView b) : r(b) {}
    size_t len()
    {
        const uint8_t b = r.u8();
        if (b < 0x80)
            return b;
        size_t n = 0;
        for (int i = 0; i < (b & 0x7F); i++)
            n = n << 8 | r.u8();
        return n;
    }
    ByteView tlv(uint8_t tag)
    {
        if (r.u8() != tag) {
            r.fail();
            return {};
        }
        return r.bytes(len());
    }
    uint32_t integer()
    {
        const ByteView v = tlv(0x02);
        uint32_t x = 0;
        for (uint8_t b : v)
            x = x << 8 | b;
        return x;
    }
};

static void test_connect_initial_fields()
{
    const Bytes user_data = test::random_bytes(300, 5);
    const Bytes ci = mcs_connect_initial(user_data);
    Ber top(ci);
    CHECK(top.r.u8() == 0x7F && top.r.u8() == 0x65);
    Ber b(top.r.bytes(top.len()));
    CHECK(top.r.ok() && top.r.empty());
    CHECK_BYTES(b.tlv(0x04), Bytes{1});     // callingDomainSelector
    CHECK_BYTES(b.tlv(0x04), Bytes{1});     // calledDomainSelector
    CHECK_BYTES(b.tlv(0x01), Bytes{0xFF});  // upwardFlag TRUE
    const std::vector<uint32_t> want[3] = {
        {34, 2, 0, 1, 0, 1, 0xFFFF, 2},          // target
        {1, 1, 1, 1, 0, 1, 0x420, 2},            // minimum
        {0xFFFF, 0xFC17, 0xFFFF, 1, 0, 1, 0xFFFF, 2},  // maximum
    };
    for (const auto& w : want) {
        Ber p(b.tlv(0x30));
        std::vector<uint32_t> got;
        while (p.r.ok() && !p.r.empty())
            got.push_back(p.integer());
        CHECK(p.r.ok());
        CHECK(got == w);
    }
    const ByteView ud = b.tlv(0x04);
    CHECK(Bytes(ud.begin(), ud.end()) == user_data);
    CHECK(b.r.ok() && b.r.empty());
    // short and medium BER lengths
    for (size_t n : {0u, 5u, 0x7Fu, 0x80u, 0xFFu, 0x100u, 0x1234u}) {
        const Bytes c = mcs_connect_initial(Bytes(n, 0));
        Ber t(c);
        t.r.u8();
        t.r.u8();
        const size_t l = t.len();
        CHECK(t.r.ok() && l == t.r.remaining());
    }
}

// The MCS PDUs the client sends, against [MS-RDPBCGR] 4.1 examples.
static void test_send_data_lengths()
{
    for (size_t n : {0u, 1u, 0x7Fu, 0x80u, 0x3FFFu}) {
        const Bytes d(n, 0x5A);
        const Bytes p = mcs_send_data_request(1007, 1003, d);
        const auto s = fake::parse_send_data_request(urdpc::x224_data(p));
        CHECK(s && s->user == 1007 && s->channel == 1003 && s->data == d);
        CHECK_EQ(p.size(), 6 + (n > 0x7F ? 2 : 1) + n);
    }
}

static void test_domain_pdu_variants()
{
    // attach user confirm without initiator (failure)
    auto p = parse_mcs_domain_pdu(test::from_hex("2c01"));
    CHECK(p && p->type == McsPduType::AttachUserConfirm && p->result == 1 && p->initiator == 0);
    // channel join confirm without channelId
    p = parse_mcs_domain_pdu(test::from_hex("3c0e 0006 03ef"));
    CHECK(p && p->type == McsPduType::ChannelJoinConfirm && p->result == 14 && p->requested == 1007 &&
          p->channel == 0);
    // send data indication with a two-byte length
    Bytes sdi = test::from_hex("68 0001 03eb 70 8100");
    sdi.insert(sdi.end(), 0x100, 7);
    p = parse_mcs_domain_pdu(sdi);
    CHECK(p && p->data.size() == 0x100);
    // unknown PDU type
    CHECK(!parse_mcs_domain_pdu(test::from_hex("ff00")));
    CHECK(!parse_mcs_domain_pdu({}));
    // every disconnect reason
    for (uint8_t reason = 0; reason < 8; reason++) {
        const Bytes d = {static_cast<uint8_t>(0x20 | reason >> 1), static_cast<uint8_t>((reason & 1) << 7)};
        p = parse_mcs_domain_pdu(d);
        CHECK(p && p->type == McsPduType::DisconnectProviderUltimatum && p->reason == reason);
    }
}

static void test_server_blocks_variants()
{
    // with message channel and multitransport blocks, and an unknown block
    Bytes blocks = fake::server_blocks({});
    const Bytes extra = test::from_hex("04 0c 06 00 ed 03  08 0c 08 00 05 03 00 00  99 0c 05 00 01");
    blocks.insert(blocks.end(), extra.begin(), extra.end());
    auto s = parse_mcs_connect_response(fake::connect_response_payload(blocks));
    CHECK(s && s->message_channel == 1005 && s->multitransport_flags == 0x305);
    // a core block of version only (old servers)
    s = parse_mcs_connect_response(fake::connect_response_payload(
        test::from_hex("01 0c 08 00 04 00 08 00  03 0c 08 00 eb 03 00 00")));
    CHECK(s && s->version == 0x00080004 && s->requested_protocols == 0 && s->io_channel == 1003);
    // core block with requested protocols but no early flags
    s = parse_mcs_connect_response(fake::connect_response_payload(
        test::from_hex("01 0c 0c 00 04 00 08 00 03 00 00 00  03 0c 08 00 eb 03 00 00")));
    CHECK(s && s->requested_protocols == 3 && s->early_flags == 0);
    // block length below its header
    CHECK(!parse_mcs_connect_response(fake::connect_response_payload(test::from_hex("01 0c 03 00"))));
    // a net block announcing more channels than it holds
    CHECK(!parse_mcs_connect_response(fake::connect_response_payload(test::from_hex("03 0c 0a 00 eb 03 02 00 ec 03"))));
    // a security block shorter than its fields
    CHECK(!parse_mcs_connect_response(fake::connect_response_payload(test::from_hex("02 0c 08 00 00 00 00 00"))));
}

static void test_connect_response_header_errors()
{
    const Bytes good = fake::connect_response_payload(fake::server_blocks({}));
    CHECK(parse_mcs_connect_response(good));
    // corrupt each structural byte in turn: tags, OID, McDn key
    for (size_t i : {0u, 1u, 3u, 6u, 9u}) {
        Bytes b = good;
        b[i] ^= 0x01;
        CHECK(!parse_mcs_connect_response(b));
    }
    const std::string key = "McDn";
    auto pos = std::search(good.begin(), good.end(), key.begin(), key.end()) - good.begin();
    Bytes b = good;
    b[static_cast<size_t>(pos)] = 'X';
    CHECK(!parse_mcs_connect_response(b));
    const Bytes oid = {0x00, 0x14, 0x7C, 0x00, 0x01};
    pos = std::search(good.begin(), good.end(), oid.begin(), oid.end()) - good.begin();
    b = good;
    b[static_cast<size_t>(pos) + 4] = 0x02;
    CHECK(!parse_mcs_connect_response(b));
    // result octet string longer than one byte
    b = good;
    b.insert(b.begin() + 5, 0x00);
    b[4] = 2;
    b[2] = static_cast<uint8_t>(b[2] + 1);
    CHECK(!parse_mcs_connect_response(b));
}


static void test_ber_per_helpers()
{
    auto ber_len = [](size_t n) {
        Writer w;
        detail::ber_length(w, n);
        return w.take();
    };
    CHECK_BYTES(ber_len(0x7F), test::from_hex("7f"));
    CHECK_BYTES(ber_len(0x80), test::from_hex("8180"));
    CHECK_BYTES(ber_len(0xFF), test::from_hex("81ff"));
    CHECK_BYTES(ber_len(0x100), test::from_hex("820100"));
    auto ber_int = [](uint32_t v) {
        Writer w;
        detail::ber_integer(w, v);
        return w.take();
    };
    CHECK_BYTES(ber_int(0x7F), test::from_hex("02 01 7f"));
    CHECK_BYTES(ber_int(0x80), test::from_hex("02 02 0080"));
    CHECK_BYTES(ber_int(0x7FFF), test::from_hex("02 02 7fff"));
    CHECK_BYTES(ber_int(0x8000), test::from_hex("02 03 008000"));
    CHECK_BYTES(ber_int(0x7FFFFF), test::from_hex("02 03 7fffff"));
    CHECK_BYTES(ber_int(0x800000), test::from_hex("02 04 00800000"));
    CHECK_BYTES(ber_int(0x12345678), test::from_hex("02 04 12345678"));
    auto rd_ber = [](const char* hex, size_t* v) {
        const Bytes b = test::from_hex(hex);
        Reader r(b);
        *v = detail::read_ber_length(r);
        return r.ok();
    };
    size_t v = 0;
    CHECK(rd_ber("7f", &v) && v == 0x7F);
    CHECK(rd_ber("8180", &v) && v == 0x80);
    CHECK(rd_ber("820102", &v) && v == 0x102);
    CHECK(!rd_ber("80", &v));       // indefinite form
    CHECK(!rd_ber("83010203", &v));  // 3-byte lengths not accepted
    CHECK(!rd_ber("81", &v));
    auto per_len = [](size_t n) {
        Writer w;
        detail::per_length(w, n);
        return w.take();
    };
    CHECK_BYTES(per_len(0x7F), test::from_hex("7f"));
    CHECK_BYTES(per_len(0x80), test::from_hex("8080"));
    CHECK_BYTES(per_len(0x3FFF), test::from_hex("bfff"));
    auto rd_per = [](const char* hex, size_t* v) {
        const Bytes b = test::from_hex(hex);
        Reader r(b);
        *v = detail::read_per_length(r);
        return r.ok();
    };
    CHECK(rd_per("7f", &v) && v == 0x7F);
    CHECK(rd_per("8080", &v) && v == 0x80);
    CHECK(rd_per("bfff", &v) && v == 0x3FFF);
    CHECK(!rd_per("c001", &v));  // fragmented
    CHECK(!rd_per("80", &v));
}

static void test_domain_pdu_fields()
{
    // attach user confirm without the initiator (bit 1 clear, bit 0 set)
    auto a = parse_mcs_domain_pdu(test::from_hex("2d 00"));
    CHECK(a && a->type == McsPduType::AttachUserConfirm && a->result == 0 && a->initiator == 0);
    a = parse_mcs_domain_pdu(test::from_hex("2e 00 0006"));
    CHECK(a && a->initiator == 1007);
    // channel join confirm: initiator offset by 1001, channel only with bit 1
    auto c = parse_mcs_domain_pdu(test::from_hex("3d 00 0006 03ec"));
    CHECK(c && c->type == McsPduType::ChannelJoinConfirm && c->initiator == 1007 && c->requested == 1004 &&
          c->channel == 0);
    c = parse_mcs_domain_pdu(test::from_hex("3e 05 0007 03ec 03ed"));
    CHECK(c && c->result == 5 && c->initiator == 1008 && c->channel == 1005);
}

static void test_server_block_edges()
{
    auto parse = [](const Bytes& blocks) {
        return parse_mcs_connect_response(urdpc::x224_data_payload(urdpc::x224_data(
                                                                        fake::connect_response_payload(blocks)))
                                              .value_or(ByteView{}));
    };
    Bytes b = fake::server_blocks({});
    // an empty unknown block (length 4) is fine, length 3 is not
    Bytes ok = b;
    for (uint8_t x : {0x99, 0x0C, 0x04, 0x00})
        ok.push_back(x);
    CHECK(parse(ok).has_value());
    Bytes bad = b;
    for (uint8_t x : {0x99, 0x0C, 0x03, 0x00})
        bad.push_back(x);
    CHECK(!parse(bad));
    // a second SC_NET replaces the channel list
    Bytes two = b;
    const Bytes net = test::from_hex("030c 0c00 eb03 0100 f103 0000");
    two.insert(two.end(), net.begin(), net.end());
    auto s = parse(two);
    CHECK(s && s->channel_ids == std::vector<uint16_t>{1009});
}

static void test_connect_response_inner_truncated()
{
    Bytes p = fake::connect_response_payload(fake::server_blocks({}));
    // shorten the result TLV's container: the outer length stays right
    // 7f66 <len> 0a 01 00 ...: make the result length claim 2 bytes
    for (size_t i = 0; i + 2 < p.size(); i++)
        if (p[i] == 0x0A && p[i + 1] == 0x01 && p[i + 2] == 0x00) {
            p[i + 1] = 0x02;
            break;
        }
    CHECK(!parse_mcs_connect_response(p));
    // the inner GCC data running past the outer container
    Bytes q = fake::connect_response_payload(fake::server_blocks({}));
    q.resize(q.size() - 1);
    CHECK(!parse_mcs_connect_response(q));
}

int main()
{
    test_domain_pdus_spec_examples();
    test_send_data();
    test_disconnect_reason();
    test_gcc_request_header();
    test_client_data_blocks();
    test_connect_response();
    test_connect_initial_structure();
    test_connect_response_freerdp();
    test_client_data_all_fields();
    test_connect_initial_fields();
    test_send_data_lengths();
    test_domain_pdu_variants();
    test_server_blocks_variants();
    test_connect_response_header_errors();
    test_ber_per_helpers();
    test_domain_pdu_fields();
    test_server_block_edges();
    test_connect_response_inner_truncated();
    return test::result();
}
