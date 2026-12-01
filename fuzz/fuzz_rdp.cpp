// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/rdp.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    const ByteView b(data, size);
    (void)parse_license_pdu(b);
    Reader r(b);
    while (r.ok() && !r.empty()) {
        ShareControl sc;
        if (!parse_share_control(r, &sc))
            break;
        if (const auto d = parse_demand_active(sc.body)) {
            const Bytes c = confirm_active_pdu(*d, 1007, ClientCapabilities{});
            (void)c;
        }
        ShareData sd;
        (void)parse_share_data(sc.body, &sd);
    }
    ChannelAssembler a(1 << 16);
    size_t off = 0;
    while (off < size) {
        const size_t n = std::min<size_t>(size - off, 1 + data[off] % 64);
        ByteView out;
        a.push(b.subspan(off, n), &out);
        off += n;
    }
    return 0;
}
