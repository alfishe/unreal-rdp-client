// SPDX-License-Identifier: GPL-3.0-or-later
// The planar codec ([MS-RDPEGDI] 2.2.2.5.1, RDPGFX_CODECID_PLANAR): alpha,
// red/luma, green/orange chroma, blue/green chroma planes, each raw or run
// length encoded (the first row absolute, the others as deltas to the row
// above); with a color loss level the planes are YCoCg, chroma optionally
// subsampled 2x2.
#pragma once

#include "codec/canvas.h"
#include "proto/buffer.h"

namespace urdpc {

// Decodes a width x height bitmap; false when the data does not make one.
bool decode_planar(ByteView data, uint32_t width, uint32_t height, Image* out);

// Run length encodes one plane as the decoder reads it (for tests and the
// fuzz seeds; not tuned for size).
Bytes planar_rle_plane(const uint8_t* plane, uint32_t width, uint32_t height);

}  // namespace urdpc
