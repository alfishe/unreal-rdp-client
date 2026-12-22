// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/rdp.h"

#include <algorithm>

namespace urdpc {
namespace {

uint16_t utf16_bytes(const std::string& s)
{
    return static_cast<uint16_t>(2 * utf8_to_utf16(s).size());
}

// Capability set: type, length (patched), body written by fn.
template <typename Fn>
void capability(Writer& w, uint16_t type, Fn&& fn, uint16_t* count)
{
    const size_t start = w.size();
    w.u16le(type);
    w.u16le(0);
    fn(w);
    w.put_u16le(start + 2, static_cast<uint16_t>(w.size() - start));
    (*count)++;
}

}  // namespace

Bytes client_info_pdu(const ClientInfo& in)
{
    Writer w;
    w.u16le(kSecInfoPkt);
    w.u16le(0);
    w.u32le(0);  // CodePage
    uint32_t flags = 0x00000001 |  // INFO_MOUSE
                     0x00000002 |  // INFO_DISABLECTRLALTDEL
                     0x00000010 |  // INFO_UNICODE
                     0x00000020 |  // INFO_MAXIMIZESHELL
                     0x00000040 |  // INFO_LOGONNOTIFY
                     0x00000100 |  // INFO_ENABLEWINDOWSKEY
                     0x00010000 |  // INFO_LOGONERRORS
                     0x00020000;   // INFO_MOUSE_HAS_WHEEL
    if (!in.audio)
        flags |= 0x00080000;  // INFO_NOAUDIOPLAYBACK
    if (in.autologon && !in.password.empty())
        flags |= 0x00000008;  // INFO_AUTOLOGON
    w.u32le(flags);
    w.u16le(utf16_bytes(in.domain));
    w.u16le(utf16_bytes(in.user));
    w.u16le(utf16_bytes(in.password));
    w.u16le(utf16_bytes(in.alternate_shell));
    w.u16le(utf16_bytes(in.working_dir));
    w.utf16(in.domain, true);
    w.utf16(in.user, true);
    w.utf16(in.password, true);
    w.utf16(in.alternate_shell, true);
    w.utf16(in.working_dir, true);
    // TS_EXTENDED_INFO_PACKET
    w.u16le(0x0002);  // AF_INET
    w.u16le(static_cast<uint16_t>(utf16_bytes(in.client_address) + 2));
    w.utf16(in.client_address, true);
    w.u16le(static_cast<uint16_t>(utf16_bytes(in.client_dir) + 2));
    w.utf16(in.client_dir, true);
    w.zeros(172);     // clientTimeZone: UTC, no daylight saving
    w.u32le(0);       // clientSessionId
    w.u32le(in.performance_flags);
    w.u16le(0);       // cbAutoReconnectCookie
    w.u16le(0);       // reserved1
    w.u16le(0);       // reserved2
    w.u16le(0);       // cbDynamicDSTTimeZoneKeyName
    w.u16le(1);       // dynamicDaylightTimeDisabled
    return w.take();
}

LicenseResult parse_license_pdu(ByteView pdu, uint8_t* msg_type)
{
    Reader r(pdu);
    const uint16_t flags = r.u16le();
    r.u16le();
    const uint8_t type = r.u8();
    r.u8();  // flags
    const uint16_t size = r.u16le();
    if (!r.ok() || !(flags & kSecLicensePkt) || size < 4 || size - 4u > r.remaining())
        return LicenseResult::Invalid;
    if (msg_type)
        *msg_type = type;
    if (type != 0xFF)  // ERROR_ALERT
        return LicenseResult::Unsupported;
    const uint32_t code = r.u32le();
    const uint32_t transition = r.u32le();
    if (!r.ok())
        return LicenseResult::Invalid;
    if (code == 0x00000007 && transition == 0x00000002)  // STATUS_VALID_CLIENT, ST_NO_TRANSITION
        return LicenseResult::Valid;
    return LicenseResult::Unsupported;
}

bool parse_share_control(Reader& r, ShareControl* out)
{
    const uint16_t total = r.u16le();
    if (!r.ok())
        return false;
    if (total == 0x8000) {  // flow control PDU: 8 bytes, nothing for us
        r.skip(6);
        out->type = 0;
        out->body = {};
        return r.ok();
    }
    if (total < 6)
        return false;
    const uint16_t type = r.u16le();
    out->source = r.u16le();
    out->type = type & 0x0F;
    out->body = r.bytes(total - 6u);
    return r.ok();
}

bool parse_share_data(ByteView body, ShareData* out)
{
    Reader r(body);
    out->share_id = r.u32le();
    r.u8();   // pad
    r.u8();   // streamId
    r.u16le();  // uncompressedLength
    out->type2 = r.u8();
    out->compression = r.u8();
    r.u16le();  // compressedLength
    out->body = r.rest();
    return r.ok();
}

std::optional<DemandActive> parse_demand_active(ByteView body)
{
    Reader r(body);
    DemandActive d;
    d.share_id = r.u32le();
    const uint16_t src_len = r.u16le();
    const uint16_t caps_len = r.u16le();
    r.skip(src_len);
    Reader caps = r.sub(caps_len);
    const uint16_t n = caps.u16le();
    caps.u16le();
    if (!r.ok() || !caps.ok())
        return std::nullopt;
    for (uint16_t i = 0; i < n; i++) {
        const uint16_t type = caps.u16le();
        const uint16_t len = caps.u16le();
        if (!caps.ok() || len < 4)
            return std::nullopt;
        Reader c = caps.sub(len - 4u);
        if (!caps.ok())
            return std::nullopt;
        d.capability_types.push_back(type);
        switch (type) {
        case 1:  // general
            c.skip(10);
            d.general_extra_flags = c.u16le();
            break;
        case 2:  // bitmap
            c.skip(8);
            d.desktop_width = c.u16le();
            d.desktop_height = c.u16le();
            break;
        case 8:  // pointer
            c.u16le();
            d.pointer_cache_size = c.u16le();
            if (c.remaining() >= 2)
                d.pointer_cache_size = c.u16le();
            break;
        case 13:  // input
            d.input_flags = c.u16le();
            break;
        case 20:  // virtual channel
            c.u32le();
            if (c.remaining() >= 4)
                d.vc_chunk_size = c.u32le();
            break;
        case 26:  // multifragment update
            d.multifrag_max = c.u32le();
            break;
        case 27:  // large pointer
            d.large_pointer_flags = c.u16le();
            break;
        case 28:  // surface commands
            d.surface_cmd_flags = c.u32le();
            break;
        case 30:  // frame acknowledge
            d.has_frame_ack = true;
            break;
        default:
            break;
        }
        if (!c.ok())
            return std::nullopt;
    }
    return d;
}

Bytes confirm_active_pdu(const DemandActive& demand, uint16_t user_id,
                         const ClientCapabilities& cc)
{
    Writer caps;
    uint16_t count = 0;
    capability(caps, 1, [](Writer& w) {  // general
        w.u16le(0);      // osMajorType: unspecified
        w.u16le(0);
        w.u16le(0x0200); // TS_CAPS_PROTOCOLVERSION
        w.u16le(0);
        w.u16le(0);      // compressionTypes
        w.u16le(0x0001 | // FASTPATH_OUTPUT_SUPPORTED
                0x0004 | // LONG_CREDENTIALS_SUPPORTED
                0x0008 | // AUTORECONNECT_SUPPORTED
                0x0010 | // ENC_SALTED_CHECKSUM
                0x0400); // NO_BITMAP_COMPRESSION_HDR
        w.u16le(0);      // updateCapabilityFlag
        w.u16le(0);      // remoteUnshareFlag
        w.u16le(0);      // compressionLevel
        w.u8(1);         // refreshRectSupport
        w.u8(1);         // suppressOutputSupport
    }, &count);
    capability(caps, 2, [&](Writer& w) {  // bitmap
        w.u16le(32);
        w.u16le(1);
        w.u16le(1);
        w.u16le(1);
        w.u16le(cc.width);
        w.u16le(cc.height);
        w.u16le(0);
        w.u16le(1);  // desktopResizeFlag
        w.u16le(1);  // bitmapCompressionFlag
        w.u8(0);     // highColorFlags
        w.u8(0x08);  // drawingFlags: DRAW_ALLOW_SKIP_ALPHA
        w.u16le(1);  // multipleRectangleSupport
        w.u16le(0);
    }, &count);
    capability(caps, 3, [](Writer& w) {  // order: no drawing orders
        w.zeros(16);  // terminalDescriptor
        w.u32le(0);
        w.u16le(1);   // desktopSaveXGranularity
        w.u16le(20);  // desktopSaveYGranularity
        w.u16le(0);
        w.u16le(1);   // maximumOrderLevel
        w.u16le(0);   // numberFonts
        w.u16le(0x0002 | 0x0008);  // NEGOTIATEORDERSUPPORT | ZEROBOUNDSDELTASSUPPORT
        w.zeros(32);  // orderSupport: none
        w.u16le(0);   // textFlags
        w.u16le(0);   // orderSupportExFlags
        w.u32le(0);
        w.u32le(0);   // desktopSaveSize
        w.u16le(0);
        w.u16le(0);
        w.u16le(0);   // textANSICodePage
        w.u16le(0);
    }, &count);
    capability(caps, 8, [](Writer& w) {  // pointer
        w.u16le(1);   // colorPointerFlag
        w.u16le(25);  // colorPointerCacheSize
        w.u16le(25);  // pointerCacheSize
    }, &count);
    capability(caps, 13, [&](Writer& w) {  // input
        w.u16le(0x0001 |  // INPUT_FLAG_SCANCODES
                0x0004 |  // INPUT_FLAG_MOUSEX
                0x0010 |  // INPUT_FLAG_UNICODE
                0x0020 |  // INPUT_FLAG_FASTPATH_INPUT2
                0x0100);  // TS_INPUT_FLAG_MOUSE_HWHEEL
        w.u16le(0);
        w.u32le(cc.keyboard_layout);
        w.u32le(4);   // keyboardType
        w.u32le(0);   // keyboardSubType
        w.u32le(12);  // keyboardFunctionKey
        w.zeros(64);  // imeFileName
    }, &count);
    capability(caps, 15, [](Writer& w) { w.u32le(0); }, &count);  // brush: default
    capability(caps, 16, [](Writer& w) {  // glyph cache: none
        w.zeros(40);
        w.u32le(0);
        w.u16le(0);  // GLYPH_SUPPORT_NONE
        w.u16le(0);
    }, &count);
    capability(caps, 17, [](Writer& w) {  // offscreen cache: none
        w.u32le(0);
        w.u16le(0);
        w.u16le(0);
    }, &count);
    capability(caps, 20, [&](Writer& w) {  // virtual channel
        w.u32le(0);  // no compression
        w.u32le(cc.vc_chunk_size);
    }, &count);
    capability(caps, 12, [](Writer& w) {  // sound
        w.u16le(0);
        w.u16le(0);
    }, &count);
    capability(caps, 5, [](Writer& w) {  // control
        w.u16le(0);
        w.u16le(0);
        w.u16le(2);  // CONTROLPRIORITY_NEVER
        w.u16le(2);
    }, &count);
    capability(caps, 7, [](Writer& w) {  // window activation
        w.zeros(8);
    }, &count);
    capability(caps, 9, [](Writer& w) {  // share
        w.u16le(0);
        w.u16le(0);
    }, &count);
    capability(caps, 14, [](Writer& w) {  // font
        w.u16le(1);  // FONTSUPPORT_FONTLIST
        w.u16le(0);
    }, &count);
    capability(caps, 26, [&](Writer& w) { w.u32le(cc.multifrag_max); }, &count);
    capability(caps, 27, [](Writer& w) {
        w.u16le(0x0001 | 0x0002);  // LARGE_POINTER_FLAG_96x96 | LARGE_POINTER_FLAG_384x384
    }, &count);
    capability(caps, 28, [](Writer& w) {  // surface commands
        w.u32le(0x02 |  // SURFCMDS_SET_SURFACE_BITS
                0x10 |  // SURFCMDS_FRAME_MARKER
                0x40);  // SURFCMDS_STREAM_SURFACE_BITS
        w.u32le(0);
    }, &count);

    static const char kSource[] = "URDPC";
    Writer w;
    w.u16le(0);  // totalLength, patched
    w.u16le(kPduConfirmActive | 0x10);
    w.u16le(user_id);
    w.u32le(demand.share_id);
    w.u16le(0x03EA);  // originatorId: server channel
    w.u16le(sizeof(kSource));
    w.u16le(static_cast<uint16_t>(caps.size() + 4));
    w.bytes(kSource, sizeof(kSource));
    w.u16le(count);
    w.u16le(0);
    w.bytes(caps.data());
    w.put_u16le(0, static_cast<uint16_t>(w.size()));
    return w.take();
}

Bytes share_data_pdu(uint32_t share_id, uint16_t user_id, uint8_t type2, ByteView body)
{
    Writer w(body.size() + 18);
    w.u16le(static_cast<uint16_t>(body.size() + 18));
    w.u16le(kPduData | 0x10);
    w.u16le(user_id);
    w.u32le(share_id);
    w.u8(0);
    w.u8(1);  // STREAM_LOW
    w.u16le(static_cast<uint16_t>(body.size() + 4));
    w.u8(type2);
    w.u8(0);
    w.u16le(0);
    w.bytes(body);
    return w.take();
}

Bytes synchronize_pdu(uint32_t share_id, uint16_t user_id, uint16_t target)
{
    Writer b;
    b.u16le(1);  // SYNCMSGTYPE_SYNC
    b.u16le(target);
    return share_data_pdu(share_id, user_id, kData2Synchronize, b.data());
}

Bytes control_pdu(uint32_t share_id, uint16_t user_id, uint16_t action)
{
    Writer b;
    b.u16le(action);
    b.u16le(0);
    b.u32le(0);
    return share_data_pdu(share_id, user_id, kData2Control, b.data());
}

Bytes font_list_pdu(uint32_t share_id, uint16_t user_id)
{
    Writer b;
    b.u16le(0);
    b.u16le(0);
    b.u16le(0x0003);  // FONTLIST_FIRST | FONTLIST_LAST
    b.u16le(0x0032);
    return share_data_pdu(share_id, user_id, kData2FontList, b.data());
}

Bytes refresh_rect_pdu(uint32_t share_id, uint16_t user_id, uint16_t left, uint16_t top,
                       uint16_t right, uint16_t bottom)
{
    Writer b;
    b.u8(1);
    b.zeros(3);
    b.u16le(left);
    b.u16le(top);
    b.u16le(right);
    b.u16le(bottom);
    return share_data_pdu(share_id, user_id, kData2RefreshRect, b.data());
}

Bytes suppress_output_pdu(uint32_t share_id, uint16_t user_id, bool allow, uint16_t width,
                          uint16_t height)
{
    Writer b;
    b.u8(allow ? 1 : 0);
    b.zeros(3);
    if (allow) {
        b.u16le(0);
        b.u16le(0);
        b.u16le(static_cast<uint16_t>(width - 1));
        b.u16le(static_cast<uint16_t>(height - 1));
    }
    return share_data_pdu(share_id, user_id, kData2SuppressOutput, b.data());
}

std::vector<Bytes> channel_chunks(ByteView message, uint32_t chunk_size, uint32_t extra_flags)
{
    std::vector<Bytes> out;
    if (chunk_size == 0)
        chunk_size = 1600;
    size_t off = 0;
    do {
        const size_t n = std::min<size_t>(chunk_size, message.size() - off);
        uint32_t flags = extra_flags;
        if (off == 0)
            flags |= kChannelFlagFirst;
        if (off + n == message.size())
            flags |= kChannelFlagLast;
        Writer w(n + 8);
        w.u32le(static_cast<uint32_t>(message.size()));
        w.u32le(flags);
        w.bytes(message.subspan(off, n));
        out.push_back(w.take());
        off += n;
    } while (off < message.size());
    return out;
}

ChannelAssembler::Result ChannelAssembler::push(ByteView chunk, ByteView* message)
{
    Reader r(chunk);
    const uint32_t length = r.u32le();
    const uint32_t flags = r.u32le();
    const ByteView data = r.rest();
    if (!r.ok())
        return Result::Error;
    if (flags & kChannelFlagFirst) {
        if (length > max_)
            return Result::Error;
        active_ = true;
        expected_ = length;
        buf_.clear();
        if (buf_.capacity() > (size_t{1} << 20))
            Bytes().swap(buf_);  // a big message's memory goes (a clipboard picture: tens of MB)
        if (flags & kChannelFlagLast) {  // single chunk: no copy
            active_ = false;
            if (data.size() != length)
                return Result::Error;
            *message = data;
            return Result::Complete;
        }
        // grows as data comes: a claimed length alone does not take memory
        buf_.reserve(std::min<size_t>(length, 1u << 20));
    } else if (!active_ || length != expected_) {
        active_ = false;
        return Result::Error;
    }
    if (buf_.size() + data.size() > expected_) {
        active_ = false;
        return Result::Error;
    }
    buf_.insert(buf_.end(), data.begin(), data.end());
    if (!(flags & kChannelFlagLast))
        return Result::Incomplete;
    active_ = false;
    if (buf_.size() != expected_)
        return Result::Error;
    *message = buf_;
    return Result::Complete;
}

std::string error_info_text(uint32_t code)
{
    switch (code) {
    case 0x00000001: return "disconnected by an administrative tool on the server";
    case 0x00000002: return "logged off by an administrative tool on the server";
    case 0x00000003: return "idle time limit reached";
    case 0x00000004: return "session time limit reached";
    case 0x00000005: return "another connection took over the session";
    case 0x00000006: return "the server ran out of memory";
    case 0x00000007: return "the server denied the connection";
    case 0x00000009: return "the user may not log on remotely";
    case 0x0000000B: return "the user disconnected the session on the server";
    case 0x0000000C: return "the user logged off on the server";
    default: return {};
    }
}

}  // namespace urdpc
