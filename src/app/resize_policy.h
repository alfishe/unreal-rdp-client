// SPDX-License-Identifier: GPL-3.0-or-later
// When to ask the server for a new desktop size.
//
// The window reports its drawable size in pixels on every change. While the
// user drags a window edge that is many changes a second, and a server
// resize is expensive (Windows re-creates the desktop), so a request goes
// out once the size has been stable for a short time. Entering or leaving
// full screen is a single change and goes out at once. Requests are also
// spaced by a minimum interval, never repeat the size the server already
// has or was last asked for, and stay off while the server has no display
// control. Until the server follows, the frontend scales the picture.
#pragma once

#include <cstdint>
#include <optional>

namespace urdpc {

struct Size
{
    uint32_t width = 0;
    uint32_t height = 0;
    bool operator==(const Size&) const = default;
};

class ResizePolicy
{
public:
    explicit ResizePolicy(uint32_t settle_ms = 200, uint32_t min_interval_ms = 500)
        : settle_(settle_ms), interval_(min_interval_ms)
    {
    }

    // Display control is usable (or no longer usable).
    void set_available(bool on, uint64_t now_ms);
    // The desktop size the server uses now.
    void remote_size(Size s);
    // The drawable size of the window in pixels. `immediate` for a single
    // discrete change, such as entering or leaving full screen.
    void window_size(Size s, uint64_t now_ms, bool immediate = false);

    // The size to request now, if one is due.
    std::optional<Size> poll(uint64_t now_ms);
    // When poll() has something, if anything is pending.
    std::optional<uint64_t> due() const;

    // Window sizes as the server would take them ([MS-RDPEDISP]: 200..8192,
    // even width).
    static Size normalize(Size s);

private:
    bool wanted() const;

    uint32_t settle_;
    uint32_t interval_;
    bool available_ = false;
    Size window_;
    Size remote_;
    std::optional<Size> requested_;
    bool pending_ = false;
    uint64_t due_ = 0;
    std::optional<uint64_t> last_request_;
};

}  // namespace urdpc
