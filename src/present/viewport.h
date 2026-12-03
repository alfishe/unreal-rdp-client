// SPDX-License-Identifier: GPL-3.0-or-later
// Where the desktop goes in the drawable: scaled to fit with its aspect kept
// and centred (letterbox), or stretched over all of it; and points mapped
// between the two (input to the desktop, the pointer back to the window).
#pragma once

#include <algorithm>
#include <cstdint>

namespace urdpc {

// A picture's pixels placed in the drawable: scaled by scale_x, scale_y,
// then moved to x, y (drawable pixels), as a compositor's transform takes it
struct Placement
{
    float x = 0;
    float y = 0;
    float scale_x = 1;
    float scale_y = 1;
};

class Viewport
{
public:
    Viewport() = default;

    // a desktop of `desktop_w` x `desktop_h` pixels in a drawable of
    // `drawable_w` x `drawable_h` pixels
    static Viewport fit(uint32_t desktop_w, uint32_t desktop_h, uint32_t drawable_w, uint32_t drawable_h, bool stretch)
    {
        Viewport v;
        if (!desktop_w || !desktop_h || !drawable_w || !drawable_h)
            return v;
        const float sx = static_cast<float>(drawable_w) / static_cast<float>(desktop_w);
        const float sy = static_cast<float>(drawable_h) / static_cast<float>(desktop_h);
        v.scale_x_ = stretch ? sx : std::min(sx, sy);
        v.scale_y_ = stretch ? sy : std::min(sx, sy);
        if (stretch)
            return v;  // all of the drawable: no bars
        v.x_ = (static_cast<float>(drawable_w) - static_cast<float>(desktop_w) * v.scale_x_) / 2;
        v.y_ = (static_cast<float>(drawable_h) - static_cast<float>(desktop_h) * v.scale_y_) / 2;
        return v;
    }

    // drawable pixels per desktop pixel
    float scale_x() const { return scale_x_; }
    float scale_y() const { return scale_y_; }

    // a desktop point in the drawable, and back
    float to_drawable_x(float x) const { return x_ + x * scale_x_; }
    float to_drawable_y(float y) const { return y_ + y * scale_y_; }
    float to_desktop_x(float px) const { return (px - x_) / scale_x_; }
    float to_desktop_y(float py) const { return (py - y_) / scale_y_; }

    // `src_w` x `src_h` pixels of a picture shown over the desktop rectangle
    // at (x, y), `w` x `h` desktop pixels
    Placement place(float x, float y, float w, float h, float src_w, float src_h) const
    {
        Placement p;
        p.x = to_drawable_x(x);
        p.y = to_drawable_y(y);
        if (src_w > 0 && src_h > 0) {
            p.scale_x = w * scale_x_ / src_w;
            p.scale_y = h * scale_y_ / src_h;
        }
        return p;
    }

private:
    float x_ = 0;  // the desktop's origin in the drawable
    float y_ = 0;
    float scale_x_ = 1;
    float scale_y_ = 1;
};

}  // namespace urdpc
