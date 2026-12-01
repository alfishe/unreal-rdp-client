// SPDX-License-Identifier: GPL-3.0-or-later
// The AVC444 combiner in a Metal compute kernel: one thread per 2x2 block
// reads the main view's Y and averaged chroma and the auxiliary view's
// three other chroma samples (straight from the decoders' IOSurfaces, no
// copy), and writes four R'G'B' pixels into an IOSurface backed BGRA buffer
// of its own.
//
// Per frame no texture is made and no buffer taken from a pool: both cost
// calls into the kernel (a CVMetalTextureCache texture five times a frame
// was 7% of a core). The decoders reuse their surfaces, so a surface's
// textures are made once and kept while it comes again; the outputs are a
// ring of buffers, one taken again once nobody holds it and the window
// server no longer shows it.
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <string_view>
#include <vector>

#include "app/avc444_combiner.h"
#include "present/yuv_convert.h"

namespace urdpc {

namespace {

const char* const kKernel = R"(
#include <metal_stdlib>
using namespace metal;

struct Convert { float3x3 matrix; float3 offset; };
struct Params
{
    uint v2;            // 0: AVC444, 1: AVC444v2
    uint layout_width;  // W
    uint filter;        // the reverse filter
    uint mask_cols;
    uint mask_rows;
    uint width;         // of the output
    uint height;
    uint pad;
};

static inline int u8(float v) { return int(rint(v * 255.0f)); }

// [MS-RDPEGFX] 3.3.8.3.2: the even/even sample from the average and the
// three others, where it changes the value by 30 or more
static inline int reverse(int avg, int b, int c, int d)
{
    const int r = clamp(4 * avg - b - c - d, 0, 255);
    return abs(r - avg) < 30 ? avg : r;
}

kernel void avc444_combine(texture2d<float, access::read> my [[texture(0)]],
                           texture2d<float, access::read> mc [[texture(1)]],
                           texture2d<float, access::read> ay [[texture(2)]],
                           texture2d<float, access::read> ac [[texture(3)]],
                           texture2d<float, access::write> out [[texture(4)]],
                           constant Convert& cv [[buffer(0)]],
                           constant Params& p [[buffer(1)]],
                           device const uchar* mask [[buffer(2)]],
                           uint2 gid [[thread_position_in_grid]])
{
    const uint X = gid.x * 2, Y = gid.y * 2;
    if (X >= p.width || Y >= p.height)
        return;
    const float2 avgf = mc.read(gid).rg;
    // per pixel of the 2x2 (00, 10, 01, 11), U and V
    int2 c[4];
    c[0] = c[1] = c[2] = c[3] = int2(u8(avgf.r), u8(avgf.g));
    const uint mx = X / 16, myb = Y / 16;
    // samples the auxiliary view does not have (a stream cropped below the
    // layout's size) stay the average
    const bool fresh = mx < p.mask_cols && myb < p.mask_rows && mask[myb * p.mask_cols + mx] != 0;
    if (fresh) {
        const uint aw = ay.get_width(), ah = ay.get_height();
        const uint cw = ac.get_width(), ch = ac.get_height();
        bool ok = true;
        if (p.v2 == 0) {
            // 10 from the auxiliary chroma; 01 and 11 from the auxiliary Y row
            // that holds the odd 4:4:4 row Y+1: U in the first 8 of each 16, V
            // in the second
            const uint j = gid.y;
            const uint ru = 16 * (j / 8) + j % 8, rv = ru + 8;
            ok = gid.x < cw && gid.y < ch && rv < ah && X + 1 < aw;
            if (ok) {
                c[1] = int2(u8(ac.read(gid).r), u8(ac.read(gid).g));
                c[2] = int2(u8(ay.read(uint2(X, ru)).r), u8(ay.read(uint2(X, rv)).r));
                c[3] = int2(u8(ay.read(uint2(X + 1, ru)).r), u8(ay.read(uint2(X + 1, rv)).r));
            }
        } else {
            // 10 and 11 from the auxiliary Y, U left and V right of W/2; 01
            // from the auxiliary chroma, U left and V right of W/4, in its U
            // plane for X % 4 == 0 and in its V plane for X % 4 == 2
            const uint i = gid.x, j = gid.y, hw = p.layout_width / 2, qw = p.layout_width / 4;
            const uint q = i / 2;
            ok = hw + i < aw && Y + 1 < ah && qw + q < cw && j < ch;
            if (ok) {
                c[1] = int2(u8(ay.read(uint2(i, Y)).r), u8(ay.read(uint2(hw + i, Y)).r));
                c[3] = int2(u8(ay.read(uint2(i, Y + 1)).r), u8(ay.read(uint2(hw + i, Y + 1)).r));
                const float2 cu = ac.read(uint2(q, j)).rg, cvv = ac.read(uint2(qw + q, j)).rg;
                c[2] = (i % 2 == 0) ? int2(u8(cu.r), u8(cvv.r)) : int2(u8(cu.g), u8(cvv.g));
            }
        }
        if (ok && p.filter != 0)
            c[0] = int2(reverse(c[0].x, c[1].x, c[2].x, c[3].x), reverse(c[0].y, c[1].y, c[2].y, c[3].y));
    }
    for (uint k = 0; k < 4; k++) {
        const uint2 at = uint2(X + (k & 1), Y + (k >> 1));
        if (at.x >= p.width || at.y >= p.height)
            continue;
        const float3 yuv = float3(my.read(at).r, float(c[k].x) / 255.0f, float(c[k].y) / 255.0f);
        out.write(float4(saturate(cv.matrix * (yuv + cv.offset)), 1), at);
    }
}
)";

struct Params
{
    uint32_t v2, layout_width, filter, mask_cols, mask_rows, width, height, pad;
};

// a CF object released with its owner
struct CfRelease
{
    void operator()(const void* p) const
    {
        if (p)
            CFRelease(p);
    }
};
using Texture = std::unique_ptr<std::remove_pointer_t<CVMetalTextureRef>, CfRelease>;

class MetalCombiner final : public Avc444Combiner
{
public:
    ~MetalCombiner() override
    {
        if (pool_)
            CVPixelBufferPoolRelease(pool_);
        if (cache_)
            CFRelease(cache_);
        for (SurfaceTextures& e : surfaces_)
            CFRelease(e.surface);
    }

    bool init(std::string* err)
    {
        device_ = MTLCreateSystemDefaultDevice();
        if (!device_) {
            *err = "no Metal device";
            return false;
        }
        NSError* e = nil;
        id<MTLLibrary> lib = [device_ newLibraryWithSource:@(kKernel) options:nil error:&e];
        if (!lib) {
            *err = std::string("AVC444 kernel: ") + e.localizedDescription.UTF8String;
            return false;
        }
        pipeline_ = [device_ newComputePipelineStateWithFunction:[lib newFunctionWithName:@"avc444_combine"] error:&e];
        queue_ = [device_ newCommandQueue];
        if (!pipeline_ || !queue_) {
            *err = std::string("AVC444 pipeline: ") + (e ? e.localizedDescription.UTF8String : "no queue");
            return false;
        }
        if (CVMetalTextureCacheCreate(nullptr, nullptr, device_, nullptr, &cache_) != kCVReturnSuccess) {
            *err = "CVMetalTextureCacheCreate failed";
            return false;
        }
        return true;
    }

    std::string name() const override { return std::string("Metal, ") + device_.name.UTF8String; }

    DecodedPicture combine(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                           uint32_t layout_width, const ChromaMask& mask, bool reverse_filter,
                           std::string* err) override
    {
        @autoreleasepool {  // a plain thread (the session's finishing one) has no pool
            return combine_now(main, aux, v, layout_width, mask, reverse_filter, err);
        }
    }

private:
    DecodedPicture combine_now(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                               uint32_t layout_width, const ChromaMask& mask, bool reverse_filter, std::string* err)
    {
        if (main.kind != DecodedPicture::Kind::CVPixelBuffer || aux.kind != DecodedPicture::Kind::CVPixelBuffer) {
            *err = "AVC444 needs NV12 pictures";
            return {};
        }
        auto* mpb = static_cast<CVPixelBufferRef>(main.handle.get());
        auto* apb = static_cast<CVPixelBufferRef>(aux.handle.get());
        const uint32_t w = main.width, h = main.height;
        std::shared_ptr<void> held = cached_ ? take_output(w, h, err) : nullptr;
        if (!cached_) {
            if (CVPixelBufferRef o = make_output(w, h, err))
                held.reset(o, [](void* q) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(q)); });
        }
        if (!held)
            return {};
        auto* out = static_cast<CVPixelBufferRef>(held.get());
        Texture cty, ctc, cay, cac, cto;  // the CVMetalTextureCache's (URDPC_AVC444_TEXTURE_CACHE=cv)
        id<MTLTexture> ty, tc, ay, ac, to;
        if (cached_) {
            ty = plane_texture(mpb, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
            tc = plane_texture(mpb, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
            ay = plane_texture(apb, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
            ac = plane_texture(apb, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
            to = plane_texture(out, 0, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderWrite);
        } else {
            cty = texture(mpb, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
            ctc = texture(mpb, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
            cay = texture(apb, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
            cac = texture(apb, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
            cto = texture(out, 0, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderWrite);
            auto get = [](const Texture& t) { return t ? CVMetalTextureGetTexture(t.get()) : nil; };
            ty = get(cty), tc = get(ctc), ay = get(cay), ac = get(cac), to = get(cto);
        }
        if (!ty || !tc || !ay || !ac || !to) {
            *err = "no Metal texture for an AVC444 picture";
            return {};
        }
        const size_t mask_bytes = std::max<size_t>(mask.fresh.size(), 1);
        if (!mask_ || mask_.length < mask_bytes)
            mask_ = [device_ newBufferWithLength:mask_bytes options:MTLResourceStorageModeShared];
        if (!mask.fresh.empty())
            std::memcpy(mask_.contents, mask.fresh.data(), mask.fresh.size());
        const YuvConvert c = YuvConvert::make(main.bt601, main.full_range);
        const Params p{v == Avc444Version::V2 ? 1u : 0u, layout_width, reverse_filter ? 1u : 0u, mask.cols,
                       mask.rows, w, h, 0};
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pipeline_];
        [enc setTexture:ty atIndex:0];
        [enc setTexture:tc atIndex:1];
        [enc setTexture:ay atIndex:2];
        [enc setTexture:ac atIndex:3];
        [enc setTexture:to atIndex:4];
        [enc setBytes:&c length:sizeof c atIndex:0];
        [enc setBytes:&p length:sizeof p atIndex:1];
        [enc setBuffer:mask_ offset:0 atIndex:2];
        const NSUInteger tw = pipeline_.threadExecutionWidth;
        const NSUInteger th = std::max<NSUInteger>(1, pipeline_.maxTotalThreadsPerThreadgroup / tw);
        [enc dispatchThreads:MTLSizeMake((w + 1) / 2, (h + 1) / 2, 1) threadsPerThreadgroup:MTLSizeMake(tw, th, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!cached_)
            CVMetalTextureCacheFlush(cache_, 0);
        if (cb.status != MTLCommandBufferStatusCompleted) {
            *err = "the AVC444 pass failed";
            return {};
        }
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::BGRA;
        r.handle = std::move(held);
        r.width = w;
        r.height = h;
        r.full_range = true;
        r.tags = DecodedPicture::Tags::Clean;  // our own: no attachments
        if (IOSurfaceRef s = CVPixelBufferGetIOSurface(out))
            r.surface = IOSurfaceGetID(s);
        return r;
    }

private:
    // a surface's plane textures, made once
    struct SurfaceTextures
    {
        IOSurfaceRef surface = nullptr;  // retained
        id<MTLTexture> planes[2] = {nil, nil};
        uint64_t used = 0;  // the frame it came last
    };
    // kept while seen within the last kMaxAge textures asked for (seconds at
    // five a frame); a surface the decoders dropped then goes; at most
    // kMaxSurfaces (each band's two decoders' pools and the outputs)
    static constexpr uint64_t kMaxAge = 4096;
    static constexpr size_t kMaxSurfaces = 256;
    static constexpr size_t kMaxOutputs = 8;  // per size

    id<MTLTexture> plane_texture(CVPixelBufferRef pb, size_t plane, MTLPixelFormat f, MTLTextureUsage usage)
    {
        IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
        if (!s || plane > 1)
            return nil;
        frame_++;
        if (frame_ % kMaxAge == 0)  // now and then: the ones not seen for long go
            std::erase_if(surfaces_, [&](const SurfaceTextures& x) {
                const bool old = frame_ - x.used > kMaxAge;
                if (old)
                    CFRelease(x.surface);
                return old;
            });
        SurfaceTextures* e = nullptr;
        for (SurfaceTextures& x : surfaces_)
            if (x.surface == s)
                e = &x;
        if (!e) {
            if (surfaces_.size() >= kMaxSurfaces) {  // the one unseen longest
                auto old = std::min_element(surfaces_.begin(), surfaces_.end(),
                                            [](const auto& a, const auto& b) { return a.used < b.used; });
                CFRelease(old->surface);
                surfaces_.erase(old);
            }
            CFRetain(s);
            surfaces_.push_back({s, {nil, nil}, 0});
            e = &surfaces_.back();
        }
        e->used = frame_;
        id<MTLTexture> t = e->planes[plane];
        if (t && t.pixelFormat == f && (t.usage & usage) == usage)
            return t;
        const bool planar = CVPixelBufferIsPlanar(pb);
        MTLTextureDescriptor* d = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:f
                                         width:planar ? IOSurfaceGetWidthOfPlane(s, plane) : IOSurfaceGetWidth(s)
                                        height:planar ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s)
                                     mipmapped:NO];
        d.usage = usage;
        d.storageMode = device_.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
        t = [device_ newTextureWithDescriptor:d iosurface:s plane:planar ? plane : 0];
        e->planes[plane] = t;
        return t;
    }

    // a buffer of the ring nobody holds and the window server does not show
    // (it holds a surface's use count while it does), else a new one
    std::shared_ptr<void> take_output(uint32_t w, uint32_t h, std::string* err)
    {
        // a ring per size: the bands of a desktop come in turns
        std::vector<std::shared_ptr<void>>& outputs = outputs_[uint64_t{w} << 32 | h];
        for (const std::shared_ptr<void>& o : outputs) {
            if (o.use_count() != 1)
                continue;
            IOSurfaceRef s = CVPixelBufferGetIOSurface(static_cast<CVPixelBufferRef>(o.get()));
            // the buffer's own count is 1 (IOSurfaceIsInUse is always true for it); the window
            // server adds one while it shows the surface, our cached Metal textures add none
            if (s && IOSurfaceGetUseCount(s) <= 1)
                return o;
        }
        CVPixelBufferRef pb = new_output(w, h, err);
        if (!pb)
            return nullptr;
        std::shared_ptr<void> o(pb, [](void* q) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(q)); });
        if (outputs.size() < kMaxOutputs)
            outputs.push_back(o);
        return o;
    }

    // a ring's buffer, made once
    CVPixelBufferRef new_output(uint32_t w, uint32_t h, std::string* err)
    {
        NSDictionary* attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferCreate(nullptr, w, h, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attrs, &pb) !=
            kCVReturnSuccess) {
            *err = "no BGRA buffer";
            return nullptr;
        }
        return pb;
    }

    Texture texture(CVPixelBufferRef pb, size_t plane, MTLPixelFormat f, MTLTextureUsage usage)
    {
        NSDictionary* attrs = @{(id)kCVMetalTextureUsage: @(usage)};
        CVMetalTextureRef t = nullptr;
        const bool planar = CVPixelBufferIsPlanar(pb);
        CVMetalTextureCacheCreateTextureFromImage(
            nullptr, cache_, pb, (__bridge CFDictionaryRef)attrs, f,
            planar ? CVPixelBufferGetWidthOfPlane(pb, plane) : CVPixelBufferGetWidth(pb),
            planar ? CVPixelBufferGetHeightOfPlane(pb, plane) : CVPixelBufferGetHeight(pb), plane, &t);
        return Texture(t);
    }

    // a buffer from the pool, which is made again for a new size
    CVPixelBufferRef make_output(uint32_t w, uint32_t h, std::string* err)
    {
        if (!pool_ || pool_w_ != w || pool_h_ != h) {
            if (pool_)
                CVPixelBufferPoolRelease(pool_);
            pool_ = nullptr;
            NSDictionary* attrs = @{
                (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
                (id)kCVPixelBufferWidthKey: @(w),
                (id)kCVPixelBufferHeightKey: @(h),
                (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
                (id)kCVPixelBufferMetalCompatibilityKey: @YES,
            };
            if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)attrs, &pool_) != kCVReturnSuccess) {
                *err = "CVPixelBufferPoolCreate failed";
                return nullptr;
            }
            pool_w_ = w, pool_h_ = h;
        }
        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(nullptr, pool_, &pb) != kCVReturnSuccess) {
            *err = "no BGRA buffer";
            return nullptr;
        }
        return pb;
    }

    id<MTLDevice> device_ = nil;
    id<MTLCommandQueue> queue_ = nil;
    id<MTLComputePipelineState> pipeline_ = nil;
    id<MTLBuffer> mask_ = nil;
    CVMetalTextureCacheRef cache_ = nullptr;
    CVPixelBufferPoolRef pool_ = nullptr;
    uint32_t pool_w_ = 0, pool_h_ = 0;
    // URDPC_AVC444_TEXTURE_CACHE=cv: a CVMetalTextureCache texture and a
    // pool buffer per frame, as before (A/B)
    const bool cached_ = [] {
        const char* e = std::getenv("URDPC_AVC444_TEXTURE_CACHE");
        return !e || std::string_view(e) != "cv";
    }();
    std::vector<SurfaceTextures> surfaces_;
    uint64_t frame_ = 0;
    std::map<uint64_t, std::vector<std::shared_ptr<void>>> outputs_;  // by width << 32 | height
};

}  // namespace

bool avc444_combiner_on_gpu()
{
    return true;
}

bool avc444_combiner_available()
{
    return MTLCreateSystemDefaultDevice() != nil;
}

std::unique_ptr<Avc444Combiner> make_avc444_combiner(std::string* err)
{
    auto c = std::make_unique<MetalCombiner>();
    if (!c->init(err))
        return nullptr;
    return c;
}

}  // namespace urdpc
