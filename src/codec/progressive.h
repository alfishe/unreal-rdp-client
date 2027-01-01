// SPDX-License-Identifier: GPL-3.0-or-later
// RemoteFX Progressive ([MS-RDPEGFX] 2.2.4.2, RDPGFX_CODECID_CAPROGRESSIVE,
// in Wire To Surface 2): 64x64 tiles of RemoteFX (RLGR1 coded, quantized
// coefficients of a three level DWT, YCbCr), sent coarse first and refined
// by upgrade passes that add the coefficients' lower bits. The decoder
// keeps every tile's coefficients per surface for the upgrades and for
// tiles sent as differences.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "codec/canvas.h"
#include "proto/buffer.h"

namespace urdpc {

namespace rfx {

// RLGR1 ([MS-RDPRFX] 3.1.8.1.7.3) into out (zeros where the data ends
// early); false when the data holds more values than out.
bool rlgr1_decode(ByteView data, int16_t* out, size_t count);
// the encoder, for tests and fuzz seeds
Bytes rlgr1_encode(const int16_t* in, size_t count);

// One component's inverse DWT in place (64x64 coefficients, the layout of
// [MS-RDPEGFX] 3.2.8.1.1: with reduce extrapolate bands of 33/31, 17/16 and
// 9/8; without, RemoteFX's 32/16/8).
void idwt(int16_t* coefficients, bool extrapolate);

// The YCbCr samples (5 fraction bits) of a 64x64 tile to B G R A rows.
void ycbcr_to_bgra(const int16_t* y, const int16_t* cb, const int16_t* cr, uint8_t* out, size_t stride);

}  // namespace rfx

class ProgressiveDecoder
{
public:
    ProgressiveDecoder();
    ~ProgressiveDecoder();
    // One Wire To Surface 2 bitmap of `surface`, drawn onto `canvas` (its
    // pixels). The tiles are the surface's, whatever the codec context id
    // (as FreeRDP: Windows sends tiles relative to the surface's).
    // `drawn` (if given) gets the rectangles of the regions drawn.
    // A region's rectangles may be covered by tiles sent earlier in the same
    // frame, in this bitmap or one before ([MS-RDPEGFX] 2.2.4.2.1.5): those
    // are drawn there too, until end_frame().
    bool decode(uint16_t surface, ByteView data, Canvas* canvas, std::string* err,
                std::vector<GfxRect>* drawn = nullptr);
    // the graphics pipeline's frame ended (RDPGFX_END_FRAME_PDU)
    void end_frame();
    // the surface is gone: its tiles too
    void drop(uint16_t surface);
    void clear();
    // memory of the tiles kept (for tests)
    size_t bytes() const;

private:
    struct Tile;
    struct Surface;
    std::map<uint16_t, std::unique_ptr<Surface>> surfaces_;
};

}  // namespace urdpc
