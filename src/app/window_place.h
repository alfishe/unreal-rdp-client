// SPDX-License-Identifier: GPL-3.0-or-later
// Where a session's window opens, on every platform: where it was, at its
// size, the last time that connection was up (kept once connected, as it is
// moved and resized), if the display it was on is still there and the
// window still fits it; else at the default size, centred on the display
// under the pointer (the one the connection was started from, in the
// manager), else on the first display. A place partly off its display
// counts as gone. Coordinates: the system's global
// ones in points, y down (macOS converts its y-up ones), the content's
// rectangle (no title bar).
#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace urdpc {

struct PlaceRect
{
    double x = 0, y = 0, w = 0, h = 0;  // (x, y): the top left corner
    bool contains(double px, double py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

// A display: its name (several may share one: two monitors of a model) and
// its usable area (without menu bar, Dock, taskbar)
struct DisplayArea
{
    std::string name;
    PlaceRect usable;
};

// A window's place as kept: the display's name and the content's rectangle
struct SavedPlace
{
    std::string display;
    PlaceRect rect;
    bool operator==(const SavedPlace& o) const
    {
        return display == o.display && rect.x == o.rect.x && rect.y == o.rect.y && rect.w == o.rect.w &&
               rect.h == o.rect.h;
    }
};

// smaller than this is not kept (a window squeezed to nothing)
constexpr double kMinPlaceSize = 200;

// The content's rectangle. saved: the last place (its size taken only with
// keep_size, else w x h there); positions: false where the system places
// windows itself (Wayland): the saved size only, centred.
inline PlaceRect place_window(const std::vector<DisplayArea>& displays, const std::optional<SavedPlace>& saved,
                              std::pair<double, double> pointer, double w, double h, bool keep_size = true,
                              bool positions = true)
{
    if (displays.empty())
        return {0, 0, w, h};
    if (saved && saved->rect.w >= kMinPlaceSize && saved->rect.h >= kMinPlaceSize) {
        const PlaceRect& s = saved->rect;
        const double sw = keep_size ? s.w : w, sh = keep_size ? s.h : h;
        // the same display (by name; of several so named, the one it was
        // on), the window wholly on its usable area (a point of rounding)
        constexpr double slack = 2;
        for (const DisplayArea& d : displays) {
            const PlaceRect& u = d.usable;
            if (d.name != saved->display || sw > u.w + slack || sh > u.h + slack)
                continue;
            if (!positions)
                return {u.x + (u.w - sw) / 2, u.y + (u.h - sh) / 2, sw, sh};
            if (s.x >= u.x - slack && s.y >= u.y - slack && s.x + sw <= u.x + u.w + slack &&
                s.y + sh <= u.y + u.h + slack)
                return {s.x, s.y, sw, sh};
        }
    }
    const DisplayArea* on = &displays.front();
    for (const DisplayArea& d : displays)
        if (d.usable.contains(pointer.first, pointer.second)) {
            on = &d;
            break;
        }
    // the default size, no larger than the display
    w = std::min(w, on->usable.w);
    h = std::min(h, on->usable.h);
    return {on->usable.x + (on->usable.w - w) / 2, on->usable.y + (on->usable.h - h) / 2, w, h};
}

// The display a rectangle is on: the one with its top left corner, else the
// one it overlaps most; nullptr if none.
inline const DisplayArea* display_of(const std::vector<DisplayArea>& displays, const PlaceRect& r)
{
    for (const DisplayArea& d : displays)
        if (d.usable.contains(r.x, r.y))
            return &d;
    const DisplayArea* best = nullptr;
    double most = 0;
    for (const DisplayArea& d : displays) {
        const double ow = std::min(r.x + r.w, d.usable.x + d.usable.w) - std::max(r.x, d.usable.x);
        const double oh = std::min(r.y + r.h, d.usable.y + d.usable.h) - std::max(r.y, d.usable.y);
        if (ow > 0 && oh > 0 && ow * oh > most) {
            most = ow * oh;
            best = &d;
        }
    }
    return best;
}

// The places kept per connection (its key: host:port), in a file of the
// user's configuration directory; read and written whole.
class PlaceStore
{
public:
    explicit PlaceStore(std::string path) : path_(std::move(path)) {}
    std::optional<SavedPlace> get(const std::string& key) const;
    bool put(const std::string& key, const SavedPlace& p);

private:
    std::string path_;
};

}  // namespace urdpc
