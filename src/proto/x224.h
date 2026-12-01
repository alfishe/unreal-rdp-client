// SPDX-License-Identifier: GPL-3.0-or-later
// TPKT (RFC 1006), X.224 class 0 (ISO 8073) and RDP negotiation
// ([MS-RDPBCGR] 2.2.1.1, 2.2.1.2).
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "proto/buffer.h"

namespace urdpc {

// requestedProtocols / selectedProtocol bits
enum : uint32_t {
    kProtocolRdp = 0x0,
    kProtocolSsl = 0x1,
    kProtocolHybrid = 0x2,
    kProtocolRdstls = 0x4,
    kProtocolHybridEx = 0x8,
    kProtocolRdsaad = 0x10,
};

// Frames on the wire start either with TPKT (0x03) or a fast-path header.
// Returns the total length of the frame starting at `data` if its header is
// complete, 0 if more bytes are needed, nullopt if it cannot be a frame.
std::optional<size_t> frame_length(ByteView data);

// Wraps payload in a TPKT header.
Bytes tpkt(ByteView payload);

// X.224 Data TPDU header (LI=2, DT, EOT) + payload, inside TPKT.
Bytes x224_data(ByteView payload);

// Strips TPKT and the X.224 Data header. Fails on anything else.
std::optional<ByteView> x224_data_payload(ByteView frame);

struct ConnectionRequest
{
    std::string cookie;        // "Cookie: mstshash=<cookie>\r\n", omitted if empty
    uint32_t protocols = kProtocolSsl;
    uint8_t flags = 0;         // RDP_NEG_REQ flags
};
Bytes x224_connection_request(const ConnectionRequest& req);

struct ConnectionConfirm
{
    bool negotiated = false;   // an RDP_NEG_RSP was present
    uint8_t flags = 0;         // RDP_NEG_RSP flags
    uint32_t selected = kProtocolRdp;
    std::optional<uint32_t> failure;  // RDP_NEG_FAILURE code
};
std::optional<ConnectionConfirm> parse_connection_confirm(ByteView frame);

}  // namespace urdpc
