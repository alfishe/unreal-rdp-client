// SPDX-License-Identifier: GPL-3.0-or-later
// AVC444's two decoded views made one R'G'B' picture (codec/avc444.h has the
// layouts) in a single GPU pass: each pixel's Y from the main view, its
// chroma from the auxiliary view or the main view's average (with the
// reverse filter), converted to R'G'B' with the main view's matrix and
// range. The result is a picture of Kind::BGRA, which the presenters show
// as they show a decoded one.
//
// Chroma that is not fresh (a 16x16 block of the mask is 0) is taken from
// the main view alone, as AVC420 would show it: the luma of the block came
// in a frame without chroma (LC 1, or AVC420) and the auxiliary view there
// is older than it ([MS-RDPEGFX] 3.3.8.3.2: the chroma follows "in subsequent
// frames if required").
//
// Called from one thread (the session's finishing thread); combine() waits
// for the GPU (a fraction of a millisecond) or for the CPU's threads.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "codec/avc444.h"
#include "present/picture.h"

namespace urdpc {

// per 16x16 block of a surface, whether its chroma is fresh
struct ChromaMask
{
    uint32_t cols = 0;
    uint32_t rows = 0;
    std::vector<uint8_t> fresh;  // rows x cols, 0 or 1

    void resize(uint32_t width, uint32_t height)
    {
        cols = (width + 15) / 16, rows = (height + 15) / 16;
        fresh.assign(static_cast<size_t>(cols) * rows, 0);
    }
    // the blocks a rectangle touches (pixels, right and bottom exclusive)
    void set(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom, bool v)
    {
        const uint32_t c1 = std::min(cols, (right + 15) / 16), r1 = std::min(rows, (bottom + 15) / 16);
        for (uint32_t r = top / 16; r < r1; r++)
            for (uint32_t c = left / 16; c < c1; c++)
                fresh[static_cast<size_t>(r) * cols + c] = v;
    }
    bool any() const
    {
        for (uint8_t v : fresh)
            if (v)
                return true;
        return false;
    }
    bool all() const
    {
        for (uint8_t v : fresh)
            if (!v)
                return false;
        return true;
    }
};

class Avc444Combiner
{
public:
    virtual ~Avc444Combiner() = default;
    virtual std::string name() const = 0;
    // the system surfaces it keeps alive (textures made on them), for tests
    virtual size_t surfaces_kept() const { return 0; }
    // `main` and `aux` decoded pictures of the same size (the GPU one: NV12,
    // Kind::CVPixelBuffer; the CPU one: Kind::I420);
    // `layout_width`: W of the layouts (the views' width aligned to 16);
    // `mask` of the views' size. Kind::None on failure (*err says why).
    virtual DecodedPicture combine(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                                   uint32_t layout_width, const ChromaMask& mask, bool reverse_filter,
                                   std::string* err) = 0;
};

// The platform's (Metal on macOS, else the CPU one); null where there is
// none, with *err.
std::unique_ptr<Avc444Combiner> make_avc444_combiner(std::string* err);
// On the CPU (avc444_combiner_cpu.cpp), every platform: views of Kind::I420
// to a picture of Kind::Rgb, the rows shared by `threads` threads (0: half
// the CPUs, at most 8).
std::unique_ptr<Avc444Combiner> make_cpu_avc444_combiner(unsigned threads = 0);
// Whether there is one here (AVC444 is advertised to the server only then).
bool avc444_combiner_available();
// Whether it combines on the GPU: it then takes system surfaces only (the
// hardware decoder's, or the software one's with zero copy); the CPU one
// takes the software decoder's pictures in memory.
bool avc444_combiner_on_gpu();

}  // namespace urdpc
