// SPDX-License-Identifier: GPL-3.0-or-later
// Between decoded pictures and canvases (codec/canvas.h), for surfaces a
// server draws with more than video (Windows: ClearCodec, planar, fills,
// copies, the bitmap cache, video in some regions):
// - picture_to_canvas: a decoded picture's regions into a canvas (video on
//   such a surface), converted to B G R on the CPU;
// - CanvasPublisher: a canvas made a picture the presenters show (macOS: an
//   IOSurface backed BGRA CVPixelBuffer, elsewhere Kind::Rgb in memory).
//   One per canvas: its buffers are reused once nothing shows them, and
//   only what changed since a buffer was last written is copied into it.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "codec/canvas.h"
#include "present/picture.h"

namespace urdpc {

// The picture's pixels in `rects` (surface coordinates, the picture's too)
// to the same places in `dst`, clipped to both. False (and *err) when the
// picture's kind cannot be read here.
bool picture_to_canvas(const DecodedPicture& pic, const std::vector<GfxRect>& rects, Canvas* dst, std::string* err);

class CanvasPublisher
{
public:
    virtual ~CanvasPublisher() = default;
    // The image as a picture; empty (and *err) on failure. `damage`: the
    // rectangles changed since the previous publish (null: any of it).
    virtual DecodedPicture publish(const Image& im, const std::vector<GfxRect>* damage, std::string* err) = 0;
    // buffers written whole so far (new ones, or too much changed)
    virtual uint64_t copies_whole() const { return 0; }
    // buffers it has (for tests)
    virtual size_t buffers() const { return 0; }
};
// `settle_ms`: how long a buffer let go waits before it is written again
// (macOS: the window server may show it until its next refresh; pictures in
// memory are held for as long as they are read)
#if defined(__APPLE__)
inline constexpr int kCanvasSettleMs = 40;
#else
inline constexpr int kCanvasSettleMs = 0;
#endif
std::unique_ptr<CanvasPublisher> make_canvas_publisher(int settle_ms = kCanvasSettleMs);

}  // namespace urdpc
