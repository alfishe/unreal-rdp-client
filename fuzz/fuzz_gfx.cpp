// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/gfx.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    std::vector<GfxPdu> pdus;
    split_gfx_pdus(ByteView(data, size), &pdus);
    const ByteView b(data, size);
    pdus.push_back({0, b});
    for (const auto& p : pdus) {
        (void)parse_wire_to_surface1(p.body);
        (void)parse_wire_to_surface2(p.body);
        (void)parse_avc420(p.body);
        (void)parse_avc444(p.body);
        (void)parse_create_surface(p.body);
        (void)parse_map_surface_to_output(p.body);
        (void)parse_map_surface_to_scaled_output(p.body);
        (void)parse_reset_graphics(p.body);
        (void)parse_start_frame(p.body);
        (void)parse_end_frame(p.body);
        (void)parse_solid_fill(p.body);
        (void)parse_surface_to_surface(p.body);
        (void)parse_surface_to_cache(p.body);
        (void)parse_cache_to_surface(p.body);
        (void)parse_caps_confirm(p.body);
    }
    return 0;
}
