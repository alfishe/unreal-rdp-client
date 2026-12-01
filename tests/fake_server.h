// SPDX-License-Identifier: GPL-3.0-or-later
// Server side encoders and client PDU parsers for tests. Written from the
// specification independently of the client code paths they exercise.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "proto/buffer.h"
#include "proto/x224.h"

namespace fake {

using urdpc::ByteView;
using urdpc::Bytes;
using urdpc::Reader;
using urdpc::Writer;

inline Bytes connection_confirm(uint32_t selected)
{
    Writer t;
    t.u8(14);
    t.u8(0xD0);
    t.u16be(0);
    t.u16be(0x1234);
    t.u8(0);
    t.u8(0x02);
    t.u8(0);
    t.u16le(8);
    t.u32le(selected);
    return urdpc::tpkt(t.data());
}

inline void ber_len(Writer& w, size_t n)
{
    if (n < 0x80) {
        w.u8(static_cast<uint8_t>(n));
    } else {
        w.u8(0x82);
        w.u16be(static_cast<uint16_t>(n));
    }
}

inline void per_len(Writer& w, size_t n)
{
    if (n > 0x7F)
        w.u16be(static_cast<uint16_t>(n | 0x8000));
    else
        w.u8(static_cast<uint8_t>(n));
}

struct ServerBlocks
{
    uint16_t io = 1003;
    std::vector<uint16_t> channels = {1004};
    uint32_t encryption_method = 0;
    uint32_t encryption_level = 0;
};

inline Bytes server_blocks(const ServerBlocks& s)
{
    Writer w;
    w.u16le(0x0C01);
    w.u16le(16);
    w.u32le(0x00080004);
    w.u32le(1);
    w.u32le(0);
    w.u16le(0x0C02);
    w.u16le(12);
    w.u32le(s.encryption_method);
    w.u32le(s.encryption_level);
    const size_t pad = s.channels.size() % 2 ? 2 : 0;
    w.u16le(0x0C03);
    w.u16le(static_cast<uint16_t>(8 + 2 * s.channels.size() + pad));
    w.u16le(s.io);
    w.u16le(static_cast<uint16_t>(s.channels.size()));
    for (uint16_t c : s.channels)
        w.u16le(c);
    w.zeros(pad);
    return w.take();
}

// MCS Connect Response carrying a GCC Conference Create Response, as the
// X.224 data payload.
inline Bytes connect_response_payload(ByteView blocks)
{
    Writer g;
    g.u8(0x14);      // conferenceCreateResponse choice
    g.u16be(0x79F3 - 1001);  // nodeID
    g.u8(1);         // tag: integer, length 1
    g.u8(1);
    g.u8(0);         // result
    g.u8(1);         // one set
    g.u8(0xC0);
    g.u8(0);
    g.bytes("McDn", 4);
    per_len(g, blocks.size());
    g.bytes(blocks);

    Writer gcc;
    gcc.u8(0);
    gcc.u8(5);
    gcc.bytes(urdpc::Bytes{0x00, 0x14, 0x7C, 0x00, 0x01});
    gcc.u8(0x2A);  // ConnectData length: a constant on real servers
    gcc.bytes(g.data());

    Writer v;
    v.bytes(urdpc::Bytes{0x0A, 0x01, 0x00});  // result
    v.bytes(urdpc::Bytes{0x02, 0x01, 0x00});  // calledConnectId
    Writer dp;
    for (uint32_t x : {34u, 3u, 0u, 1u, 0u, 1u, 0xFFF8u, 2u}) {
        dp.u8(0x02);
        if (x < 0x80) {
            dp.u8(1);
            dp.u8(static_cast<uint8_t>(x));
        } else {
            dp.u8(3);
            dp.u8(0);
            dp.u16be(static_cast<uint16_t>(x));
        }
    }
    v.u8(0x30);
    ber_len(v, dp.size());
    v.bytes(dp.data());
    v.u8(0x04);
    ber_len(v, gcc.size());
    v.bytes(gcc.data());

    Writer w;
    w.u8(0x7F);
    w.u8(0x66);
    ber_len(w, v.size());
    w.bytes(v.data());
    return w.take();
}

inline Bytes attach_user_confirm(uint16_t user)
{
    Writer w;
    w.u8(0x2E);
    w.u8(0);
    w.u16be(static_cast<uint16_t>(user - 1001));
    return urdpc::x224_data(w.data());
}

inline Bytes channel_join_confirm(uint16_t user, uint16_t channel, uint8_t result = 0)
{
    Writer w;
    w.u8(0x3E);
    w.u8(result);
    w.u16be(static_cast<uint16_t>(user - 1001));
    w.u16be(channel);
    w.u16be(channel);
    return urdpc::x224_data(w.data());
}

inline Bytes send_data_indication(uint16_t channel, ByteView data)
{
    Writer w;
    w.u8(0x68);
    w.u16be(1002 - 1001);
    w.u16be(channel);
    w.u8(0x70);
    per_len(w, data.size());
    w.bytes(data);
    return urdpc::x224_data(w.data());
}

inline Bytes license_valid_client()
{
    Writer w;
    w.u16le(0x0080);  // SEC_LICENSE_PKT
    w.u16le(0);
    w.u8(0xFF);       // ERROR_ALERT
    w.u8(0x03);       // PREAMBLE_VERSION_3_0
    w.u16le(16);
    w.u32le(7);       // STATUS_VALID_CLIENT
    w.u32le(2);       // ST_NO_TRANSITION
    w.u16le(4);       // BB_ERROR_BLOB
    w.u16le(0);
    return w.take();
}

inline Bytes share_control(uint16_t type, ByteView body, uint16_t source = 0x03EA)
{
    Writer w;
    w.u16le(static_cast<uint16_t>(body.size() + 6));
    w.u16le(static_cast<uint16_t>(type | 0x10));
    w.u16le(source);
    w.bytes(body);
    return w.take();
}

inline Bytes demand_active(uint32_t share_id, uint16_t width, uint16_t height)
{
    Writer caps;
    // general with fast-path output
    caps.u16le(1);
    caps.u16le(24);
    caps.u16le(1);
    caps.u16le(3);
    caps.u16le(0x200);
    caps.u16le(0);
    caps.u16le(0);
    caps.u16le(0x0401 | 0x4);
    caps.zeros(8);
    // bitmap
    caps.u16le(2);
    caps.u16le(28);
    caps.u16le(32);
    caps.u16le(1);
    caps.u16le(1);
    caps.u16le(1);
    caps.u16le(width);
    caps.u16le(height);
    caps.zeros(12);
    // virtual channel with a chunk size
    caps.u16le(20);
    caps.u16le(12);
    caps.u32le(0);
    caps.u32le(1600);
    Writer b;
    b.u32le(share_id);
    b.u16le(4);
    b.u16le(static_cast<uint16_t>(caps.size() + 4));
    b.bytes("RDP", 4);
    b.u16le(3);
    b.u16le(0);
    b.bytes(caps.data());
    b.u32le(0);  // sessionId
    return share_control(0x1, b.data());
}

inline Bytes share_data(uint32_t share_id, uint8_t type2, ByteView body)
{
    Writer b;
    b.u32le(share_id);
    b.u8(0);
    b.u8(1);
    b.u16le(static_cast<uint16_t>(body.size() + 4));
    b.u8(type2);
    b.u8(0);
    b.u16le(0);
    b.bytes(body);
    return share_control(0x7, b.data());
}

inline Bytes font_map(uint32_t share_id)
{
    Writer b;
    b.u16le(0);
    b.u16le(0);
    b.u16le(3);
    b.u16le(4);
    return share_data(share_id, 40, b.data());
}

inline Bytes channel_message(ByteView msg)
{
    Writer w;
    w.u32le(static_cast<uint32_t>(msg.size()));
    w.u32le(0x03);
    w.bytes(msg);
    return w.take();
}

inline Bytes gfx_pdu(uint16_t cmd, ByteView body)
{
    Writer w;
    w.u16le(cmd);
    w.u16le(0);
    w.u32le(static_cast<uint32_t>(body.size() + 8));
    w.bytes(body);
    return w.take();
}

// ---- client PDU parsing ----

// Splits client output into TPKT / fast-path frames.
inline std::vector<Bytes> frames(ByteView out)
{
    std::vector<Bytes> f;
    size_t off = 0;
    while (off < out.size()) {
        const auto len = urdpc::frame_length(out.subspan(off));
        if (!len || *len == 0 || off + *len > out.size())
            break;
        f.emplace_back(out.begin() + static_cast<ptrdiff_t>(off),
                       out.begin() + static_cast<ptrdiff_t>(off + *len));
        off += *len;
    }
    return f;
}

struct SendData
{
    uint16_t user = 0;
    uint16_t channel = 0;
    Bytes data;
};

inline std::optional<SendData> parse_send_data_request(ByteView frame)
{
    const auto p = urdpc::x224_data_payload(frame);
    if (!p)
        return std::nullopt;
    Reader r(*p);
    if (r.u8() != 0x64)
        return std::nullopt;
    SendData s;
    s.user = static_cast<uint16_t>(r.u16be() + 1001);
    s.channel = r.u16be();
    r.u8();
    size_t n = r.u8();
    if (n & 0x80)
        n = (n & 0x7F) << 8 | r.u8();
    const ByteView d = r.bytes(n);
    if (!r.ok() || !r.empty())
        return std::nullopt;
    s.data.assign(d.begin(), d.end());
    return s;
}

// Static channel chunk -> message (single chunk only).
inline std::optional<Bytes> channel_payload(ByteView chunk)
{
    Reader r(chunk);
    const uint32_t len = r.u32le();
    const uint32_t flags = r.u32le();
    const ByteView d = r.rest();
    if (!r.ok() || (flags & 3) != 3 || d.size() != len)
        return std::nullopt;
    return Bytes(d.begin(), d.end());
}

}  // namespace fake
