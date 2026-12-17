// SPDX-License-Identifier: GPL-3.0-or-later
// Where a session's window opens (app/window_place.h): the last place and
// size of that connection while its display is there and it fits, else the
// default size on the display under the pointer; and the file they are kept
// in. Regressions: the window always opened on the main display; then only
// its position was kept (macOS only), not its size nor its display.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "app/window_place.h"
#include "check.h"

using namespace urdpc;

namespace {

bool on(const PlaceRect& r, const DisplayArea& d)
{
    return r.x >= d.usable.x && r.x + r.w <= d.usable.x + d.usable.w && r.y >= d.usable.y &&
           r.y + r.h <= d.usable.y + d.usable.h;
}

bool same(const PlaceRect& a, const PlaceRect& b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

void test_place()
{
    // the main display at the origin, a second one to its left (y down)
    const std::vector<DisplayArea> displays = {{"Studio 30", {0, 25, 2560, 1575}}, {"Side 24", {-1920, 0, 1920, 1050}}};

    // nothing saved: the default size centred on the display under the pointer
    PlaceRect r = place_window(displays, std::nullopt, {-1000, 700}, 1280, 720);
    CHECK(same(r, {-1920 + (1920 - 1280) / 2.0, (1050 - 720) / 2.0, 1280, 720}));
    r = place_window(displays, std::nullopt, {1000, 700}, 1280, 720);
    CHECK(on(r, displays[0]));
    // the pointer on no display: the first one
    r = place_window(displays, std::nullopt, {5000, 5000}, 1280, 720);
    CHECK(on(r, displays[0]));

    // saved: there again at its size, whatever the pointer
    const SavedPlace lg{"Side 24", {-1800, 100, 1600, 900}};
    r = place_window(displays, lg, {1000, 700}, 1280, 720);
    CHECK(same(r, lg.rect));
    // a size given (the profile's, the command line's): that size, there
    r = place_window(displays, lg, {1000, 700}, 1024, 768, false);
    CHECK(same(r, {-1800, 100, 1024, 768}));
    // where the system places windows (Wayland): the size, centred on that display
    r = place_window(displays, lg, {1000, 700}, 1280, 720, true, false);
    CHECK(same(r, {-1920 + (1920 - 1600) / 2.0, (1050 - 900) / 2.0, 1600, 900}));

    // its display gone (no display of that name): the default
    r = place_window(displays, SavedPlace{"BenQ", lg.rect}, {1000, 700}, 1280, 720);
    CHECK(same(r, {(2560 - 1280) / 2.0, 25 + (1575 - 720) / 2.0, 1280, 720}));
    // the display there but the place no longer on it (another arrangement)
    r = place_window(displays, SavedPlace{"Side 24", {500, 100, 1600, 900}}, {1000, 700}, 1280, 720);
    CHECK(same(r, {(2560 - 1280) / 2.0, 25 + (1575 - 720) / 2.0, 1280, 720}));
    // partly off its display (above, to the right): not kept
    r = place_window(displays, SavedPlace{"Studio 30", {100, 20, 1280, 720}}, {1000, 700}, 1280, 720);
    CHECK(r.y > 25);
    r = place_window(displays, SavedPlace{"Studio 30", {2000, 100, 1280, 720}}, {1000, 700}, 1280, 720);
    CHECK(same(r, {(2560 - 1280) / 2.0, 25 + (1575 - 720) / 2.0, 1280, 720}));
    // against its edges: kept
    r = place_window(displays, SavedPlace{"Studio 30", {1280, 880, 1280, 720}}, {1000, 700}, 1280, 720);
    CHECK(same(r, {1280, 880, 1280, 720}));
    // larger than the display now (a lower resolution): the default
    r = place_window(displays, SavedPlace{"Side 24", {-1900, 30, 1900, 1100}}, {-1000, 700}, 1280, 720);
    CHECK(same(r, {-1920 + (1920 - 1280) / 2.0, (1050 - 720) / 2.0, 1280, 720}));
    // squeezed to nothing: the default
    r = place_window(displays, SavedPlace{"Side 24", {-1800, 100, 120, 80}}, {-1000, 700}, 1280, 720);
    CHECK(r.w == 1280 && r.h == 720);

    // two monitors of one model: the one it was on
    const std::vector<DisplayArea> twins = {{"U2720Q", {0, 0, 2560, 1440}}, {"U2720Q", {2560, 0, 2560, 1440}}};
    r = place_window(twins, SavedPlace{"U2720Q", {3000, 200, 1500, 900}}, {100, 100}, 1280, 720);
    CHECK(same(r, {3000, 200, 1500, 900}));

    // the default larger than the display: no larger than it
    const std::vector<DisplayArea> small = {{"small", {0, 0, 1024, 600}}};
    r = place_window(small, std::nullopt, {10, 10}, 1280, 720);
    CHECK(same(r, {0, 0, 1024, 600}));

    // no displays at all
    r = place_window({}, std::nullopt, {0, 0}, 800, 600);
    CHECK(r.w == 800 && r.h == 600);

    // the display of a window: its top left corner's, else the most overlap
    CHECK(display_of(displays, {-1800, 100, 100, 100}) == &displays[1]);
    CHECK(display_of(displays, {-100, -20, 1000, 500}) == &displays[0]);
    CHECK(display_of(displays, {9000, 9000, 10, 10}) == nullptr);
}

void test_store()
{
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("urdpc-test-place-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string path = (dir / "sub" / "windows.json").string();
    PlaceStore s(path);
    CHECK(!s.get("a:3389"));  // no file
    const SavedPlace a{"Studio 30", {-12, 40, 1600, 900}}, b{"Side 24", {5, 6, 700, 500}};
    CHECK(s.put("a:3389", a));
    CHECK(s.put("b:3390", b));
    CHECK(PlaceStore(path).get("a:3389") == a);  // read again: kept, the other one too
    CHECK(PlaceStore(path).get("b:3390") == b);
    CHECK(!s.get("c:3389"));
    const SavedPlace a2{"Side 24", {1, 2, 300, 400}};
    CHECK(s.put("a:3389", a2));
    CHECK(s.get("a:3389") == a2 && s.get("b:3390") == b);
    // a broken file: nothing saved, and written anew
    std::ofstream(path, std::ios::trunc) << "{\"a:3389\": [1, ";
    CHECK(!s.get("a:3389"));
    CHECK(s.put("b:3390", b) && s.get("b:3390") == b);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main()
{
    test_place();
    test_store();
    return test::result();
}
