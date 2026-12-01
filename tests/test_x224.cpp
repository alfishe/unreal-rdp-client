// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "proto/x224.h"

using namespace urdpc;

// [MS-RDPBCGR] 4.1.1
static void test_connection_request_spec_example()
{
    ConnectionRequest req;
    req.cookie = "eltons";
    req.protocols = kProtocolRdp;
    CHECK_BYTES(x224_connection_request(req),
                test::from_hex("0300002c27e00000000000436f6f6b69653a206d737473686173683d656c746f6e730d0a"
                               "0100080000000000"));
}

// [MS-RDPBCGR] 4.1.2
static void test_connection_confirm_spec_example()
{
    const auto cc = parse_connection_confirm(test::from_hex("030000130ed000001234000200080000000000"));
    CHECK(cc.has_value());
    CHECK(cc && cc->negotiated);
    CHECK(cc && cc->selected == kProtocolRdp);
}

static void test_connection_confirm_variants()
{
    // TLS selected
    auto cc = parse_connection_confirm(test::from_hex("030000130ed000001234000200080001000000"));
    CHECK(cc && cc->selected == kProtocolSsl);
    // negotiation failure: SSL_NOT_ALLOWED_BY_SERVER (2)
    cc = parse_connection_confirm(test::from_hex("030000130ed000001234000300080002000000"));
    CHECK(cc && cc->failure && *cc->failure == 2);
    // no negotiation data (old server)
    cc = parse_connection_confirm(test::from_hex("0300000b06d00000123400"));
    CHECK(cc && !cc->negotiated);
    // wrong length in TPKT
    CHECK(!parse_connection_confirm(test::from_hex("030000140ed000001234000200080001000000")));
    // wrong LI
    CHECK(!parse_connection_confirm(test::from_hex("030000130dd000001234000200080001000000")));
    // not a CC
    CHECK(!parse_connection_confirm(test::from_hex("030000130ee000001234000200080001000000")));
    // trailing garbage inside the TPDU
    CHECK(!parse_connection_confirm(test::from_hex("030000140fd00000123400020008000100000000")));
}

static void test_frame_length()
{
    CHECK(frame_length({}) == std::optional<size_t>(0));
    CHECK(frame_length(test::from_hex("0300")) == std::optional<size_t>(0));
    CHECK(frame_length(test::from_hex("03000102")) == std::optional<size_t>(0x102));
    CHECK(!frame_length(test::from_hex("03000003")).has_value());  // shorter than its header
    CHECK(frame_length(test::from_hex("0005")) == std::optional<size_t>(5));
    CHECK(frame_length(test::from_hex("008123")) == std::optional<size_t>(0x123));
    CHECK(frame_length(test::from_hex("0081")) == std::optional<size_t>(0));
    CHECK(!frame_length(test::from_hex("0001")).has_value());
    CHECK(!frame_length(test::from_hex("01")).has_value());  // fast-path action must be 0
}

static void test_data_roundtrip()
{
    const Bytes payload = {1, 2, 3};
    const Bytes f = x224_data(payload);
    CHECK_BYTES(f, test::from_hex("0300000a02f080010203"));
    const auto p = x224_data_payload(f);
    CHECK(p && Bytes(p->begin(), p->end()) == payload);
    CHECK(!x224_data_payload(test::from_hex("0300000a02f180010203")));
}

int main()
{
    test_connection_request_spec_example();
    test_connection_confirm_spec_example();
    test_connection_confirm_variants();
    test_frame_length();
    test_data_roundtrip();
    return test::result();
}
