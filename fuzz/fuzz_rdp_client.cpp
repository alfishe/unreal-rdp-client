// SPDX-License-Identifier: GPL-3.0-or-later
// The whole client: a scripted prefix brings it to the active state with the
// graphics channel open, then the fuzzer input follows as server bytes.
#include <cstring>

#include "client/rdp_client.h"
#include "../tests/fake_server.h"

using namespace urdpc;

namespace {

struct Ev : ClientEvents
{
};

Bytes& prefix()
{
    static Bytes p = [] {
        Bytes all;
        auto add = [&](const Bytes& b) { all.insert(all.end(), b.begin(), b.end()); };
        add(urdpc::x224_data(fake::connect_response_payload(fake::server_blocks({}))));
        add(fake::attach_user_confirm(1007));
        for (uint16_t ch : {1007, 1003, 1004})
            add(fake::channel_join_confirm(1007, ch));
        add(fake::send_data_indication(1003, fake::license_valid_client()));
        add(fake::send_data_indication(1003, fake::demand_active(0x103EA, 1280, 720)));
        add(fake::send_data_indication(1003, fake::font_map(0x103EA)));
        Bytes caps = {0x50, 0x00, 0x02, 0x00};
        add(fake::send_data_indication(1004, fake::channel_message(caps)));
        Bytes create = {0x10, 0x03};
        const char* n = kGfxChannelName;
        create.insert(create.end(), n, n + std::strlen(n) + 1);
        add(fake::send_data_indication(1004, fake::channel_message(create)));
        return all;
    }();
    return p;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    Ev ev;
    RdpClient c(ClientConfig{}, &ev);
    c.start();
    c.receive(fake::connection_confirm(kProtocolSsl));
    c.tls_established();
    if (!c.receive(prefix()) || c.state() != RdpClient::State::Active)
        __builtin_trap();
    // input in chunks to exercise reassembly
    size_t off = 0;
    while (off < size) {
        const size_t n = std::min<size_t>(size - off, 1 + (off * 131 % 4096));
        if (!c.receive(ByteView(data + off, n)))
            break;
        off += n;
        if (c.can_change_layout())  // the request path, with sizes from the input
            c.request_size(data[off - 1] * 37u, data[off - 1] * 23u);
        c.take_output();
    }
    return 0;
}
