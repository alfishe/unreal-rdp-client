// SPDX-License-Identifier: GPL-3.0-or-later
// Where a session's window opens: where it was last time for that
// connection, if that place is still on a display; else centred on the
// display under the pointer (the one the connection was started from, in
// the manager); else on the first display. Coordinates as the system's
// (macOS: global, y up), any unit.
#pragma once

#include <optional>
#include <vector>

namespace urdpc {

struct PlaceRect
{
    double x = 0, y = 0, w = 0, h = 0;  // (x, y): the bottom left corner
    bool contains(double px, double py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

// The content's rectangle (w x h) on one of the displays' usable areas
// (the first: the main display). saved: the content's top left corner the
// last time.
inline PlaceRect place_window(const std::vector<PlaceRect>& displays, std::optional<std::pair<double, double>> saved,
                              std::pair<double, double> pointer, double w, double h)
{
    if (displays.empty())
        return {0, 0, w, h};
    if (saved) {
        // kept if the title bar's start (just above the content) can still be grabbed
        const double gx = saved->first + 20, gy = saved->second + 10;
        for (const PlaceRect& d : displays)
            if (d.contains(gx, gy))
                return {saved->first, saved->second - h, w, h};
    }
    const PlaceRect* on = &displays.front();
    for (const PlaceRect& d : displays)
        if (d.contains(pointer.first, pointer.second)) {
            on = &d;
            break;
        }
    return {on->x + (on->w - w) / 2, on->y + (on->h - h) / 2, w, h};
}

}  // namespace urdpc
