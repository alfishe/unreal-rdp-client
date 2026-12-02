// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/picture_pixels.h"

#include <algorithm>
#include <cstring>

#include "present/yuv_convert.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#endif

namespace urdpc {
namespace {

// a rectangle clipped to w x h; false when nothing is left
bool clip(GfxRect& r, uint32_t w, uint32_t h)
{
    r.right = static_cast<uint16_t>(std::min<uint32_t>(r.right, w));
    r.bottom = static_cast<uint16_t>(std::min<uint32_t>(r.bottom, h));
    return r.left < r.right && r.top < r.bottom;
}

// Y'CbCr samples to B G R A; `cb`/`cr` give a pixel's chroma
template <typename Chroma>
void yuv_rows(const DecodedPicture& pic, GfxRect r, Canvas* dst, const uint8_t* y_plane, size_t y_stride,
              Chroma chroma)
{
    const YuvConvert c = YuvConvert::make(pic.bt601, pic.full_range);
    for (uint32_t y = r.top; y < r.bottom; ++y) {
        const uint8_t* yp = y_plane + y * y_stride;
        uint8_t* o = dst->row(y) + static_cast<size_t>(r.left) * 4;
        for (uint32_t x = r.left; x < r.right; ++x, o += 4) {
            uint8_t cb, cr, rgb[3];
            chroma(x, y, &cb, &cr);
            c.to_rgb(yp[x], cb, cr, rgb);
            o[0] = rgb[2];
            o[1] = rgb[1];
            o[2] = rgb[0];
            o[3] = 0xFF;
        }
    }
}

void bgra_rows(GfxRect r, Canvas* dst, const uint8_t* data, size_t stride)
{
    for (uint32_t y = r.top; y < r.bottom; ++y) {
        uint8_t* o = dst->row(y) + static_cast<size_t>(r.left) * 4;
        std::memcpy(o, data + y * stride + static_cast<size_t>(r.left) * 4, static_cast<size_t>(r.right - r.left) * 4);
        for (uint32_t x = r.left; x < r.right; ++x, o += 4)
            o[3] = 0xFF;
    }
}

}  // namespace

bool picture_to_canvas(const DecodedPicture& pic, const std::vector<GfxRect>& rects, Canvas* dst, std::string* err)
{
    const uint32_t w = std::min(pic.width, dst->width()), h = std::min(pic.height, dst->height());
    if (const RgbPicture* rp = pic.rgb()) {
        for (GfxRect r : rects)
            if (clip(r, w, h))
                bgra_rows(r, dst, rp->data, static_cast<size_t>(rp->stride));
        return true;
    }
    if (const PlanarPicture* pp = pic.planar()) {
        for (GfxRect r : rects)
            if (clip(r, w, h))
                yuv_rows(pic, r, dst, pp->plane[0], static_cast<size_t>(pp->stride[0]),
                         [&](uint32_t x, uint32_t y, uint8_t* cb, uint8_t* cr) {
                             *cb = pp->plane[1][(y / 2) * static_cast<size_t>(pp->stride[1]) + x / 2];
                             *cr = pp->plane[2][(y / 2) * static_cast<size_t>(pp->stride[2]) + x / 2];
                         });
        return true;
    }
#if defined(__APPLE__)
    if (pic.kind == DecodedPicture::Kind::CVPixelBuffer || pic.kind == DecodedPicture::Kind::BGRA) {
        auto* pb = static_cast<CVPixelBufferRef>(pic.handle.get());
        if (!pb || CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            *err = "cannot read the picture";
            return false;
        }
        bool ok = true;
        const OSType fmt = CVPixelBufferGetPixelFormatType(pb);
        if (fmt == kCVPixelFormatType_32BGRA) {
            const auto* data = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
            const size_t stride = CVPixelBufferGetBytesPerRow(pb);
            for (GfxRect r : rects)
                if (clip(r, w, h))
                    bgra_rows(r, dst, data, stride);
        } else if ((fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                    fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) &&
                   CVPixelBufferGetPlaneCount(pb) == 2) {
            const auto* yp = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            const auto* cp = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            for (GfxRect r : rects)
                if (clip(r, w, h))
                    yuv_rows(pic, r, dst, yp, ys, [&](uint32_t x, uint32_t y, uint8_t* cb, uint8_t* cr) {
                        const uint8_t* c = cp + (y / 2) * cs + (x / 2) * 2;
                        *cb = c[0];
                        *cr = c[1];
                    });
        } else {
            *err = "pixel format not read here";
            ok = false;
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        return ok;
    }
#endif
    *err = "picture kind not read here";
    return false;
}

namespace {

#if defined(__APPLE__)
class PixelBufferPublisher final : public CanvasPublisher
{
public:
    ~PixelBufferPublisher() override
    {
        if (pool_)
            CVPixelBufferPoolRelease(pool_);
    }

    DecodedPicture publish(const Image& im, std::string* err) override
    {
        if (!pool_ || w_ != im.width || h_ != im.height) {
            if (pool_)
                CVPixelBufferPoolRelease(pool_);
            pool_ = nullptr;
            if (!make_pool(im.width, im.height)) {
                *err = "CVPixelBufferPoolCreate failed";
                return {};
            }
        }
        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(nullptr, pool_, &pb) != kCVReturnSuccess) {
            *err = "no BGRA buffer";
            return {};
        }
        std::shared_ptr<void> held(pb, [](void* p) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(p)); });
        CVPixelBufferLockBaseAddress(pb, 0);
        auto* data = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb));
        const size_t stride = CVPixelBufferGetBytesPerRow(pb);
        for (uint32_t y = 0; y < im.height; ++y)
            std::memcpy(data + y * stride, im.row(y), static_cast<size_t>(im.width) * 4);
        CVPixelBufferUnlockBaseAddress(pb, 0);
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::BGRA;
        r.handle = std::move(held);
        r.width = im.width;
        r.height = im.height;
        r.full_range = true;
        r.tags = DecodedPicture::Tags::Clean;  // our own: no attachments
        if (IOSurfaceRef s = CVPixelBufferGetIOSurface(pb))
            r.surface = IOSurfaceGetID(s);
        return r;
    }

private:
    bool make_pool(uint32_t w, uint32_t h)
    {
        auto num = [](int32_t v) { return CFNumberCreate(nullptr, kCFNumberSInt32Type, &v); };
        CFNumberRef fmt = num(static_cast<int32_t>(kCVPixelFormatType_32BGRA));
        CFNumberRef cw = num(static_cast<int32_t>(w)), ch = num(static_cast<int32_t>(h));
        CFDictionaryRef io = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
        const void* keys[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
                              kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferMetalCompatibilityKey};
        const void* vals[] = {fmt, cw, ch, io, kCFBooleanTrue};
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 5, &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
        const bool ok = CVPixelBufferPoolCreate(nullptr, nullptr, attrs, &pool_) == kCVReturnSuccess;
        CFRelease(attrs);
        CFRelease(io);
        CFRelease(ch);
        CFRelease(cw);
        CFRelease(fmt);
        if (ok)
            w_ = w, h_ = h;
        return ok;
    }

    CVPixelBufferPoolRef pool_ = nullptr;
    uint32_t w_ = 0, h_ = 0;
};
#else
// pictures in memory, buffers reused once nothing holds them
class MemoryPublisher final : public CanvasPublisher
{
public:
    DecodedPicture publish(const Image& im, std::string*) override
    {
        std::shared_ptr<Buffer> buf;
        for (auto& b : pool_)
            if (b.use_count() == 1) {
                buf = b;
                break;
            }
        if (!buf) {
            buf = std::make_shared<Buffer>();
            pool_.push_back(buf);
            if (pool_.size() > 8)
                pool_.erase(pool_.begin());  // held by the presenter for long: let it go with it
        }
        buf->data = im.px;
        buf->pic.data = buf->data.data();
        buf->pic.stride = static_cast<int>(im.width * 4);
        buf->pic.serial = ++serial_;
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::Rgb;
        r.width = im.width;
        r.height = im.height;
        r.full_range = true;
        r.surface = (uint64_t{1} << 61) | reinterpret_cast<uintptr_t>(buf.get());
        r.handle = std::shared_ptr<void>(buf, &buf->pic);
        return r;
    }

private:
    struct Buffer
    {
        std::vector<uint8_t> data;
        RgbPicture pic;
    };
    std::vector<std::shared_ptr<Buffer>> pool_;
    uint64_t serial_ = 0;
};
#endif

}  // namespace

std::unique_ptr<CanvasPublisher> make_canvas_publisher()
{
#if defined(__APPLE__)
    return std::make_unique<PixelBufferPublisher>();
#else
    return std::make_unique<MemoryPublisher>();
#endif
}

}  // namespace urdpc
