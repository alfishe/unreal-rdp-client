// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/gfx.h"

namespace urdpc {
namespace {

GfxRect read_rect(Reader& r)
{
    GfxRect g;
    g.left = r.u16le();
    g.top = r.u16le();
    g.right = r.u16le();
    g.bottom = r.u16le();
    return g;
}

bool rect_valid(const GfxRect& g) { return g.left <= g.right && g.top <= g.bottom; }

std::vector<std::pair<uint16_t, uint16_t>> read_points(Reader& r)
{
    const uint16_t n = r.u16le();
    std::vector<std::pair<uint16_t, uint16_t>> pts;
    if (!r.ok() || r.remaining() < 4u * n) {
        r.fail();
        return pts;
    }
    pts.reserve(n);
    for (uint16_t i = 0; i < n; i++) {
        const uint16_t x = r.u16le();
        const uint16_t y = r.u16le();
        pts.emplace_back(x, y);
    }
    return pts;
}

template <typename T>
std::optional<T> done(const Reader& r, T v)
{
    if (!r.ok())
        return std::nullopt;
    return v;
}

Bytes gfx_pdu(uint16_t cmd, ByteView body)
{
    Writer w(body.size() + 8);
    w.u16le(cmd);
    w.u16le(0);
    w.u32le(static_cast<uint32_t>(body.size() + 8));
    w.bytes(body);
    return w.take();
}

}  // namespace

bool split_gfx_pdus(ByteView data, std::vector<GfxPdu>* out)
{
    Reader r(data);
    while (r.ok() && !r.empty()) {
        const uint16_t cmd = r.u16le();
        r.u16le();  // flags
        const uint32_t len = r.u32le();
        if (!r.ok() || len < 8)
            return false;
        const ByteView body = r.bytes(len - 8);
        if (!r.ok())
            return false;
        out->push_back({cmd, body});
    }
    return r.ok();
}

std::optional<GfxWireToSurface1> parse_wire_to_surface1(ByteView body)
{
    Reader r(body);
    GfxWireToSurface1 p;
    p.surface = r.u16le();
    p.codec = r.u16le();
    p.pixel_format = r.u8();
    p.dest = read_rect(r);
    const uint32_t n = r.u32le();
    p.bitmap = r.bytes(n);
    if (r.ok() && !rect_valid(p.dest))
        return std::nullopt;
    return done(r, p);
}

std::optional<GfxWireToSurface2> parse_wire_to_surface2(ByteView body)
{
    Reader r(body);
    GfxWireToSurface2 p;
    p.surface = r.u16le();
    p.codec = r.u16le();
    p.context = r.u32le();
    p.pixel_format = r.u8();
    const uint32_t n = r.u32le();
    p.bitmap = r.bytes(n);
    return done(r, p);
}

namespace {

bool read_avc420(Reader& r, Avc420* a)
{
    const uint32_t n = r.u32le();
    if (!r.ok() || n > r.remaining() / 10)
        return false;
    a->regions.resize(n);
    for (auto& reg : a->regions) {
        reg.rect = read_rect(r);
        if (!rect_valid(reg.rect))
            return false;
    }
    for (auto& reg : a->regions) {
        reg.qp = r.u8();
        reg.quality = r.u8();
    }
    a->bitstream = r.rest();
    return r.ok();
}

}  // namespace

std::optional<Avc420> parse_avc420(ByteView bitmap)
{
    Reader r(bitmap);
    Avc420 a;
    if (!read_avc420(r, &a))
        return std::nullopt;
    return a;
}

std::optional<Avc444> parse_avc444(ByteView bitmap)
{
    Reader r(bitmap);
    const uint32_t info = r.u32le();
    Avc444 a;
    a.lc = static_cast<uint8_t>(info >> 30);
    const uint32_t len1 = info & 0x3FFFFFFF;
    if (!r.ok() || a.lc == 3)
        return std::nullopt;
    Reader s1 = r.sub(len1);
    if (!r.ok() || !read_avc420(s1, &a.stream1))
        return std::nullopt;
    if (a.lc == 0) {
        Avc420 s2;
        if (!read_avc420(r, &s2))
            return std::nullopt;
        a.stream2 = std::move(s2);
    } else if (!r.empty()) {
        return std::nullopt;
    }
    return a;
}

std::optional<GfxCreateSurface> parse_create_surface(ByteView body)
{
    Reader r(body);
    GfxCreateSurface p;
    p.surface = r.u16le();
    p.width = r.u16le();
    p.height = r.u16le();
    p.pixel_format = r.u8();
    return done(r, p);
}

std::optional<GfxMapSurfaceToOutput> parse_map_surface_to_output(ByteView body)
{
    Reader r(body);
    GfxMapSurfaceToOutput p;
    p.surface = r.u16le();
    r.u16le();
    p.x = r.u32le();
    p.y = r.u32le();
    return done(r, p);
}

std::optional<GfxMapSurfaceToScaledOutput> parse_map_surface_to_scaled_output(ByteView body)
{
    Reader r(body);
    GfxMapSurfaceToScaledOutput p;
    p.surface = r.u16le();
    r.u16le();
    p.x = r.u32le();
    p.y = r.u32le();
    p.target_width = r.u32le();
    p.target_height = r.u32le();
    return done(r, p);
}

std::optional<GfxResetGraphics> parse_reset_graphics(ByteView body)
{
    Reader r(body);
    GfxResetGraphics p;
    p.width = r.u32le();
    p.height = r.u32le();
    const uint32_t n = r.u32le();
    if (!r.ok() || n > 16)
        return std::nullopt;
    for (uint32_t i = 0; i < n; i++) {
        GfxMonitor m;
        m.left = r.i32le();
        m.top = r.i32le();
        m.right = r.i32le();
        m.bottom = r.i32le();
        m.flags = r.u32le();
        p.monitors.push_back(m);
    }
    return done(r, p);  // trailing pad up to 340 bytes is ignored
}

std::optional<GfxFrameMarker> parse_start_frame(ByteView body)
{
    Reader r(body);
    GfxFrameMarker p;
    p.timestamp = r.u32le();
    p.frame_id = r.u32le();
    return done(r, p);
}

std::optional<GfxFrameMarker> parse_end_frame(ByteView body)
{
    Reader r(body);
    GfxFrameMarker p;
    p.frame_id = r.u32le();
    return done(r, p);
}

std::optional<GfxSolidFill> parse_solid_fill(ByteView body)
{
    Reader r(body);
    GfxSolidFill p;
    p.surface = r.u16le();
    p.bgra = r.u32le();
    const uint16_t n = r.u16le();
    if (!r.ok() || r.remaining() < 8u * n)
        return std::nullopt;
    for (uint16_t i = 0; i < n; i++) {
        p.rects.push_back(read_rect(r));
        if (!rect_valid(p.rects.back()))
            return std::nullopt;
    }
    return done(r, p);
}

std::optional<GfxSurfaceToSurface> parse_surface_to_surface(ByteView body)
{
    Reader r(body);
    GfxSurfaceToSurface p;
    p.src = r.u16le();
    p.dst = r.u16le();
    p.rect = read_rect(r);
    p.points = read_points(r);
    if (r.ok() && !rect_valid(p.rect))
        return std::nullopt;
    return done(r, p);
}

std::optional<GfxSurfaceToCache> parse_surface_to_cache(ByteView body)
{
    Reader r(body);
    GfxSurfaceToCache p;
    p.surface = r.u16le();
    const uint64_t lo = r.u32le();
    const uint64_t hi = r.u32le();
    p.key = hi << 32 | lo;
    p.slot = r.u16le();
    p.rect = read_rect(r);
    if (r.ok() && !rect_valid(p.rect))
        return std::nullopt;
    return done(r, p);
}

std::optional<GfxCacheToSurface> parse_cache_to_surface(ByteView body)
{
    Reader r(body);
    GfxCacheToSurface p;
    p.slot = r.u16le();
    p.surface = r.u16le();
    p.points = read_points(r);
    return done(r, p);
}

std::optional<GfxCapSet> parse_caps_confirm(ByteView body)
{
    Reader r(body);
    GfxCapSet c;
    c.version = r.u32le();
    const uint32_t len = r.u32le();
    Reader d = r.sub(len);
    if (len >= 4)
        c.flags = d.u32le();
    if (!r.ok() || !d.ok())
        return std::nullopt;
    return c;
}

std::optional<uint16_t> parse_u16_body(ByteView body)
{
    Reader r(body);
    const uint16_t v = r.u16le();
    return done(r, v);
}

Bytes gfx_caps_advertise(const std::vector<GfxCapSet>& caps)
{
    Writer b;
    b.u16le(static_cast<uint16_t>(caps.size()));
    for (const auto& c : caps) {
        b.u32le(c.version);
        if (c.version == kGfxCapVersion101) {
            b.u32le(16);
            b.zeros(16);  // reserved
        } else {
            b.u32le(4);
            b.u32le(c.flags);
        }
    }
    return gfx_pdu(kGfxCapsAdvertise, b.data());
}

Bytes gfx_frame_acknowledge(uint32_t queue_depth, uint32_t frame_id, uint32_t total_decoded)
{
    Writer b;
    b.u32le(queue_depth);
    b.u32le(frame_id);
    b.u32le(total_decoded);
    return gfx_pdu(kGfxFrameAcknowledge, b.data());
}

Bytes gfx_qoe_frame_acknowledge(uint32_t frame_id, uint32_t timestamp, uint16_t time_diff_se,
                                uint16_t time_diff_edr)
{
    Writer b;
    b.u32le(frame_id);
    b.u32le(timestamp);
    b.u16le(time_diff_se);
    b.u16le(time_diff_edr);
    return gfx_pdu(kGfxQoeFrameAcknowledge, b.data());
}

Bytes gfx_cache_import_offer_empty()
{
    Writer b;
    b.u16le(0);
    return gfx_pdu(kGfxCacheImportOffer, b.data());
}

std::vector<GfxCapSet> default_gfx_caps(bool avc, bool avc444)
{
    if (avc && !avc444)
        return {{kGfxCapVersion81, kGfxCapsAvc420Enabled}, {kGfxCapVersion8, 0}};
    const uint32_t v10 = avc ? 0u : static_cast<uint32_t>(kGfxCapsAvcDisabled);
    return {
        {kGfxCapVersion107, v10}, {kGfxCapVersion106, v10}, {kGfxCapVersion105, v10},
        {kGfxCapVersion104, v10}, {kGfxCapVersion103, v10}, {kGfxCapVersion102, v10},
        {kGfxCapVersion101, 0},   {kGfxCapVersion10, v10},
        {kGfxCapVersion81, avc ? kGfxCapsAvc420Enabled : 0u}, {kGfxCapVersion8, 0},
    };
}

}  // namespace urdpc
