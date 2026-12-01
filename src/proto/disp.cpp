// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/disp.h"

#include <algorithm>

namespace urdpc {

std::optional<DispCaps> parse_disp_caps(ByteView msg)
{
    Reader r(msg);
    const uint32_t type = r.u32le();
    const uint32_t length = r.u32le();
    // the length covers the header; later versions may append fields
    if (!r.ok() || type != kDispPduCaps || length < 20 || length > msg.size())
        return std::nullopt;
    DispCaps c;
    c.max_monitors = r.u32le();
    c.max_area_factor_a = r.u32le();
    c.max_area_factor_b = r.u32le();
    if (!r.ok())
        return std::nullopt;
    return c;
}

DispMonitor disp_normalize(DispMonitor m)
{
    m.width = std::clamp(m.width, kDispMinSize, kDispMaxSize) & ~1u;
    m.height = std::clamp(m.height, kDispMinSize, kDispMaxSize);
    // 2.2.2.2.1: physical sizes outside 10..10000 mm are ignored; send 0
    // so the server does not discard the whole layout
    if (m.physical_width < 10 || m.physical_width > 10000 || m.physical_height < 10 ||
        m.physical_height > 10000)
        m.physical_width = m.physical_height = 0;
    if (m.orientation != 0 && m.orientation != 90 && m.orientation != 180 && m.orientation != 270)
        m.orientation = 0;
    m.desktop_scale = std::clamp(m.desktop_scale, 100u, 500u);
    // device scale: the nearest of the three defined values
    m.device_scale = m.device_scale < 120 ? 100 : m.device_scale < 160 ? 140 : 180;
    return m;
}

bool disp_layout_fits(const DispCaps& caps, const std::vector<DispMonitor>& monitors)
{
    if (monitors.empty() || monitors.size() > caps.max_monitors)
        return false;
    // saturating: three 32-bit factors do not fit in 64 bits
    constexpr uint64_t kMax = UINT64_MAX;
    uint64_t limit = uint64_t{caps.max_area_factor_a} * caps.max_area_factor_b;
    limit = limit && caps.max_monitors > kMax / limit ? kMax : limit * caps.max_monitors;
    uint64_t area = 0;
    for (const auto& m : monitors) {
        const uint64_t a = uint64_t{m.width} * m.height;
        area = a > kMax - area ? kMax : area + a;
    }
    return area <= limit;
}

Bytes disp_monitor_layout_pdu(const std::vector<DispMonitor>& monitors)
{
    constexpr uint32_t kMonitorSize = 40;
    const uint32_t length = 16 + kMonitorSize * static_cast<uint32_t>(monitors.size());
    Writer w(length);
    w.u32le(kDispPduMonitorLayout);
    w.u32le(length);
    w.u32le(kMonitorSize);
    w.u32le(static_cast<uint32_t>(monitors.size()));
    for (const auto& m : monitors) {
        w.u32le(m.flags);
        w.u32le(static_cast<uint32_t>(m.left));
        w.u32le(static_cast<uint32_t>(m.top));
        w.u32le(m.width);
        w.u32le(m.height);
        w.u32le(m.physical_width);
        w.u32le(m.physical_height);
        w.u32le(m.orientation);
        w.u32le(m.desktop_scale);
        w.u32le(m.device_scale);
    }
    return w.take();
}

}  // namespace urdpc
