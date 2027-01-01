// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/picture_pixels.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>

#include "present/yuv_convert.h"

#if defined(_WIN32)
#include "app/d3d11_device.h"
#elif defined(__linux__)
#include "app/vulkan_pictures.h"
#endif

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

bool picture_to_canvas(const DecodedPicture& pic_in, const std::vector<GfxRect>& rects, Canvas* dst, std::string* err)
{
#if defined(_WIN32)
    const DecodedPicture pic = d3d11::in_memory(pic_in);  // a GPU picture read back
#elif defined(__linux__)
    const DecodedPicture pic = vk::in_memory(pic_in);  // a GPU picture read back
#else
    const DecodedPicture& pic = pic_in;
#endif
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

// Buffers of one canvas, reused once nothing shows them; each is brought up
// to date with the rectangles changed since it was last written, or copied
// whole when those are many. The platform part: a new buffer, whether it is
// still shown, its pixels.
class RingPublisher : public CanvasPublisher
{
public:
    explicit RingPublisher(int64_t settle_ns) : settle_ns_(settle_ns) {}

    DecodedPicture publish(const Image& im, const std::vector<GfxRect>* damage, std::string* err) override
    {
        if (im.width != w_ || im.height != h_) {
            slots_.clear();
            w_ = im.width, h_ = im.height;
        }
        for (Slot& s : slots_)
            add_damage(s, damage);
        // free: not held, and let go at least settle_ns_ ago (as far as
        // the publishes saw)
        const int64_t now = steady_ns();
        // after a burst (many held at once) the ring shrinks back: slots let
        // go for a second go, a few stay
        for (size_t i = 0; i < slots_.size() && slots_.size() > kKeepSlots;) {
            const Slot& s = slots_[i];
            if (!busy(s.pic) && s.free_since && now - s.free_since >= kIdleNs)
                slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(i));
            else
                i++;
        }
        Slot* slot = nullptr;
        for (Slot& s : slots_) {
            if (busy(s.pic))
                continue;
            if (!s.free_since)
                s.free_since = now;
            if (!slot && now - s.free_since >= settle_ns_)
                slot = &s;
        }
        if (!slot) {
            if (slots_.size() >= kMaxSlots)
                slots_.erase(slots_.begin());  // held for long: it goes with its holder
            Slot s;
            s.pic = make(im.width, im.height, err);
            if (!s.pic)
                return {};
            slots_.push_back(std::move(s));
            slot = &slots_.back();
            copies_whole_++;
        } else if (slot->whole) {
            copies_whole_++;
        }
        uint8_t* data = nullptr;
        size_t stride = 0;
        if (!lock(slot->pic, &data, &stride)) {
            *err = "cannot write a canvas buffer";
            return {};
        }
        if (slot->whole) {
            for (uint32_t y = 0; y < im.height; ++y)
                std::memcpy(data + y * stride, im.row(y), static_cast<size_t>(im.width) * 4);
        } else {
            for (const GfxRect& r : slot->stale)
                for (uint32_t y = r.top; y < r.bottom; ++y)
                    std::memcpy(data + y * stride + static_cast<size_t>(r.left) * 4, im.row(y) + static_cast<size_t>(r.left) * 4,
                                static_cast<size_t>(r.right - r.left) * 4);
        }
        unlock(slot->pic);
        slot->whole = false;
        slot->stale.clear();
        slot->stale_area = 0;
        slot->free_since = 0;  // handed out: held from now on
        written(slot->pic);
        return slot->pic;
    }

    uint64_t copies_whole() const override { return copies_whole_; }
    size_t buffers() const override { return slots_.size(); }

protected:
    virtual DecodedPicture make(uint32_t w, uint32_t h, std::string* err) = 0;
    // shown or held: not to be written
    virtual bool busy(const DecodedPicture& p) const = 0;
    virtual bool lock(const DecodedPicture& p, uint8_t** data, size_t* stride) = 0;
    virtual void unlock(const DecodedPicture& p) = 0;
    virtual void written(DecodedPicture&) {}

    // our own copy held in the ring: more than that is someone else's
    static bool held(const DecodedPicture& p) { return p.handle.use_count() > 1; }

private:
    static constexpr size_t kMaxSlots = 8;
    static constexpr size_t kKeepSlots = 3;
    static constexpr int64_t kIdleNs = 1'000'000'000;

    static int64_t steady_ns()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    static constexpr size_t kMaxRects = 64;

    struct Slot
    {
        DecodedPicture pic;
        bool whole = true;  // all of it to be written (new, or too much changed)
        std::vector<GfxRect> stale;  // changed since it was written, clipped
        uint64_t stale_area = 0;
        int64_t free_since = 0;  // steady ns first seen let go since written, 0 if not yet
    };

    void add_damage(Slot& s, const std::vector<GfxRect>* damage) const
    {
        if (s.whole)
            return;
        if (!damage) {
            s.whole = true;
            s.stale.clear();
            s.stale_area = 0;
            return;
        }
        for (GfxRect r : *damage) {
            if (!clip(r, w_, h_))
                continue;
            s.stale.push_back(r);
            s.stale_area += static_cast<uint64_t>(r.right - r.left) * (r.bottom - r.top);
        }
        // overlapping rectangles copied more than once: past half the
        // canvas, or too many, the whole of it is one straight copy
        if (s.stale.size() > kMaxRects || s.stale_area * 2 > static_cast<uint64_t>(w_) * h_) {
            s.whole = true;
            s.stale.clear();
            s.stale_area = 0;
        }
    }

    const int64_t settle_ns_;
    std::vector<Slot> slots_;
    uint32_t w_ = 0, h_ = 0;
    uint64_t copies_whole_ = 0;
};

#if defined(__APPLE__)
// IOSurface backed BGRA pixel buffers. The layer tree lets a replaced picture
// go at its commit, the window server may show it until its next refresh;
// its use count does not tell (one, the pixel buffer's own, also while
// shown): a buffer let go waits before it is written again.
class PixelBufferPublisher final : public RingPublisher
{
public:
    explicit PixelBufferPublisher(int64_t settle_ns) : RingPublisher(settle_ns)
    {
        CFDictionaryRef io = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
        const void* keys[] = {kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferMetalCompatibilityKey};
        const void* vals[] = {io, kCFBooleanTrue};
        attrs_ = CFDictionaryCreate(nullptr, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks,
                                    &kCFTypeDictionaryValueCallBacks);
        CFRelease(io);
    }
    ~PixelBufferPublisher() override
    {
        if (attrs_)
            CFRelease(attrs_);
    }

protected:
    DecodedPicture make(uint32_t w, uint32_t h, std::string* err) override
    {
        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferCreate(nullptr, w, h, kCVPixelFormatType_32BGRA, attrs_, &pb) != kCVReturnSuccess) {
            *err = "no BGRA buffer";
            return {};
        }
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::BGRA;
        r.handle = std::shared_ptr<void>(pb, [](void* p) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(p)); });
        r.width = w;
        r.height = h;
        r.full_range = true;
        r.tags = DecodedPicture::Tags::Clean;  // our own: no attachments
        if (IOSurfaceRef s = CVPixelBufferGetIOSurface(pb))
            r.surface = IOSurfaceGetID(s);
        return r;
    }
    bool busy(const DecodedPicture& p) const override { return held(p); }
    bool lock(const DecodedPicture& p, uint8_t** data, size_t* stride) override
    {
        auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
        if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess)
            return false;
        *data = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb));
        *stride = CVPixelBufferGetBytesPerRow(pb);
        return true;
    }
    void unlock(const DecodedPicture& p) override
    {
        CVPixelBufferUnlockBaseAddress(static_cast<CVPixelBufferRef>(p.handle.get()), 0);
    }

private:
    CFDictionaryRef attrs_ = nullptr;
};
#else
// pictures in memory (Kind::Rgb), a new serial for each write (the
// presenters upload a picture again only when its serial changed). All of a
// canvas's buffers are one `surface`: the presenters then keep one texture for
// the canvas, not one for each buffer. Both numbers are the process's: a
// publisher made where another one was must not find that one's texture.
class MemoryPublisher final : public RingPublisher
{
public:
    explicit MemoryPublisher(int64_t settle_ns) : RingPublisher(settle_ns) {}

protected:
    DecodedPicture make(uint32_t w, uint32_t h, std::string*) override
    {
        auto buf = std::make_shared<Buffer>();
        buf->data.assign(static_cast<size_t>(w) * h * 4, 0);
        buf->pic.data = buf->data.data();
        buf->pic.stride = static_cast<int>(w * 4);
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::Rgb;
        r.width = w;
        r.height = h;
        r.full_range = true;
        r.surface = id_;
        r.handle = std::shared_ptr<void>(buf, &buf->pic);
        return r;
    }
    bool busy(const DecodedPicture& p) const override { return held(p); }
    bool lock(const DecodedPicture& p, uint8_t** data, size_t* stride) override
    {
        auto* rp = static_cast<RgbPicture*>(p.handle.get());
        *data = const_cast<uint8_t*>(rp->data);
        *stride = static_cast<size_t>(rp->stride);
        return true;
    }
    void unlock(const DecodedPicture&) override {}
    void written(DecodedPicture& p) override { static_cast<RgbPicture*>(p.handle.get())->serial = next(); }

private:
    struct Buffer
    {
        std::vector<uint8_t> data;
        RgbPicture pic;
    };
    static uint64_t next()
    {
        static std::atomic<uint64_t> n{0};
        return ++n;
    }
    const uint64_t id_ = (uint64_t{1} << 61) | next();
};
#endif

}  // namespace

std::unique_ptr<CanvasPublisher> make_canvas_publisher(int settle_ms)
{
    const int64_t ns = int64_t{settle_ms} * 1'000'000;
#if defined(__APPLE__)
    return std::make_unique<PixelBufferPublisher>(ns);
#else
    return std::make_unique<MemoryPublisher>(ns);
#endif
}

}  // namespace urdpc
