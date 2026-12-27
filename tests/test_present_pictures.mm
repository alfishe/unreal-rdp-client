// SPDX-License-Identifier: GPL-3.0-or-later
// What the macOS presenter's two ways put on screen, offscreen (no window):
// the layers mode's pictures as the window server draws them (CARenderer
// into a Metal texture) and the render mode's (MetalDraw into a texture).
// Every picture of the test streams from the hardware decoder, and
// desktop-like pictures with sharp coloured edges, must come out as the
// reference converts them on the CPU: the picture's matrix and range, the
// chroma sampled bilinearly between its samples where they are sited (none
// said: centred; H.264's default: left). Both ranges, both matrices. Then
// placement: letterboxing, a cropped picture, several layers, scaling. Then
// the layers mode's holding: a replaced picture is let go at the commit, the
// one shown never, and the hardware decoder never writes into a surface the
// window server still holds.
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "app/layer_tree_apple.h"
#include "app/metal_draw_apple.h"
#include "app/video_decoder.h"
#include "check.h"
#include "codec/h264.h"
#include "present/yuv_convert.h"

using namespace urdpc;

namespace {

id<MTLDevice> device;
id<MTLCommandQueue> queue;

enum class Way { Layers, Metal };
Way way = Way::Layers;  // what render() draws with
std::unique_ptr<MetalDraw> metal;

Bytes read_file(const std::string& name)
{
    Bytes b;
    FILE* f = std::fopen((std::string(URDPC_TEST_DATA_DIR) + "/h264/" + name).c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

// BGRA pixels of a w x h render
struct Image
{
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    bool bottom_up = false;  // rows in memory
    // (x, y) from the top left, as on screen
    const uint8_t* at(int x, int y) const
    {
        return &px[(static_cast<size_t>(bottom_up ? h - 1 - y : y) * w + x) * 4];
    }
    static inline bool renderer_bottom_up = false;  // CARenderer's rows, found by calibrate()
};

// Which way CARenderer's rows go: a red band at the top of an unflipped
// layer (macOS layers have y up, as the window server shows them).
void calibrate()
{
    const int w = 16, h = 16;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> t = [device newTextureWithDescriptor:td];
    CARenderer* r = [CARenderer rendererWithMTLTexture:t options:@{kCARendererMetalCommandQueue : queue}];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer* parent = [CALayer layer];
    parent.frame = CGRectMake(0, 0, w, h);
    CALayer* band = [CALayer layer];
    band.frame = CGRectMake(0, h - 4, w, 4);
    CGColorRef red = CGColorCreateGenericRGB(1, 0, 0, 1);
    band.backgroundColor = red;
    CGColorRelease(red);
    [parent addSublayer:band];
    r.layer = parent;
    r.bounds = parent.frame;
    [CATransaction commit];
    [CATransaction flush];
    uint8_t top[4] = {}, bottom[4] = {};
    {
        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:nullptr];
        [r addUpdateRect:r.bounds];
        [r render];
        [r endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b synchronizeResource:t];
        [b endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        [t getBytes:top bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
        [t getBytes:bottom bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, h - 1, 1, 1) mipmapLevel:0];
    }
    CHECK(top[2] > 200 || bottom[2] > 200);
    Image::renderer_bottom_up = bottom[2] > 200;
    std::printf("CARenderer rows %s\n", Image::renderer_bottom_up ? "bottom up" : "top down");
}

// the layers drawn as the window server would: a parent of w x h points
// at one pixel per point, black behind
// the parent layer flipped, as the backing layer of a flipped NSView
bool g_flip_parent = false;

Image render_once(const std::vector<Layer>& layers, uint32_t desk_w, uint32_t desk_h, int w, int h, LayerTree** keep)
{
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:static_cast<NSUInteger>(w)
                                                                                 height:static_cast<NSUInteger>(h)
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> t = [device newTextureWithDescriptor:td];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    // on our queue: the read back after it waits for the render
    CARenderer* r = [CARenderer rendererWithMTLTexture:t
                                               options:@{kCARendererColorSpace : (__bridge id)srgb,
                                                         kCARendererMetalCommandQueue : queue}];
    CGColorSpaceRelease(srgb);
    static CALayer* parent = nil;
    static LayerTree* tree = nullptr;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!keep || !*keep) {
        parent = [CALayer layer];
        CGColorRef black = CGColorCreateGenericRGB(0, 0, 0, 1);
        parent.backgroundColor = black;
        CGColorRelease(black);
        tree = new LayerTree((__bridge void*)parent);
        if (keep)
            *keep = tree;
    }
    parent.frame = CGRectMake(0, 0, w, h);
    parent.geometryFlipped = g_flip_parent;
    const Viewport vp = Viewport::fit(desk_w, desk_h, static_cast<uint32_t>(w), static_cast<uint32_t>(h), false);
    tree->update(layers, vp, 1);
    r.layer = parent;
    r.bounds = parent.frame;
    [CATransaction commit];
    [CATransaction flush];
    [r beginFrameAtTime:CACurrentMediaTime() timeStamp:nullptr];
    [r addUpdateRect:r.bounds];
    [r render];
    [r endFrame];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b synchronizeResource:t];
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    Image im;
    im.w = w, im.h = h;
    im.px.resize(static_cast<size_t>(w) * h * 4);
    [t getBytes:im.px.data()
        bytesPerRow:static_cast<NSUInteger>(w) * 4
         fromRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h))
        mipmapLevel:0];
    CHECK(im.px[3] != 0);
    if (!keep) {
        [CATransaction begin];
        delete tree;
        tree = nullptr;
        [CATransaction commit];
    }
    return im;
}

// the render mode's drawing into a w x h texture
Image render_metal(const std::vector<Layer>& layers, uint32_t desk_w, uint32_t desk_h, int w, int h)
{
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:static_cast<NSUInteger>(w)
                                                                                 height:static_cast<NSUInteger>(h)
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> t = [device newTextureWithDescriptor:td];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    const Viewport vp = Viewport::fit(desk_w, desk_h, static_cast<uint32_t>(w), static_cast<uint32_t>(h), false);
    auto keep = metal->draw((__bridge void*)cb, (__bridge void*)t, layers, vp);
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b synchronizeResource:t];
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    metal->flush();
    Image im;
    im.w = w, im.h = h;
    im.px.resize(static_cast<size_t>(w) * h * 4);
    [t getBytes:im.px.data()
        bytesPerRow:static_cast<NSUInteger>(w) * 4
         fromRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h))
        mipmapLevel:0];
    return im;
}

// each render's renderer and textures gone with it
Image render(const std::vector<Layer>& layers, uint32_t desk_w, uint32_t desk_h, int w, int h, LayerTree** keep = nullptr)
{
    @autoreleasepool {
        if (way == Way::Metal && !keep)
            return render_metal(layers, desk_w, desk_h, w, h);
        Image im = render_once(layers, desk_w, desk_h, w, h, keep);
        im.bottom_up = Image::renderer_bottom_up;
        return im;
    }
}

// where the chroma samples sit: left (or not: centred), top (1), bottom (-1)
// or between (0)
void siting(CVPixelBufferRef pb, bool* left, int* vertical)
{
    *left = false, *vertical = 0;
    CFTypeRef v = CVBufferCopyAttachment(pb, kCVImageBufferChromaLocationTopFieldKey, nullptr);
    if (!v)
        return;
    *left = CFEqual(v, kCVImageBufferChromaLocation_Left) || CFEqual(v, kCVImageBufferChromaLocation_TopLeft) ||
            CFEqual(v, kCVImageBufferChromaLocation_BottomLeft);
    *vertical = CFEqual(v, kCVImageBufferChromaLocation_TopLeft) || CFEqual(v, kCVImageBufferChromaLocation_Top) ? 1
                : CFEqual(v, kCVImageBufferChromaLocation_BottomLeft) || CFEqual(v, kCVImageBufferChromaLocation_Bottom)
                    ? -1
                    : 0;
    CFRelease(v);
}

// The picture converted at (fx, fy) in picture pixels (pixel centres at
// whole numbers): luma and chroma each sampled bilinearly there, clamped at
// the edges, then converted, as the render mode's shader does. At whole
// numbers: the picture's own pixels, as the window server converts them too.
void reference_at(CVPixelBufferRef pb, const YuvConvert& c, float fx, float fy, uint8_t rgb[3]);

void reference(CVPixelBufferRef pb, const YuvConvert& c, int x, int y, uint8_t rgb[3])
{
    reference_at(pb, c, static_cast<float>(x), static_cast<float>(y), rgb);
}

void reference_at(CVPixelBufferRef pb, const YuvConvert& c, float px, float py, uint8_t rgb[3])
{
    const auto* yp = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const int cw = static_cast<int>(CVPixelBufferGetWidthOfPlane(pb, 1));
    const int ch = static_cast<int>(CVPixelBufferGetHeightOfPlane(pb, 1));
    // chroma sited left (H.264's default, chroma_sample_loc_type 0): its
    // samples sit with the even luma columns; top: with the even rows,
    // bottom: with the odd ones; else between
    bool left;
    int vertical;
    siting(pb, &left, &vertical);
    const float fx = left ? px / 2.0f : (px + 0.5f) / 2 - 0.5f;
    const float fy = vertical > 0 ? py / 2.0f : vertical < 0 ? (py - 1) / 2.0f : (py + 0.5f) / 2 - 0.5f;
    const int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
    const float ax = fx - x0, ay = fy - y0;
    float cbcr[2];
    for (int k = 0; k < 2; k++) {
        auto s = [&](int sx, int sy) {
            sx = std::clamp(sx, 0, cw - 1), sy = std::clamp(sy, 0, ch - 1);
            return static_cast<float>(uv[static_cast<size_t>(sy) * uvs + static_cast<size_t>(sx) * 2 + k]);
        };
        cbcr[k] = (s(x0, y0) * (1 - ax) + s(x0 + 1, y0) * ax) * (1 - ay) + (s(x0, y0 + 1) * (1 - ax) + s(x0 + 1, y0 + 1) * ax) * ay;
    }
    const int lw = static_cast<int>(CVPixelBufferGetWidthOfPlane(pb, 0));
    const int lh = static_cast<int>(CVPixelBufferGetHeightOfPlane(pb, 0));
    const float lx = std::clamp(px, 0.0f, static_cast<float>(lw - 1)), ly = std::clamp(py, 0.0f, static_cast<float>(lh - 1));
    const int lx0 = static_cast<int>(lx), ly0 = static_cast<int>(ly);
    const int lx1 = std::min(lx0 + 1, lw - 1), ly1 = std::min(ly0 + 1, lh - 1);
    const float bx = lx - lx0, by = ly - ly0;
    auto l = [&](int sx, int sy) { return static_cast<float>(yp[static_cast<size_t>(sy) * ys + static_cast<size_t>(sx)]); };
    const float luma = (l(lx0, ly0) * (1 - bx) + l(lx1, ly0) * bx) * (1 - by) + (l(lx0, ly1) * (1 - bx) + l(lx1, ly1) * bx) * by;
    // to_rgb takes 8-bit values: do the same sums in float here
    const float v[3] = {luma / 255.0f + c.offset[0], cbcr[0] / 255.0f + c.offset[1], cbcr[1] / 255.0f + c.offset[2]};
    for (int i = 0; i < 3; i++) {
        const float o = c.m[0][i] * v[0] + c.m[1][i] * v[1] + c.m[2][i] * v[2];
        rgb[i] = static_cast<uint8_t>(std::lround(std::clamp(o, 0.0f, 1.0f) * 255));
    }
}

struct Diff
{
    int max = 0;
    double sq = 0;
    size_t n = 0;
    size_t over2 = 0;  // values off by more than 2
    void add(int d)
    {
        d = std::abs(d);
        max = std::max(max, d);
        sq += static_cast<double>(d) * d;
        n++;
        over2 += d > 2;
    }
    double psnr() const { return sq == 0 ? 99 : 10 * std::log10(255.0 * 255.0 * static_cast<double>(n) / sq); }
};

// a 1:1 render of the picture against the reference
Diff compare_1to1(const DecodedPicture& p, bool bt601)
{
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    Layer l{p, p.width, p.height, 0, 0, p.width, p.height};
    const Image im = render({l}, p.width, p.height, static_cast<int>(p.width), static_cast<int>(p.height));
    const YuvConvert c = YuvConvert::make(bt601, p.full_range);
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    Diff d;
    for (int y = 0; y < im.h; y++)
        for (int x = 0; x < im.w; x++) {
            uint8_t want[3];
            reference(pb, c, x, y, want);
            const uint8_t* got = im.at(x, y);  // BGRA
            for (int i = 0; i < 3; i++)
                d.add(got[2 - i] - want[i]);
        }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return d;
}

// a desktop-like NV12 picture: flat colours with sharp edges, thin lines and
// one-pixel text-like strokes in saturated colours
DecodedPicture synthetic(uint32_t w, uint32_t h, bool full, bool bt601, CFStringRef siting = nullptr)
{
    NSDictionary* a = @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    CVPixelBufferRef pb = nullptr;
    CVPixelBufferCreate(nullptr, w, h,
                        full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                        (__bridge CFDictionaryRef)a, &pb);
    CVPixelBufferLockBaseAddress(pb, 0);
    auto* y = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    auto* uv = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const uint8_t lo = full ? 0 : 16, hi = full ? 255 : 235, clo = full ? 0 : 16, chi = full ? 255 : 240;
    for (uint32_t r = 0; r < h; r++)
        for (uint32_t x = 0; x < w; x++) {
            const bool stroke = (x % 7 == 3) || (r % 11 == 5) || ((x + r) % 13 == 0);
            y[r * ys + x] = stroke ? lo : static_cast<uint8_t>(lo + (hi - lo) * ((x / 16 + r / 16) % 4) / 3);
        }
    for (uint32_t r = 0; r < h / 2; r++)
        for (uint32_t x = 0; x < w / 2; x++) {
            const uint32_t k = (x / 5 + r / 3) % 4;
            uv[r * uvs + 2 * x] = k == 0 ? clo : k == 1 ? chi : 128;
            uv[r * uvs + 2 * x + 1] = k == 2 ? clo : k == 3 ? chi : 128;
        }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                          bt601 ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    // what a stream's VUI may bring: must not change the colours
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    if (siting) {
        CVBufferSetAttachment(pb, kCVImageBufferChromaLocationTopFieldKey, siting, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(pb, kCVImageBufferChromaLocationBottomFieldKey, siting, kCVAttachmentMode_ShouldPropagate);
    }
    DecodedPicture p;
    p.kind = DecodedPicture::Kind::CVPixelBuffer;
    p.handle = std::shared_ptr<void>(pb, [](void* v) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(v)); });
    p.width = w, p.height = h;
    p.surface = IOSurfaceGetID(CVPixelBufferGetIOSurface(pb));
    p.full_range = full;
    p.bt601 = bt601;
    return p;
}

bool is_bt601(const DecodedPicture& p)
{
    CFTypeRef m = CVBufferCopyAttachment(static_cast<CVPixelBufferRef>(p.handle.get()), kCVImageBufferYCbCrMatrixKey,
                                         nullptr);
    const bool r = m && CFEqual(m, kCVImageBufferYCbCrMatrix_ITU_R_601_4);
    if (m)
        CFRelease(m);
    return r;
}

void report(const char* what, const Diff& d)
{
    std::printf("%-34s max %d  >2: %zu of %zu  psnr %.1f\n", what, d.max, d.over2, d.n, d.psnr());
}

void test_colours()
{
    const struct
    {
        CFStringRef v;
        const char* name;
    } sitings[] = {{nullptr, "centred"},
                   {kCVImageBufferChromaLocation_Left, "left"},
                   {kCVImageBufferChromaLocation_TopLeft, "top left"},
                   {kCVImageBufferChromaLocation_Bottom, "bottom"}};
    for (const auto& st : sitings)
        for (bool full : {false, true})
            for (bool bt601 : {false, true}) {
                const DecodedPicture p = synthetic(256, 128, full, bt601, st.v);
                const Diff d = compare_1to1(p, bt601);
                char what[64];
                std::snprintf(what, sizeof what, "desktop-like %s %s, %s", full ? "full" : "limited",
                              bt601 ? "601" : "709", st.name);
                report(what, d);
                CHECK(d.max <= 2);
            }
}

void test_streams()
{
    for (const char* name : {"high_200x120.h264", "baseline_176x144.h264", "fade_200x120.h264",
                             "motion4x4_320x240.h264", "motion8x8_320x240.h264"}) {
        for (int k = 0; k < 4; k++) {
            // the hardware decoder's pictures and the software one's (in IOSurfaces too)
            const VideoRange range = k % 2 ? VideoRange::Full : VideoRange::Limited;
            const bool sw = k >= 2;
            std::string err;
            auto d = sw ? make_software_decoder(&err, range) : make_platform_decoder(&err, range);
            if (!d) {
                std::printf("no %s decoder: streams not tested (%s)\n", sw ? "software" : "hardware", err.c_str());
                continue;
            }
            Diff all;
            int pictures = 0;
            for (const Bytes& au : split_access_units(read_file(name))) {
                DecodedPicture p;
                CHECK(d->decode(au, &p) && p && p.kind == DecodedPicture::Kind::CVPixelBuffer);
                if (!p)
                    continue;
                const Diff one = compare_1to1(p, is_bt601(p));
                all.max = std::max(all.max, one.max);
                all.sq += one.sq, all.n += one.n, all.over2 += one.over2;
                pictures++;
            }
            char what[80];
            std::snprintf(what, sizeof what, "%s %s %s, %d pictures", sw ? "sw" : "hw", name,
                          range == VideoRange::Full ? "full" : "limited", pictures);
            report(what, all);
            CHECK(pictures > 0);
            CHECK(all.max <= 2);
        }
    }
}

// the reference of picture p as RGB, 1:1
std::vector<uint8_t> reference_rgb(const DecodedPicture& p)
{
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    const YuvConvert c = YuvConvert::make(is_bt601(p), p.full_range);
    std::vector<uint8_t> rgb(static_cast<size_t>(p.width) * p.height * 3);
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    for (uint32_t y = 0; y < p.height; y++)
        for (uint32_t x = 0; x < p.width; x++)
            reference(pb, c, static_cast<int>(x), static_cast<int>(y), &rgb[(static_cast<size_t>(y) * p.width + x) * 3]);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return rgb;
}

// the render's (x0, y0, w, h) against the reference's (rx, ry, w, h)
Diff compare_region(const Image& im, int x0, int y0, int w, int h, const std::vector<uint8_t>& ref, uint32_t ref_w,
                    int rx, int ry)
{
    Diff d;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t* got = im.at(x0 + x, y0 + y);
            const uint8_t* want = &ref[(static_cast<size_t>(ry + y) * ref_w + static_cast<size_t>(rx + x)) * 3];
            for (int i = 0; i < 3; i++)
                d.add(got[2 - i] - want[i]);
        }
    return d;
}

bool black(const Image& im, int x0, int y0, int w, int h)
{
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            if (im.at(x, y)[0] || im.at(x, y)[1] || im.at(x, y)[2])
                return false;
    return true;
}

// A desktop as a server encodes it: an RGB picture (flat colours, gradients,
// one-pixel strokes) converted to Y'CbCr 4:2:0, each chroma sample the mean
// of its 2x2 block. Its colours are in the RGB gamut, as a desktop's are (the
// synthetic pictures' are not: scaled, their clamped colours depend on
// whether a way filters before converting or after).
DecodedPicture from_rgb(uint32_t w, uint32_t h, bool full)
{
    NSDictionary* a = @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    CVPixelBufferRef pb = nullptr;
    CVPixelBufferCreate(nullptr, w, h,
                        full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                        (__bridge CFDictionaryRef)a, &pb);
    auto rgb = [](uint32_t x, uint32_t y, float c[3]) {
        const uint32_t tile = (x / 24 + y / 16) % 5;
        const float base[5][3] = {{0.95f, 0.95f, 0.95f}, {0.1f, 0.3f, 0.8f}, {0.9f, 0.2f, 0.1f}, {0.2f, 0.7f, 0.3f},
                                  {0.15f, 0.15f, 0.15f}};
        for (int i = 0; i < 3; i++)
            c[i] = base[tile][i];
        if ((x % 9 == 4 && y % 16 < 11) || y % 16 == 13)  // text-like strokes
            c[0] = c[1] = c[2] = tile == 4 ? 1.0f : 0.0f;
        if (tile == 0)  // a gradient
            c[2] = static_cast<float>(x % 64) / 63;
    };
    const float kr = 0.2126f, kb = 0.0722f, kg = 1 - kr - kb;
    CVPixelBufferLockBaseAddress(pb, 0);
    auto* yp = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    auto* uv = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (uint32_t y = 0; y < h; y += 2)
        for (uint32_t x = 0; x < w; x += 2) {
            float cb = 0, cr = 0;
            for (uint32_t k = 0; k < 4; k++) {
                float c[3];
                rgb(x + k % 2, y + k / 2, c);
                const float l = kr * c[0] + kg * c[1] + kb * c[2];
                yp[(y + k / 2) * ys + x + k % 2] =
                    static_cast<uint8_t>(std::lround(full ? l * 255 : 16 + l * 219));
                cb += (c[2] - l) / (2 * (1 - kb)) / 4;
                cr += (c[0] - l) / (2 * (1 - kr)) / 4;
            }
            uv[y / 2 * uvs + x] = static_cast<uint8_t>(std::lround(128 + cb * (full ? 255 : 224)));
            uv[y / 2 * uvs + x + 1] = static_cast<uint8_t>(std::lround(128 + cr * (full ? 255 : 224)));
        }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    DecodedPicture p;
    p.kind = DecodedPicture::Kind::CVPixelBuffer;
    p.handle = std::shared_ptr<void>(pb, [](void* v) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(v)); });
    p.width = w, p.height = h;
    p.surface = IOSurfaceGetID(CVPixelBufferGetIOSurface(pb));
    p.full_range = full;
    return p;
}

// What a way gives at (fx, fy) of the picture between its pixels: the window
// server converts the pixels and filters the RGB (`ref`, the 1:1 reference);
// the render mode filters luma and chroma and converts once. They differ
// where the 4:2:0 picture's own pixels are out of the RGB gamut (a thin dark
// stroke takes its neighbours' chroma): one clamps before filtering, the
// other after.
void scaled_reference(const DecodedPicture& p, const std::vector<uint8_t>& ref, float fx, float fy, uint8_t want[3])
{
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    if (way == Way::Metal) {
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        reference_at(pb, YuvConvert::make(is_bt601(p), p.full_range), fx, fy, want);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        return;
    }
    const int W = static_cast<int>(p.width), H = static_cast<int>(p.height);
    fx = std::clamp(fx, 0.0f, static_cast<float>(W - 1));
    fy = std::clamp(fy, 0.0f, static_cast<float>(H - 1));
    const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
    const int x1 = std::min(x0 + 1, W - 1), y1 = std::min(y0 + 1, H - 1);
    const float ax = fx - x0, ay = fy - y0;
    for (int i = 0; i < 3; i++) {
        auto v = [&](int xx, int yy) {
            return static_cast<float>(ref[(static_cast<size_t>(yy) * p.width + static_cast<size_t>(xx)) * 3 + i]);
        };
        want[i] = static_cast<uint8_t>(std::lround(
            (v(x0, y0) * (1 - ax) + v(x1, y0) * ax) * (1 - ay) + (v(x0, y1) * (1 - ax) + v(x1, y1) * ax) * ay));
    }
}

// placement, and scaling of a desktop
void test_placement(const DecodedPicture& p)
{
    const int W = static_cast<int>(p.width), H = static_cast<int>(p.height);
    const uint32_t w = p.width, h = p.height;
    const auto ref = reference_rgb(p);
    // letterboxed: the desktop in a window twice as high, 1:1 in the middle
    {
        const Image im = render({{p, w, h, 0, 0, w, h}}, w, h, W, 2 * H);
        CHECK(black(im, 0, 0, W, H / 2));
        CHECK(black(im, 0, H / 2 + H, W, H / 2));
        const Diff d = compare_region(im, 0, H / 2, W, H, ref, w, 0, 0);
        report("letterboxed", d);
        CHECK(d.max <= 2);
    }
    // two layers: the top left quarter of the picture at (0, 0), cropped;
    // the whole picture at (W/2, H/2) at half size
    {
        const Image im =
            render({{p, w / 2, h / 2, 0, 0, w / 2, h / 2}, {p, w, h, W / 2, H / 2, w / 2, h / 2}}, w, h, W, H);
        // the cropped one is 1:1; at its right and bottom edges the chroma
        // between the samples may come from outside the crop or not
        const Diff d = compare_region(im, 0, 0, W / 2 - 1, H / 2 - 1, ref, w, 0, 0);
        report("cropped", d);
        CHECK(d.max <= 2);
        CHECK(black(im, W / 2, 0, W / 2, H / 2));
        CHECK(black(im, 0, H / 2, W / 2, H / 2));
        // the half size one
        Diff hd;
        for (int y = 0; y < H / 2; y++)
            for (int x = 0; x < W / 2; x++) {
                uint8_t want[3];
                scaled_reference(p, ref, 2 * x + 0.5f, 2 * y + 0.5f, want);
                for (int i = 0; i < 3; i++)
                    hd.add(im.at(W / 2 + x, H / 2 + y)[2 - i] - want[i]);
            }
        report("half size", hd);
        CHECK(hd.max <= 2);
    }
    // mapped to a target of another shape (MAP_SURFACE_TO_SCALED_OUTPUT):
    // twice as wide, half as high, in the lower half of the desktop
    {
        const Image im = render({{p, w, h, 0, H / 2, 2 * w, h / 2}}, 2 * w, h, 2 * W, H);
        Diff d;
        for (int y = 0; y < H / 2; y++)
            for (int x = 0; x < 2 * W; x++) {
                uint8_t want[3];
                scaled_reference(p, ref, (x + 0.5f) / 2 - 0.5f, 2 * y + 0.5f, want);
                for (int i = 0; i < 3; i++)
                    d.add(im.at(x, H / 2 + y)[2 - i] - want[i]);
            }
        report("wider and lower", d);
        CHECK(d.max <= 2);
        CHECK(black(im, 0, 0, 2 * W, H / 2));
    }
    // twice the size: the picture interpolated between its pixels
    {
        const Image im = render({{p, w, h, 0, 0, w, h}}, w, h, 2 * W, 2 * H);
        Diff d;
        for (int y = 0; y < 2 * H; y++)
            for (int x = 0; x < 2 * W; x++) {
                uint8_t want[3];
                scaled_reference(p, ref, (x + 0.5f) / 2 - 0.5f, (y + 0.5f) / 2 - 0.5f, want);
                for (int i = 0; i < 3; i++)
                    d.add(im.at(x, y)[2 - i] - want[i]);
            }
        report("twice the size", d);
        CHECK(d.max <= 2);
    }
}

// the nearest pixel, whole and not: each output pixel is one of the
// picture's, as shown 1:1; Sharp (the render mode) the same at a whole scale
void test_filters(const DecodedPicture& p)
{
    const uint32_t w = p.width, h = p.height;
    const auto ref = reference_rgb(p);
    struct Case
    {
        ScaleFilter f;
        uint32_t tw, th;
    };
    for (const Case c : {Case{ScaleFilter::Nearest, w * 2, h * 2}, Case{ScaleFilter::Nearest, w * 5 / 2, h * 5 / 2},
                         Case{ScaleFilter::Sharp, w * 2, h * 2}}) {
        Layer l{p, w, h, 0, 0, c.tw, c.th};
        l.filter = c.f;
        const Image im = render({l}, c.tw, c.th, static_cast<int>(c.tw), static_cast<int>(c.th));
        Diff d;
        for (uint32_t y = 0; y < c.th; y++)
            for (uint32_t x = 0; x < c.tw; x++) {
                // on an edge between two either will do (2.5: the middle one of five)
                const uint32_t sx = (2 * x + 1) * w / (2 * c.tw), sy = (2 * y + 1) * h / (2 * c.th);
                const bool ex = (2 * x + 1) * w % (2 * c.tw) == 0, ey = (2 * y + 1) * h % (2 * c.th) == 0;
                int best[3] = {999, 999, 999}, worst = 999;
                for (uint32_t b = 0; b <= ey; b++)
                    for (uint32_t a = 0; a <= ex; a++) {
                        int e[3], most = 0;
                        for (int i = 0; i < 3; i++) {
                            e[i] = im.at(static_cast<int>(x), static_cast<int>(y))[2 - i] -
                                   ref[(static_cast<size_t>(sy - b) * w + sx - a) * 3 + static_cast<size_t>(i)];
                            most = std::max(most, std::abs(e[i]));
                        }
                        if (most < worst)
                            worst = most, std::copy(e, e + 3, best);
                    }
                for (const int e : best)
                    d.add(e);
            }
        report(c.f == ScaleFilter::Sharp ? "sharp, twice" : c.tw == w * 2 ? "nearest, twice" : "nearest, 2.5 times", d);
        CHECK(d.max <= 2);
    }
}

// a flipped parent (a flipped view's backing layer): the desktop's top is
// still at the top. The first native frontend had a flipped view, and with
// two bands the bottom one came out on top (GNOME's top bar mid-window).
void test_flipped_parent(const DecodedPicture& p)
{
    const int W = static_cast<int>(p.width), H = static_cast<int>(p.height);
    const uint32_t w = p.width, h = p.height;
    const auto ref = reference_rgb(p);
    g_flip_parent = true;
    // the top band only (a desktop's first band, e.g. GNOME's top bar)
    const Image im = render({{p, w, h / 2, 0, 0, w, h / 2}}, w, h, W, H);
    g_flip_parent = false;
    const Diff d = compare_region(im, 0, 0, W, H / 2 - 1, ref, w, 0, 0);
    report("flipped parent, top band", d);
    CHECK(d.max <= 2);
    CHECK(black(im, 0, H / 2, W, H / 2));
}

// a replaced picture is let go at the commit, the one shown is held
void test_holding()
{
    LayerTree* tree = nullptr;
    DecodedPicture a = synthetic(64, 32, false, false), b = synthetic(64, 32, false, false);
    render({{a, 64, 32, 0, 0, 64, 32}}, 64, 32, 64, 32, &tree);
    tree->committed();
    CHECK(a.handle.use_count() > 1);  // shown: held
    render({{b, 64, 32, 0, 0, 64, 32}}, 64, 32, 64, 32, &tree);
    CHECK_EQ(tree->retired(), size_t{1});
    tree->committed();
    CHECK_EQ(tree->retired(), size_t{0});
    CHECK_EQ(a.handle.use_count(), long{1});  // let go
    CHECK(b.handle.use_count() > 1);         // still shown
    // the same picture again is no replacement
    render({{b, 64, 32, 0, 0, 64, 32}}, 64, 32, 64, 32, &tree);
    CHECK_EQ(tree->retired(), size_t{0});
    // no layers: nothing shown, all let go
    render({}, 64, 32, 64, 32, &tree);
    tree->committed();
    CHECK_EQ(b.handle.use_count(), long{1});
    [CATransaction begin];
    delete tree;
    [CATransaction commit];
}

// The window server sees the matrix alone: the rest trimmed, read first
// (Unknown) or not (Matrix); Clean pictures left as they are.
void test_trimmed()
{
    LayerTree* tree = nullptr;
    for (auto t : {DecodedPicture::Tags::Unknown, DecodedPicture::Tags::Matrix, DecodedPicture::Tags::Clean}) {
        DecodedPicture p = synthetic(64, 32, false, true);
        p.tags = t;
        render({{p, 64, 32, 0, 0, 64, 32}}, 64, 32, 64, 32, &tree);
        auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
        CFDictionaryRef all = CVBufferCopyAttachments(pb, kCVAttachmentMode_ShouldPropagate);
        const void* m = all ? CFDictionaryGetValue(all, kCVImageBufferYCbCrMatrixKey) : nullptr;
        CHECK(m && CFEqual(m, kCVImageBufferYCbCrMatrix_ITU_R_601_4));
        const bool rest = all && (CFDictionaryContainsKey(all, kCVImageBufferColorPrimariesKey) ||
                                  CFDictionaryContainsKey(all, kCVImageBufferTransferFunctionKey));
        CHECK_EQ(rest, t == DecodedPicture::Tags::Clean);
        if (all)
            CFRelease(all);
    }
    render({}, 64, 32, 64, 32, &tree);
    tree->committed();
    [CATransaction begin];
    delete tree;
    [CATransaction commit];
}

// What letting go at the commit relies on: the window server holds the use
// count of a surface it shows (as IOSurfaceIncrementUseCount here), and the
// hardware decoder does not write into a surface in use, even let go of.
void test_decoder_skips_surfaces_in_use()
{
    std::string err;
    auto d = make_platform_decoder(&err);
    if (!d)
        return;
    const auto aus = split_access_units(read_file("motion4x4_320x240.h264"));
    std::vector<IOSurfaceRef> in_use;
    std::vector<uint32_t> seen;  // surface IDs, for the control: the free ones do come again
    int reused = 0, pictures = 0, again = 0;
    for (const Bytes& au : aus) {
        DecodedPicture p;
        if (!d->decode(au, &p) || !p)
            continue;
        pictures++;
        IOSurfaceRef s = CVPixelBufferGetIOSurface(static_cast<CVPixelBufferRef>(p.handle.get()));
        for (IOSurfaceRef u : in_use)
            reused += u == s;
        again += std::find(seen.begin(), seen.end(), IOSurfaceGetID(s)) != seen.end();
        seen.push_back(IOSurfaceGetID(s));
        if (in_use.size() < 3) {  // "shown": in use, the picture let go
            CFRetain(s);
            IOSurfaceIncrementUseCount(s);
            in_use.push_back(s);
        }
    }
    std::printf("decoder: %d pictures, surfaces free handed out again %d times, in use %d\n", pictures, again, reused);
    CHECK(pictures > 10);
    CHECK(again > 0);
    CHECK_EQ(reused, 0);
    for (IOSurfaceRef s : in_use) {
        IOSurfaceDecrementUseCount(s);
        CFRelease(s);
    }
}

}  // namespace

int main()
{
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        CHECK(device != nil);
        if (!device)
            return test::result();
        queue = [device newCommandQueue];
        std::string err;
        metal = MetalDraw::make((__bridge void*)device, &err);
        CHECK(metal != nullptr);
        if (!metal)
            return test::result();
        calibrate();
        for (Way w : {Way::Layers, Way::Metal}) {
            way = w;
            std::printf("-- %s\n", w == Way::Layers ? "layers (the window server)" : "render (Metal)");
            test_colours();
            test_streams();
            test_placement(from_rgb(320, 192, false));
            test_placement(from_rgb(320, 192, true));
            test_filters(from_rgb(320, 192, false));
            test_filters(from_rgb(320, 192, true));
            test_flipped_parent(from_rgb(320, 192, false));
        }
        test_holding();
        test_trimmed();
        test_decoder_skips_surfaces_in_use();
    }
    return test::result();
}
