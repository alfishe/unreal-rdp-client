// SPDX-License-Identifier: GPL-3.0-or-later
// The client's display rhythm to an unreal-rdp server: a static virtual
// channel "urvsync" (asked for along with the refresh, refresh_channel.h).
//
// A server sending a video at the display's rate, evenly, on its own clock
// drifts against the client's refreshes: pictures come ever closer to the
// moment a refresh takes the newest one, then some make it and some do not
// (a step of none, then of two). The client says how much later (or
// earlier) the server should send for its pictures to come just before
// those moments; the server moves its sending grid, a part of it at a
// time. A server that serves the channel sends one message first (shift
// 0): its hello. Without it nothing is sent (a standard server gives the
// channel an id, but has no use for it).
//
// Message (little endian), version 1:
//   u32 version (1)
//   i32 shift_us: send this much later (< 0: earlier)
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace urdpc {

constexpr const char* kVsyncChannelName = "urvsync";
constexpr uint32_t kVsyncVersion = 1;

inline std::vector<uint8_t> vsync_shift_message(int32_t shift_us)
{
    std::vector<uint8_t> m(8);
    auto put = [&](size_t at, uint32_t v) {
        for (int i = 0; i < 4; i++)
            m[at + i] = static_cast<uint8_t>(v >> (8 * i));
    };
    put(0, kVsyncVersion);
    put(4, static_cast<uint32_t>(shift_us));
    return m;
}

inline std::optional<int32_t> parse_vsync_shift(const uint8_t* p, size_t n)
{
    if (!p || n < 8)
        return std::nullopt;
    auto get = [&](size_t at) {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++)
            v |= static_cast<uint32_t>(p[at + i]) << (8 * i);
        return v;
    };
    if (get(0) != kVsyncVersion)
        return std::nullopt;
    return static_cast<int32_t>(get(4));
}

}  // namespace urdpc
