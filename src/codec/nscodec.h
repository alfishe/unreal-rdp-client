// SPDX-License-Identifier: GPL-3.0-or-later
// NSCodec ([MS-RDPNSC] 2.2, 3.1.8): luma, orange chroma, green chroma and
// alpha planes, each raw or run length encoded; YCoCg with a color loss
// level, chroma optionally subsampled. ClearCodec's subcodec 1.
#pragma once

#include "codec/canvas.h"
#include "proto/buffer.h"

namespace urdpc {

bool decode_nscodec(ByteView data, uint32_t width, uint32_t height, Image* out);

// The RLE of one plane as the decoder reads it, and a whole bitmap with raw
// planes and no subsampling (tests, fuzz seeds).
Bytes nscodec_rle(ByteView plane);
Bytes nscodec_encode_raw(const Image& im, uint8_t color_loss_level);

}  // namespace urdpc
