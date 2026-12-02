// SPDX-License-Identifier: GPL-3.0-or-later
// Between decoded pictures and canvases (codec/canvas.h), for surfaces a
// server draws with more than video (Windows: ClearCodec, planar, fills,
// copies, the bitmap cache, video in some regions):
// - picture_to_canvas: a decoded picture's regions into a canvas (video on
//   such a surface), converted to B G R on the CPU;
// - CanvasPublisher: a canvas made a picture the presenters show (macOS: an
//   IOSurface backed BGRA CVPixelBuffer, elsewhere Kind::Rgb in memory).
//   A new buffer for every snapshot: the one shown is never written into.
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
    // the image as a picture; empty (and *err) on failure
    virtual DecodedPicture publish(const Image& im, std::string* err) = 0;
};
std::unique_ptr<CanvasPublisher> make_canvas_publisher();

}  // namespace urdpc
