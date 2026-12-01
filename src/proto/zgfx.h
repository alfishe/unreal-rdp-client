// SPDX-License-Identifier: GPL-3.0-or-later
// RDP 8.0 bulk compression (ZGFX) and RDP_SEGMENTED_DATA ([MS-RDPEGFX]
// 2.2.5). The decoder keeps the 2.5 MB history across messages, so one
// instance per channel.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

class ZgfxDecoder
{
public:
    static constexpr size_t kHistorySize = 2'500'000;

    explicit ZgfxDecoder(size_t max_output = 64 * 1024 * 1024);
    // Decodes one RDP_SEGMENTED_DATA message into *out (replaced).
    bool decompress(ByteView segmented, Bytes* out);
    // One RDP8_BULK_ENCODED_DATA segment, appended to *out.
    bool segment(ByteView seg, Bytes* out);

private:
    void put(uint8_t b);
    void put(const uint8_t* p, size_t n);  // in pieces up to the end of the ring
    std::unique_ptr<uint8_t[]> hist_;  // uninitialized: only the filled_ bytes are ever read
    size_t idx_ = 0;     // next write position
    size_t filled_ = 0;  // valid bytes in the history, up to kHistorySize
    size_t max_out_;
};

// Encoder producing what ZgfxDecoder accepts. Greedy matching over 3-byte
// hash chains plus the previous match distance; history mirrored from the
// decoder's point of view.
class ZgfxEncoder
{
public:
    // compress = false writes raw segments (what FreeRDP's server does).
    explicit ZgfxEncoder(bool compress = true) : compress_(compress) {}
    Bytes compress(ByteView data);

private:
    Bytes segment(ByteView data);
    bool compress_;
    void insert(size_t i);  // index position i (in window_) into the chains
    Bytes window_;          // the most recent stream bytes, up to the history size
    uint64_t base_ = 0;     // stream position of window_[0]
    std::vector<uint64_t> head_;  // hash -> stream position + 1 (0: empty)
    std::vector<uint64_t> prev_;  // parallel to window_: previous position + 1 with the same hash
    uint32_t last_dist_ = 0;
};

}  // namespace urdpc
