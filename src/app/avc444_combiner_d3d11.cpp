// SPDX-License-Identifier: GPL-3.0-or-later
// The AVC444 combiner on Windows: what the Metal kernel does
// (avc444_combiner_apple.mm) in a Direct3D 11 pixel shader on the shared
// device (d3d11_device.h). It reads the hardware decoder's NV12 textures
// (the views of the D3D11 presenter's pictures) and writes a B8G8R8A8
// texture from a pool, a picture of Kind::D3D11 the presenter draws: the
// views never leave the GPU. Nothing waits for the pass: the immediate
// context runs it before the draw that shows its result, and before a
// decoder's next copy into the views' textures.
//
// Views in memory (the software decoder's, or the hardware one's while SDL's
// renderer presents) go to the CPU combiner, which this one holds as well.
// URDPC_NO_D3D11_COMBINER: the CPU one alone (A/B).
#include "app/d3d11_device.h"  // windows.h first

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#include "app/avc444_combiner.h"
#include "present/yuv_convert.h"

namespace urdpc {

namespace {

using d3d11::ComPtr;

// One pixel per invocation: its 2x2 block's chroma as the CPU combiner takes
// it (avc444_combiner_cpu.cpp: the same samples, the same bounds, from the
// views' sizes, not their textures', which may be larger), then R'G'B'.
constexpr const char kShader[] = R"(
cbuffer P : register(b0)
{
    float4 m0;  // Y'CbCr to R'G'B': the columns (Y, Cb, Cr) and the offset
    float4 m1;
    float4 m2;
    float4 off;
    uint v2;            // 0: AVC444, 1: AVC444v2
    uint layout_width;  // W
    uint filter;        // the reverse filter
    uint mask_cols;
    uint mask_rows;
    uint aw;            // the auxiliary view's size
    uint ah;
    uint pad;
};
Texture2D<float> my : register(t0);
Texture2D<float2> mc : register(t1);
Texture2D<float> ay : register(t2);
Texture2D<float2> ac : register(t3);
Texture2D<uint> mask : register(t4);

int u8(float v) { return int(round(v * 255.0f)); }
float y_at(uint x, uint y) { return ay.Load(int3(x, y, 0)); }

// [MS-RDPEGFX] 3.3.8.3.2: the even/even sample from the average and the
// three others, where it changes the value by 30 or more
int rev(int avg, int b, int c, int d)
{
    const int r = clamp(4 * avg - b - c - d, 0, 255);
    return abs(r - avg) < 30 ? avg : r;
}

float4 vs(uint id : SV_VertexID) : SV_Position
{
    const float2 t = float2(id & 1, id >> 1);
    return float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1);
}

float4 ps(float4 pos : SV_Position) : SV_Target
{
    const uint2 at = uint2(pos.xy);
    const uint2 g = at / 2;
    const uint X = g.x * 2, Y = g.y * 2;
    const uint k = (at.x & 1) | ((at.y & 1) << 1);  // 00, 10, 01, 11
    const float2 avgf = mc.Load(int3(g, 0));
    const int2 avg = int2(u8(avgf.x), u8(avgf.y));
    int2 c[4] = {avg, avg, avg, avg};
    const uint cw = (aw + 1) / 2, ch = (ah + 1) / 2;
    const uint bx = X / 16, by = Y / 16;
    if (bx < mask_cols && by < mask_rows && mask.Load(int3(bx, by, 0)) != 0) {
        bool ok = false;
        if (v2 == 0) {
            // 10 from the auxiliary chroma; 01 and 11 from the auxiliary Y row
            // that holds the odd 4:4:4 row Y+1: U in the first 8 of each 16, V
            // in the second
            const uint ru = 16 * (g.y / 8) + g.y % 8, rv = ru + 8;
            ok = g.y < ch && rv < ah && g.x < cw && X + 1 < aw;
            if (ok) {
                const float2 a = ac.Load(int3(g, 0));
                c[1] = int2(u8(a.x), u8(a.y));
                c[2] = int2(u8(y_at(X, ru)), u8(y_at(X, rv)));
                c[3] = int2(u8(y_at(X + 1, ru)), u8(y_at(X + 1, rv)));
            }
        } else {
            // 10 and 11 from the auxiliary Y, U left and V right of W/2; 01
            // from the auxiliary chroma, U left and V right of W/4, in its U
            // plane for X % 4 == 0 and in its V plane for X % 4 == 2
            const uint hw = layout_width / 2, qw = layout_width / 4, q = g.x / 2;
            ok = Y + 1 < ah && g.y < ch && hw + g.x < aw && qw + q < cw;
            if (ok) {
                c[1] = int2(u8(y_at(g.x, Y)), u8(y_at(hw + g.x, Y)));
                c[3] = int2(u8(y_at(g.x, Y + 1)), u8(y_at(hw + g.x, Y + 1)));
                const float2 cu = ac.Load(int3(q, g.y, 0)), cv = ac.Load(int3(qw + q, g.y, 0));
                c[2] = (g.x % 2 == 0) ? int2(u8(cu.x), u8(cv.x)) : int2(u8(cu.y), u8(cv.y));
            }
        }
        if (ok && filter != 0)
            c[0] = int2(rev(c[0].x, c[1].x, c[2].x, c[3].x), rev(c[0].y, c[1].y, c[2].y, c[3].y));
    }
    const int2 mine = c[k];
    const float3 v = float3(my.Load(int3(at, 0)), mine.x / 255.0f, mine.y / 255.0f) + off.xyz;
    return float4(saturate(m0.xyz * v.x + m1.xyz * v.y + m2.xyz * v.z), 1);
}
)";

struct Params
{
    float m[3][4];
    float off[4];
    uint32_t v2, layout_width, filter, mask_cols, mask_rows, aw, ah, pad;
};

// a texture's views, made once while it comes again
struct Views
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv[2];  // NV12: R8 and R8G8
    ComPtr<ID3D11RenderTargetView> rtv;       // an output
    uint64_t used = 0;
};

// views unused for this many passes go: they hold their texture, so one the
// pool freed (or a decoder dropped) lives on until then
constexpr uint64_t kIdle = 32;
constexpr size_t kSizes = 8;     // output pools kept (a desktop's bands come in turns)

class D3d11Combiner final : public Avc444Combiner
{
public:
    D3d11Combiner(const d3d11::Device* dev, std::unique_ptr<Avc444Combiner> cpu) : dev_(dev), cpu_(std::move(cpu)) {}

    bool init(std::string* err)
    {
        const auto vs = d3d11::compile_shader(kShader, sizeof kShader - 1, "vs", "vs_5_0", err);
        const auto ps = vs ? d3d11::compile_shader(kShader, sizeof kShader - 1, "ps", "ps_5_0", err) : nullptr;
        if (!ps)
            return false;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(Params);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(dev_->dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) ||
            FAILED(dev_->dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_)) ||
            FAILED(dev_->dev->CreateBuffer(&bd, nullptr, &cb_)) || FAILED(dev_->dev->CreateRasterizerState(&rd, &rs_))) {
            *err = "AVC444 pipeline objects not made";
            return false;
        }
        return true;
    }

    // after the device was lost: the pipeline made again on the new one
    bool renew(std::string* err)
    {
        const d3d11::Device* d = d3d11::shared_device(err);
        if (!d || d3d11::lost(*d)) {
            if (err->empty())
                *err = "the D3D11 device was lost";
            return false;
        }
        std::fprintf(stderr, "urdpc: AVC444 on the GPU: its device was lost; on the new one\n");
        dev_ = d;
        views_.clear();
        pools_.clear();
        mask_tex_.Reset();
        mask_srv_.Reset();
        mask_cols_ = mask_rows_ = 0;
        vs_.Reset();
        ps_.Reset();
        cb_.Reset();
        rs_.Reset();
        return init(err);
    }

    std::string name() const override { return "D3D11, " + dev_->adapter + " (views in memory: " + cpu_->name() + ")"; }
    size_t surfaces_kept() const override { return views_.size(); }

    DecodedPicture combine(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                           uint32_t layout_width, const ChromaMask& mask, bool reverse_filter,
                           std::string* err) override
    {
        const auto nv12 = [](const DecodedPicture& p) {
            return p.kind == DecodedPicture::Kind::D3D11 &&
                   static_cast<const d3d11::Picture*>(p.handle.get())->format == DXGI_FORMAT_NV12;
        };
        if (!nv12(main) || !nv12(aux))
            return cpu_->combine(main, aux, v, layout_width, mask, reverse_filter, err);
        if (d3d11::lost(*dev_) && !renew(err))
            return {};
        const uint32_t w = main.width, h = main.height;
        if (w == 0 || h == 0 || (w & 1) || (h & 1)) {
            *err = "view size " + std::to_string(w) + "x" + std::to_string(h);
            return {};
        }
        passes_++;
        std::erase_if(views_, [&](const auto& e) { return passes_ - e.second.used > kIdle; });
        const auto* pm = static_cast<const d3d11::Picture*>(main.handle.get());
        const auto* pa = static_cast<const d3d11::Picture*>(aux.handle.get());
        std::shared_ptr<d3d11::Picture> out = pool(w, h).take(w, h);
        Views* vm = views(pm->texture, false);
        Views* va = views(pa->texture, false);
        Views* vo = out ? views(out->texture, true) : nullptr;
        if (!vm || !va || !vo || !upload_mask(mask)) {
            *err = "no D3D11 views for an AVC444 picture";
            return {};
        }
        Params p{};
        const YuvConvert c = YuvConvert::make(main.bt601, main.full_range);
        std::memcpy(p.m, c.m, sizeof p.m);
        std::memcpy(p.off, c.offset, sizeof p.off);
        p.v2 = v == Avc444Version::V2;
        p.layout_width = layout_width;
        p.filter = reverse_filter;
        p.mask_cols = mask.cols;
        p.mask_rows = mask.rows;
        p.aw = aux.width;
        p.ah = aux.height;
        ID3D11DeviceContext* ctx = dev_->ctx.Get();
        d3d11::ContextLock lock(*dev_);  // the presenter draws on the UI thread
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            *err = "AVC444 constants not written";
            return {};
        }
        std::memcpy(m.pData, &p, sizeof p);
        ctx->Unmap(cb_.Get(), 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
        ctx->RSSetState(rs_.Get());
        ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        ID3D11ShaderResourceView* srv[5] = {vm->srv[0].Get(), vm->srv[1].Get(), va->srv[0].Get(), va->srv[1].Get(),
                                            mask_srv_.Get()};
        ctx->PSSetShaderResources(0, 5, srv);
        ctx->OMSetRenderTargets(1, vo->rtv.GetAddressOf(), nullptr);
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->Draw(4, 0);
        // nothing of ours stays bound: the output is drawn from next
        ID3D11ShaderResourceView* none[5] = {};
        ctx->PSSetShaderResources(0, 5, none);
        ID3D11RenderTargetView* no_target = nullptr;
        ctx->OMSetRenderTargets(1, &no_target, nullptr);
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::D3D11;
        r.handle = std::move(out);
        r.width = w;
        r.height = h;
        r.full_range = true;
        r.surface = main.surface ^ (uint64_t{1} << 62);  // not the main view's texture
        return r;
    }

private:
    d3d11::TexturePool& pool(uint32_t w, uint32_t h)
    {
        const uint64_t key = uint64_t{w} << 32 | h;
        auto it = pools_.find(key);
        if (it == pools_.end()) {
            if (pools_.size() >= kSizes)
                pools_.clear();  // sizes of an older desktop
            it = pools_.emplace(key, std::make_shared<d3d11::TexturePool>(dev_->dev, DXGI_FORMAT_B8G8R8A8_UNORM)).first;
        }
        return *it->second;
    }

    Views* views(const ComPtr<ID3D11Texture2D>& tex, bool output)
    {
        auto it = views_.find(tex.Get());
        if (it == views_.end()) {
            if (!d3d11::made_on(tex.Get(), dev_->dev.Get()))
                return nullptr;  // a lost device's picture
            Views v;
            v.tex = tex;
            if (output) {
                if (FAILED(dev_->dev->CreateRenderTargetView(tex.Get(), nullptr, &v.rtv)))
                    return nullptr;
            } else {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = 1;
                sd.Format = DXGI_FORMAT_R8_UNORM;
                if (FAILED(dev_->dev->CreateShaderResourceView(tex.Get(), &sd, &v.srv[0])))
                    return nullptr;
                sd.Format = DXGI_FORMAT_R8G8_UNORM;
                if (FAILED(dev_->dev->CreateShaderResourceView(tex.Get(), &sd, &v.srv[1])))
                    return nullptr;
            }
            it = views_.emplace(tex.Get(), std::move(v)).first;
        }
        it->second.used = passes_;
        return &it->second;
    }

    // the mask as a texture of its blocks
    bool upload_mask(const ChromaMask& mask)
    {
        const uint32_t cols = std::max(mask.cols, 1u), rows = std::max(mask.rows, 1u);
        if (!mask_tex_ || cols != mask_cols_ || rows != mask_rows_) {
            mask_tex_.Reset();
            mask_srv_.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = cols;
            td.Height = rows;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8_UINT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DYNAMIC;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(dev_->dev->CreateTexture2D(&td, nullptr, &mask_tex_)) ||
                FAILED(dev_->dev->CreateShaderResourceView(mask_tex_.Get(), nullptr, &mask_srv_)))
                return false;
            mask_cols_ = cols, mask_rows_ = rows;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(dev_->ctx->Map(mask_tex_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return false;
        for (uint32_t r = 0; r < rows; r++) {
            auto* row = static_cast<uint8_t*>(m.pData) + static_cast<size_t>(r) * m.RowPitch;
            if (r < mask.rows && mask.cols)
                std::memcpy(row, &mask.fresh[static_cast<size_t>(r) * mask.cols], mask.cols);
            else
                std::memset(row, 0, cols);
        }
        dev_->ctx->Unmap(mask_tex_.Get(), 0);
        return true;
    }

    const d3d11::Device* dev_;
    std::unique_ptr<Avc444Combiner> cpu_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11RasterizerState> rs_;
    ComPtr<ID3D11Texture2D> mask_tex_;
    ComPtr<ID3D11ShaderResourceView> mask_srv_;
    uint32_t mask_cols_ = 0, mask_rows_ = 0;
    std::map<uint64_t, std::shared_ptr<d3d11::TexturePool>> pools_;
    std::map<ID3D11Texture2D*, Views> views_;
    uint64_t passes_ = 0;
};

}  // namespace

std::unique_ptr<Avc444Combiner> make_avc444_combiner(std::string* err)
{
    auto cpu = make_cpu_avc444_combiner();
    if (std::getenv("URDPC_NO_D3D11_COMBINER"))  // A/B: the CPU one
        return cpu;
    std::string why;
    const d3d11::Device* dev = d3d11::shared_device(&why);
    if (!dev)
        return cpu;  // no GPU pictures either
    auto c = std::make_unique<D3d11Combiner>(dev, std::move(cpu));
    if (!c->init(&why)) {
        std::fprintf(stderr, "urdpc: AVC444 on the GPU: %s; on the CPU\n", why.c_str());
        return make_cpu_avc444_combiner();
    }
    (void)err;
    return c;
}

// both: views on the GPU and in memory (avc444_combiner_on_gpu: false, the
// software decoder's pictures are taken as they are)
bool avc444_combiner_available()
{
    return true;
}

bool avc444_combiner_on_gpu()
{
    return false;
}

}  // namespace urdpc
