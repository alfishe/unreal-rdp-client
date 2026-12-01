// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/fastpath.h"

namespace urdpc {

bool FastPathParser::parse(ByteView pdu, std::vector<FastPathUpdate>* out)
{
    keep_.clear();
    Reader r(pdu);
    const uint8_t hdr = r.u8();
    if ((hdr & 0x03) != 0)
        return false;
    if (hdr & 0x80)  // FASTPATH_OUTPUT_ENCRYPTED: RDP encryption, not with TLS
        return false;
    uint16_t len = r.u8();
    if (len & 0x80)
        len = static_cast<uint16_t>((len & 0x7F) << 8 | r.u8());
    if (!r.ok() || len != pdu.size())
        return false;
    while (r.ok() && !r.empty()) {
        const uint8_t uh = r.u8();
        const uint8_t code = uh & 0x0F;
        const uint8_t frag = (uh >> 4) & 0x03;
        if ((uh >> 6) & 0x02) {  // FASTPATH_OUTPUT_COMPRESSION_USED
            const uint8_t cflags = r.u8();
            if (cflags & 0x20)  // PACKET_COMPRESSED: bulk compression not negotiated
                return false;
        }
        const uint16_t size = r.u16le();
        const ByteView data = r.bytes(size);
        if (!r.ok())
            return false;
        switch (frag) {
        case 0:  // FASTPATH_FRAGMENT_SINGLE
            if (in_frag_)
                return false;
            out->push_back({code, data});
            break;
        case 2:  // FIRST
            if (in_frag_)
                return false;
            in_frag_ = true;
            frag_code_ = code;
            frag_.assign(data.begin(), data.end());
            break;
        case 3:  // NEXT
        case 1:  // LAST
            if (!in_frag_ || code != frag_code_ || frag_.size() + data.size() > max_)
                return false;
            frag_.insert(frag_.end(), data.begin(), data.end());
            if (frag == 1) {
                in_frag_ = false;
                keep_.push_back(std::move(frag_));
                frag_.clear();
                out->push_back({code, keep_.back()});
            }
            break;
        }
    }
    return r.ok();
}

namespace {

std::optional<PointerShape> read_color(Reader& r, uint16_t xor_bpp)
{
    PointerShape p;
    p.xor_bpp = xor_bpp;
    p.cache_index = r.u16le();
    p.hot_x = r.u16le();
    p.hot_y = r.u16le();
    p.width = r.u16le();
    p.height = r.u16le();
    const uint16_t and_len = r.u16le();
    const uint16_t xor_len = r.u16le();
    p.xor_mask = r.bytes(xor_len);
    p.and_mask = r.bytes(and_len);
    if (!r.ok())
        return std::nullopt;
    return p;
}

}  // namespace

std::optional<PointerShape> parse_color_pointer(ByteView data, uint16_t xor_bpp)
{
    Reader r(data);
    return read_color(r, xor_bpp);
}

std::optional<PointerShape> parse_new_pointer(ByteView data)
{
    Reader r(data);
    const uint16_t bpp = r.u16le();
    if (!r.ok())
        return std::nullopt;
    return read_color(r, bpp);
}

std::optional<PointerShape> parse_large_pointer(ByteView data)
{
    Reader r(data);
    PointerShape p;
    p.xor_bpp = r.u16le();
    p.cache_index = r.u16le();
    p.hot_x = r.u16le();
    p.hot_y = r.u16le();
    p.width = r.u16le();
    p.height = r.u16le();
    const uint32_t and_len = r.u32le();
    const uint32_t xor_len = r.u32le();
    p.xor_mask = r.bytes(xor_len);
    p.and_mask = r.bytes(and_len);
    if (!r.ok())
        return std::nullopt;
    return p;
}

bool decode_pointer(const PointerShape& p, std::vector<uint8_t>* bgra)
{
    const size_t w = p.width;
    const size_t h = p.height;
    bgra->clear();
    // check before allocating: the size comes from the server
    if (w > 384 || h > 384)
        return false;
    bgra->assign(w * h * 4, 0);
    if (w == 0 || h == 0)
        return true;
    const size_t bpp = p.xor_bpp;
    if (bpp != 1 && bpp != 16 && bpp != 24 && bpp != 32)
        return false;  // 8 bpp needs the palette, which the client does not keep
    size_t xor_step = bpp == 1 ? (w + 7) / 8 : w * (bpp / 8);
    xor_step += xor_step % 2;
    size_t and_step = (w + 7) / 8;
    and_step += and_step % 2;
    if (p.xor_mask.size() < xor_step * h)
        return false;
    const bool has_and = !p.and_mask.empty();
    if (has_and && p.and_mask.size() < and_step * h)
        return false;
    // Masks are stored bottom-up, except with a 1 bpp XOR mask.
    const bool flip = bpp != 1;

    bool alpha_in_data = false;
    if (bpp == 32) {
        for (size_t y = 0; y < h && !alpha_in_data; y++)
            for (size_t x = 0; x < w; x++)
                if (p.xor_mask[y * xor_step + x * 4 + 3] != 0) {
                    alpha_in_data = true;
                    break;
                }
    }

    for (size_t y = 0; y < h; y++) {
        const size_t sy = flip ? h - 1 - y : y;
        const uint8_t* xr = p.xor_mask.data() + sy * xor_step;
        const uint8_t* ar = has_and ? p.and_mask.data() + sy * and_step : nullptr;
        uint8_t* d = bgra->data() + y * w * 4;
        for (size_t x = 0; x < w; x++, d += 4) {
            const bool and_bit = ar && (ar[x / 8] & (0x80 >> (x % 8)));
            uint8_t b = 0;
            uint8_t g = 0;
            uint8_t rr = 0;
            uint8_t a = 0xFF;
            switch (bpp) {
            case 1: {
                const bool xb = xr[x / 8] & (0x80 >> (x % 8));
                if (!and_bit) {
                    b = g = rr = xb ? 0xFF : 0;
                } else if (!xb) {
                    a = 0;  // transparent
                }  // and=1, xor=1: inverted screen; shown black
                break;
            }
            case 16: {  // RGB555
                const uint16_t v = static_cast<uint16_t>(xr[x * 2] | xr[x * 2 + 1] << 8);
                rr = static_cast<uint8_t>(((v >> 10) & 0x1F) * 255 / 31);
                g = static_cast<uint8_t>(((v >> 5) & 0x1F) * 255 / 31);
                b = static_cast<uint8_t>((v & 0x1F) * 255 / 31);
                break;
            }
            case 24:
                b = xr[x * 3];
                g = xr[x * 3 + 1];
                rr = xr[x * 3 + 2];
                break;
            case 32:
                b = xr[x * 4];
                g = xr[x * 4 + 1];
                rr = xr[x * 4 + 2];
                if (alpha_in_data)
                    a = xr[x * 4 + 3];
                break;
            }
            if (bpp != 1 && !(bpp == 32 && alpha_in_data) && and_bit) {
                if ((b | g | rr) == 0)
                    a = 0;  // transparent
                else
                    b = g = rr = 0;  // inverted screen; shown black
            }
            // only 0 and 0xFF occur without per-pixel alpha, and 32 bpp data
            // with alpha is premultiplied already
            if (a == 0)
                b = g = rr = 0;
            d[0] = b;
            d[1] = g;
            d[2] = rr;
            d[3] = a;
        }
    }
    return true;
}

Bytes fastpath_input_pdu(const std::vector<InputEvent>& events)
{
    Writer body;
    for (const auto& e : events) {
        switch (e.kind) {
        case InputEvent::Kind::Scancode:
            body.u8(static_cast<uint8_t>(0 << 5 | (e.flags & 0x1F)));
            body.u8(static_cast<uint8_t>(e.code));
            break;
        case InputEvent::Kind::Mouse:
        case InputEvent::Kind::MouseX:
            body.u8(static_cast<uint8_t>((e.kind == InputEvent::Kind::Mouse ? 1 : 2) << 5));
            body.u16le(e.pointer_flags);
            body.u16le(e.x);
            body.u16le(e.y);
            break;
        case InputEvent::Kind::Sync:
            body.u8(static_cast<uint8_t>(3 << 5 | (e.flags & 0x1F)));
            break;
        case InputEvent::Kind::Unicode:
            body.u8(static_cast<uint8_t>(4 << 5 | (e.flags & kKbdRelease)));
            body.u16le(e.code);
            break;
        case InputEvent::Kind::QoeTimestamp:
            body.u8(static_cast<uint8_t>(6 << 5));
            body.u32le(e.timestamp);
            break;
        }
    }
    const size_t n = events.size();
    const size_t extra = n > 15 ? 1 : 0;
    size_t total = 1 + 1 + extra + body.size();
    const bool long_len = total > 0x7F;
    if (long_len)
        total++;
    Writer w(total);
    w.u8(static_cast<uint8_t>((n > 15 ? 0 : n) << 2));
    if (long_len)
        w.u16be(static_cast<uint16_t>(total | 0x8000));
    else
        w.u8(static_cast<uint8_t>(total));
    if (extra)
        w.u8(static_cast<uint8_t>(n));
    w.bytes(body.data());
    return w.take();
}

}  // namespace urdpc
