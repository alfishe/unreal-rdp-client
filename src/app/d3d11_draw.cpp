// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/d3d11_draw.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>

#include "present/yuv_convert.h"

namespace urdpc {

namespace {

using d3d11::ComPtr;

// A rectangle from the vertex id (a strip of four), placed and textured by
// the constants; three pixel shaders, by the picture's planes.
constexpr const char kShaders[] = R"(
cbuffer Layer : register(b0)
{
    float4 dst;      // clip space: left, top, right, bottom
    float4 src;      // texture coordinates: left, top, right, bottom
    float4 m0;       // Y'CbCr to R'G'B': the columns (Y, Cb, Cr) and the offset
    float4 m1;
    float4 m2;
    float4 off;
    float4 chroma;   // xy: the chroma's sampling point from the luma's
    float4 lim;      // the last sample centres of the picture: luma xy, chroma zw
    float4 tex;      // the texture's size in pixels; the filter's steepness, x and y
};
struct V
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};
V vs(uint id : SV_VertexID)
{
    float2 t = float2(id & 1, id >> 1);
    V o;
    o.pos = float4(lerp(dst.x, dst.z, t.x), lerp(dst.y, dst.w, t.y), 0, 1);
    o.uv = lerp(src.xy, src.zw, t);
    return o;
}
SamplerState smp : register(s0);
Texture2D<float> ty : register(t0);
Texture2D<float2> tuv : register(t1);
Texture2D<float> tu : register(t1);
Texture2D<float> tv : register(t2);
Texture2D<float4> trgb : register(t0);
float4 rgb_of(float y, float2 c)
{
    float3 v = float3(y, c.x, c.y) + off.xyz;
    return float4(saturate(m0.xyz * v.x + m1.xyz * v.y + m2.xyz * v.z), 1);
}
// Where a coordinate in pixels is read (present/scale_filter.h,
// filter_position()): k 1 linear, from 1e6 the nearest pixel, between them
// nearest with its edges an output pixel wide
float filtered(float p, float k)
{
    if (k <= 1)
        return p;
    if (k >= 1e6)
        return floor(p + 1e-3) + 0.5;
    float edge = floor(p + 0.5);
    return edge + clamp((p - edge) * k, -0.5, 0.5);
}
float2 at(float2 uv)
{
    if (tex.z <= 1 && tex.w <= 1)
        return uv;
    return float2(filtered(uv.x * tex.x, tex.z), filtered(uv.y * tex.y, tex.w)) / tex.xy;
}
// a texture larger than the picture (the decoder's, even sized) is never
// sampled beyond it: its edge repeats, as a texture's own edge does
float2 luma_uv(V i) { return min(at(i.uv), lim.xy); }
float2 chroma_uv(V i) { return min(at(i.uv) + chroma.xy, lim.zw); }
float4 ps_nv12(V i) : SV_Target
{
    return rgb_of(ty.Sample(smp, luma_uv(i)), tuv.Sample(smp, chroma_uv(i)));
}
float4 ps_i420(V i) : SV_Target
{
    float2 c = chroma_uv(i);
    return rgb_of(ty.Sample(smp, luma_uv(i)), float2(tu.Sample(smp, c), tv.Sample(smp, c)));
}
float4 ps_rgb(V i) : SV_Target
{
    return float4(trgb.Sample(smp, luma_uv(i)).rgb, 1);
}
)";

struct Constants
{
    float dst[4];
    float src[4];
    float m[3][4];
    float off[4];
    float chroma[4];
    float lim[4];
    float tex[4];
};

// a picture in memory loaded into textures, by its surface
struct Upload
{
    uint32_t w = 0, h = 0;
    bool rgb = false;
    ComPtr<ID3D11Texture2D> tex[3];
    ComPtr<ID3D11ShaderResourceView> srv[3];
    uint64_t serial = 0;
    uint64_t used = 0;  // the draw that used it last
};

// shader views of a GPU picture's texture
struct Views
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv[2];
    uint64_t used = 0;
};

// textures and views unused this long go: a canvas's buffers each have a
// texture, and the views of a picture's texture hold it; those a ring or a
// pool let go after a burst (or a decoder dropped) go with them
constexpr uint64_t kIdleDraws = 32;

class Draw final : public D3d11Draw
{
public:
    Draw(ID3D11Device* dev, ID3D11DeviceContext* ctx) : dev_(dev), ctx_(ctx) {}

    bool init(std::string* err)
    {
        auto blob = [&](const char* entry, const char* target) {
            return d3d11::compile_shader(kShaders, sizeof kShaders - 1, entry, target, err);
        };
        const auto vs = blob("vs", "vs_5_0");
        const auto nv12 = blob("ps_nv12", "ps_5_0");
        const auto i420 = blob("ps_i420", "ps_5_0");
        const auto rgb = blob("ps_rgb", "ps_5_0");
        if (!vs || !nv12 || !i420 || !rgb)
            return false;
        bool ok = SUCCEEDED(dev_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) &&
                  SUCCEEDED(dev_->CreatePixelShader(nv12->GetBufferPointer(), nv12->GetBufferSize(), nullptr, &ps_nv12_)) &&
                  SUCCEEDED(dev_->CreatePixelShader(i420->GetBufferPointer(), i420->GetBufferSize(), nullptr, &ps_i420_)) &&
                  SUCCEEDED(dev_->CreatePixelShader(rgb->GetBufferPointer(), rgb->GetBufferSize(), nullptr, &ps_rgb_));
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(Constants);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ok = ok && SUCCEEDED(dev_->CreateBuffer(&bd, nullptr, &cb_));
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = ok && SUCCEEDED(dev_->CreateSamplerState(&sd, &sampler_));
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok = ok && SUCCEEDED(dev_->CreateRasterizerState(&rd, &raster_));
        if (!ok)
            *err = "D3D11 pipeline objects not made";
        return ok;
    }

    void draw(ID3D11RenderTargetView* target, uint32_t w, uint32_t h, const std::vector<Layer>& layers,
              const Viewport& vp) override
    {
        draws_++;
        const float black[4] = {0, 0, 0, 1};
        ctx_->ClearRenderTargetView(target, black);
        ctx_->OMSetRenderTargets(1, &target, nullptr);
        const D3D11_VIEWPORT v{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        ctx_->RSSetViewports(1, &v);
        ctx_->RSSetState(raster_.Get());
        ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        ctx_->IASetInputLayout(nullptr);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx_->VSSetShader(vs_.Get(), nullptr, 0);
        ctx_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
        ctx_->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
        ctx_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
        std::vector<DecodedPicture> now;
        for (const Layer& l : layers) {
            if (draw_layer(l, w, h, vp))
                now.push_back(l.picture);
            else
                skipped_++;
        }
        ID3D11ShaderResourceView* none[3] = {};
        ctx_->PSSetShaderResources(0, 3, none);
        ID3D11RenderTargetView* no_target = nullptr;
        ctx_->OMSetRenderTargets(1, &no_target, nullptr);
        held_ = std::move(now);
        evict();
    }

    uint64_t skipped() const override { return skipped_; }

    std::string stats_text() const override
    {
        return "textures " + std::to_string(created_) + "/" + std::to_string(uploads_.size() + views_.size()) +
               (skipped_ ? " skipped " + std::to_string(skipped_) : "");
    }

private:
    bool draw_layer(const Layer& l, uint32_t w, uint32_t h, const Viewport& vp)
    {
        const DecodedPicture& p = l.picture;
        if (!p || !p.width || !p.height || !l.src_width || !l.src_height)
            return false;
        uint32_t tex_w = p.width, tex_h = p.height, chroma_w = (p.width + 1) / 2, chroma_h = (p.height + 1) / 2;
        ID3D11PixelShader* ps = nullptr;
        ID3D11ShaderResourceView* srv[3] = {};
        bool yuv = true;
        if (p.kind == DecodedPicture::Kind::D3D11) {
            Views* vw = views_of(static_cast<const d3d11::Picture*>(p.handle.get()));
            if (!vw)
                return false;
            D3D11_TEXTURE2D_DESC td{};
            vw->tex->GetDesc(&td);
            tex_w = td.Width, tex_h = td.Height, chroma_w = td.Width / 2, chroma_h = td.Height / 2;
            yuv = td.Format == DXGI_FORMAT_NV12;
            ps = yuv ? ps_nv12_.Get() : ps_rgb_.Get();
            srv[0] = vw->srv[0].Get();
            srv[1] = vw->srv[1].Get();
        } else if (p.kind == DecodedPicture::Kind::I420 || p.kind == DecodedPicture::Kind::Rgb) {
            Upload* u = upload(p);
            if (!u)
                return false;
            yuv = !u->rgb;
            ps = yuv ? ps_i420_.Get() : ps_rgb_.Get();
            for (int i = 0; i < 3; i++)
                srv[i] = u->srv[i].Get();
        } else {
            return false;
        }
        Constants c{};
        const float x0 = vp.to_drawable_x(static_cast<float>(l.x));
        const float y0 = vp.to_drawable_y(static_cast<float>(l.y));
        const float x1 = vp.to_drawable_x(static_cast<float>(l.x) + static_cast<float>(l.width));
        const float y1 = vp.to_drawable_y(static_cast<float>(l.y) + static_cast<float>(l.height));
        c.dst[0] = x0 / static_cast<float>(w) * 2 - 1;
        c.dst[1] = 1 - y0 / static_cast<float>(h) * 2;
        c.dst[2] = x1 / static_cast<float>(w) * 2 - 1;
        c.dst[3] = 1 - y1 / static_cast<float>(h) * 2;
        c.src[0] = 0;
        c.src[1] = 0;
        c.src[2] = static_cast<float>(l.src_width) / static_cast<float>(tex_w);
        c.src[3] = static_cast<float>(l.src_height) / static_cast<float>(tex_h);
        const float tw = static_cast<float>(tex_w), th = static_cast<float>(tex_h);
        const float cw = static_cast<float>(chroma_w), chh = static_cast<float>(chroma_h);
        c.lim[0] = (static_cast<float>(l.src_width) - 0.5f) / tw;
        c.lim[1] = (static_cast<float>(l.src_height) - 0.5f) / th;
        c.lim[2] = (static_cast<float>((l.src_width + 1) / 2) - 0.5f) / cw;
        c.lim[3] = (static_cast<float>((l.src_height + 1) / 2) - 0.5f) / chh;
        c.tex[0] = tw, c.tex[1] = th;
        c.tex[2] = filter_steepness(l.filter, (x1 - x0) / static_cast<float>(l.src_width));
        c.tex[3] = filter_steepness(l.filter, (y1 - y0) / static_cast<float>(l.src_height));
        if (yuv) {
            const YuvConvert yc = YuvConvert::make(p.bt601, p.full_range);
            std::memcpy(c.m, yc.m, sizeof c.m);
            std::memcpy(c.off, yc.offset, sizeof c.off);
            // left sited: a quarter of a chroma sample to the right of where
            // the luma's coordinate falls between them
            c.chroma[0] = 0.25f / static_cast<float>(chroma_w);
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return false;
        std::memcpy(m.pData, &c, sizeof c);
        ctx_->Unmap(cb_.Get(), 0);
        ctx_->PSSetShader(ps, nullptr, 0);
        ctx_->PSSetShaderResources(0, 3, srv);
        ctx_->Draw(4, 0);
        return true;
    }

    Views* views_of(const d3d11::Picture* pic)
    {
        if (!pic || !pic->texture)
            return nullptr;
        auto it = views_.find(pic->texture.Get());
        if (it == views_.end()) {
            if (!d3d11::made_on(pic->texture.Get(), dev_.Get()))
                return nullptr;  // a lost device's picture: left out
            Views v;
            v.tex = pic->texture;
            const bool nv12 = pic->format == DXGI_FORMAT_NV12;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            sd.Format = nv12 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
            if (FAILED(dev_->CreateShaderResourceView(v.tex.Get(), &sd, &v.srv[0])))
                return nullptr;
            sd.Format = DXGI_FORMAT_R8G8_UNORM;
            if (nv12 && FAILED(dev_->CreateShaderResourceView(v.tex.Get(), &sd, &v.srv[1])))
                return nullptr;
            it = views_.emplace(pic->texture.Get(), std::move(v)).first;
        }
        it->second.used = draws_;
        return &it->second;
    }

    Upload* upload(const DecodedPicture& p)
    {
        const bool rgb = p.kind == DecodedPicture::Kind::Rgb;
        const uint64_t serial = rgb ? p.rgb()->serial : p.planar()->serial;
        const auto key = std::make_tuple(p.surface, p.width, p.height, rgb);
        Upload& u = uploads_[key];
        u.used = draws_;
        if (!u.tex[0]) {
            u.w = p.width, u.h = p.height, u.rgb = rgb;
            const int planes = rgb ? 1 : 3;
            for (int i = 0; i < planes; i++) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = i ? (p.width + 1) / 2 : p.width;
                td.Height = i ? (p.height + 1) / 2 : p.height;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = rgb ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DYNAMIC;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(dev_->CreateTexture2D(&td, nullptr, &u.tex[i])) ||
                    FAILED(dev_->CreateShaderResourceView(u.tex[i].Get(), nullptr, &u.srv[i]))) {
                    uploads_.erase(key);
                    return nullptr;
                }
            }
            created_++;
        }
        if (u.serial == serial)
            return &u;  // presented again: loaded already
        const int planes = rgb ? 1 : 3;
        for (int i = 0; i < planes; i++) {
            const uint8_t* src = rgb ? p.rgb()->data : p.planar()->plane[i];
            const size_t stride = static_cast<size_t>(rgb ? p.rgb()->stride : p.planar()->stride[i]);
            const size_t rows = i ? (p.height + 1) / 2 : p.height;
            const size_t bytes = rgb ? static_cast<size_t>(p.width) * 4 : (i ? (p.width + 1) / 2 : p.width);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx_->Map(u.tex[i].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                return nullptr;
            for (size_t r = 0; r < rows; r++)
                std::memcpy(static_cast<uint8_t*>(m.pData) + r * m.RowPitch, src + r * stride, bytes);
            ctx_->Unmap(u.tex[i].Get(), 0);
        }
        u.serial = serial;
        return &u;
    }

    void evict()
    {
        for (auto it = uploads_.begin(); it != uploads_.end();)
            it = draws_ - it->second.used > kIdleDraws ? uploads_.erase(it) : std::next(it);
        for (auto it = views_.begin(); it != views_.end();)
            it = draws_ - it->second.used > kIdleDraws ? views_.erase(it) : std::next(it);
    }

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_nv12_, ps_i420_, ps_rgb_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11RasterizerState> raster_;
    std::map<std::tuple<uint64_t, uint32_t, uint32_t, bool>, Upload> uploads_;
    std::map<ID3D11Texture2D*, Views> views_;
    std::vector<DecodedPicture> held_;
    uint64_t draws_ = 0;
    uint64_t skipped_ = 0;
    uint64_t created_ = 0;
};

}  // namespace

std::unique_ptr<D3d11Draw> D3d11Draw::make(ID3D11Device* dev, ID3D11DeviceContext* ctx, std::string* err)
{
    auto d = std::make_unique<Draw>(dev, ctx);
    if (!d->init(err))
        return nullptr;
    return d;
}

}  // namespace urdpc
