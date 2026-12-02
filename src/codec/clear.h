// SPDX-License-Identifier: GPL-3.0-or-later
// ClearCodec ([MS-RDPEGFX] 2.2.4.1, RDPGFX_CODECID_CLEARCODEC): a residual
// layer (runs of colors), bands of vertical bars (two caches of them), and
// subcodec rectangles (raw, NSCodec, RLEX palette runs) on top; small
// results go to a glyph cache the server refers to later. The decoder keeps
// those caches across bitmaps, one decoder per connection (the channel's
// order), and checks the sequence numbers.
#pragma once

#include <memory>
#include <string>

#include "codec/canvas.h"
#include "proto/buffer.h"

namespace urdpc {

class ClearDecoder
{
public:
    static constexpr size_t kGlyphSlots = 4000;
    static constexpr size_t kVBarSlots = 32768;
    static constexpr size_t kShortVBarSlots = 16384;

    ClearDecoder();
    ~ClearDecoder();
    // One bitmap onto `im`, which holds the surface's pixels under it (its
    // size is the bitmap's): without a residual layer the bands and
    // subcodecs draw over them. False (and *err) on malformed data; `im` may
    // then be partly drawn.
    bool decode(ByteView data, Image* im, std::string* err);

private:
    struct Caches;
    std::unique_ptr<Caches> c_;
};

}  // namespace urdpc
