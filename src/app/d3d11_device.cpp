// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/d3d11_device.h"

#include <d3d10.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <cstdio>
#include <cstring>

#include "app/frame_pool.h"

namespace urdpc::d3d11 {

namespace {

std::string narrow(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

std::atomic<bool> g_gpu_pictures{false};
std::atomic<uint64_t> g_serial{1};

struct Readback
{
    std::mutex mx;
    ComPtr<ID3D11Device> dev;  // the staging texture's
    ComPtr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC desc{};
    std::shared_ptr<FramePool> pool = std::make_shared<FramePool>();
};

Readback& readback()
{
    static Readback r;
    return r;
}

struct RgbFrame : RgbPicture
{
    std::vector<uint8_t> bytes;
};

}  // namespace

namespace {

std::unique_ptr<Device> make_device(std::string* why)
{
    auto d = std::make_unique<Device>();
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                                   D3D11_SDK_VERSION, &d->dev, nullptr, &d->ctx);
    if (FAILED(hr)) {
        char b[96];
        std::snprintf(b, sizeof b, "no hardware D3D11 device (0x%08lx)", static_cast<unsigned long>(hr));
        *why = b;
        return nullptr;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(d->ctx.As(&mt)))
        mt->SetMultithreadProtected(TRUE);
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(d->dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)))
        d->adapter = narrow(desc.Description);
    return d;
}

}  // namespace

const Device* shared_device(std::string* err)
{
    static std::mutex mx;
    static Device* dev = nullptr;  // never freed, nor lost ones: their users hold them
    static std::string why;        // no device, why (not tried again unless one was lost)
    static bool had = false;       // after a loss, tried again at every call (the GPU may be back)
    std::lock_guard lk(mx);
    if (dev && lost(*dev)) {
        std::fprintf(stderr, "urdpc: d3d11: the device (%s) was lost; a new one\n", dev->adapter.c_str());
        dev = nullptr;
    }
    if (!dev && (why.empty() || had)) {
        why.clear();
        dev = make_device(&why).release();
        had = had || dev;
    }
    if (!dev && err)
        *err = why;
    return dev;
}

bool lost(const Device& d)
{
    return d.test_lost || d.dev->GetDeviceRemovedReason() != S_OK;
}

void test_lose(const Device& d)
{
    d.test_lost = true;
}

bool made_on(ID3D11Texture2D* texture, ID3D11Device* dev)
{
    ComPtr<ID3D11Device> d;
    texture->GetDevice(&d);
    return d.Get() == dev;
}

void set_gpu_pictures(bool on)
{
    g_gpu_pictures = on;
}

bool gpu_pictures()
{
    return g_gpu_pictures;
}

std::shared_ptr<Picture> TexturePool::take(uint32_t w, uint32_t h)
{
    std::unique_ptr<Picture> p;
    {
        std::lock_guard lk(mx_);
        if (w != w_ || h != h_) {
            free_.clear();  // another size now
            w_ = w, h_ = h;
        }
        if (!free_.empty()) {
            p = std::move(free_.back());
            free_.pop_back();
        }
    }
    if (!p) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format_;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        p = std::make_unique<Picture>();
        p->format = format_;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &p->texture)))
            return nullptr;
    }
    std::weak_ptr<TexturePool> pool = weak_from_this();
    return std::shared_ptr<Picture>(p.release(), [pool, w, h](Picture* q) {
        if (auto self = pool.lock())
            self->give_back(q, w, h);
        else
            delete q;
    });
}

void TexturePool::give_back(Picture* p, uint32_t w, uint32_t h)
{
    std::lock_guard lk(mx_);
    // a few kept for the next takes; more (back after a burst of pictures
    // held at once) are freed, not kept for ever
    if (w == w_ && h == h_ && free_.size() < kKeepFree)
        free_.emplace_back(p);
    else
        delete p;
}

DecodedPicture in_memory(const DecodedPicture& p)
{
    if (p.kind != DecodedPicture::Kind::D3D11)
        return p;
    const auto* pic = static_cast<const Picture*>(p.handle.get());
    if (!pic || !pic->texture)
        return {};
    // through the picture's own device (a lost one's fails: no picture)
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    pic->texture->GetDevice(&dev);
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC td{};
    pic->texture->GetDesc(&td);
    Readback& rb = readback();
    std::lock_guard lk(rb.mx);
    if (!rb.staging || rb.dev != dev || rb.desc.Width != td.Width || rb.desc.Height != td.Height ||
        rb.desc.Format != td.Format) {
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        rb.staging.Reset();
        rb.dev.Reset();
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, &rb.staging)))
            return {};
        rb.dev = dev;
        rb.desc = td;
    }
    ctx->CopyResource(rb.staging.Get(), pic->texture.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(rb.staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return {};
    const auto* base = static_cast<const uint8_t*>(m.pData);
    const size_t w = p.width, h = p.height, pitch = m.RowPitch;
    DecodedPicture out = p;
    if (pic->format == DXGI_FORMAT_NV12) {
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        std::shared_ptr<Frame> f = rb.pool->take(w * h + 2 * cw * ch);
        uint8_t* y = f->data.data();
        uint8_t* u = y + w * h;
        uint8_t* v = u + cw * ch;
        for (size_t r = 0; r < h; r++)
            std::memcpy(y + r * w, base + r * pitch, w);
        const uint8_t* uv = base + pitch * td.Height;  // the chroma plane follows the texture's rows
        for (size_t r = 0; r < ch; r++)
            for (size_t c = 0; c < cw; c++) {
                u[r * cw + c] = uv[r * pitch + 2 * c];
                v[r * cw + c] = uv[r * pitch + 2 * c + 1];
            }
        f->plane[0] = y, f->plane[1] = u, f->plane[2] = v;
        f->stride[0] = static_cast<int>(w);
        f->stride[1] = f->stride[2] = static_cast<int>(cw);
        f->serial = g_serial++;
        out.kind = DecodedPicture::Kind::I420;
        out.handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
    } else {
        auto f = std::make_shared<RgbFrame>();
        f->bytes.resize(w * h * 4);
        for (size_t r = 0; r < h; r++)
            std::memcpy(f->bytes.data() + r * w * 4, base + r * pitch, w * 4);
        f->data = f->bytes.data();
        f->stride = static_cast<int>(w * 4);
        f->serial = g_serial++;
        out.kind = DecodedPicture::Kind::Rgb;
        out.handle = std::static_pointer_cast<void>(std::static_pointer_cast<RgbPicture>(f));
    }
    ctx->Unmap(rb.staging.Get(), 0);
    return out;
}

ContextLock::ContextLock(const Device& d)
{
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(d.ctx.As(&mt))) {
        mt->Enter();
        mt_ = mt;
    }
}

ContextLock::~ContextLock()
{
    ComPtr<ID3D10Multithread> mt;
    if (mt_ && SUCCEEDED(mt_.As(&mt)))
        mt->Leave();
}

ComPtr<ID3DBlob> compile_shader(const char* source, size_t size, const char* entry, const char* target,
                                std::string* err)
{
    static const pD3DCompile compile = [] {
        HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
        return dll ? reinterpret_cast<pD3DCompile>(GetProcAddress(dll, "D3DCompile")) : nullptr;
    }();
    if (!compile) {
        *err = "no d3dcompiler_47.dll";
        return nullptr;
    }
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(compile(source, size, "urdpc", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code,
                       &errors))) {
        *err = std::string("shader ") + entry + ": " +
               (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

}  // namespace urdpc::d3d11
