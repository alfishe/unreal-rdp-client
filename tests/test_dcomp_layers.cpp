// SPDX-License-Identifier: GPL-3.0-or-later
// The Windows presenter's layers mode (app/dcomp_layers.h) over a window of
// its own: which swap chain each kind of picture gets (NV12 for the hardware
// decoder's textures, in the picture's colour space; B G R A for the rest,
// none for pictures it cannot show), the part of the picture shown (odd
// sizes, padded textures), where the visuals are placed (letterboxed,
// scaled, several layers), the largest picture's swap chain as the one
// timed, layers going away, the A/B switch. Where the window manager lets
// the window be captured, what it composed too. Exits 77 without a hardware
// D3D11 device or a desktop to compose on (a service session).
#include "app/dcomp_layers.h"

#include <dxgi1_6.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app/d3d11_draw.h"
#include "check.h"

using namespace urdpc;
using d3d11::ComPtr;

namespace {

const d3d11::Device* dev = nullptr;
std::unique_ptr<D3d11Draw> drawer;
HWND hwnd = nullptr;
bool nv12_swaps = false;  // the driver makes NV12 composition swap chains

constexpr uint32_t kW = 640, kH = 360;  // the window's client area

// a flat NV12 texture of tw x th, the picture w x h of it
DecodedPicture nv12_picture(uint32_t w, uint32_t h, uint32_t tw, uint32_t th, uint8_t y, uint8_t u, uint8_t v,
                            bool bt601 = false, bool full = false)
{
    std::vector<uint8_t> data(static_cast<size_t>(tw) * th * 3 / 2, y);
    for (size_t i = static_cast<size_t>(tw) * th; i < data.size(); i += 2)
        data[i] = u, data[i + 1] = v;
    auto pic = std::make_shared<d3d11::Picture>();
    pic->format = DXGI_FORMAT_NV12;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = tw, td.Height = th, td.MipLevels = 1, td.ArraySize = 1, td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{data.data(), tw, 0};
    CHECK(SUCCEEDED(dev->dev->CreateTexture2D(&td, &init, &pic->texture)));
    DecodedPicture d;
    d.kind = DecodedPicture::Kind::D3D11;
    d.handle = std::static_pointer_cast<void>(pic);
    d.width = w, d.height = h, d.bt601 = bt601, d.full_range = full;
    return d;
}

struct Rgb : RgbPicture
{
    std::vector<uint8_t> bytes;
};

DecodedPicture rgb_picture(uint32_t w, uint32_t h, uint8_t b, uint8_t g, uint8_t r)
{
    auto f = std::make_shared<Rgb>();
    f->bytes.resize(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < f->bytes.size(); i += 4)
        f->bytes[i] = b, f->bytes[i + 1] = g, f->bytes[i + 2] = r, f->bytes[i + 3] = 255;
    f->data = f->bytes.data();
    f->stride = static_cast<int>(w * 4);
    f->serial = 1;
    DecodedPicture d;
    d.kind = DecodedPicture::Kind::Rgb;
    d.handle = std::static_pointer_cast<void>(std::static_pointer_cast<RgbPicture>(f));
    d.width = w, d.height = h, d.surface = 7;
    return d;
}

Layer layer(const DecodedPicture& p, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    Layer l;
    l.picture = p;
    l.src_width = p.width, l.src_height = p.height;
    l.x = x, l.y = y, l.width = w, l.height = h;
    return l;
}

bool close_to(float a, float b)
{
    return std::fabs(a - b) < 1e-3f;
}

bool probe_nv12_swaps()
{
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(dev->dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return false;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 64, sd.Height = 64, sd.Format = DXGI_FORMAT_NV12, sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2, sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> s;
    return SUCCEEDED(factory->CreateSwapChainForComposition(dev->dev.Get(), &sd, nullptr, &s));
}

std::unique_ptr<DcompLayers> make_layers()
{
    std::string err;
    auto l = DcompLayers::make(*dev, hwnd, drawer.get(), &err);
    CHECK(l != nullptr);
    if (!l)
        std::printf("layers: %s\n", err.c_str());
    return l;
}

// the client area as the window manager composed it, if it lets it be
// captured (PW_RENDERFULLCONTENT takes DirectComposition's content)
bool capture(std::vector<uint8_t>* bgra)
{
    for (int i = 0; i < 10; i++) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&m);
        Sleep(30);
    }
    HDC wdc = GetDC(hwnd);
    HDC mdc = CreateCompatibleDC(wdc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = kW;
    bi.bmiHeader.biHeight = -static_cast<LONG>(kH);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mdc, bmp);
    const bool ok = PrintWindow(hwnd, mdc, PW_CLIENTONLY | PW_RENDERFULLCONTENT) != 0;
    if (ok)
        bgra->assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + static_cast<size_t>(kW) * kH * 4);
    SelectObject(mdc, old);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(hwnd, wdc);
    return ok;
}

// a hardware decoder's picture, padded texture: NV12, its colour space,
// the part shown, scaled into the letterboxed viewport
void test_nv12()
{
    auto l = make_layers();
    if (!l)
        return;
    const Viewport vp = Viewport::fit(1920, 1080, kW, kH, false);  // a third
    const DecodedPicture p = nv12_picture(1920, 1080, 1920, 1088, 81, 90, 240);
    CHECK(l->update({layer(p, 0, 0, 1920, 1080)}, vp, kW, kH));
    auto s = l->shown();
    CHECK(s.size() == 1);
    if (s.size() != 1)
        return;
    CHECK(s[0].format == (nv12_swaps ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM));
    CHECK(s[0].w == 1920 && s[0].h == 1080);
    CHECK(close_to(s[0].at.x, 0) && close_to(s[0].at.y, 0) && close_to(s[0].at.scale_x, 1.0f / 3) && close_to(s[0].at.scale_y, 1.0f / 3));
    if (nv12_swaps)
        CHECK(s[0].space == DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    UINT n1 = 0, n2 = 0;
    IDXGISwapChain1* sc = l->primary(&n1);
    CHECK(sc != nullptr);
    if (sc) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        sc->GetDesc1(&d);
        CHECK(d.Width == 1920 && d.Height == 1080);
    }
    CHECK(l->update({layer(p, 0, 0, 1920, 1080)}, vp, kW, kH));
    CHECK(l->primary(&n2) == sc && n2 == n1 + 1);  // the same swap chain, presented again
    CHECK(l->skipped() == 0);
    std::printf("%s\n", l->stats_text().c_str());

    // BT.601 full range: its colour space; the same swap chain
    CHECK(l->update({layer(nv12_picture(1920, 1080, 1920, 1088, 81, 90, 240, true, true), 0, 0, 1920, 1080)}, vp,
                    kW, kH));
    s = l->shown();
    if (nv12_swaps)
        CHECK(s.size() == 1 && s[0].space == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601);
    CHECK(l->primary(&n2) == sc);

    // odd: the swap chain even, the part shown the picture's
    CHECK(l->update({layer(nv12_picture(101, 51, 102, 52, 81, 90, 240), 0, 0, 1920, 1080)}, vp, kW, kH));
    s = l->shown();
    CHECK(s.size() == 1 && s[0].w == 101 && s[0].h == 51);
    CHECK(s.size() == 1 && close_to(s[0].at.scale_x, 640.0f / 101) && close_to(s[0].at.scale_y, 360.0f / 51));
    sc = l->primary(&n1);
    CHECK(sc != nullptr);
    if (sc) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        sc->GetDesc1(&d);
        ComPtr<IDXGISwapChain2> s2;
        UINT w = 0, h = 0;
        CHECK(SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s2))) && SUCCEEDED(s2->GetSourceSize(&w, &h)));
        CHECK(w == 101 && h == 51);
        if (nv12_swaps)
            CHECK(d.Width == 102 && d.Height == 52);
    }
}

// pictures in memory drawn into B G R A swap chains, several layers in a
// letterboxed desktop, one it cannot show, the largest timed, then fewer
void test_layers()
{
    auto l = make_layers();
    if (!l)
        return;
    const Viewport vp = Viewport::fit(1600, 900, 800, 600, false);  // halved, 75 down
    DecodedPicture none;  // a kind it does not know
    none.kind = DecodedPicture::Kind::CVPixelBuffer;
    none.handle = std::make_shared<int>(0);
    none.width = none.height = 16;
    const std::vector<Layer> layers = {
        layer(rgb_picture(1600, 900, 10, 20, 30), 0, 0, 1600, 900),
        layer(rgb_picture(200, 150, 200, 10, 10), 100, 50, 400, 300),
        layer(none, 0, 0, 16, 16),
        layer(nv12_picture(320, 180, 320, 192, 81, 90, 240), 800, 450, 320, 180),
    };
    CHECK(l->update(layers, vp, 800, 600));
    auto s = l->shown();
    CHECK(s.size() == 4);
    if (s.size() != 4)
        return;
    CHECK(s[0].format == DXGI_FORMAT_B8G8R8A8_UNORM && s[0].w == 1600 && s[0].h == 900);
    CHECK(close_to(s[0].at.x, 0) && close_to(s[0].at.y, 75) && close_to(s[0].at.scale_x, 0.5f));
    CHECK(s[1].format == DXGI_FORMAT_B8G8R8A8_UNORM && s[1].w == 200);
    CHECK(close_to(s[1].at.x, 50) && close_to(s[1].at.y, 100) && close_to(s[1].at.scale_x, 1) && close_to(s[1].at.scale_y, 1));
    CHECK(s[2].format == DXGI_FORMAT_UNKNOWN);  // shows nothing
    CHECK(l->skipped() == 1);
    CHECK(s[3].format == (nv12_swaps ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM));
    CHECK(close_to(s[3].at.x, 400) && close_to(s[3].at.y, 300) && close_to(s[3].at.scale_x, 0.5f));
    UINT n = 0;
    IDXGISwapChain1* sc = l->primary(&n);
    CHECK(sc != nullptr);
    if (sc) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        sc->GetDesc1(&d);
        CHECK(d.Width == 1600 && d.Height == 900);  // the largest
    }
    std::printf("%s\n", l->stats_text().c_str());
    // a layer without a picture shows nothing either; then one layer
    std::vector<Layer> fewer = layers;
    fewer[1].picture = {};
    CHECK(l->update(fewer, vp, 800, 600));
    s = l->shown();
    CHECK(s.size() == 4 && s[1].format == DXGI_FORMAT_UNKNOWN && s[0].format == DXGI_FORMAT_B8G8R8A8_UNORM);
    CHECK(l->update({layers[1]}, vp, 800, 600));
    s = l->shown();
    CHECK(s.size() == 1 && s[0].w == 200 && close_to(s[0].at.x, 50));
    CHECK(l->primary(&n) != nullptr);
    // the nearest pixel, B G R A and NV12: drawn at the size it is shown at,
    // on whole pixels, the window manager scales nothing; not where it is
    // made smaller
    for (Layer c : {layer(rgb_picture(200, 150, 200, 10, 10), 100, 50, 1000, 750),
                    layer(nv12_picture(320, 180, 320, 192, 81, 90, 240), 101, 50, 960, 540)}) {
        c.filter = ScaleFilter::Nearest;
        CHECK(l->update({c}, vp, 800, 600));
        s = l->shown();
        const uint32_t w = c.width / 2, h = c.height / 2;
        CHECK(s.size() == 1 && s[0].format == DXGI_FORMAT_B8G8R8A8_UNORM && s[0].w == w && s[0].h == h);
        CHECK(close_to(s[0].at.scale_x, 1) && close_to(s[0].at.scale_y, 1) && close_to(s[0].at.y, 100));
        CHECK(close_to(s[0].at.x, std::round(static_cast<float>(c.x) / 2)));
        c.width = 100, c.height = 60;
        CHECK(l->update({c}, vp, 800, 600));
        s = l->shown();
        CHECK(s.size() == 1 && s[0].w == c.src_width && s[0].at.scale_x < 1);
    }
}

// the A/B switch: NV12 pictures drawn too
void test_no_nv12()
{
    _putenv_s("URDPC_DCOMP_NO_NV12", "1");
    auto l = make_layers();
    _putenv_s("URDPC_DCOMP_NO_NV12", "");
    if (!l)
        return;
    CHECK(l->update({layer(nv12_picture(320, 180, 320, 192, 81, 90, 240), 0, 0, 320, 180)},
                    Viewport::fit(320, 180, kW, kH, false), kW, kH));
    auto s = l->shown();
    CHECK(s.size() == 1 && s[0].format == DXGI_FORMAT_B8G8R8A8_UNORM && s[0].w == 320);
}

// what the window manager composed: a red picture letterboxed (BT.709
// limited Y 63 Cb 102 Cr 240: R 255 G 0 B 0 near enough), black bars
void test_composed()
{
    auto l = make_layers();
    if (!l)
        return;
    // a 4:3 desktop in the 16:9 window: bars left and right (80 each)
    const Viewport vp = Viewport::fit(640, 480, kW, kH, false);
    CHECK(l->update({layer(nv12_picture(640, 480, 640, 480, 63, 102, 240), 0, 0, 640, 480)}, vp, kW, kH));
    std::vector<uint8_t> px;
    if (!capture(&px)) {
        std::printf("composed: no capture, not checked\n");
        return;
    }
    auto at = [&](uint32_t x, uint32_t y) { return &px[(static_cast<size_t>(y) * kW + x) * 4]; };
    bool blank = true;
    for (size_t i = 0; i < px.size() && blank; i += 4)
        blank = !px[i] && !px[i + 1] && !px[i + 2];
    const uint8_t* c = at(kW / 2, kH / 2);
    const uint8_t* bar = at(20, kH / 2);
    std::printf("composed: centre %u %u %u, bar %u %u %u%s\n", c[2], c[1], c[0], bar[2], bar[1], bar[0],
                blank ? " (all black: nothing composed here, not checked)" : "");
    if (blank)
        return;
    CHECK(c[2] > 220 && c[1] < 40 && c[0] < 40);
    CHECK(bar[2] < 16 && bar[1] < 16 && bar[0] < 16);
    const uint8_t* edge_in = at(80 + 4, kH / 2);
    const uint8_t* edge_out = at(80 - 4, kH / 2);
    CHECK(edge_in[2] > 200 && edge_out[2] < 16);
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

int main()
{
    std::string err;
    dev = d3d11::shared_device(&err);
    if (!dev) {
        std::printf("%s: skipped\n", err.c_str());
        return 77;
    }
    drawer = D3d11Draw::make(dev->dev.Get(), dev->ctx.Get(), &err);
    CHECK(drawer != nullptr);
    if (!drawer)
        return test::result();
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"urdpc_test_dcomp";
    RegisterClassW(&wc);
    RECT r{0, 0, static_cast<LONG>(kW), static_cast<LONG>(kH)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"urdpc test", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           0, 0, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::printf("no window: skipped\n");
        return 77;
    }
    // no desktop composed (a service session): DirectComposition refuses
    {
        auto probe = DcompLayers::make(*dev, hwnd, drawer.get(), &err);
        if (!probe) {
            std::printf("%s: skipped\n", err.c_str());
            return 77;
        }
    }
    nv12_swaps = probe_nv12_swaps();
    std::printf("%s, NV12 swap chains %s, NV12 overlays %s\n", dev->adapter.c_str(), nv12_swaps ? "yes" : "no",
                nv12_overlays(*dev, hwnd) ? "yes" : "no");
    test_nv12();
    test_layers();
    test_no_nv12();
    test_composed();
    DestroyWindow(hwnd);
    return test::result();
}
