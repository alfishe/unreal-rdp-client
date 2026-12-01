// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/x224.h"

namespace urdpc {

std::optional<size_t> frame_length(ByteView d)
{
    if (d.empty())
        return 0;
    if (d[0] == 0x03) {
        if (d.size() < 4)
            return 0;
        const size_t len = static_cast<size_t>(d[2]) << 8 | d[3];
        if (len < 4)
            return std::nullopt;
        return len;
    }
    // fast-path: action bits must be FASTPATH_OUTPUT_ACTION_FASTPATH (0)
    if ((d[0] & 0x03) != 0)
        return std::nullopt;
    if (d.size() < 2)
        return 0;
    size_t len = d[1];
    if (len & 0x80) {
        if (d.size() < 3)
            return 0;
        len = (len & 0x7F) << 8 | d[2];
        if (len < 3)
            return std::nullopt;
    } else if (len < 2) {
        return std::nullopt;
    }
    return len;
}

Bytes tpkt(ByteView payload)
{
    Writer w(payload.size() + 4);
    w.u8(3);
    w.u8(0);
    w.u16be(static_cast<uint16_t>(payload.size() + 4));
    w.bytes(payload);
    return w.take();
}

Bytes x224_data(ByteView payload)
{
    Writer w(payload.size() + 7);
    w.u8(3);
    w.u8(0);
    w.u16be(static_cast<uint16_t>(payload.size() + 7));
    w.u8(2);     // LI
    w.u8(0xF0);  // DT
    w.u8(0x80);  // EOT
    w.bytes(payload);
    return w.take();
}

std::optional<ByteView> x224_data_payload(ByteView frame)
{
    Reader r(frame);
    if (r.u8() != 3)
        return std::nullopt;
    r.skip(1);
    const uint16_t len = r.u16be();
    if (!r.ok() || len != frame.size())
        return std::nullopt;
    const uint8_t li = r.u8();
    const uint8_t code = r.u8();
    if (!r.ok() || li != 2 || code != 0xF0)
        return std::nullopt;
    r.skip(1);  // EOT
    if (!r.ok())
        return std::nullopt;
    return r.rest();
}

Bytes x224_connection_request(const ConnectionRequest& req)
{
    Writer v;
    if (!req.cookie.empty()) {
        const std::string c = "Cookie: mstshash=" + req.cookie + "\r\n";
        v.bytes(c.data(), c.size());
    }
    v.u8(0x01);  // TYPE_RDP_NEG_REQ
    v.u8(req.flags);
    v.u16le(8);
    v.u32le(req.protocols);

    Writer t;
    t.u8(static_cast<uint8_t>(6 + v.size()));  // LI: header after LI
    t.u8(0xE0);                                  // CR, credit 0
    t.u16be(0);                                  // DST-REF
    t.u16be(0);                                  // SRC-REF
    t.u8(0);                                     // class 0
    t.bytes(v.data());
    return tpkt(t.data());
}

std::optional<ConnectionConfirm> parse_connection_confirm(ByteView frame)
{
    Reader r(frame);
    if (r.u8() != 3)
        return std::nullopt;
    r.skip(1);
    const uint16_t len = r.u16be();
    if (!r.ok() || len != frame.size())
        return std::nullopt;
    const uint8_t li = r.u8();
    const uint8_t code = r.u8();
    if (!r.ok() || (code & 0xF0) != 0xD0 || li < 6 || li + 5u != len)
        return std::nullopt;
    r.skip(5);  // DST-REF, SRC-REF, class
    ConnectionConfirm cc;
    if (r.remaining() >= 8) {
        const uint8_t type = r.u8();
        const uint8_t flags = r.u8();
        const uint16_t nlen = r.u16le();
        const uint32_t v = r.u32le();
        if (!r.ok() || nlen != 8)
            return std::nullopt;
        if (type == 0x02) {
            cc.negotiated = true;
            cc.flags = flags;
            cc.selected = v;
        } else if (type == 0x03) {
            cc.failure = v;
        } else {
            return std::nullopt;
        }
    }
    if (!r.ok() || !r.empty())
        return std::nullopt;
    return cc;
}

}  // namespace urdpc
