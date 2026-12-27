// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/dcomp_layers.h"

#include <dcomp.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app/d3d11_draw.h"

namespace urdpc {

namespace {

using d3d11::ComPtr;

// H.264's chroma sits left; the matrix and range the picture's
DXGI_COLOR_SPACE_TYPE yuv_space(bool bt601, bool full)
{
    if (bt601)
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

bool is_nv12(const DecodedPicture& p)
{
    return p.kind == DecodedPicture::Kind::D3D11 &&
           static_cast<const d3d11::Picture*>(p.handle.get())->format == DXGI_FORMAT_NV12;
}

bool is_bgra_texture(const DecodedPicture& p)
{
    return p.kind == DecodedPicture::Kind::D3D11 &&
           static_cast<const d3d11::Picture*>(p.handle.get())->format == DXGI_FORMAT_B8G8R8A8_UNORM;
}

// a layer's visual and swap chain
D2D_MATRIX_3X2_F matrix(float sx, float sy, float dx, float dy)
{
    D2D_MATRIX_3X2_F m{};
    m._11 = sx;
    m._22 = sy;
    m._31 = dx;
    m._32 = dy;
    return m;
}

struct Visual
{
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11Texture2D> back;  // buffer 0: always the one to write (flip model, D3D11)
    ComPtr<ID3D11RenderTargetView> rtv;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;  // the picture's part shown
    DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    D2D_MATRIX_3X2_F placed{};  // the transform set last
};

class Layers final : public DcompLayers
{
public:
    Layers(const d3d11::Device& dev, D3d11Draw* draw) : dev_(dev), draw_(draw) {}

    bool init(HWND hwnd, std::string* err)
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        HRESULT hr = dev_.dev.As(&dxgi);
        if (SUCCEEDED(hr))
            hr = dxgi->GetAdapter(&adapter);
        if (SUCCEEDED(hr))
            hr = adapter->GetParent(IID_PPV_ARGS(&factory_));
        if (SUCCEEDED(hr))
            hr = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp_));
        if (SUCCEEDED(hr))
            hr = dcomp_->CreateTargetForHwnd(hwnd, TRUE, &target_);
        if (SUCCEEDED(hr))
            hr = dcomp_->CreateVisual(&root_);
        if (SUCCEEDED(hr))
            hr = target_->SetRoot(root_.Get());
        if (FAILED(hr)) {
            char b[64];
            std::snprintf(b, sizeof b, "DirectComposition 0x%08lx", static_cast<unsigned long>(hr));
            *err = b;
            return false;
        }
        // the backdrop: 2x2 black, scaled over the window
        if (!make_swap(&backdrop_, DXGI_FORMAT_B8G8R8A8_UNORM, 2, 2) ||
            FAILED(dcomp_->CreateVisual(&backdrop_.visual)) || FAILED(backdrop_.visual->SetContent(backdrop_.swap.Get())) ||
            FAILED(root_->AddVisual(backdrop_.visual.Get(), FALSE, nullptr))) {
            *err = "no backdrop visual";
            return false;
        }
        const float black[4] = {0, 0, 0, 1};
        dev_.ctx->ClearRenderTargetView(backdrop_.rtv.Get(), black);
        backdrop_.swap->Present(0, 0);
        nv12_ok_ = !std::getenv("URDPC_DCOMP_NO_NV12");  // A/B: every picture drawn
        return true;
    }

    bool update(const std::vector<Layer>& layers, const Viewport& vp, uint32_t w, uint32_t h) override
    {
        bool tree_changed = false;
        if (w != w_ || h != h_) {
            backdrop_.visual->SetTransform(matrix(w / 2.0f, h / 2.0f, 0, 0));
            w_ = w, h_ = h;
            tree_changed = true;
        }
        // a visual per layer, in order
        while (visuals_.size() > layers.size()) {
            root_->RemoveVisual(visuals_.back().visual.Get());
            visuals_.pop_back();
            tree_changed = true;
        }
        while (visuals_.size() < layers.size()) {
            Visual v;
            if (FAILED(dcomp_->CreateVisual(&v.visual)) ||
                FAILED(root_->AddVisual(v.visual.Get(), TRUE,
                                        visuals_.empty() ? backdrop_.visual.Get() : visuals_.back().visual.Get())))
                return false;
            visuals_.push_back(std::move(v));
            tree_changed = true;
        }
        primary_ = nullptr;
        uint64_t primary_area = 0;
        nv12_n_ = bgra_n_ = 0;
        for (size_t i = 0; i < layers.size(); i++) {
            const Layer& l = layers[i];
            const DecodedPicture& p = l.picture;
            Visual& v = visuals_[i];
            const uint32_t pw = l.src_width ? l.src_width : p.width, ph = l.src_height ? l.src_height : p.height;
            if (!p || !pw || !ph) {
                tree_changed |= hide(v);
                continue;
            }
            // the window manager scales linearly: a picture enlarged another
            // way is drawn at the size it is shown at, on whole pixels
            const PixelRect at = drawn_rect(l, pw, ph, vp, w, h);
            const uint32_t sw = at.w ? at.w : pw, sh = at.w ? at.h : ph;
            const bool nv12 = nv12_ok_ && is_nv12(p) && !at.w;
            const DXGI_FORMAT f = nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
            if (!v.swap || v.format != f || v.w != sw || v.h != sh) {
                if (!make_swap(&v, f, sw, sh)) {
                    if (f == DXGI_FORMAT_NV12) {  // the driver makes none: drawn from now on
                        std::fprintf(stderr, "urdpc: layers: no NV12 swap chain; pictures drawn\n");
                        nv12_ok_ = false;
                        i--;
                        continue;
                    }
                    return false;
                }
                v.visual->SetContent(v.swap.Get());
                tree_changed = true;
            }
            if (nv12) {
                const DXGI_COLOR_SPACE_TYPE space = yuv_space(p.bt601, p.full_range);
                if (space != v.space) {
                    ComPtr<IDXGISwapChain3> s3;
                    UINT support = 0;
                    if (FAILED(v.swap.As(&s3)) || FAILED(s3->CheckColorSpaceSupport(space, &support)) ||
                        !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ||
                        FAILED(s3->SetColorSpace1(space))) {
                        std::fprintf(stderr, "urdpc: layers: NV12 colour space refused; pictures drawn\n");
                        nv12_ok_ = false;
                        v.swap.Reset();
                        i--;
                        continue;
                    }
                    v.space = space;
                }
            }
            if (!fill(v, l, sw, sh, at.w != 0)) {
                tree_changed |= hide(v);  // not what was there before
                continue;
            }
            v.swap->Present(0, 0);
            (nv12 ? nv12_n_ : bgra_n_)++;
            const Placement pl = at.w ? Placement{static_cast<float>(at.x), static_cast<float>(at.y), 1, 1}
                                      : vp.place(static_cast<float>(l.x), static_cast<float>(l.y), static_cast<float>(l.width),
                                          static_cast<float>(l.height), static_cast<float>(sw),
                                          static_cast<float>(sh));
            const D2D_MATRIX_3X2_F m = matrix(pl.scale_x, pl.scale_y, pl.x, pl.y);
            if (std::memcmp(&m, &v.placed, sizeof m) != 0) {
                v.visual->SetTransform(m);
                std::memcpy(&v.placed, &m, sizeof m);
                tree_changed = true;
            }
            const uint64_t area = uint64_t{sw} * sh;
            if (area > primary_area) {
                primary_area = area;
                primary_ = v.swap.Get();
                primary_->GetLastPresentCount(&primary_count_);
            }
        }
        if (tree_changed)
            dcomp_->Commit();
        return true;
    }

    IDXGISwapChain1* primary(UINT* present_count) const override
    {
        *present_count = primary_count_;
        return primary_;
    }

    uint64_t skipped() const override { return skipped_; }

    std::vector<Shown> shown() const override
    {
        std::vector<Shown> out;
        for (const Visual& v : visuals_) {
            Shown s;
            if (v.swap) {
                s.format = v.format;
                s.w = v.w, s.h = v.h;
                s.at = {v.placed._31, v.placed._32, v.placed._11, v.placed._22};
                s.space = v.space;
            }
            out.push_back(s);
        }
        return out;
    }

    std::string stats_text() const override
    {
        char t[96];
        std::snprintf(t, sizeof t, "layers %zu nv12 %u bgra %u", visuals_.size(), nv12_n_, bgra_n_);
        return skipped_ ? t + std::string(" skipped ") + std::to_string(skipped_) : t;
    }

private:
    static PixelRect drawn_rect(const Layer& l, uint32_t pw, uint32_t ph, const Viewport& vp, uint32_t w, uint32_t h)
    {
        const float sx = static_cast<float>(l.width) * vp.scale_x() / static_cast<float>(pw);
        const float sy = static_cast<float>(l.height) * vp.scale_y() / static_cast<float>(ph);
        if (filter_steepness(l.filter, sx) <= 1 && filter_steepness(l.filter, sy) <= 1)
            return {};
        return vp.pixels(static_cast<float>(l.x), static_cast<float>(l.y), static_cast<float>(l.width),
                         static_cast<float>(l.height), 2 * w, 2 * h);
    }

    // a visual without a picture: shows nothing
    bool hide(Visual& v)
    {
        if (!v.swap)
            return false;
        v.visual->SetContent(nullptr);
        v.rtv.Reset();
        v.back.Reset();
        v.swap.Reset();
        return true;
    }

    bool make_swap(Visual* v, DXGI_FORMAT f, uint32_t w, uint32_t h)
    {
        v->rtv.Reset();
        v->back.Reset();
        v->swap.Reset();
        DXGI_SWAP_CHAIN_DESC1 sd{};
        // NV12: even sizes; the part beyond the picture is left out (source size)
        sd.Width = f == DXGI_FORMAT_NV12 ? (w + 1) & ~1u : w;
        sd.Height = f == DXGI_FORMAT_NV12 ? (h + 1) & ~1u : h;
        sd.Format = f;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(factory_->CreateSwapChainForComposition(dev_.dev.Get(), &sd, nullptr, &v->swap)) ||
            FAILED(v->swap->GetBuffer(0, IID_PPV_ARGS(&v->back))))
            return false;
        if (sd.Width != w || sd.Height != h) {
            ComPtr<IDXGISwapChain2> s2;
            if (FAILED(v->swap.As(&s2)) || FAILED(s2->SetSourceSize(w, h)))
                return false;
        }
        if (f == DXGI_FORMAT_B8G8R8A8_UNORM && FAILED(dev_.dev->CreateRenderTargetView(v->back.Get(), nullptr, &v->rtv)))
            return false;
        v->format = f;
        v->w = w, v->h = h;
        v->space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        std::memset(&v->placed, 0, sizeof v->placed);
        return true;
    }

    // the layer's picture into its swap chain's back buffer
    bool fill(Visual& v, const Layer& l, uint32_t sw, uint32_t sh, bool scaled)
    {
        const DecodedPicture& p = l.picture;
        if (!scaled && (v.format == DXGI_FORMAT_NV12 || is_bgra_texture(p))) {
            // copied: NV12 in even sizes (the decoder's textures are)
            const auto* pic = static_cast<const d3d11::Picture*>(p.handle.get());
            if (!d3d11::made_on(pic->texture.Get(), dev_.dev.Get())) {
                skipped_++;  // a lost device's picture: not copied across devices
                return false;
            }
            const UINT cw = v.format == DXGI_FORMAT_NV12 ? (sw + 1) & ~1u : sw;
            const UINT ch = v.format == DXGI_FORMAT_NV12 ? (sh + 1) & ~1u : sh;
            const D3D11_BOX box{0, 0, 0, cw, ch, 1};
            dev_.ctx->CopySubresourceRegion(v.back.Get(), 0, 0, 0, 0, pic->texture.Get(), 0, &box);
            return true;
        }
        Layer one = l;
        one.x = one.y = 0;
        one.width = sw;
        one.height = sh;
        const uint64_t before = draw_->skipped();
        {
            d3d11::ContextLock lock(dev_);
            draw_->draw(v.rtv.Get(), sw, sh, {one}, Viewport::fit(sw, sh, sw, sh, false));
        }
        if (draw_->skipped() != before) {
            skipped_++;
            return false;
        }
        return true;
    }

    const d3d11::Device& dev_;
    D3d11Draw* draw_;
    ComPtr<IDXGIFactory2> factory_;
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<IDCompositionTarget> target_;
    ComPtr<IDCompositionVisual> root_;
    Visual backdrop_;
    std::vector<Visual> visuals_;
    uint32_t w_ = 0, h_ = 0;
    bool nv12_ok_ = true;
    IDXGISwapChain1* primary_ = nullptr;
    UINT primary_count_ = 0;
    uint64_t skipped_ = 0;
    unsigned nv12_n_ = 0, bgra_n_ = 0;
};

}  // namespace

std::unique_ptr<DcompLayers> DcompLayers::make(const d3d11::Device& dev, HWND hwnd, D3d11Draw* draw, std::string* err)
{
    auto l = std::make_unique<Layers>(dev, draw);
    if (!l->init(hwnd, err))
        return nullptr;
    return l;
}

bool nv12_overlays(const d3d11::Device& dev, HWND hwnd)
{
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dev.dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)))
        return false;
    ComPtr<IDXGIOutput> out;
    for (UINT i = 0; adapter->EnumOutputs(i, &out) != DXGI_ERROR_NOT_FOUND; i++, out.Reset()) {
        DXGI_OUTPUT_DESC d{};
        if (FAILED(out->GetDesc(&d)) || d.Monitor != mon)
            continue;
        ComPtr<IDXGIOutput3> o3;
        UINT flags = 0;
        return SUCCEEDED(out.As(&o3)) && SUCCEEDED(o3->CheckOverlaySupport(DXGI_FORMAT_NV12, dev.dev.Get(), &flags)) &&
               (flags & (DXGI_OVERLAY_SUPPORT_FLAG_DIRECT | DXGI_OVERLAY_SUPPORT_FLAG_SCALING));
    }
    return false;
}

}  // namespace urdpc
