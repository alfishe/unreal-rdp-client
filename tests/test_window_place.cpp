// SPDX-License-Identifier: GPL-3.0-or-later
// Where a session's window opens (app/window_place.h). Regression: the
// window always opened on the main display, not where it was the last time
// nor on the display the manager (the pointer) was on.
#include "app/window_place.h"
#include "check.h"

using namespace urdpc;

int main()
{
    // the main display at the origin, a second one to its left (macOS: y up)
    const std::vector<PlaceRect> displays = {{0, 0, 3840, 2135}, {-2560, 0, 2560, 1575}};
    const auto on = [&](const PlaceRect& r, const PlaceRect& d) {
        return r.x >= d.x && r.x + r.w <= d.x + d.w && r.y >= d.y && r.y + r.h <= d.y + d.h;
    };

    // nothing saved: centred on the display under the pointer
    PlaceRect r = place_window(displays, std::nullopt, {-1000, 700}, 1280, 720);
    CHECK(on(r, displays[1]));
    CHECK(r.x == -2560 + (2560 - 1280) / 2.0 && r.y == (1575 - 720) / 2.0);
    r = place_window(displays, std::nullopt, {1000, 700}, 1280, 720);
    CHECK(on(r, displays[0]));
    // the pointer nowhere (between the displays' usable areas): the main one
    r = place_window(displays, std::nullopt, {-1000, 1590}, 1280, 720);
    CHECK(on(r, displays[0]));

    // saved: there again, whatever the pointer
    r = place_window(displays, std::pair{-2400.0, 1400.0}, {1000, 700}, 1280, 720);
    CHECK(r.x == -2400 && r.y == 1400 - 720 && r.w == 1280 && r.h == 720);
    // saved on a display that is gone: as if nothing was saved
    r = place_window(displays, std::pair{5000.0, 1400.0}, {1000, 700}, 1280, 720);
    CHECK(on(r, displays[0]));
    // the title bar off the top: not kept
    r = place_window(displays, std::pair{100.0, 2130.0}, {-1000, 700}, 1280, 720);
    CHECK(on(r, displays[1]));

    // no displays at all
    r = place_window({}, std::nullopt, {0, 0}, 800, 600);
    CHECK(r.w == 800 && r.h == 600);
    return test::result();
}
