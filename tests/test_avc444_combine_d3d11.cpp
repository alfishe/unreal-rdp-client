// SPDX-License-Identifier: GPL-3.0-or-later
// Windows' AVC444 combine (app/avc444_combiner_d3d11.cpp) on the real
// streams of tests/data/avc444, views of every kind it takes:
//
// - the hardware decoder's (D3D11VA) on the GPU, as the D3D11 presenter has
//   them; the software decoder's put into NV12 textures larger than the
//   views (as the hardware decoder's may be: the bounds are the views'); and
//   the software decoder's in memory, which go to the CPU combiner;
// - each picture is the CPU reference's (codec/avc444.h combine, then
//   present/yuv_convert.h) within one step of rounding, for both versions,
//   with and without the reverse filter; blocks whose chroma is not fresh
//   show the main view alone, and so do samples the auxiliary view does not
//   have; AVC444 brings back the chroma detail AVC420 loses;
// - an output still held is not written again; outputs of two sizes in
//   turns are reused; URDPC_NO_D3D11_COMBINER gives the CPU one.
// Exits 77 where there is no hardware D3D11 device.
#include "app/d3d11_device.h"  // windows.h first

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "app/avc444_combiner.h"
#include "app/video_decoder.h"
#include "avc444_pattern.h"
#include "check.h"
#include "codec/h264.h"
#include "decoder_compare.h"
#include "present/yuv_convert.h"

using namespace urdpc;
using d3d11::ComPtr;

namespace {

constexpr uint32_t kW = 320, kH = 240;
const d3d11::Device* dev = nullptr;

Bytes avc444_file(const std::string& name)
{
    return dectest::read_file("avc444/" + name);
}

struct Yuv420
{
    std::vector<uint8_t> p[3];
    bool full = false;
    ConstPlanes planes() const
    {
        ConstPlanes c;
        for (int i = 0; i < 3; i++)
            c.p[i] = p[i].data(), c.stride[i] = static_cast<int>(i == 0 ? kW : kW / 2);
        return c;
    }
};

Yuv420 read_yuv(const DecodedPicture& d)
{
    Yuv420 r;
    r.full = d.full_range;
    const DecodedPicture m = d3d11::in_memory(d);
    const PlanarPicture* pp = m.planar();
    CHECK(pp != nullptr);
    for (int i = 0; i < 3; i++) {
        const uint32_t w = i ? kW / 2 : kW, h = i ? kH / 2 : kH;
        r.p[i].resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; pp && y < h; y++)
            std::memcpy(&r.p[i][static_cast<size_t>(y) * w], pp->plane[i] + static_cast<size_t>(y) * pp->stride[i], w);
    }
    return r;
}

// R'G'B' of a combined picture (on the GPU or in memory)
std::vector<uint8_t> read_rgb(const DecodedPicture& d)
{
    std::vector<uint8_t> rgb(kW * kH * 3);
    const DecodedPicture m = d3d11::in_memory(d);
    const RgbPicture* p = m.rgb();
    CHECK(p != nullptr);
    for (uint32_t y = 0; p && y < kH; y++)
        for (uint32_t x = 0; x < kW; x++)
            for (int c = 0; c < 3; c++)
                rgb[(y * kW + x) * 3 + c] = p->data[static_cast<size_t>(y) * p->stride + x * 4 + 2 - c];  // B G R A
    return rgb;
}

// an I420 picture as an NV12 texture of the shared device, `pad` larger each
// way (the padding bright: read where it must not be, it shows)
DecodedPicture to_gpu(const DecodedPicture& d, uint32_t pad)
{
    const Yuv420 y = read_yuv(d);
    const uint32_t tw = kW + pad, th = kH + pad;
    std::vector<uint8_t> data(static_cast<size_t>(tw) * th * 3 / 2, 250);
    for (uint32_t r = 0; r < kH; r++)
        std::memcpy(&data[static_cast<size_t>(r) * tw], &y.p[0][r * kW], kW);
    for (uint32_t r = 0; r < kH / 2; r++)
        for (uint32_t x = 0; x < kW / 2; x++) {
            data[static_cast<size_t>(th + r) * tw + 2 * x] = y.p[1][r * kW / 2 + x];
            data[static_cast<size_t>(th + r) * tw + 2 * x + 1] = y.p[2][r * kW / 2 + x];
        }
    auto pic = std::make_shared<d3d11::Picture>();
    pic->format = DXGI_FORMAT_NV12;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = tw, td.Height = th, td.MipLevels = 1, td.ArraySize = 1, td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{data.data(), tw, 0};
    CHECK(SUCCEEDED(dev->dev->CreateTexture2D(&td, &init, &pic->texture)));
    DecodedPicture g = d;
    g.kind = DecodedPicture::Kind::D3D11;
    g.handle = std::static_pointer_cast<void>(pic);
    return g;
}

std::vector<uint8_t> reference(Avc444Version v, const Yuv420& m, const Yuv420& a, const ChromaMask& mask, bool filter)
{
    std::vector<uint8_t> p444[3];
    Planes d;
    for (int i = 0; i < 3; i++) {
        p444[i].resize(kW * kH);
        d.p[i] = p444[i].data(), d.stride[i] = static_cast<int>(kW);
    }
    avc444_combine(v, m.planes(), a.planes(), kW, kH, filter, d);
    const YuvConvert c = YuvConvert::make(false, m.full);
    std::vector<uint8_t> rgb(kW * kH * 3);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) {
            const bool fresh = mask.fresh[(y / 16) * mask.cols + x / 16] != 0;
            const size_t i = y * kW + x, ci = (y / 2) * (kW / 2) + x / 2;
            const uint8_t u = fresh ? p444[1][i] : m.p[1][ci];
            const uint8_t vv = fresh ? p444[2][i] : m.p[2][ci];
            c.to_rgb(p444[0][i], u, vv, &rgb[i * 3]);
        }
    return rgb;
}

double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    double se = 0;
    for (size_t i = 0; i < a.size(); i++)
        se += (a[i] - b[i]) * (a[i] - b[i]);
    return se == 0 ? 99 : 10 * std::log10(255.0 * 255.0 * static_cast<double>(a.size()) / se);
}

std::vector<uint8_t> source_rgb(uint32_t f)
{
    std::vector<uint8_t> rgb(kW * kH * 3);
    const YuvConvert c = YuvConvert::make(false, true);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) {
            uint8_t yuv[3];
            avc444_pattern_yuv(x, y, f, yuv);
            c.to_rgb(yuv[0], yuv[1], yuv[2], &rgb[(y * kW + x) * 3]);
        }
    return rgb;
}

enum class Views
{
    Hardware,  // D3D11VA, on the GPU
    Uploaded,  // the software decoder's, in padded NV12 textures
    Memory,    // the software decoder's I420
};

struct Result
{
    double psnr444 = 0, psnr420 = 0;
};

Result run(Avc444Combiner& comb, Views views, const char* name, Avc444Version v)
{
    Result res;
    const auto main_aus = split_access_units(avc444_file("main.h264"));
    const auto aux_aus = split_access_units(avc444_file(v == Avc444Version::V1 ? "aux_v1.h264" : "aux_v2.h264"));
    CHECK_EQ(main_aus.size(), size_t{12});
    CHECK_EQ(aux_aus.size(), size_t{12});
    std::string err;
    d3d11::set_gpu_pictures(views == Views::Hardware);
    const DecoderChoice choice = views == Views::Hardware ? DecoderChoice::Hardware : DecoderChoice::Software;
    auto dm = make_video_decoder(choice, VideoRange::Auto, &err);
    auto da = make_video_decoder(choice, VideoRange::Auto, &err);
    d3d11::set_gpu_pictures(false);
    CHECK(dm && da);
    if (!dm || !da)
        return res;
    ChromaMask all, none, half;
    all.resize(kW, kH);
    none.resize(kW, kH);
    half.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    half.set(0, 0, kW / 2 + 8, kH, true);
    const DecodedPicture::Kind want_in = views == Views::Memory ? DecodedPicture::Kind::I420 : DecodedPicture::Kind::D3D11;
    const DecodedPicture::Kind want_out = views == Views::Memory ? DecodedPicture::Kind::Rgb : DecodedPicture::Kind::D3D11;
    int wrong = 0, worst = 0;
    double p444 = 0, p420 = 0;
    for (size_t f = 0; f < main_aus.size(); f++) {
        DecodedPicture m, a;
        CHECK(dm->decode(main_aus[f], &m) && da->decode(aux_aus[f], &a));
        if (views == Views::Uploaded && m && a)
            m = to_gpu(m, 32), a = to_gpu(a, 48);
        if (!m || !a || m.kind != want_in || m.width != kW || m.height != kH) {
            wrong++;
            continue;
        }
        const Yuv420 ym = read_yuv(m), ya = read_yuv(a);
        for (const ChromaMask* mask : {&all, &none, &half})
            for (bool filter : {true, false}) {
                const DecodedPicture out = comb.combine(m, a, v, kW, *mask, filter, &err);
                CHECK(out.kind == want_out && out.width == kW && out.height == kH);
                if (!out) {
                    std::fprintf(stderr, "combine: %s\n", err.c_str());
                    wrong++;
                    continue;
                }
                const auto got = read_rgb(out), want = reference(v, ym, ya, *mask, filter);
                for (size_t i = 0; i < got.size(); i++) {
                    const int d = std::abs(got[i] - want[i]);
                    worst = std::max(worst, d);
                    wrong += d > 1;
                }
                // a layout wider than the auxiliary view: AVC420's chroma
                if (v == Avc444Version::V2 && filter && mask == &all) {
                    const DecodedPicture o2 = comb.combine(m, a, v, 2 * kW, *mask, filter, &err);
                    const auto g2 = o2 ? read_rgb(o2) : std::vector<uint8_t>{};
                    const auto w2 = reference(v, ym, ya, none, filter);
                    int off = 0;
                    for (size_t i = 0; i < g2.size() && i < w2.size(); i++)
                        off += std::abs(g2[i] - w2[i]) > 1;
                    CHECK(o2 && off == 0);
                }
                if (filter && mask != &half) {
                    const double q = psnr(got, source_rgb(static_cast<uint32_t>(f)));
                    (mask == &all ? p444 : p420) += q;
                }
            }
    }
    res.psnr444 = p444 / static_cast<double>(main_aus.size());
    res.psnr420 = p420 / static_cast<double>(main_aus.size());
    std::printf("%-8s v%d: off by more than 1: %d (worst %d); R'G'B' PSNR to the source: AVC444 %.1f dB, "
                "AVC420 %.1f dB\n",
                name, v == Avc444Version::V1 ? 1 : 2, wrong, worst, res.psnr444, res.psnr420);
    CHECK_EQ(wrong, 0);
    return res;
}

// as the CPU combiner: an auxiliary view smaller than the main one (its
// stream cropped: the samples it lacks are the main view's average), and
// the main view's matrix and range other than the streams' (BT.601, limited)
void test_against_cpu(Avc444Combiner& comb)
{
    std::string err;
    auto cpu = make_cpu_avc444_combiner(2);
    ChromaMask all;
    all.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2}) {
        auto dm = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
        auto da = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
        DecodedPicture m, a;
        CHECK(dm && da && dm->decode(split_access_units(avc444_file("main.h264"))[0], &m) &&
              da->decode(split_access_units(avc444_file(v == Avc444Version::V1 ? "aux_v1.h264" : "aux_v2.h264"))[0],
                         &a) &&
              m && a);
        if (!m || !a)
            continue;
        struct Case
        {
            uint32_t aw, ah;
            bool bt601, full;
        };
        for (const Case& c : {Case{kW, kH, true, false}, Case{kW, kH - 24, false, m.full_range},
                              Case{kW - 40, kH, false, m.full_range}, Case{kW - 40, kH - 24, true, false}}) {
            DecodedPicture mm = m, am = a;
            mm.bt601 = c.bt601, mm.full_range = c.full;
            am.width = c.aw, am.height = c.ah;
            DecodedPicture mg = to_gpu(m, 16), ag = to_gpu(a, 16);
            mg.bt601 = c.bt601, mg.full_range = c.full;
            ag.width = c.aw, ag.height = c.ah;
            const auto want = read_rgb(cpu->combine(mm, am, v, kW, all, true, &err));
            const auto got = read_rgb(comb.combine(mg, ag, v, kW, all, true, &err));
            int off = 0;
            for (size_t i = 0; i < got.size(); i++)
                off += std::abs(got[i] - want[i]) > 1;
            std::printf("v%d aux %ux%u %s %s: %d off the CPU's\n", v == Avc444Version::V1 ? 1 : 2, c.aw, c.ah,
                        c.bt601 ? "BT.601" : "BT.709", c.full ? "full" : "limited", off);
            CHECK_EQ(off, 0);
        }
    }
}

ID3D11Texture2D* texture_of(const DecodedPicture& p)
{
    return p.kind == DecodedPicture::Kind::D3D11 ? static_cast<const d3d11::Picture*>(p.handle.get())->texture.Get()
                                                  : nullptr;
}

// an output held is not written again; let go, it is reused; two sizes in
// turns keep theirs
void test_outputs(Avc444Combiner& comb)
{
    std::string err;
    auto dm = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    auto da = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    DecodedPicture m, a;
    CHECK(dm && da && dm->decode(split_access_units(avc444_file("main.h264"))[0], &m) &&
          da->decode(split_access_units(avc444_file("aux_v2.h264"))[0], &a) && m && a);
    if (!m || !a)
        return;
    m = to_gpu(m, 0), a = to_gpu(a, 0);
    ChromaMask all;
    all.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    std::vector<DecodedPicture> held;
    for (int i = 0; i < 3; i++)
        held.push_back(comb.combine(m, a, Avc444Version::V2, kW, all, true, &err));
    ID3D11Texture2D *t0 = texture_of(held[0]), *t1 = texture_of(held[1]), *t2 = texture_of(held[2]);
    CHECK(t0 && t1 && t2 && t0 != t1 && t1 != t2 && t0 != t2);
    // the first still held (shown), the others let go: one of those again
    held.erase(held.begin() + 1, held.end());
    const DecodedPicture again = comb.combine(m, a, Avc444Version::V2, kW, all, true, &err);
    CHECK(texture_of(again) != t0 && (texture_of(again) == t1 || texture_of(again) == t2));
    // two sizes in turns (a desktop's bands)
    DecodedPicture sm = m, sa = a;
    sm.height = sa.height = kH / 2;
    ChromaMask top;
    top.resize(kW, kH / 2);
    top.set(0, 0, kW, kH / 2, true);
    ID3D11Texture2D* wide = texture_of(comb.combine(m, a, Avc444Version::V2, kW, all, true, &err));
    ID3D11Texture2D* s1 = texture_of(comb.combine(sm, sa, Avc444Version::V2, kW, top, true, &err));
    CHECK(s1 && s1 != wide);
    CHECK(texture_of(comb.combine(m, a, Avc444Version::V2, kW, all, true, &err)) == wide);
    CHECK(texture_of(comb.combine(sm, sa, Avc444Version::V2, kW, top, true, &err)) == s1);
    // an odd size: refused, not drawn
    DecodedPicture om = m;
    om.width = kW - 1;
    CHECK(!comb.combine(om, a, Avc444Version::V2, kW, all, true, &err) && !err.empty());
}

// After a burst (many outputs held at once) the pool keeps a few and frees
// the rest; the combiner's views must not keep those textures alive.
void test_burst_freed(Avc444Combiner& comb)
{
    std::string err;
    auto dm = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    auto da = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    DecodedPicture m, a;
    CHECK(dm && da && dm->decode(split_access_units(avc444_file("main.h264"))[0], &m) &&
          da->decode(split_access_units(avc444_file("aux_v2.h264"))[0], &a) && m && a);
    if (!m || !a)
        return;
    m = to_gpu(m, 0), a = to_gpu(a, 0);
    ChromaMask all;
    all.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    {
        std::vector<DecodedPicture> burst;
        for (int i = 0; i < 12; i++)
            burst.push_back(comb.combine(m, a, Avc444Version::V2, kW, all, true, &err));
        CHECK(texture_of(burst.back()) != nullptr);
    }
    std::vector<DecodedPicture> held;  // as a presenter: the last two
    for (int i = 0; i < 64; i++) {
        held.push_back(comb.combine(m, a, Avc444Version::V2, kW, all, true, &err));
        if (held.size() > 2)
            held.erase(held.begin());
    }
    // the two views' textures and the few outputs in turn
    std::printf("textures kept after a burst of 12: %zu\n", comb.surfaces_kept());
    CHECK(comb.surfaces_kept() <= 6);
}

// A pool given back a burst keeps a few, not all
void test_pool_keeps_few()
{
    std::string err;
    const d3d11::Device* d = d3d11::shared_device(&err);
    if (!d)
        return;
    auto pool = std::make_shared<d3d11::TexturePool>(d->dev, DXGI_FORMAT_B8G8R8A8_UNORM);
    {
        std::vector<std::shared_ptr<d3d11::Picture>> burst;
        for (int i = 0; i < 12; i++)
            burst.push_back(pool->take(64, 32));
    }
    CHECK(pool->free_count() <= 4);
}

// the shared device lost (reset by Windows, here taken for lost): the
// combiner goes on with the new shared device, pictures on it combine as
// before (the same picture); one of the lost device's is refused, not drawn
void test_device_lost(Avc444Combiner& comb)
{
    std::string err;
    auto dm = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    auto da = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    DecodedPicture m, a;
    CHECK(dm && da && dm->decode(split_access_units(avc444_file("main.h264"))[0], &m) &&
          da->decode(split_access_units(avc444_file("aux_v2.h264"))[0], &a) && m && a);
    if (!m || !a)
        return;
    ChromaMask all;
    all.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    const DecodedPicture old_m = to_gpu(m, 0), old_a = to_gpu(a, 0);
    const std::vector<uint8_t> before = read_rgb(comb.combine(old_m, old_a, Avc444Version::V2, kW, all, true, &err));
    CHECK(!before.empty());
    const d3d11::Device* first = dev;
    d3d11::test_lose(*first);
    dev = d3d11::shared_device(&err);
    CHECK(dev != nullptr && dev != first);
    if (!dev || dev == first)
        return;
    const DecodedPicture new_m = to_gpu(m, 0), new_a = to_gpu(a, 0);
    const DecodedPicture after = comb.combine(new_m, new_a, Avc444Version::V2, kW, all, true, &err);
    CHECK(after && after.kind == DecodedPicture::Kind::D3D11);
    if (after && after.kind == DecodedPicture::Kind::D3D11) {
        CHECK(d3d11::made_on(texture_of(after), dev->dev.Get()));
        const std::vector<uint8_t> rgb = read_rgb(after);
        CHECK(rgb == before);
    }
    std::printf("device lost: %s\n", comb.name().c_str());
    err.clear();
    CHECK(!comb.combine(old_m, old_a, Avc444Version::V2, kW, all, true, &err) && !err.empty());
    CHECK(comb.combine(new_m, new_a, Avc444Version::V2, kW, all, true, &err));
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
    // off for A/B: the CPU one
    dectest::set_env("URDPC_NO_D3D11_COMBINER", "1");
    auto cpu = make_avc444_combiner(&err);
    CHECK(cpu && cpu->name().find("CPU") == 0);
    dectest::unset_env("URDPC_NO_D3D11_COMBINER");
    auto comb = make_avc444_combiner(&err);
    CHECK(comb != nullptr);
    if (!comb) {
        std::fprintf(stderr, "no combiner: %s\n", err.c_str());
        return test::result();
    }
    std::printf("combiner: %s\n", comb->name().c_str());
    CHECK(comb->name().find("D3D11") == 0);
    struct Kind
    {
        Views views;
        const char* name;
    };
    std::vector<Kind> kinds = {{Views::Uploaded, "uploaded"}, {Views::Memory, "memory"}};
    if (make_platform_decoder(&err))
        kinds.push_back({Views::Hardware, "hw"});
    for (const Kind& k : kinds)
        for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2}) {
            const Result r = run(*comb, k.views, k.name, v);
            CHECK(r.psnr444 > 35);
            CHECK(r.psnr444 > r.psnr420 + 15);
        }
    test_against_cpu(*comb);
    test_outputs(*comb);
    test_burst_freed(*comb);
    test_pool_keeps_few();
    test_device_lost(*comb);  // last: the first shared device is gone after it
    return test::result();
}
