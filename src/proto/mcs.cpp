// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/mcs.h"

#include <array>

namespace urdpc {
namespace detail {

// ---- BER (connect PDUs) ----

void ber_length(Writer& w, size_t n)
{
    if (n < 0x80) {
        w.u8(static_cast<uint8_t>(n));
    } else if (n < 0x100) {
        w.u8(0x81);
        w.u8(static_cast<uint8_t>(n));
    } else {
        w.u8(0x82);
        w.u16be(static_cast<uint16_t>(n));
    }
}

void ber_integer(Writer& w, uint32_t v)
{
    w.u8(0x02);
    if (v < 0x80) {
        w.u8(1);
        w.u8(static_cast<uint8_t>(v));
    } else if (v < 0x8000) {
        w.u8(2);
        w.u16be(static_cast<uint16_t>(v));
    } else if (v < 0x800000) {
        w.u8(3);
        w.u8(static_cast<uint8_t>(v >> 16));
        w.u16be(static_cast<uint16_t>(v));
    } else {
        w.u8(4);
        w.u32be(v);
    }
}

// Reads a BER length; fails the reader on forms we do not accept.
size_t read_ber_length(Reader& r)
{
    const uint8_t b = r.u8();
    if (b < 0x80)
        return b;
    if (b == 0x81)
        return r.u8();
    if (b == 0x82)
        return r.u16be();
    r.fail();
    return 0;
}

// ---- PER (GCC and domain PDUs) ----

void per_length(Writer& w, size_t n)
{
    if (n > 0x7F)
        w.u16be(static_cast<uint16_t>(n | 0x8000));
    else
        w.u8(static_cast<uint8_t>(n));
}

size_t read_per_length(Reader& r)
{
    const uint8_t b = r.u8();
    if (b & 0x80) {
        if ((b & 0xC0) == 0xC0) {  // fragmented form, never used by RDP
            r.fail();
            return 0;
        }
        return static_cast<size_t>(b & 0x7F) << 8 | r.u8();
    }
    return b;
}

}  // namespace detail

namespace {

using detail::ber_integer;
using detail::ber_length;
using detail::per_length;
using detail::read_ber_length;
using detail::read_per_length;

void ber_tlv(Writer& w, uint8_t tag, ByteView value)
{
    w.u8(tag);
    ber_length(w, value.size());
    w.bytes(value);
}

void domain_parameters(Writer& w, const std::array<uint32_t, 8>& p)
{
    Writer s;
    for (uint32_t v : p)
        ber_integer(s, v);
    ber_tlv(w, 0x30, s.data());
}

// Reads tag + length and returns a sub reader over the value.
Reader read_ber_tlv(Reader& r, uint8_t tag)
{
    if (r.u8() != tag)
        r.fail();
    const size_t n = read_ber_length(r);
    return r.sub(n);
}

constexpr std::array<uint8_t, 5> kT124Oid = {0x00, 0x14, 0x7C, 0x00, 0x01};  // 0.0.20.124.0.1

}  // namespace

Bytes gcc_client_data(const ClientCoreSettings& s)
{
    Writer w;
    // CS_CORE
    const size_t core = w.size();
    w.u16le(0xC001);
    w.u16le(0);  // length, patched
    w.u32le(0x00080004);  // RDP 5.0+ (the version field caps at this value in practice)
    w.u16le(s.width);
    w.u16le(s.height);
    w.u16le(0xCA01);  // colorDepth: RNS_UD_COLOR_8BPP, superseded below
    w.u16le(0xAA03);  // SASSequence
    w.u32le(s.keyboard_layout);
    w.u32le(s.client_build);
    w.utf16_fixed(s.client_name, 16);
    w.u32le(s.keyboard_type);
    w.u32le(s.keyboard_subtype);
    w.u32le(s.keyboard_function_keys);
    w.zeros(64);      // imeFileName
    w.u16le(0xCA01);  // postBeta2ColorDepth
    w.u16le(1);       // clientProductId
    w.u32le(0);       // serialNumber
    w.u16le(24);      // highColorDepth; 32 bpp is requested through the flags
    w.u16le(0x000F);  // supportedColorDepths: 24, 16, 15, 32
    w.u16le(0x0001 |  // RNS_UD_CS_SUPPORT_ERRINFO_PDU
            0x0002 |  // RNS_UD_CS_WANT_32BPP_SESSION
            0x0004 |  // RNS_UD_CS_SUPPORT_STATUSINFO_PDU
            0x0008 |  // RNS_UD_CS_STRONG_ASYMMETRIC_KEYS
            0x0020 |  // RNS_UD_CS_VALID_CONNECTION_TYPE
            0x0040 |  // RNS_UD_CS_SUPPORT_MONITOR_LAYOUT_PDU
            0x0100 |  // RNS_UD_CS_SUPPORT_DYNVC_GFX_PROTOCOL
            0x0200);  // RNS_UD_CS_SUPPORT_DYNAMIC_TIME_ZONE
    // no RNS_UD_CS_SUPPORT_HEARTBEAT_PDU yet: it needs the message channel
    w.zeros(64);      // clientDigProductId
    w.u8(s.connection_type);
    w.u8(0);
    w.u32le(s.selected_protocol);
    w.u32le(s.physical_width_mm);
    w.u32le(s.physical_height_mm);
    w.u16le(0);  // ORIENTATION_LANDSCAPE
    w.u32le(s.desktop_scale);
    w.u32le(s.device_scale);
    w.put_u16le(core + 2, static_cast<uint16_t>(w.size() - core));

    // CS_SECURITY: no RDP encryption, TLS protects the connection
    w.u16le(0xC002);
    w.u16le(12);
    w.u32le(0);
    w.u32le(0);

    // CS_NET
    if (!s.channels.empty()) {
        w.u16le(0xC003);
        w.u16le(static_cast<uint16_t>(8 + 12 * s.channels.size()));
        w.u32le(static_cast<uint32_t>(s.channels.size()));
        for (const auto& name : s.channels) {
            char n[8] = {};
            for (size_t i = 0; i < 7 && i < name.size(); i++)
                n[i] = name[i];
            w.bytes(n, 8);
            w.u32le(0x80000000 |  // CHANNEL_OPTION_INITIALIZED
                    0x40000000);  // CHANNEL_OPTION_ENCRYPT_RDP
        }
    }

    // CS_CLUSTER: redirection supported, version 4
    w.u16le(0xC004);
    w.u16le(12);
    w.u32le(0x01 | (3 << 2));
    w.u32le(0);
    return w.take();
}

Bytes gcc_conference_create_request(ByteView client_data)
{
    Writer g;
    g.u8(0x00);  // ConnectGCCPDU: conferenceCreateRequest
    g.u8(0x08);  // optional userData present
    g.u8(0x00);  // conferenceName: numeric string, length 1 - 1
    g.u8(0x10);  // "1"
    g.u8(0x00);  // padding
    g.u8(0x01);  // one set of UserData
    g.u8(0xC0);  // value present, h221NonStandard
    g.u8(0x00);  // octet string length 4 - 4
    g.bytes("Duca", 4);
    per_length(g, client_data.size());
    g.bytes(client_data);

    Writer w;
    w.u8(0x00);  // Key: object
    w.u8(static_cast<uint8_t>(kT124Oid.size()));
    w.bytes(kT124Oid.data(), kT124Oid.size());
    per_length(w, g.size());
    w.bytes(g.data());
    return w.take();
}

Bytes mcs_connect_initial(ByteView gcc_request)
{
    Writer v;
    ber_tlv(v, 0x04, std::array<uint8_t, 1>{1});  // callingDomainSelector
    ber_tlv(v, 0x04, std::array<uint8_t, 1>{1});  // calledDomainSelector
    ber_tlv(v, 0x01, std::array<uint8_t, 1>{0xFF});  // upwardFlag
    domain_parameters(v, {34, 2, 0, 1, 0, 1, 0xFFFF, 2});         // target
    domain_parameters(v, {1, 1, 1, 1, 0, 1, 0x420, 2});           // minimum
    domain_parameters(v, {0xFFFF, 0xFC17, 0xFFFF, 1, 0, 1, 0xFFFF, 2});  // maximum
    ber_tlv(v, 0x04, gcc_request);

    Writer w;
    w.u8(0x7F);  // [APPLICATION 101], long tag form
    w.u8(0x65);
    ber_length(w, v.size());
    w.bytes(v.data());
    return w.take();
}

namespace {

bool parse_server_blocks(Reader r, ServerSettings* out)
{
    while (r.ok() && !r.empty()) {
        const uint16_t type = r.u16le();
        const uint16_t len = r.u16le();
        if (!r.ok() || len < 4)
            return false;
        Reader b = r.sub(len - 4u);
        switch (type) {
        case 0x0C01:  // SC_CORE
            out->version = b.u32le();
            if (b.remaining() >= 4)
                out->requested_protocols = b.u32le();
            if (b.remaining() >= 4)
                out->early_flags = b.u32le();
            break;
        case 0x0C02:  // SC_SECURITY
            out->encryption_method = b.u32le();
            out->encryption_level = b.u32le();
            break;
        case 0x0C03: {  // SC_NET
            out->io_channel = b.u16le();
            const uint16_t n = b.u16le();
            if (b.remaining() < 2u * n)
                return false;
            out->channel_ids.clear();
            for (uint16_t i = 0; i < n; i++)
                out->channel_ids.push_back(b.u16le());
            break;
        }
        case 0x0C04:  // SC_MCS_MSGCHANNEL
            out->message_channel = b.u16le();
            break;
        case 0x0C08:  // SC_MULTITRANSPORT
            out->multitransport_flags = b.u32le();
            break;
        default:
            break;  // unknown blocks are skipped
        }
        if (!b.ok())
            return false;
    }
    return r.ok();
}

}  // namespace

std::optional<ServerSettings> parse_mcs_connect_response(ByteView payload)
{
    Reader r(payload);
    if (r.u8() != 0x7F || r.u8() != 0x66)
        return std::nullopt;
    Reader c = r.sub(read_ber_length(r));
    Reader result = read_ber_tlv(c, 0x0A);
    if (!result.ok() || result.remaining() != 1 || result.u8() != 0)
        return std::nullopt;
    read_ber_tlv(c, 0x02);  // calledConnectId
    read_ber_tlv(c, 0x30);  // domainParameters
    Reader gcc = read_ber_tlv(c, 0x04);
    if (!c.ok() || !r.ok())
        return std::nullopt;

    // GCC Conference Create Response
    gcc.u8();  // Key choice: object
    if (gcc.u8() != kT124Oid.size())
        return std::nullopt;
    const ByteView oid = gcc.bytes(kT124Oid.size());
    if (!gcc.ok() || !std::equal(oid.begin(), oid.end(), kT124Oid.begin()))
        return std::nullopt;
    // ConnectData length: servers write the constant 0x2A whatever follows
    // (the [MS-RDPBCGR] 4.1.4 example does too), so it is read and ignored.
    read_per_length(gcc);
    Reader pdu = gcc;
    pdu.u8();     // ConnectGCCPDU choice: conferenceCreateResponse
    pdu.u16be();  // nodeID
    pdu.skip(read_per_length(pdu));  // tag (INTEGER)
    pdu.u8();     // result (ENUMERATED)
    pdu.u8();     // number of UserData sets
    pdu.u8();     // value present, h221NonStandard
    if (read_per_length(pdu) != 0)  // octet string of length 4 + 0
        return std::nullopt;
    const ByteView key = pdu.bytes(4);
    if (!pdu.ok() || std::string(key.begin(), key.end()) != "McDn")
        return std::nullopt;
    Reader blocks = pdu.sub(read_per_length(pdu));
    if (!pdu.ok())
        return std::nullopt;
    ServerSettings s;
    if (!parse_server_blocks(blocks, &s))
        return std::nullopt;
    return s;
}

Bytes mcs_erect_domain_request()
{
    return {0x04, 0x01, 0x00, 0x01, 0x00};  // subHeight 0, subInterval 0
}

Bytes mcs_attach_user_request() { return {0x28}; }

Bytes mcs_channel_join_request(uint16_t user_id, uint16_t channel_id)
{
    Writer w;
    w.u8(0x38);
    w.u16be(static_cast<uint16_t>(user_id - kMcsUserIdBase));
    w.u16be(channel_id);
    return w.take();
}

Bytes mcs_send_data_request(uint16_t user_id, uint16_t channel_id, ByteView data)
{
    Writer w(data.size() + 8);
    w.u8(0x64);
    w.u16be(static_cast<uint16_t>(user_id - kMcsUserIdBase));
    w.u16be(channel_id);
    w.u8(0x70);  // dataPriority high, segmentation begin | end
    per_length(w, data.size());
    w.bytes(data);
    return w.take();
}

std::optional<McsPdu> parse_mcs_domain_pdu(ByteView payload)
{
    Reader r(payload);
    const uint8_t b0 = r.u8();
    McsPdu p;
    switch (b0 >> 2) {
    case 11:  // AttachUserConfirm
        p.type = McsPduType::AttachUserConfirm;
        p.result = r.u8();
        if (b0 & 0x02)
            p.initiator = static_cast<uint16_t>(r.u16be() + kMcsUserIdBase);
        break;
    case 15:  // ChannelJoinConfirm
        p.type = McsPduType::ChannelJoinConfirm;
        p.result = r.u8();
        p.initiator = static_cast<uint16_t>(r.u16be() + kMcsUserIdBase);
        p.requested = r.u16be();
        if (b0 & 0x02)
            p.channel = r.u16be();
        break;
    case 26: {  // SendDataIndication
        p.type = McsPduType::SendDataIndication;
        p.initiator = static_cast<uint16_t>(r.u16be() + kMcsUserIdBase);
        p.channel = r.u16be();
        r.u8();  // priority, segmentation
        const size_t n = read_per_length(r);
        p.data = r.bytes(n);
        break;
    }
    case 8: {  // DisconnectProviderUltimatum
        p.type = McsPduType::DisconnectProviderUltimatum;
        const uint8_t b1 = r.u8();
        // 6-bit choice, then the 3-bit reason across the byte boundary
        p.reason = static_cast<uint8_t>((b0 & 0x03) << 1 | b1 >> 7);
        break;
    }
    default:
        return std::nullopt;
    }
    if (!r.ok())
        return std::nullopt;
    return p;
}

}  // namespace urdpc
