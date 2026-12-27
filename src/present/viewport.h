// SPDX-License-Identifier: GPL-3.0-or-later
// Where the desktop goes in the drawable: scaled to fit with its aspect kept
// and centred (letterbox), stretched over all of it, or at a whole number of
// drawable pixels a desktop pixel; and points mapped
// between the two (input to the desktop, the pointer back to the window).
#pragma once

#include <algorithm>
#include <cmath>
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

// How the desktop fills the drawable. Whole: the largest whole multiple of
// its pixels that fits, black around it (every pixel then is as wide as the
// others); as Letterbox where not even one fits
enum class Fit : uint8_t { Letterbox, Stretch, Whole };

// A rectangle of whole drawable pixels
struct PixelRect
{
    int32_t x = 0;
    int32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
};

class Viewport
{
public:
    Viewport() = default;

    // a desktop of `desktop_w` x `desktop_h` pixels in a drawable of
    // `drawable_w` x `drawable_h` pixels
    static Viewport fit(uint32_t desktop_w, uint32_t desktop_h, uint32_t drawable_w, uint32_t drawable_h, bool stretch)
    {
        return fit(desktop_w, desktop_h, drawable_w, drawable_h, stretch ? Fit::Stretch : Fit::Letterbox);
    }
    static Viewport fit(uint32_t desktop_w, uint32_t desktop_h, uint32_t drawable_w, uint32_t drawable_h, Fit how)
    {
        const bool stretch = how == Fit::Stretch;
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
        if (how == Fit::Whole && v.scale_x_ >= 1) {
            const uint32_t k = std::min(drawable_w / desktop_w, drawable_h / desktop_h);
            v.scale_x_ = v.scale_y_ = static_cast<float>(k);
            v.x_ = static_cast<float>((drawable_w - desktop_w * k) / 2);  // on whole pixels
            v.y_ = static_cast<float>((drawable_h - desktop_h * k) / 2);
        }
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

    // The desktop rectangle in whole drawable pixels, its edges rounded: two
    // that touch in the desktop touch there too. Empty if it is larger than
    // `max_w` x `max_h` (a target no window shows)
    PixelRect pixels(float x, float y, float w, float h, uint32_t max_w, uint32_t max_h) const
    {
        const float x0 = std::round(to_drawable_x(x)), x1 = std::round(to_drawable_x(x + w));
        const float y0 = std::round(to_drawable_y(y)), y1 = std::round(to_drawable_y(y + h));
        if (!(x1 - x0 <= static_cast<float>(max_w)) || !(y1 - y0 <= static_cast<float>(max_h)) ||
            std::fabs(x0) > 1e6f || std::fabs(y0) > 1e6f)
            return {};
        return {static_cast<int32_t>(x0), static_cast<int32_t>(y0), static_cast<uint32_t>(std::max(1.0f, x1 - x0)),
                static_cast<uint32_t>(std::max(1.0f, y1 - y0))};
    }

private:
    float x_ = 0;  // the desktop's origin in the drawable
    float y_ = 0;
    float scale_x_ = 1;
    float scale_y_ = 1;
};

}  // namespace urdpc
