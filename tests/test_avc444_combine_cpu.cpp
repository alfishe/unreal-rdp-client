// SPDX-License-Identifier: GPL-3.0-or-later
// The CPU's AVC444 combine (app/avc444_combiner_cpu.cpp) on the real
// streams of tests/data/avc444, decoded by the software decoder to I420:
//
// - each picture is the CPU reference's (codec/avc444.h combine, then
//   present/yuv_convert.h) within one step of rounding, for both versions,
//   with and without the reverse filter, with one thread and with several
//   (the rows shared in bands of 16);
// - blocks whose chroma is not fresh show the main view alone (AVC420's
//   chroma, repeated over each 2x2), and so do samples the auxiliary view
//   does not have;
// - the quality against the source (tests/avc444_pattern.h): AVC444 brings
//   back the chroma detail AVC420 loses;
// - a buffer still shown is not written again; the time of a 4K combine.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "app/avc444_combiner.h"
#include "app/video_decoder.h"
#include "avc444_pattern.h"
#include "check.h"
#include "codec/h264.h"
#include "present/yuv_convert.h"

using namespace urdpc;

namespace {

constexpr uint32_t kW = 320, kH = 240;

Bytes read_file(const std::string& name)
{
    Bytes b;
    FILE* f = std::fopen((std::string(URDPC_TEST_DATA_DIR) + "/avc444/" + name).c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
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

Yuv420 read_i420(const DecodedPicture& d)
{
    Yuv420 r;
    r.full = d.full_range;
    const PlanarPicture* pp = d.planar();
    for (int i = 0; i < 3; i++) {
        const uint32_t w = i ? kW / 2 : kW, h = i ? kH / 2 : kH;
        r.p[i].resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                r.p[i][y * w + x] = pp->plane[i][static_cast<size_t>(y) * pp->stride[i] + x];
    }
    return r;
}

std::vector<uint8_t> read_rgb(const DecodedPicture& d)
{
    std::vector<uint8_t> rgb(kW * kH * 3);
    const RgbPicture* rp = d.rgb();
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++)
            for (int c = 0; c < 3; c++)
                rgb[(y * kW + x) * 3 + c] = rp->data[static_cast<size_t>(y) * rp->stride + x * 4 + 2 - c];
    return rgb;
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
            c.to_rgb(p444[0][i], fresh ? p444[1][i] : m.p[1][ci], fresh ? p444[2][i] : m.p[2][ci], &rgb[i * 3]);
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

void run(Avc444Combiner& comb, Avc444Version v)
{
    const auto main_aus = split_access_units(read_file("main.h264"));
    const auto aux_aus = split_access_units(read_file(v == Avc444Version::V1 ? "aux_v1.h264" : "aux_v2.h264"));
    CHECK_EQ(main_aus.size(), size_t{12});
    CHECK_EQ(aux_aus.size(), size_t{12});
    std::string err;
    auto dm = make_software_decoder(&err);
    auto da = make_software_decoder(&err);
    CHECK(dm && da);
    if (!dm || !da)
        return;
    ChromaMask all, none, half;
    all.resize(kW, kH);
    none.resize(kW, kH);
    half.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    half.set(0, 0, kW / 2 + 8, kH, true);
    int wrong = 0, worst = 0;
    double p444 = 0, p420 = 0;
    for (size_t f = 0; f < main_aus.size() && f < aux_aus.size(); f++) {
        DecodedPicture m, a;
        CHECK(dm->decode(main_aus[f], &m) && da->decode(aux_aus[f], &a));
        if (!m.planar() || !a.planar() || m.width != kW || m.height != kH) {
            wrong++;
            continue;
        }
        const Yuv420 ym = read_i420(m), ya = read_i420(a);
        for (const ChromaMask* mask : {&all, &none, &half})
            for (bool filter : {true, false}) {
                const DecodedPicture out = comb.combine(m, a, v, kW, *mask, filter, &err);
                CHECK(out.kind == DecodedPicture::Kind::Rgb && out.width == kW && out.height == kH);
                if (!out.rgb()) {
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
                if (v == Avc444Version::V2 && filter && mask == &all) {
                    const DecodedPicture o2 = comb.combine(m, a, v, 2 * kW, *mask, filter, &err);
                    const auto g2 = o2.rgb() ? read_rgb(o2) : std::vector<uint8_t>{};
                    const auto w2 = reference(v, ym, ya, none, filter);
                    int off = 0;
                    for (size_t i = 0; i < g2.size() && i < w2.size(); i++)
                        off += std::abs(g2[i] - w2[i]) > 1;
                    CHECK(o2.rgb() && off == 0);
                }
                if (filter && mask != &half)
                    (mask == &all ? p444 : p420) += psnr(got, source_rgb(static_cast<uint32_t>(f)));
            }
    }
    p444 /= static_cast<double>(main_aus.size());
    p420 /= static_cast<double>(main_aus.size());
    std::printf("%s v%d: off by more than 1: %d (worst %d); PSNR to the source: AVC444 %.1f dB, AVC420 %.1f dB\n",
                comb.name().c_str(), v == Avc444Version::V1 ? 1 : 2, wrong, worst, p444, p420);
    CHECK_EQ(wrong, 0);
    CHECK(p444 > 35);
    CHECK(p444 > p420 + 15);
}

// a picture still held (shown) keeps its pixels; one let go is reused
void test_pool()
{
    auto comb = make_cpu_avc444_combiner(2);
    const uint32_t w = 64, h = 32;
    std::vector<uint8_t> y(w * h, 100), c(w * h / 4, 128);
    auto pic = [&](uint8_t luma) {
        std::fill(y.begin(), y.end(), luma);
        auto pp = std::make_shared<PlanarPicture>();
        pp->plane[0] = y.data(), pp->plane[1] = c.data(), pp->plane[2] = c.data();
        pp->stride[0] = static_cast<int>(w), pp->stride[1] = pp->stride[2] = static_cast<int>(w / 2);
        pp->serial = luma;
        DecodedPicture d;
        d.kind = DecodedPicture::Kind::I420;
        d.handle = pp;
        d.width = w, d.height = h, d.full_range = true;
        return d;
    };
    ChromaMask mask;
    mask.resize(w, h);
    std::string err;
    DecodedPicture m1 = pic(50);
    const DecodedPicture o1 = comb->combine(m1, m1, Avc444Version::V2, w, mask, true, &err);
    DecodedPicture m2 = pic(200);
    DecodedPicture o2 = comb->combine(m2, m2, Avc444Version::V2, w, mask, true, &err);
    CHECK(o1.rgb() && o2.rgb() && o1.rgb()->data != o2.rgb()->data);
    CHECK_EQ(int{o1.rgb()->data[1]}, 50);   // grey: G = Y
    CHECK_EQ(int{o2.rgb()->data[1]}, 200);
    CHECK(o1.rgb()->serial != o2.rgb()->serial && o1.surface == o2.surface);
    const uint8_t* reused = o2.rgb()->data;
    o2 = {};
    const DecodedPicture o3 = comb->combine(m1, m1, Avc444Version::V2, w, mask, true, &err);
    CHECK(o3.rgb() && o3.rgb()->data == reused);
    CHECK_EQ(int{o1.rgb()->data[1]}, 50);
    // after a burst of outputs held at once, a few stay free, not all
    {
        std::vector<DecodedPicture> burst;
        for (int i = 0; i < 12; i++)
            burst.push_back(comb->combine(m1, m1, Avc444Version::V2, w, mask, true, &err));
    }
    const DecodedPicture o4 = comb->combine(m1, m1, Avc444Version::V2, w, mask, true, &err);
    std::printf("buffers after a burst of 12: %zu\n", comb->surfaces_kept());
    CHECK(o4.rgb() && comb->surfaces_kept() <= 6);  // o1, o3 held, 4 free (o4 one of them)
    // views not in memory: refused
    DecodedPicture none;
    CHECK(!comb->combine(none, none, Avc444Version::V1, w, mask, true, &err));
    CHECK(!err.empty());
}

// 4K, every block fresh: the time it takes
void bench()
{
    const uint32_t w = 3840, h = 2160;
    std::vector<uint8_t> y(w * h), c(w * h / 4);
    for (size_t i = 0; i < y.size(); i++)
        y[i] = static_cast<uint8_t>(i * 7);
    for (size_t i = 0; i < c.size(); i++)
        c[i] = static_cast<uint8_t>(i * 13);
    auto pp = std::make_shared<PlanarPicture>();
    pp->plane[0] = y.data(), pp->plane[1] = c.data(), pp->plane[2] = c.data();
    pp->stride[0] = static_cast<int>(w), pp->stride[1] = pp->stride[2] = static_cast<int>(w / 2);
    pp->serial = 1;
    DecodedPicture d;
    d.kind = DecodedPicture::Kind::I420;
    d.handle = pp;
    d.width = w, d.height = h;
    ChromaMask mask;
    mask.resize(w, h);
    mask.set(0, 0, w, h, true);
    for (unsigned threads : {1u, 0u}) {
        auto comb = make_cpu_avc444_combiner(threads);
        std::string err;
        double best = 1e9;
        for (int i = 0; i < 10; i++) {
            const auto t0 = std::chrono::steady_clock::now();
            const DecodedPicture o = comb->combine(d, d, Avc444Version::V2, w, mask, true, &err);
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            CHECK(o.rgb());
        }
        std::printf("4K combine (%s): %.1f ms\n", comb->name().c_str(), best);
    }
}

}  // namespace

int main()
{
    // the software decoder's pictures in memory (I420), not system surfaces
    set_software_surfaces(false);
    for (unsigned threads : {1u, 4u}) {
        auto comb = make_cpu_avc444_combiner(threads);
        for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2})
            run(*comb, v);
    }
    test_pool();
    bench();
    return test::result();
}
