// SPDX-License-Identifier: GPL-3.0-or-later
// Display control virtual channel ([MS-RDPEDISP]): the client asks the
// server to change the monitor layout, for a window resize or a switch to
// and from full screen.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

constexpr const char* kDispChannelName = "Microsoft::Windows::RDS::DisplayControl";

enum : uint32_t {
    kDispPduMonitorLayout = 0x00000002,
    kDispPduCaps = 0x00000005,
};

enum : uint32_t {
    kDispMonitorPrimary = 0x00000001,
};

// 2.2.2.1: the limits the server accepts.
struct DispCaps
{
    uint32_t max_monitors = 0;
    uint32_t max_area_factor_a = 0;
    uint32_t max_area_factor_b = 0;
};

// 2.2.2.2.1
struct DispMonitor
{
    uint32_t flags = 0;
    int32_t left = 0;
    int32_t top = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t physical_width = 0;   // millimetres, 0 if unknown
    uint32_t physical_height = 0;
    uint32_t orientation = 0;      // 0, 90, 180, 270
    uint32_t desktop_scale = 100;  // percent
    uint32_t device_scale = 100;   // percent: 100, 140 or 180
};

constexpr uint32_t kDispMinSize = 200;
constexpr uint32_t kDispMaxSize = 8192;

// Parses a server message; only the capabilities PDU is defined in that
// direction. nullopt for anything else or for a malformed message.
std::optional<DispCaps> parse_disp_caps(ByteView msg);

// Adjusts a monitor to the protocol rules: width and height between 200 and
// 8192, width even, scale factors and orientation within the defined values.
DispMonitor disp_normalize(DispMonitor m);

// True if the layout fits the server limits (monitor count and total area).
bool disp_layout_fits(const DispCaps& caps, const std::vector<DispMonitor>& monitors);

// 2.2.2.2: the monitors are written as given; normalize them first.
Bytes disp_monitor_layout_pdu(const std::vector<DispMonitor>& monitors);

}  // namespace urdpc
