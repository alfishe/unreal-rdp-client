// SPDX-License-Identifier: GPL-3.0-or-later
// What the Linux presenter draws (app/vulkan_draw.h), offscreen: pictures of
// every kind it takes (I420 in memory, B G R A) must come out as the CPU
// converts them (present/yuv_convert.h): the picture's matrix and range, the
// chroma sampled bilinearly between its samples where H.264 sites them (left
// with the even columns, centred between the rows). Both ranges, both
// matrices, desktop-like content with sharp coloured edges. Then placement:
// letterboxing, a cropped picture, several layers, scaling. Pictures on the
// device (the hardware decoders' and the GPU combiner's, Kind::Vulkan: NV12
// and B G R A images, app/vulkan_pictures.h) drawn as they are, and read
// back into memory as they were written. Any Vulkan 1.3
// device does (a software one too: llvmpipe); exits 77 where there is none.
#include "app/vulkan_draw.h"
#include "app/vulkan_pictures.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>

#include "check.h"
#include "vulkan_upload.h"
#include "present/yuv_convert.h"

using namespace urdpc;

namespace {

const vk::Device* dev = nullptr;
std::unique_ptr<VulkanDraw> drawer;
// GPUs filter exactly enough to be within rounding (0.5-0.6 seen on Intel
// and NVIDIA); llvmpipe's coarse bilinear weights between chroma samples
// make up to about 2 levels
float tolerance = 1.5f;

struct Yuv
{
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> y, u, v;  // I420, tight
    uint32_t cw() const { return (w + 1) / 2; }
    uint32_t ch() const { return (h + 1) / 2; }
};

// desktop-like: flat areas, coloured edges, a gradient, noise
Yuv test_yuv(uint32_t w, uint32_t h, uint32_t seed)
{
    Yuv p;
    p.w = w, p.h = h;
    p.y.resize(static_cast<size_t>(w) * h);
    p.u.resize(static_cast<size_t>(p.cw()) * p.ch());
    p.v.resize(p.u.size());
    uint32_t r = seed;
    auto rnd = [&] { return (r = r * 1103515245u + 12345u) >> 16; };
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            p.y[static_cast<size_t>(y) * w + x] =
                static_cast<uint8_t>(x < w / 3 ? 16 + (x * 7 + y * 3) % 220 : x < 2 * w / 3 ? (y & 4 ? 235 : 16) : rnd() & 255);
    for (uint32_t y = 0; y < p.ch(); y++)
        for (uint32_t x = 0; x < p.cw(); x++) {
            const size_t i = static_cast<size_t>(y) * p.cw() + x;
            const bool left = x < p.cw() / 2;
            p.u[i] = static_cast<uint8_t>(left ? (x * 37 + y * 11) & 255 : (y & 2 ? 40 : 220));
            p.v[i] = static_cast<uint8_t>(left ? (x * 13 + y * 29) & 255 : (x & 1 ? 200 : 60));
        }
    return p;
}

// the CPU's R'G'B' of pixel (x, y)
void reference(const Yuv& p, bool bt601, bool full, uint32_t x, uint32_t y, float rgb[3])
{
    // chroma sample i sits at luma column 2i (left), row 2j + 0.5 (centred)
    const float fx = static_cast<float>(x) / 2;
    const float fy = (static_cast<float>(y) + 0.5f) / 2 - 0.5f;
    auto sample = [&](const std::vector<uint8_t>& plane) {
        const float cx = std::clamp(fx, 0.0f, static_cast<float>(p.cw() - 1));
        const float cy = std::clamp(fy, 0.0f, static_cast<float>(p.ch() - 1));
        const uint32_t x0 = static_cast<uint32_t>(cx), y0 = static_cast<uint32_t>(cy);
        const uint32_t x1 = std::min(x0 + 1, p.cw() - 1), y1 = std::min(y0 + 1, p.ch() - 1);
        const float ax = cx - static_cast<float>(x0), ay = cy - static_cast<float>(y0);
        auto at = [&](uint32_t a, uint32_t b) { return static_cast<float>(plane[static_cast<size_t>(b) * p.cw() + a]); };
        return ((at(x0, y0) * (1 - ax) + at(x1, y0) * ax) * (1 - ay) + (at(x0, y1) * (1 - ax) + at(x1, y1) * ax) * ay) /
               255;
    };
    const YuvConvert c = YuvConvert::make(bt601, full);
    const float v[3] = {p.y[static_cast<size_t>(y) * p.w + x] / 255.0f + c.offset[0], sample(p.u) + c.offset[1],
                        sample(p.v) + c.offset[2]};
    for (int i = 0; i < 3; i++)
        rgb[i] = std::clamp(c.m[0][i] * v[0] + c.m[1][i] * v[1] + c.m[2][i] * v[2], 0.0f, 1.0f) * 255;
}

struct Frame : PlanarPicture
{
    Yuv yuv;
};

DecodedPicture i420_picture(const Yuv& p, bool bt601, bool full, uint64_t surface)
{
    static uint64_t serial = 1;
    auto f = std::make_shared<Frame>();
    f->yuv = p;
    f->plane[0] = f->yuv.y.data(), f->plane[1] = f->yuv.u.data(), f->plane[2] = f->yuv.v.data();
    f->stride[0] = static_cast<int>(p.w);
    f->stride[1] = f->stride[2] = static_cast<int>(p.cw());
    f->serial = serial++;
    DecodedPicture d;
    d.kind = DecodedPicture::Kind::I420;
    d.handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
    d.width = p.w, d.height = p.h, d.surface = surface, d.bt601 = bt601, d.full_range = full;
    return d;
}

// I420 in planes larger than the picture (tw x th, as a decoder's padded
// buffers), the rest `padding`
DecodedPicture padded_picture(const Yuv& p, bool bt601, bool full, uint32_t tw, uint32_t th, uint8_t padding = 0)
{
    Yuv big;
    big.w = tw, big.h = th;
    big.y.assign(static_cast<size_t>(tw) * th, padding);
    big.u.assign(static_cast<size_t>(big.cw()) * big.ch(), padding);
    big.v = big.u;
    for (uint32_t y = 0; y < p.h; y++)
        std::memcpy(&big.y[static_cast<size_t>(y) * tw], &p.y[static_cast<size_t>(y) * p.w], p.w);
    for (uint32_t y = 0; y < p.ch(); y++) {
        std::memcpy(&big.u[static_cast<size_t>(y) * big.cw()], &p.u[static_cast<size_t>(y) * p.cw()], p.cw());
        std::memcpy(&big.v[static_cast<size_t>(y) * big.cw()], &p.v[static_cast<size_t>(y) * p.cw()], p.cw());
    }
    static uint64_t surface = 1000;
    return i420_picture(big, bt601, full, surface++);
}

void upload(vk::Picture& pic, int plane, const std::vector<uint8_t>& bytes, uint32_t w, uint32_t h)
{
    vktest::upload(*dev, pic, plane, bytes, w, h);
}

std::shared_ptr<vk::PicturePool> bgra_pool;

// p in a device picture of tw x th (NV12, as a decoder's), the rest `padding`
DecodedPicture vulkan_picture(const Yuv& p, bool bt601, bool full, uint32_t tw, uint32_t th, uint8_t padding)
{
    static std::map<uint64_t, std::shared_ptr<vk::PicturePool>> pools;
    static uint64_t surface = 5000;
    DecodedPicture like;
    like.surface = surface++, like.full_range = full, like.bt601 = bt601;
    const uint8_t* const planes[3] = {p.y.data(), p.u.data(), p.v.data()};
    return vktest::nv12_on_device(*dev, pools, planes, p.w, p.h, tw, th, padding, like);
}

struct Rgb : RgbPicture
{
    std::vector<uint8_t> bytes;
};

DecodedPicture rgb_picture(uint32_t w, uint32_t h, std::vector<uint8_t>* bgra)
{
    auto f = std::make_shared<Rgb>();
    f->bytes.resize(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < f->bytes.size(); i++)
        f->bytes[i] = static_cast<uint8_t>(i * 97 % 251);
    *bgra = f->bytes;
    f->data = f->bytes.data();
    f->stride = static_cast<int>(w * 4);
    f->serial = 1;
    DecodedPicture d;
    d.kind = DecodedPicture::Kind::Rgb;
    d.handle = std::static_pointer_cast<void>(std::static_pointer_cast<RgbPicture>(f));
    d.width = w, d.height = h, d.surface = 99;
    return d;
}

// B G R A pixels of a w x h draw
struct Image
{
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    const uint8_t* at(uint32_t x, uint32_t y) const { return &px[(static_cast<size_t>(y) * w + x) * 4]; }
};

Image render(const std::vector<Layer>& layers, uint32_t w, uint32_t h, const Viewport& vp)
{
    Image img;
    img.w = w, img.h = h;
    CHECK(drawer->draw_to_memory(w, h, layers, vp, &img.px));
    img.px.resize(static_cast<size_t>(w) * h * 4);
    return img;
}

Layer layer(const DecodedPicture& p, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    Layer l;
    l.picture = p;
    // the part shown: all of a picture; of a padded one the size it is drawn
    // at (1:1 where it is used)
    l.src_width = std::min(p.width, w), l.src_height = std::min(p.height, h);
    l.x = x, l.y = y, l.width = w, l.height = h;
    return l;
}

// the largest difference from the reference over a picture drawn 1:1 at (ox, oy)
float worst(const Image& img, const Yuv& p, bool bt601, bool full, uint32_t ox = 0, uint32_t oy = 0)
{
    float d = 0;
    for (uint32_t y = 0; y < p.h; y++)
        for (uint32_t x = 0; x < p.w; x++) {
            float want[3];
            reference(p, bt601, full, x, y, want);
            const uint8_t* got = img.at(ox + x, oy + y);  // B G R
            for (int i = 0; i < 3; i++)
                d = std::max(d, std::fabs(static_cast<float>(got[2 - i]) - want[i]));
            if (got[3] != 255)
                d = 999;
        }
    return d;
}

void test_conversion()
{
    const Yuv p = test_yuv(70, 46, 7);
    for (const bool bt601 : {false, true})
        for (const bool full : {false, true}) {
            const Viewport vp = Viewport::fit(p.w, p.h, p.w, p.h, false);
            const Image a = render({layer(i420_picture(p, bt601, full, 1), 0, 0, p.w, p.h)}, p.w, p.h, vp);
            const Image b = render({layer(padded_picture(p, bt601, full, 80, 50, 255), 0, 0, p.w, p.h)}, p.w, p.h, vp);
            const float da = worst(a, p, bt601, full), db = worst(b, p, bt601, full);
            std::printf("%s %s range: I420 %.2f, padded %.2f from the reference\n", bt601 ? "BT.601" : "BT.709",
                        full ? "full" : "limited", da, db);
            CHECK(da <= tolerance && db <= tolerance);
        }
    // B G R A as it is
    std::vector<uint8_t> want;
    const DecodedPicture r = rgb_picture(33, 21, &want);
    const Image img = render({layer(r, 0, 0, 33, 21)}, 33, 21, Viewport::fit(33, 21, 33, 21, false));
    bool same = true;
    for (size_t i = 0; i < want.size(); i += 4)
        same = same && img.px[i] == want[i] && img.px[i + 1] == want[i + 1] && img.px[i + 2] == want[i + 2] &&
               img.px[i + 3] == 255;
    CHECK(same);
}

void test_placement()
{
    const Yuv p = test_yuv(32, 24, 3);
    // letterboxed: a 32x24 desktop in 64x64 is scaled 2x, bars above and below
    const Viewport vp = Viewport::fit(32, 24, 64, 64, false);
    const Image img = render({layer(i420_picture(p, false, true, 2), 0, 0, 32, 24)}, 64, 64, vp);
    for (uint32_t y : {0u, 7u, 56u, 63u})
        for (uint32_t x : {0u, 31u, 63u})
            CHECK(img.at(x, y)[0] == 0 && img.at(x, y)[1] == 0 && img.at(x, y)[2] == 0 && img.at(x, y)[3] == 255);
    // the scaled picture: output (33, 10) samples the source at (16.75, 1.25),
    // inside a dark stripe (rows 0..3 of the middle third): near pixel (16, 1)
    float want[3];
    reference(p, false, true, 16, 1, want);
    CHECK(std::fabs(img.at(33, 10)[1] - want[1]) <= 40);
    // and (33, 18) samples (16.75, 5.25), a bright stripe (rows 4..7)
    reference(p, false, true, 16, 5, want);
    CHECK(std::fabs(img.at(33, 18)[1] - want[1]) <= 40);
    // a cropped picture (shown 40x30 of an 80x50 texture) at (5, 7) among other layers, 1:1
    const Yuv q = test_yuv(40, 30, 11);
    Layer cropped = layer(padded_picture(q, true, false, 80, 50, 255), 5, 7, 40, 30);
    std::vector<uint8_t> bgra;
    const Layer below = layer(rgb_picture(64, 48, &bgra), 0, 0, 64, 48);
    const Image two = render({below, cropped}, 64, 48, Viewport::fit(64, 48, 64, 48, false));
    CHECK(worst(two, q, true, false, 5, 7) <= tolerance);
    // around it the layer below
    CHECK(two.at(2, 2)[0] == bgra[(2 * 64 + 2) * 4] && two.at(50, 40)[1] == bgra[(40 * 64 + 50) * 4 + 1]);
    // the planes are wider than the picture: only the picture is shown
    // (src_width over the texture's width), nothing of the padding
    CHECK(two.at(46, 20)[0] == bgra[(20 * 64 + 46) * 4]);
    // stretched: all of the target, no bars
    const Image s = render({layer(i420_picture(p, false, true, 2), 0, 0, 32, 24)}, 64, 30,
                           Viewport::fit(32, 24, 64, 30, true));
    CHECK(s.at(0, 0)[3] == 255 && !(s.at(63, 29)[0] == 0 && s.at(63, 29)[1] == 0 && s.at(63, 29)[2] == 0));
    // a kind it does not take: left out, counted
    const uint64_t skipped = drawer->skipped();
    DecodedPicture odd;
    odd.kind = DecodedPicture::Kind::CVPixelBuffer;
    odd.handle = std::make_shared<int>(1);
    odd.width = odd.height = 4;
    render({layer(odd, 0, 0, 4, 4)}, 8, 8, Viewport::fit(4, 4, 8, 8, false));
    CHECK_EQ(drawer->skipped(), skipped + 1);
}

// a picture scaled up, at a layer position in a letterboxed viewport: just
// its rectangle, and the texture's padding beyond the picture (the decoder's
// textures are larger) never blends into its edges
void test_scaled_layer()
{
    Yuv flat;
    flat.w = flat.h = 16;
    flat.y.assign(256, 100);
    flat.u.assign(64, 90);
    flat.v.assign(64, 170);
    // desktop 64x48 in 160x96: 2x, bars of 16 left and right
    const Viewport vp = Viewport::fit(64, 48, 160, 96, false);
    const Image img = render({layer(padded_picture(flat, false, false, 32, 32, 255), 8, 8, 16, 16)}, 160, 96, vp);
    float want[3];
    reference(flat, false, false, 0, 0, want);
    float d = 0;
    for (uint32_t y = 16; y < 48; y++)
        for (uint32_t x = 32; x < 64; x++)
            for (int i = 0; i < 3; i++)
                d = std::max(d, std::fabs(static_cast<float>(img.at(x, y)[2 - i]) - want[i]));
    std::printf("scaled layer: %.2f from the flat colour\n", d);
    CHECK(d <= tolerance);
    // outside its rectangle nothing of it
    for (const auto& [x, y] : {std::pair{30u, 20u}, {65u, 20u}, {40u, 14u}, {40u, 49u}})
        CHECK(img.at(x, y)[1] == 0);
}

// surfaces mapped to targets of another size (MAP_SURFACE_TO_SCALED_OUTPUT):
// each picture over just its target, whichever axis grows or shrinks, all of
// it and nothing of the texture's padding; targets side by side leave no gap
void test_scaled_target()
{
    // four flat quarters, each its own luma and chroma
    Yuv q;
    q.w = 40, q.h = 24;
    q.y.resize(static_cast<size_t>(q.w) * q.h);
    q.u.resize(static_cast<size_t>(q.cw()) * q.ch());
    q.v.resize(q.u.size());
    for (uint32_t y = 0; y < q.h; y++)
        for (uint32_t x = 0; x < q.w; x++)
            q.y[static_cast<size_t>(y) * q.w + x] = static_cast<uint8_t>(80 + 40 * (x >= 20) + 60 * (y >= 12));
    for (uint32_t y = 0; y < q.ch(); y++)
        for (uint32_t x = 0; x < q.cw(); x++) {
            q.u[static_cast<size_t>(y) * q.cw() + x] = static_cast<uint8_t>(x >= 10 ? 150 : 110);
            q.v[static_cast<size_t>(y) * q.cw() + x] = static_cast<uint8_t>(y >= 6 ? 150 : 110);
        }
    struct Target
    {
        int32_t x, y;
        uint32_t w, h;
    };
    const uint32_t W = 200, H = 120;
    // larger, smaller, wider but lower
    for (const Target t : {Target{10, 5, 160, 96}, Target{31, 17, 20, 12}, Target{0, 100, 200, 12}}) {
        Layer l = layer(padded_picture(q, false, false, 64, 48, 255), t.x, t.y, t.w, t.h);
        l.src_width = q.w, l.src_height = q.h;
        const Image img = render({l}, W, H, Viewport::fit(W, H, W, H, false));
        // each quarter's colour at its middle and at the target's corners
        float d = 0;
        for (int i = 0; i < 4; i++) {
            const bool right = i & 1, low = i & 2;
            float want[3];
            reference(q, false, false, right ? 39 : 0, low ? 23 : 0, want);
            const uint32_t x0 = static_cast<uint32_t>(t.x), y0 = static_cast<uint32_t>(t.y);
            for (const auto& [x, y] : {std::pair{x0 + (right ? t.w * 3 / 4 : t.w / 4), y0 + (low ? t.h * 3 / 4 : t.h / 4)},
                                       {x0 + (right ? t.w - 1 : 0), y0 + (low ? t.h - 1 : 0)}})
                for (int c = 0; c < 3; c++)
                    d = std::max(d, std::fabs(static_cast<float>(img.at(x, y)[2 - c]) - want[c]));
        }
        // black everywhere else, the picture everywhere on the target
        size_t outside = 0, missing = 0;
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) {
                const auto sx = static_cast<int32_t>(x), sy = static_cast<int32_t>(y);
                const bool in = sx >= t.x && sy >= t.y && sx < t.x + static_cast<int32_t>(t.w) &&
                                sy < t.y + static_cast<int32_t>(t.h);
                const uint8_t* p = img.at(x, y);
                const bool lit = p[0] || p[1] || p[2];
                outside += !in && lit;
                missing += in && !lit;
            }
        std::printf("scaled target %ux%u: %.2f from the quarters, %zu pixels outside, %zu missing\n", t.w, t.h, d,
                    outside, missing);
        CHECK(d <= tolerance && outside == 0 && missing == 0);
    }
    // two halves of a desktop, each scaled 2.5 times, in a window that does
    // not divide evenly: no line between them
    Yuv flat = q;
    std::fill(flat.y.begin(), flat.y.end(), uint8_t{120});
    std::fill(flat.u.begin(), flat.u.end(), uint8_t{100});
    std::fill(flat.v.begin(), flat.v.end(), uint8_t{160});
    Layer a = layer(padded_picture(flat, false, false, 64, 48, 255), 0, 0, 100, 60);
    a.src_width = q.w, a.src_height = q.h;
    Layer b = a;
    b.x = 100;
    const Image two = render({a, b}, 333, 100, Viewport::fit(200, 60, 333, 100, true));
    float want[3], d = 0;
    reference(flat, false, false, 0, 0, want);
    for (uint32_t y = 0; y < 100; y++)
        for (uint32_t x = 0; x < 333; x++)
            for (int c = 0; c < 3; c++)
                d = std::max(d, std::fabs(static_cast<float>(two.at(x, y)[2 - c]) - want[c]));
    std::printf("scaled targets side by side: %.2f from the flat colour\n", d);
    CHECK(d <= tolerance);
}

// how a picture is enlarged (present/scale_filter.h): each output pixel is
// what the rule reads, on a grey picture whose pixels all differ from their
// neighbours; in colour the nearest pixel has exactly its colour at 1:1
void test_filters()
{
    Yuv g = test_yuv(32, 24, 3);
    for (uint32_t y = 0; y < g.h; y++)
        for (uint32_t x = 0; x < g.w; x++)
            g.y[static_cast<size_t>(y) * g.w + x] = static_cast<uint8_t>((x + y) % 2 ? 230 - 3 * x : 20 + 4 * y);
    std::fill(g.u.begin(), g.u.end(), uint8_t{128});
    std::fill(g.v.begin(), g.v.end(), uint8_t{128});
    struct Size
    {
        uint32_t w, h;
    };
    for (const ScaleFilter f : {ScaleFilter::Linear, ScaleFilter::Nearest, ScaleFilter::Sharp})
        for (const Size t : {Size{96, 72}, Size{80, 60}, Size{87, 24}, Size{48, 36}}) {  // 3, 2.5, one axis, 1.5
            Layer l = layer(padded_picture(g, false, true, 64, 48, 255), 4, 6, t.w, t.h);
            l.src_width = g.w, l.src_height = g.h, l.filter = f;
            const Image img = render({l}, 110, 90, Viewport::fit(110, 90, 110, 90, false));
            const float sx = static_cast<float>(t.w) / 32, sy = static_cast<float>(t.h) / 24;
            auto luma = [&](float px, float py) {  // linear, at pixel coordinates
                px = std::clamp(px - 0.5f, 0.0f, 31.0f), py = std::clamp(py - 0.5f, 0.0f, 23.0f);
                const auto x0 = static_cast<uint32_t>(px), y0 = static_cast<uint32_t>(py);
                const uint32_t x1 = std::min(x0 + 1, 31u), y1 = std::min(y0 + 1, 23u);
                const float ax = px - static_cast<float>(x0), ay = py - static_cast<float>(y0);
                auto v = [&](uint32_t a, uint32_t b) { return static_cast<float>(g.y[b * 32 + a]); };
                return (v(x0, y0) * (1 - ax) + v(x1, y0) * ax) * (1 - ay) + (v(x0, y1) * (1 - ax) + v(x1, y1) * ax) * ay;
            };
            float d = 0;
            for (uint32_t y = 0; y < t.h; y++)
                for (uint32_t x = 0; x < t.w; x++) {
                    const float want = luma(filter_position((static_cast<float>(x) + 0.5f) / sx, filter_steepness(f, sx)),
                                            filter_position((static_cast<float>(y) + 0.5f) / sy, filter_steepness(f, sy)));
                    d = std::max(d, std::fabs(static_cast<float>(img.at(4 + x, 6 + y)[1]) - want));
                }
            std::printf("filter %d at %ux%u: %.2f from the rule\n", static_cast<int>(f), t.w, t.h, d);
            // the samplers' 8 bits between two pixels: up to 210 / 256 more an axis
            CHECK(d <= tolerance + (f == ScaleFilter::Nearest ? 0.0f : 2.0f));
        }
    const Yuv c = test_yuv(32, 24, 5);
    for (const Size t : {Size{96, 72}, Size{80, 60}, Size{48, 36}}) {
        Layer l = layer(padded_picture(c, true, false, 64, 48, 255), 0, 0, t.w, t.h);
        l.src_width = c.w, l.src_height = c.h, l.filter = ScaleFilter::Nearest;
        const Image img = render({l}, t.w, t.h, Viewport::fit(t.w, t.h, t.w, t.h, false));
        float d = 0;
        for (uint32_t y = 0; y < t.h; y++)
            for (uint32_t x = 0; x < t.w; x++) {
                float want[3];
                reference(c, true, false, (2 * x + 1) * 32 / (2 * t.w), (2 * y + 1) * 24 / (2 * t.h), want);
                for (int i = 0; i < 3; i++)
                    d = std::max(d, std::fabs(static_cast<float>(img.at(x, y)[2 - i]) - want[i]));
            }
        std::printf("nearest in colour at %ux%u: %.2f from the picture's own pixels\n", t.w, t.h, d);
        CHECK(d <= tolerance);
    }
}

// a picture in memory shown again is not loaded again; a new one is
void test_reload()
{
    const Yuv a = test_yuv(16, 16, 1), b = test_yuv(16, 16, 2);
    const Viewport vp = Viewport::fit(16, 16, 16, 16, false);
    const DecodedPicture pa = i420_picture(a, false, true, 5);
    CHECK(worst(render({layer(pa, 0, 0, 16, 16)}, 16, 16, vp), a, false, true) <= tolerance);
    CHECK(worst(render({layer(pa, 0, 0, 16, 16)}, 16, 16, vp), a, false, true) <= tolerance);
    // the same surface, the next picture
    CHECK(worst(render({layer(i420_picture(b, false, true, 5), 0, 0, 16, 16)}, 16, 16, vp), b, false, true) <= tolerance);
}

// what the draws load pictures through, from "... staging N KB"
size_t staging_kb()
{
    const std::string s = drawer->stats_text();
    const size_t at = s.find("staging ");
    return at == std::string::npos ? 9999 : std::stoul(s.substr(at + 8));
}

// Pictures in memory are loaded through one buffer: several in a frame each
// at its own place (also in the frame that makes the buffer grow), the next
// frames' at the same place again; after large pictures it gets small again.
void test_one_staging()
{
    const uint32_t n = 64;
    std::vector<Yuv> src;
    for (uint32_t i = 0; i < 8; i++)
        src.push_back(test_yuv(n, n, 20 + i));
    const Viewport vp = Viewport::fit(n, n, n, n, false);
    for (int round = 0; round < 3; round++) {
        std::vector<DecodedPicture> pics;
        for (uint32_t i = 0; i < 4; i++)
            pics.push_back(i420_picture(src[(i + static_cast<uint32_t>(round)) % 8], false, true, 700 + i));
        // all four loaded by one frame, one on top at a time
        for (size_t top = 0; top < 4; top++) {
            std::vector<Layer> ls;
            for (size_t k = 1; k <= 4; k++)
                ls.push_back(layer(pics[(top + k) % 4], 0, 0, n, n));
            CHECK(worst(render(ls, n, n, vp), src[(top + static_cast<size_t>(round)) % 8], false, true) <= tolerance);
        }
    }
    // four pictures of 6 KB a frame, 12 loads: one frame's worth
    std::printf("staging after 4 pictures a frame, 3 times: %zu KB\n", staging_kb());
    CHECK(staging_kb() <= 4 * 6 + 4);
    const Yuv big = test_yuv(512, 512, 9);
    render({layer(i420_picture(big, false, true, 710), 0, 0, n, n)}, n, n, vp);
    CHECK(staging_kb() >= 384);
    for (uint32_t i = 0; i < 70; i++) {
        const Yuv& y = src[i % 8];
        CHECK(worst(render({layer(i420_picture(y, false, true, 700), 0, 0, n, n)}, n, n, vp), y, false, true) <= tolerance);
    }
    std::printf("staging 70 draws after a large one: %zu KB\n", staging_kb());
    CHECK(staging_kb() <= 28);
}

}  // namespace

// the decoders' NV12 and the combiner's B G R A on the device: drawn as
// the same pictures in memory are, read back as written
// The decoders' and the combiner's work never waits behind a present: where
// the queue family has a second queue it goes there, so a held presenter queue
// (vkQueuePresentKHR under queue_mx blocks for up to a refresh, far longer
// presenting to an X server on another GPU) must not stall it.
void test_work_queue()
{
    CHECK(dev->work_queue != VK_NULL_HANDLE);
    if (!dev->separate_work) {
        std::printf("  work queue: the presenter's (family has one queue)\n");
        CHECK(dev->work_queue == dev->queue);
        return;
    }
    CHECK(dev->work_queue != dev->queue);
    std::atomic<int> done{0};
    std::thread t;
    {
        std::lock_guard held(dev->queue_mx);
        t = std::thread([&] {
            vk::OneShot shot(*dev);
            done = shot.run([](VkCommandBuffer) {}) ? 1 : 2;
        });
        for (int i = 0; i < 200 && !done; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::printf("  work queue: separate, ran while the present queue was held: %s\n",
                    done == 1 ? "yes" : "no");
        CHECK(done == 1);
    }
    t.join();
}

// GPU work that never ends (waiting for an event the host sets only
// afterwards, as a hung device would hold it) fails the one-shot run within
// its deadline, and every run after it, instead of waiting for good
void test_one_shot_deadline()
{
    VkEventCreateInfo ec{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    VkEvent ev = VK_NULL_HANDLE;
    CHECK(dev->vkCreateEvent(dev->dev, &ec, nullptr, &ev) == VK_SUCCESS);
    if (!ev)
        return;
    auto shot = std::make_unique<vk::OneShot>(*dev);
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = shot->run([&](VkCommandBuffer cmd) {
        dev->vkCmdWaitEvents(cmd, 1, &ev, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, nullptr,
                             0, nullptr, 0, nullptr);
    });
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    std::printf("  one-shot work that never ends: %s after %d ms\n", ok ? "done" : "failed",
                static_cast<int>(ms.count()));
    CHECK(!ok && shot->stuck());
    CHECK(ms.count() < 6000);
    CHECK(!shot->run([](VkCommandBuffer) {}));  // stuck for good
    // the GPU let go, then everything freed
    dev->vkSetEvent(dev->dev, ev);
    dev->vkDeviceWaitIdle(dev->dev);
    dev->vkDestroyEvent(dev->dev, ev, nullptr);
    shot.reset();
    vk::OneShot fresh(*dev);
    CHECK(fresh.run([](VkCommandBuffer) {}));
}

// a frame's work that never ends (it waits for an event no one sets): the
// draw waits up to the deadline, then is stuck (nothing drawn again);
// vk::queue_done (vkQueueWaitIdle with the deadline) gives up the same, and
// says done once the GPU let go
void test_draw_deadline()
{
    VkEventCreateInfo ec{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    VkEvent ev = VK_NULL_HANDLE;
    CHECK(dev->vkCreateEvent(dev->dev, &ec, nullptr, &ev) == VK_SUCCESS);
    if (!ev)
        return;
    std::string err;
    auto draw = VulkanDraw::make(*dev, VK_FORMAT_B8G8R8A8_UNORM, &err);
    CHECK(draw != nullptr);
    if (!draw)
        return;
    VkCommandBuffer cmd = draw->begin();
    CHECK(cmd != VK_NULL_HANDLE);
    dev->vkCmdWaitEvents(cmd, 1, &ev, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, nullptr, 0,
                         nullptr, 0, nullptr);
    CHECK(draw->submit(VK_NULL_HANDLE, VK_NULL_HANDLE));
    auto t0 = std::chrono::steady_clock::now();
    const bool idle = vk::queue_done(*dev);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    std::printf("  queue with work that never ends: %s after %d ms\n", idle ? "done" : "given up",
                static_cast<int>(ms.count()));
    CHECK(!idle && ms.count() < 6000);
    t0 = std::chrono::steady_clock::now();
    draw->finish();
    ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    std::printf("  frame that never ends: %s after %d ms\n", draw->stuck() ? "stuck" : "done",
                static_cast<int>(ms.count()));
    CHECK(draw->stuck() && ms.count() < 6000);
    CHECK(draw->begin() == VK_NULL_HANDLE);  // stuck for good
    std::vector<uint8_t> bgra;
    CHECK(!draw->draw_to_memory(8, 8, {}, Viewport::fit(8, 8, 8, 8, false), &bgra));
    // the GPU let go: the queue done; the draw left as it is
    dev->vkSetEvent(dev->dev, ev);
    CHECK(vk::queue_done(*dev));
    dev->vkDestroyEvent(dev->dev, ev, nullptr);
    draw.reset();
    auto fresh = VulkanDraw::make(*dev, VK_FORMAT_B8G8R8A8_UNORM, &err);
    CHECK(fresh && fresh->draw_to_memory(8, 8, {}, Viewport::fit(8, 8, 8, 8, false), &bgra));
}

void test_vulkan_pictures()
{
    bgra_pool = std::make_shared<vk::PicturePool>(*dev, vk::Picture::Format::Bgra, false);
    for (bool full : {false, true})
        for (bool bt601 : {false, true}) {
            const Yuv p = test_yuv(53, 37, full * 2 + bt601);
            const Viewport vp = Viewport::fit(p.w, p.h, p.w, p.h, false);
            const DecodedPicture v = vulkan_picture(p, bt601, full, 64, 48, 255);
            const float e = worst(render({layer(v, 0, 0, p.w, p.h)}, p.w, p.h, vp), p, bt601, full);
            std::printf("  device NV12 full %d bt601 %d: worst %.2f\n", full, bt601, e);
            CHECK(e <= tolerance);
            // read back: the picture's I420, tight
            const DecodedPicture m = vk::in_memory(v);
            const PlanarPicture* pp = m.planar();
            CHECK(m.kind == DecodedPicture::Kind::I420 && pp && m.width == p.w && m.height == p.h);
            bool same = pp != nullptr;
            for (uint32_t y = 0; same && y < p.h; y++)
                same = std::memcmp(pp->plane[0] + static_cast<size_t>(y) * pp->stride[0],
                                   &p.y[static_cast<size_t>(y) * p.w], p.w) == 0;
            for (uint32_t y = 0; same && y < p.ch(); y++)
                same = std::memcmp(pp->plane[1] + static_cast<size_t>(y) * pp->stride[1],
                                   &p.u[static_cast<size_t>(y) * p.cw()], p.cw()) == 0 &&
                       std::memcmp(pp->plane[2] + static_cast<size_t>(y) * pp->stride[2],
                                   &p.v[static_cast<size_t>(y) * p.cw()], p.cw()) == 0;
            CHECK(same);
        }
    // B G R A: drawn as the same bytes in memory, read back as they are
    std::vector<uint8_t> bgra;
    const DecodedPicture r = rgb_picture(33, 21, &bgra);
    std::shared_ptr<vk::Picture> pic = bgra_pool->take(40, 24);
    CHECK(pic != nullptr);
    if (!pic)
        return;
    vk::Picture* const first = pic.get();
    {
        std::vector<uint8_t> padded(static_cast<size_t>(40) * 24 * 4, 255);
        for (uint32_t y = 0; y < 21; y++)
            std::memcpy(&padded[static_cast<size_t>(y) * 40 * 4], &bgra[static_cast<size_t>(y) * 33 * 4], 33 * 4);
        upload(*pic, 0, padded, 40, 24);
        const DecodedPicture v = vk::decoded(pic, 33, 21, 6000, true, false);
        const Viewport vp = Viewport::fit(33, 21, 33, 21, false);
        const Image a = render({layer(r, 0, 0, 33, 21)}, 33, 21, vp);
        const Image b = render({layer(v, 0, 0, 33, 21)}, 33, 21, vp);
        CHECK(a.px == b.px);
        const DecodedPicture m = vk::in_memory(v);
        const RgbPicture* rp = m.rgb();
        CHECK(m.kind == DecodedPicture::Kind::Rgb && rp && rp->stride == 33 * 4 &&
              std::memcmp(rp->data, bgra.data(), bgra.size()) == 0);
    }
    // a picture back in its pool (once the drawer's frame that showed it is
    // done) is handed out again
    pic.reset();
    render({layer(r, 0, 0, 33, 21)}, 33, 21, Viewport::fit(33, 21, 33, 21, false));
    std::shared_ptr<vk::Picture> again = bgra_pool->take(40, 24);
    CHECK(again.get() == first);
}

// A pool given back a burst of pictures (many held at once) keeps a few,
// not all of them for ever
void test_pool_keeps_few()
{
    auto pool = std::make_shared<vk::PicturePool>(*dev, vk::Picture::Format::Bgra, false);
    {
        std::vector<std::shared_ptr<vk::Picture>> burst;
        for (int i = 0; i < 12; i++)
            burst.push_back(pool->take(64, 32));
        CHECK(burst.back() != nullptr);
    }
    std::printf("pictures kept after a burst of 12: %zu\n", pool->free_count());
    CHECK(pool->free_count() <= 4);
}

int main()
{
    std::string err;
    if (!vk::instance({}, &err) || !(dev = vk::device(VK_NULL_HANDLE, &err))) {
        std::printf("%s: skipped\n", err.c_str());
        return 77;
    }
    drawer = VulkanDraw::make(*dev, VK_FORMAT_B8G8R8A8_UNORM, &err);
    CHECK(drawer != nullptr);
    if (!drawer) {
        std::printf("%s\n", err.c_str());
        return test::result();
    }
    std::printf("%s\n", dev->name.c_str());
    if (dev->software)
        tolerance = 2.5f;
    test_conversion();
    test_placement();
    test_scaled_layer();
    test_scaled_target();
    test_filters();
    test_reload();
    test_one_staging();
    test_vulkan_pictures();
    test_pool_keeps_few();
    test_work_queue();
    test_one_shot_deadline();
    test_draw_deadline();
    drawer.reset();
    bgra_pool.reset();
    return test::result();
}
