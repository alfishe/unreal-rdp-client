// SPDX-License-Identifier: GPL-3.0-or-later
// The software decoder's pictures in system surfaces the screen shows as
// they are (macOS: IOSurface backed CVPixelBuffers, drawn by the window
// server or the Metal presenter like the hardware decoder's).
//
// OpenH264 decodes each picture into a buffer from here
// (UrdpcSetPictureAllocator): its padded luma lies where the surface's
// luma plane is, so luma is not copied. Its chroma planes (I420, which the
// window server does not show) follow; finish() interleaves them into the
// surface's CbCr plane (NV12), one pass over a quarter of the picture.
// Elsewhere (no system surfaces yet) available() is false and nothing here
// is used.
#pragma once

#include <cstddef>
#include <cstdint>

namespace urdpc::sw_surfaces {

bool available();

// one per decoder; new surfaces get the range set last (a surface's range
// is part of its format)
struct Allocator;
Allocator* make_allocator();
void destroy(Allocator* a);
void set_full_range(Allocator* a, bool full);

// OpenH264's allocator calls (user: the Allocator)
void* alloc(void* user, int32_t luma_stride, int32_t luma_rows, int32_t width, int32_t height, size_t bytes,
            void** cookie);
void free(void* user, void* cookie);

// The picture in `cookie`'s surface finished: its chroma (`u`, `v`, rows
// `stride` apart) into the surface's CbCr plane, the colour tags set.
// Returns the CVPixelBufferRef (owned by the surface), or null when the
// surface does not suit (another range than the stream's now).
void* finish(void* cookie, const uint8_t* u, const uint8_t* v, int stride, uint32_t width, uint32_t height,
             bool full, bool bt601);

// someone besides the decoder still uses the surface (the window server
// shows it, a GPU pass reads it): it must not be decoded into
bool in_use(void* cookie);
uint64_t surface_id(void* cookie);

// A picture copied into a surface of the allocator's pool (all held, or
// --no-sw-zero-copy): a retained CVPixelBufferRef, null on failure.
void* copy(Allocator* a, const uint8_t* const plane[3], const int stride[3], uint32_t width, uint32_t height,
           bool full, bool bt601, uint64_t* id);
void release(void* pixel_buffer);

}  // namespace urdpc::sw_surfaces
