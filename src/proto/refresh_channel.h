// SPDX-License-Identifier: GPL-3.0-or-later
// The display refresh the client wants for the server's (virtual) monitor,
// said at connection time: the client asks for a static virtual channel
// named "urhz" and the rate in Hz ("urhz60", "urhz144") in its network data
// ([MS-RDPBCGR] 2.2.1.3.4). Nothing is ever sent on that channel. A server
// that does not know the name serves no such channel and the client never
// uses it, so standard servers are not affected; an unreal-rdp server
// creates the session's monitor at that refresh rate, so that what the
// desktop draws matches the client's display (an application animating at
// 144 Hz shown on a 60 Hz display moves in uneven steps).
#pragma once

#include <cstdint>
#include <string>

namespace urdpc {

constexpr const char* kRefreshChannelPrefix = "urhz";
constexpr uint32_t kRefreshMaxHz = 999;  // seven characters at most

// The channel name for hz, or "" outside 1..kRefreshMaxHz.
inline std::string refresh_channel_name(uint32_t hz)
{
    if (hz < 1 || hz > kRefreshMaxHz)
        return {};
    return kRefreshChannelPrefix + std::to_string(hz);
}

}  // namespace urdpc
