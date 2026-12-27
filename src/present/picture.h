// SPDX-License-Identifier: GPL-3.0-or-later
// What a transport hands to the presenter: decoded
// pictures and where they go on the desktop.
#pragma once

#include <cstdint>
#include <memory>

#include "present/scale_filter.h"

namespace urdpc {

// A picture in memory, 8-bit 4:2:0: Y, then U and V at half the width and
// height (a software decoder's output).
struct PlanarPicture
{
    const uint8_t* plane[3] = {};
    int stride[3] = {};
    uint64_t serial = 0;  // a new one for each picture decoded, never 0
};

// A picture in memory, B G R A bytes per pixel (AVC444's two views combined
// on the CPU).
struct RgbPicture
{
    const uint8_t* data = nullptr;
    int stride = 0;
    uint64_t serial = 0;  // a new one for each picture made, never 0
};

// A decoded picture, left in the decoder's memory and drawn from there. A
// hardware decoder's (on macOS an IOSurface backed CVPixelBuffer) is not
// copied on the CPU between the decoder and the screen.
struct DecodedPicture
{
    // CVPixelBuffer: `handle` is the CVPixelBufferRef (NV12); BGRA: a
    // CVPixelBufferRef of R'G'B' (AVC444's two views combined on the GPU);
    // I420: a PlanarPicture; Rgb: an RgbPicture (combined on the CPU);
    // D3D11: a d3d11::Picture (Windows, app/d3d11_device.h: an NV12 texture
    // of the shared device, or B8G8R8A8 of AVC444 combined on the GPU);
    // Vulkan: a vk::Picture (Linux, app/vulkan_pictures.h: NV12 as two
    // images of the presenter's device, or B8G8R8A8)
    enum class Kind { None, CVPixelBuffer, BGRA, I420, Rgb, D3D11, Vulkan };
    Kind kind = Kind::None;
    std::shared_ptr<void> handle;  // keeps the picture alive while it is shown
    uint32_t width = 0;
    uint32_t height = 0;
    // Identity of the memory behind the picture (IOSurface ID; I420: the
    // decoder's), stable while the decoder reuses it; 0 if unknown.
    uint64_t surface = 0;
    bool full_range = false;  // values 0..255, else 16..235
    bool bt601 = false;       // the stream's matrix is BT.601, else BT.709
    // CVPixelBuffer, BGRA: what the buffer's colour attachments are. The
    // window server is to see the matrix alone (none for BGRA); the layer
    // tree trims the rest. Reading an IOSurface buffer's attachments after
    // another process wrote them is a call into the kernel (40 us), removing
    // one is cheaper, so: Unknown: read and trimmed; Matrix: the matrix
    // right, other colour attachments removed unread; Clean: as shown.
    enum class Tags { Unknown, Matrix, Clean };
    Tags tags = Tags::Unknown;
    explicit operator bool() const { return handle != nullptr; }
    const PlanarPicture* planar() const
    {
        return kind == Kind::I420 ? static_cast<const PlanarPicture*>(handle.get()) : nullptr;
    }
    const RgbPicture* rgb() const
    {
        return kind == Kind::Rgb ? static_cast<const RgbPicture*>(handle.get()) : nullptr;
    }
};

// A picture placed on the desktop.
struct Layer
{
    DecodedPicture picture;
    uint32_t src_width = 0;  // the part of the picture shown (it may be padded beyond)
    uint32_t src_height = 0;
    int32_t x = 0;  // in the desktop
    int32_t y = 0;
    uint32_t width = 0;  // target size, differs for scaled mappings
    uint32_t height = 0;
    ScaleFilter filter = ScaleFilter::Linear;  // when it is enlarged
};

}  // namespace urdpc
