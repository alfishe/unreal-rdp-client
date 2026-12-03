// SPDX-License-Identifier: GPL-3.0-or-later
// Device redirection's core with no devices (proto/rdpdr.h), byte for byte
// against [MS-RDPEFS]. Regression: without this channel a Windows server
// sent no sound at all.
#include "check.h"
#include "proto/rdpdr.h"

using namespace urdpc;
using test::from_hex;

namespace {

std::vector<Bytes> send(RdpdrClient& c, const char* hex, bool* ok = nullptr)
{
    std::vector<Bytes> out;
    const Bytes m = from_hex(hex);
    const bool r = c.receive(m, &out);
    if (ok)
        *ok = r;
    return out;
}

void test_exchange()
{
    RdpdrClient c("urdpc");
    bool ok = false;
    // Server Announce (2.2.2.2): version 1.12, client id 2
    auto out = send(c, "72446e4901000c0002000000", &ok);
    CHECK(ok && out.size() == 2);
    if (out.size() == 2) {
        CHECK_BYTES(out[0], from_hex("7244434301000c0002000000"));  // Client Announce Reply
        // Client Name Request: Unicode, code page 0, 12 bytes, "urdpc" terminated
        CHECK_BYTES(out[1], from_hex("72444e4301000000000000000c000000750072006400700063000000"));
    }
    CHECK(!c.ready());
    // Server Core Capability Request (2.2.2.7): one general set; answered with the general set
    out = send(c, "7244505301000000010028000200000000000000000000000100" "0c00ffff0000000000000700000000000000000000000000", &ok);
    CHECK(ok && out.size() == 1);
    if (out.size() == 1)
        CHECK_BYTES(out[0], from_hex("72445043010000000100" "2c00" "02000000" "00000000" "00000000" "0100" "0c00" "ffff0000" "00000000"
                                     "07000000" "00000000" "00000000" "00000000"));
    // Server Client ID Confirm (2.2.2.6): the device list, empty
    out = send(c, "7244434301000c0002000000", &ok);
    CHECK(ok && out.size() == 1 && c.ready());
    if (out.size() == 1)
        CHECK_BYTES(out[0], from_hex("7244414400000000"));
    // User Logged On (2.2.2.5): the list again
    out = send(c, "72444c55", &ok);
    CHECK(ok && out.size() == 1);
    if (out.size() == 1)
        CHECK_BYTES(out[0], from_hex("7244414400000000"));
    // device I/O, printers: nothing to answer (no devices)
    out = send(c, "7244524901000000", &ok);
    CHECK(ok && out.empty());
    out = send(c, "52500100", &ok);
    CHECK(ok && out.empty());
}

void test_versions_and_errors()
{
    // a newer server: the client's version; an older one: the server's
    RdpdrClient a("x");
    auto out = send(a, "72446e4901000d0007000000");
    CHECK(out.size() == 2 && out[0] == from_hex("7244434301000c0007000000"));
    RdpdrClient b("x");
    out = send(b, "72446e490100050007000000");
    CHECK(out.size() == 2 && out[0] == from_hex("72444343010005000700000"  "0"));
    out = send(b, "7244505300000000");
    CHECK(out.size() == 1 && out[0].size() == 52 && out[0][26] == 5);  // protocolMinorVersion
    bool ok = true;
    RdpdrClient c("x");
    send(c, "724450530000", &ok);  // capabilities before the announce
    CHECK(!ok);
    send(c, "7244434301000c0002000000", &ok);  // a confirm before it
    CHECK(!ok);
    send(c, "724450", &ok);  // short
    CHECK(!ok);
    send(c, "72446e4902000c0002000000", &ok);  // version 2
    CHECK(!ok);
    send(c, "72446e4901000c00", &ok);  // no client id
    CHECK(!ok);
}

}  // namespace

int main()
{
    test_exchange();
    test_versions_and_errors();
    return test::result();
}
