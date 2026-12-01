// SPDX-License-Identifier: GPL-3.0-or-later
// Display control: the capabilities parser, and the normalization and limit
// check on monitors taken from the input.
#include "proto/disp.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    const ByteView b(data, size);
    (void)parse_disp_caps(b);
    Reader r(b);
    DispCaps caps;
    caps.max_monitors = r.u8();
    caps.max_area_factor_a = r.u32le();
    caps.max_area_factor_b = r.u32le();
    std::vector<DispMonitor> mons;
    while (r.remaining() >= 40 && mons.size() < 64) {
        DispMonitor m;
        m.flags = r.u32le();
        m.left = r.i32le();
        m.top = r.i32le();
        m.width = r.u32le();
        m.height = r.u32le();
        m.physical_width = r.u32le();
        m.physical_height = r.u32le();
        m.orientation = r.u32le();
        m.desktop_scale = r.u32le();
        m.device_scale = r.u32le();
        const DispMonitor n = disp_normalize(m);
        if (n.width < kDispMinSize || n.width > kDispMaxSize || (n.width & 1) || n.height < kDispMinSize ||
            n.height > kDispMaxSize || n.desktop_scale < 100 || n.desktop_scale > 500 ||
            (n.device_scale != 100 && n.device_scale != 140 && n.device_scale != 180) || n.orientation % 90 ||
            n.orientation > 270 || disp_normalize(n).width != n.width)
            __builtin_trap();
        mons.push_back(n);
    }
    (void)disp_layout_fits(caps, mons);
    if (disp_monitor_layout_pdu(mons).size() != 16 + 40 * mons.size())
        __builtin_trap();
    return 0;
}
