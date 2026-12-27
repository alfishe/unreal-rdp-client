// SPDX-License-Identifier: GPL-3.0-or-later
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

#include <cstdio>

#include "app/metal_draw_apple.h"
#include "present/yuv_convert.h"

namespace urdpc {

namespace {

const char* const kShaders = R"(
#include <metal_stdlib>
using namespace metal;

struct Vertex { float2 pos; float2 uv; };
struct Varying { float4 pos [[position]]; float2 uv; };
struct Convert { float3x3 matrix; float3 offset; };

vertex Varying layer_vertex(uint id [[vertex_id]], constant Vertex* v [[buffer(0)]])
{
    Varying o;
    o.pos = float4(v[id].pos, 0, 1);
    o.uv = v[id].uv;
    return o;
}

// Where a coordinate in pixels is read (present/scale_filter.h,
// filter_position()): k 1 linear, from 1e6 the nearest pixel, between them
// nearest with its edges an output pixel wide
static float filtered(float p, float k)
{
    if (k <= 1)
        return p;
    if (k >= 1e6)
        return floor(p + 1e-3f) + 0.5;
    float edge = floor(p + 0.5);
    return edge + clamp((p - edge) * k, -0.5, 0.5);
}
static float2 filtered_uv(float2 uv, float4 tex)
{
    if (tex.z <= 1 && tex.w <= 1)
        return uv;
    return float2(filtered(uv.x * tex.x, tex.z), filtered(uv.y * tex.y, tex.w)) / tex.xy;
}

// tex: the texture's size in pixels, the filter's steepness in x and y
// chroma_shift: from a luma sample's place to where the chroma between the
// chroma samples is for it (texture coordinates)
fragment float4 nv12_fragment(Varying in [[stage_in]], texture2d<float> y [[texture(0)]], texture2d<float> cbcr [[texture(1)]],
                     constant Convert& c [[buffer(0)]], constant float2& chroma_shift [[buffer(1)]],
                     constant float4& tex [[buffer(2)]])
{
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    const float2 at = filtered_uv(in.uv, tex);
    const float3 yuv = float3(y.sample(s, at).r, cbcr.sample(s, at + chroma_shift).rg);
    return float4(saturate(c.matrix * (yuv + c.offset)), 1);
}

// an R'G'B' picture (AVC444 combined)
fragment float4 rgb_fragment(Varying in [[stage_in]], texture2d<float> rgb [[texture(0)]],
                     constant float4& tex [[buffer(2)]])
{
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    return float4(rgb.sample(s, filtered_uv(in.uv, tex)).rgb, 1);
}
)";

// Where the chroma samples sit, in chroma samples from the centre of their
// 2x2 luma block: left (H.264's default) is a quarter of a sample left, as
// the window server takes it; nothing said: centred.
void chroma_siting(CVPixelBufferRef pb, float* dx, float* dy)
{
    *dx = 0, *dy = 0;
    CFTypeRef v = CVBufferCopyAttachment(pb, kCVImageBufferChromaLocationTopFieldKey, nullptr);
    if (!v)
        return;
    if (CFEqual(v, kCVImageBufferChromaLocation_Left) || CFEqual(v, kCVImageBufferChromaLocation_TopLeft) ||
        CFEqual(v, kCVImageBufferChromaLocation_BottomLeft))
        *dx = 0.25f;
    if (CFEqual(v, kCVImageBufferChromaLocation_TopLeft) || CFEqual(v, kCVImageBufferChromaLocation_Top))
        *dy = 0.25f;
    if (CFEqual(v, kCVImageBufferChromaLocation_BottomLeft) || CFEqual(v, kCVImageBufferChromaLocation_Bottom))
        *dy = -0.25f;
    CFRelease(v);
}

// a picture and its plane textures, alive while the GPU reads them
struct Held
{
    std::shared_ptr<void> picture;
    CVMetalTextureRef y = nullptr;
    CVMetalTextureRef cbcr = nullptr;
    Held() = default;
    Held(const Held&) = delete;
    Held(Held&& o) noexcept
        : picture(std::move(o.picture)), y(std::exchange(o.y, nullptr)), cbcr(std::exchange(o.cbcr, nullptr))
    {
    }
    ~Held()
    {
        if (y)
            CFRelease(y);
        if (cbcr)
            CFRelease(cbcr);
    }
};

class Draw final : public MetalDraw
{
public:
    ~Draw() override
    {
        if (textures_)
            CFRelease(textures_);
    }

    bool init(id<MTLDevice> device, std::string* err)
    {
        NSError* e = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@(kShaders) options:nil error:&e];
        if (!lib) {
            *err = std::string("shaders: ") + e.localizedDescription.UTF8String;
            return false;
        }
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"layer_vertex"];
        pd.fragmentFunction = [lib newFunctionWithName:@"nv12_fragment"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pipeline_ = [device newRenderPipelineStateWithDescriptor:pd error:&e];
        pd.fragmentFunction = [lib newFunctionWithName:@"rgb_fragment"];
        rgb_pipeline_ = pipeline_ ? [device newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
        if (!pipeline_ || !rgb_pipeline_) {
            *err = std::string("pipeline: ") + e.localizedDescription.UTF8String;
            return false;
        }
        if (CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &textures_) != kCVReturnSuccess) {
            *err = "CVMetalTextureCacheCreate failed";
            return false;
        }
        return true;
    }

    std::shared_ptr<void> draw(void* cbp, void* targetp, const std::vector<Layer>& layers, const Viewport& vp) override
    {
        id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)cbp;
        id<MTLTexture> target = (__bridge id<MTLTexture>)targetp;
        auto held = std::make_shared<std::vector<Held>>();
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        const float tw = static_cast<float>(target.width);
        const float th = static_cast<float>(target.height);
        for (const auto& l : layers) {
            const bool rgb = l.picture.kind == DecodedPicture::Kind::BGRA;
            if ((l.picture.kind != DecodedPicture::Kind::CVPixelBuffer && !rgb) || !l.picture.width ||
                !l.picture.height)
                continue;
            auto* pb = static_cast<CVPixelBufferRef>(l.picture.handle.get());
            Held h;
            h.picture = l.picture.handle;
            if (rgb) {
                h.y = plane(pb, 0, MTLPixelFormatBGRA8Unorm);
            } else {
                h.y = plane(pb, 0, MTLPixelFormatR8Unorm);
                h.cbcr = plane(pb, 1, MTLPixelFormatRG8Unorm);
            }
            if (!h.y || (!rgb && !h.cbcr)) {
                if (!texture_error_)
                    std::fprintf(stderr, "urdpc: metal: no texture for a picture\n");
                texture_error_ = true;
                continue;
            }
            // the layer's rectangle in normalized device coordinates (y up)
            const float x0 = vp.to_drawable_x(static_cast<float>(l.x)) / tw * 2 - 1;
            const float x1 = vp.to_drawable_x(static_cast<float>(l.x) + static_cast<float>(l.width)) / tw * 2 - 1;
            const float y0 = 1 - vp.to_drawable_y(static_cast<float>(l.y)) / th * 2;
            const float y1 = 1 - vp.to_drawable_y(static_cast<float>(l.y) + static_cast<float>(l.height)) / th * 2;
            // of the buffer, which may be larger than the picture (the software
            // decoder's: whole macroblocks, the picture cropped from them)
            const float u1 = static_cast<float>(l.src_width) / static_cast<float>(CVPixelBufferGetWidth(pb));
            const float v1 = static_cast<float>(l.src_height) / static_cast<float>(CVPixelBufferGetHeight(pb));
            const float quad[4][4] = {{x0, y0, 0, 0}, {x1, y0, u1, 0}, {x0, y1, 0, v1}, {x1, y1, u1, v1}};
            [enc setVertexBytes:quad length:sizeof quad atIndex:0];
            const float tex[4] = {
                static_cast<float>(CVPixelBufferGetWidth(pb)), static_cast<float>(CVPixelBufferGetHeight(pb)),
                filter_steepness(l.filter, static_cast<float>(l.width) * vp.scale_x() / static_cast<float>(l.src_width)),
                filter_steepness(l.filter, static_cast<float>(l.height) * vp.scale_y() / static_cast<float>(l.src_height))};
            [enc setFragmentBytes:tex length:sizeof tex atIndex:2];
            if (rgb) {
                [enc setRenderPipelineState:rgb_pipeline_];
                [enc setFragmentTexture:CVMetalTextureGetTexture(h.y) atIndex:0];
            } else {
                const YuvConvert c = YuvConvert::make(l.picture.bt601, l.picture.full_range);
                float dx = 0, dy = 0;
                chroma_siting(pb, &dx, &dy);
                const float shift[2] = {dx / static_cast<float>(CVPixelBufferGetWidthOfPlane(pb, 1)),
                                        dy / static_cast<float>(CVPixelBufferGetHeightOfPlane(pb, 1))};
                [enc setRenderPipelineState:pipeline_];
                [enc setFragmentBytes:&c length:sizeof c atIndex:0];
                [enc setFragmentBytes:shift length:sizeof shift atIndex:1];
                [enc setFragmentTexture:CVMetalTextureGetTexture(h.y) atIndex:0];
                [enc setFragmentTexture:CVMetalTextureGetTexture(h.cbcr) atIndex:1];
            }
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            held->push_back(std::move(h));
        }
        [enc endEncoding];
        return held;
    }

    void flush() override { CVMetalTextureCacheFlush(textures_, 0); }

private:
    CVMetalTextureRef plane(CVPixelBufferRef pb, size_t index, MTLPixelFormat format)
    {
        CVMetalTextureRef t = nullptr;
        const bool planar = CVPixelBufferIsPlanar(pb);
        CVMetalTextureCacheCreateTextureFromImage(
            nullptr, textures_, pb, nullptr, format,
            planar ? CVPixelBufferGetWidthOfPlane(pb, index) : CVPixelBufferGetWidth(pb),
            planar ? CVPixelBufferGetHeightOfPlane(pb, index) : CVPixelBufferGetHeight(pb), index, &t);
        return t;
    }

    id<MTLRenderPipelineState> pipeline_ = nil;
    id<MTLRenderPipelineState> rgb_pipeline_ = nil;
    CVMetalTextureCacheRef textures_ = nullptr;
    bool texture_error_ = false;
};

}  // namespace

std::unique_ptr<MetalDraw> MetalDraw::make(void* device, std::string* err)
{
    auto d = std::make_unique<Draw>();
    if (!d->init((__bridge id<MTLDevice>)device, err))
        return nullptr;
    return d;
}

}  // namespace urdpc
