// SPDX-License-Identifier: GPL-3.0-or-later
// The software decoder's pictures in IOSurfaces (sw_surfaces.h).
//
// A surface per OpenH264 picture buffer, laid out as OpenH264 wants it:
//   [padded luma, luma_stride x luma_rows][Cb][Cr]  (OpenH264's, `bytes`)
//   [CbCr, NV12]                                    (ours)
// The surface's luma plane starts at the first pixel inside the padding,
// its rows luma_stride apart; its CbCr plane is ours. The surface stays
// locked for the CPU while it lives (OpenH264 writes into it whenever it
// decodes); finish() unlocks and locks it again, which tells its readers
// it changed.
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include <cstring>
#include <mutex>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "app/sw_surfaces.h"

namespace urdpc::sw_surfaces {

namespace {

constexpr int kPadding = 32;  // OpenH264's PADDING_LENGTH

size_t align(size_t v, size_t a)
{
    return (v + a - 1) / a * a;
}

struct Surface
{
    IOSurfaceRef surface = nullptr;
    CVPixelBufferRef pb = nullptr;
    uint8_t* cbcr = nullptr;
    size_t cbcr_stride = 0;
    bool full = false;
    int tagged = -1;  // the matrix attached: 1 BT.601, 0 BT.709, -1 none yet
};

void interleave(uint8_t* to, const uint8_t* u, const uint8_t* v, size_t n)
{
    size_t i = 0;
#if defined(__ARM_NEON)
    for (; i + 16 <= n; i += 16) {
        uint8x16x2_t p;
        p.val[0] = vld1q_u8(u + i);
        p.val[1] = vld1q_u8(v + i);
        vst2q_u8(to + 2 * i, p);
    }
#endif
    for (; i < n; i++) {
        to[2 * i] = u[i];
        to[2 * i + 1] = v[i];
    }
}

void tag(CVPixelBufferRef pb, bool bt601)
{
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                          bt601 ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    // H.264's default siting (no chroma_loc in the VUI): with the even columns
    CVBufferSetAttachment(pb, kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_Left,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferChromaLocationBottomFieldKey, kCVImageBufferChromaLocation_Left,
                          kCVAttachmentMode_ShouldPropagate);
}

OSType format(bool full)
{
    return full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

}  // namespace

struct Allocator
{
    bool full = false;
    std::mutex mx;  // the copy pool (the decoding thread; held pictures go on others)
    CVPixelBufferPoolRef pool = nullptr;
    uint32_t pool_w = 0, pool_h = 0;
    bool pool_full = false;
};

bool available()
{
    return true;
}

Allocator* make_allocator()
{
    return new Allocator;
}

void destroy(Allocator* a)
{
    if (!a)
        return;
    if (a->pool)
        CVPixelBufferPoolRelease(a->pool);
    delete a;
}

void set_full_range(Allocator* a, bool full)
{
    if (a)
        a->full = full;
}

void* alloc(void* user, int32_t luma_stride, int32_t luma_rows, int32_t width, int32_t height, size_t bytes,
            void** cookie)
{
    auto* a = static_cast<Allocator*>(user);
    if (!a || luma_stride <= 0 || luma_rows <= 0 || width <= 0 || height <= 0)
        return nullptr;
    const size_t stride = static_cast<size_t>(luma_stride);
    const size_t cw = (static_cast<size_t>(width) + 1) / 2, ch = (static_cast<size_t>(height) + 1) / 2;
    const size_t luma_at = (1 + stride) * kPadding;
    const size_t cbcr_at = align(bytes, 64);
    const size_t cbcr_stride = align(2 * cw, 64);
    const size_t total = align(cbcr_at + cbcr_stride * ch, 16384);
    @autoreleasepool {
        NSDictionary* luma = @{
            (id)kIOSurfacePlaneWidth: @(width),
            (id)kIOSurfacePlaneHeight: @(height),
            (id)kIOSurfacePlaneBytesPerRow: @(stride),
            (id)kIOSurfacePlaneBytesPerElement: @1,
            (id)kIOSurfacePlaneOffset: @(luma_at),
            (id)kIOSurfacePlaneSize: @(stride * static_cast<size_t>(height)),
        };
        NSDictionary* cbcr = @{
            (id)kIOSurfacePlaneWidth: @(cw),
            (id)kIOSurfacePlaneHeight: @(ch),
            (id)kIOSurfacePlaneBytesPerRow: @(cbcr_stride),
            (id)kIOSurfacePlaneBytesPerElement: @2,
            (id)kIOSurfacePlaneOffset: @(cbcr_at),
            (id)kIOSurfacePlaneSize: @(cbcr_stride * ch),
        };
        NSDictionary* props = @{
            (id)kIOSurfaceWidth: @(width),
            (id)kIOSurfaceHeight: @(height),
            (id)kIOSurfacePixelFormat: @(format(a->full)),
            (id)kIOSurfaceAllocSize: @(total),
            (id)kIOSurfacePlaneInfo: @[luma, cbcr],
        };
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!s)
            return nullptr;
        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferCreateWithIOSurface(nullptr, s, nullptr, &pb) != kCVReturnSuccess || !pb) {
            CFRelease(s);
            return nullptr;
        }
        IOSurfaceLock(s, 0, nullptr);
        auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(s));
        auto* sf = new Surface;
        sf->surface = s;
        sf->pb = pb;
        sf->cbcr = base + cbcr_at;
        sf->cbcr_stride = cbcr_stride;
        sf->full = a->full;
        *cookie = sf;
        return base;
    }
}

void free(void*, void* cookie)
{
    auto* sf = static_cast<Surface*>(cookie);
    if (!sf)
        return;
    IOSurfaceUnlock(sf->surface, 0, nullptr);
    CVPixelBufferRelease(sf->pb);  // the window server keeps its own while it shows it
    CFRelease(sf->surface);
    delete sf;
}

void* finish(void* cookie, const uint8_t* u, const uint8_t* v, int stride, uint32_t width, uint32_t height,
             bool full, bool bt601)
{
    auto* sf = static_cast<Surface*>(cookie);
    if (!sf || sf->full != full)
        return nullptr;
    const size_t cw = (width + 1) / 2, ch = (height + 1) / 2;
    for (size_t r = 0; r < ch; r++)
        interleave(sf->cbcr + r * sf->cbcr_stride, u + r * static_cast<size_t>(stride),
                   v + r * static_cast<size_t>(stride), cw);
    if (sf->tagged != static_cast<int>(bt601)) {
        tag(sf->pb, bt601);
        sf->tagged = bt601;
    }
    // the CPU's writes done: a new seed for the readers
    IOSurfaceUnlock(sf->surface, 0, nullptr);
    IOSurfaceLock(sf->surface, 0, nullptr);
    return sf->pb;
}

bool in_use(void* cookie)
{
    auto* sf = static_cast<Surface*>(cookie);
    // our CVPixelBuffer counts one
    return sf && IOSurfaceGetUseCount(sf->surface) > 1;
}

uint64_t surface_id(void* cookie)
{
    auto* sf = static_cast<Surface*>(cookie);
    return sf ? IOSurfaceGetID(sf->surface) : 0;
}

void* copy(Allocator* a, const uint8_t* const plane[3], const int stride[3], uint32_t width, uint32_t height,
           bool full, bool bt601, uint64_t* surface_id_out)
{
    if (!a)
        return nullptr;
    CVPixelBufferRef pb = nullptr;
    {
        std::lock_guard lk(a->mx);
        if (!a->pool || a->pool_w != width || a->pool_h != height || a->pool_full != full) {
            if (a->pool)
                CVPixelBufferPoolRelease(a->pool);
            a->pool = nullptr;
            @autoreleasepool {
                NSDictionary* attrs = @{
                    (id)kCVPixelBufferPixelFormatTypeKey: @(format(full)),
                    (id)kCVPixelBufferWidthKey: @(width),
                    (id)kCVPixelBufferHeightKey: @(height),
                    (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
                    (id)kCVPixelBufferMetalCompatibilityKey: @YES,
                };
                if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)attrs, &a->pool) != kCVReturnSuccess)
                    a->pool = nullptr;
            }
            a->pool_w = width;
            a->pool_h = height;
            a->pool_full = full;
        }
        if (!a->pool || CVPixelBufferPoolCreatePixelBuffer(nullptr, a->pool, &pb) != kCVReturnSuccess)
            return nullptr;
    }
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return nullptr;
    }
    auto* y = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    auto* uv = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (size_t r = 0; r < height; r++)
        std::memcpy(y + r * ys, plane[0] + r * static_cast<size_t>(stride[0]), width);
    const size_t cw = (width + 1) / 2, ch = (height + 1) / 2;
    for (size_t r = 0; r < ch; r++)
        interleave(uv + r * uvs, plane[1] + r * static_cast<size_t>(stride[1]),
                   plane[2] + r * static_cast<size_t>(stride[2]), cw);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    tag(pb, bt601);
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    if (s && surface_id_out)
        *surface_id_out = IOSurfaceGetID(s);
    return pb;
}

void release(void* pixel_buffer)
{
    if (pixel_buffer)
        CVPixelBufferRelease(static_cast<CVPixelBufferRef>(pixel_buffer));
}

}  // namespace urdpc::sw_surfaces
