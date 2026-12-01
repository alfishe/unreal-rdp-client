// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU's AVC444 combine (app/avc444_combiner.h) on the real streams of
// tests/data/avc444, decoded by every decoder here (software, hardware):
//
// - each picture is the CPU reference's (codec/avc444.h combine, then
//   present/yuv_convert.h) within one step of rounding, for both versions,
//   with and without the reverse filter;
// - blocks whose chroma is not fresh show the main view alone (AVC420's
//   chroma, repeated over each 2x2), and so do samples the auxiliary view
//   does not have;
// - the quality against the source (tests/avc444_pattern.h): AVC444 brings
//   back the chroma detail AVC420 loses.
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>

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

// a 4:2:0 picture as three planes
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

Yuv420 read_nv12(const DecodedPicture& d)
{
    Yuv420 r;
    r.full = d.full_range;
    auto* pb = static_cast<CVPixelBufferRef>(d.handle.get());
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    r.p[0].resize(kW * kH);
    r.p[1].resize(kW * kH / 4);
    r.p[2].resize(kW * kH / 4);
    for (uint32_t row = 0; row < kH; row++)
        for (uint32_t x = 0; x < kW; x++)
            r.p[0][row * kW + x] = y[row * ys + x];
    for (uint32_t row = 0; row < kH / 2; row++)
        for (uint32_t x = 0; x < kW / 2; x++) {
            r.p[1][row * kW / 2 + x] = uv[row * uvs + 2 * x];
            r.p[2][row * kW / 2 + x] = uv[row * uvs + 2 * x + 1];
        }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return r;
}

// R'G'B' rows of a BGRA picture
std::vector<uint8_t> read_bgra(const DecodedPicture& d)
{
    std::vector<uint8_t> rgb(kW * kH * 3);
    auto* pb = static_cast<CVPixelBufferRef>(d.handle.get());
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const auto* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
    const size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++)
            for (int c = 0; c < 3; c++)
                rgb[(y * kW + x) * 3 + c] = base[y * stride + x * 4 + 2 - c];  // B G R A
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return rgb;
}

// the reference: combine on the CPU, blocks not fresh from the main view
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
    // the source in Y'CbCr (as encoded), converted as the presenters do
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

struct Result
{
    double psnr444 = 0, psnr420 = 0;
};

Result run(Avc444Combiner& comb, DecoderChoice choice, const char* name, Avc444Version v)
{
    Result res;
    const auto main_aus = split_access_units(read_file("main.h264"));
    const auto aux_aus = split_access_units(read_file(v == Avc444Version::V1 ? "aux_v1.h264" : "aux_v2.h264"));
    CHECK_EQ(main_aus.size(), size_t{12});
    CHECK_EQ(aux_aus.size(), size_t{12});
    std::string err;
    auto dm = make_video_decoder(choice, VideoRange::Auto, &err);
    auto da = make_video_decoder(choice, VideoRange::Auto, &err);
    CHECK(dm && da);
    if (!dm || !da)
        return res;
    ChromaMask all, none, half;
    all.resize(kW, kH);
    none.resize(kW, kH);
    half.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    half.set(0, 0, kW / 2 + 8, kH, true);  // blocks of the left half, and one column more
    int wrong = 0, worst = 0;
    double p444 = 0, p420 = 0;
    for (size_t f = 0; f < main_aus.size() && f < aux_aus.size(); f++) {
        DecodedPicture m, a;
        CHECK(dm->decode(main_aus[f], &m) && da->decode(aux_aus[f], &a));
        if (!m || !a || m.kind != DecodedPicture::Kind::CVPixelBuffer || m.width != kW || m.height != kH) {
            wrong++;
            continue;
        }
        const Yuv420 ym = read_nv12(m), ya = read_nv12(a);
        for (const ChromaMask* mask : {&all, &none, &half})
            for (bool filter : {true, false}) {
                const DecodedPicture out = comb.combine(m, a, v, kW, *mask, filter, &err);
                CHECK(out.kind == DecodedPicture::Kind::BGRA && out.width == kW && out.height == kH);
                if (!out) {
                    std::fprintf(stderr, "combine: %s\n", err.c_str());
                    wrong++;
                    continue;
                }
                const auto got = read_bgra(out), want = reference(v, ym, ya, *mask, filter);
                for (size_t i = 0; i < got.size(); i++) {
                    const int d = std::abs(got[i] - want[i]);
                    worst = std::max(worst, d);
                    wrong += d > 1;
                }
                // samples beyond the auxiliary view (a layout wider than
                // it, as a stream cropped below its layout): AVC420's chroma
                if (v == Avc444Version::V2 && filter && mask == &all) {
                    const DecodedPicture o2 = comb.combine(m, a, v, 2 * kW, *mask, filter, &err);
                    const auto g2 = o2 ? read_bgra(o2) : std::vector<uint8_t>{};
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
    std::printf("%-4s v%d: off by more than 1: %d (worst %d); R'G'B' PSNR to the source: AVC444 %.1f dB, "
                "AVC420 %.1f dB\n",
                name, v == Avc444Version::V1 ? 1 : 2, wrong, worst, res.psnr444, res.psnr420);
    CHECK_EQ(wrong, 0);
    return res;
}

// The outputs: a buffer someone holds, or the window server shows (holds
// its surface's use count), is not written again; others are, no new ones.
void test_outputs(Avc444Combiner& comb)
{
    std::string err;
    auto dm = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    auto da = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    DecodedPicture m, a;
    CHECK(dm && da && dm->decode(split_access_units(read_file("main.h264"))[0], &m) &&
          da->decode(split_access_units(read_file("aux_v2.h264"))[0], &a) && m && a);
    if (!m || !a)
        return;
    ChromaMask all;
    all.resize(kW, kH);
    all.set(0, 0, kW, kH, true);
    std::vector<DecodedPicture> held;
    for (int i = 0; i < 3; i++)
        held.push_back(comb.combine(m, a, Avc444Version::V2, kW, all, true, &err));
    CHECK(held[0].surface && held[0].surface != held[1].surface && held[1].surface != held[2].surface &&
          held[0].surface != held[2].surface);
    // the first shown (in use), the others let go: one of those again
    IOSurfaceRef shown = CVPixelBufferGetIOSurface(static_cast<CVPixelBufferRef>(held[0].handle.get()));
    CFRetain(shown);
    IOSurfaceIncrementUseCount(shown);
    const uint64_t shown_id = held[0].surface, b = held[1].surface, c = held[2].surface;
    held.clear();
    const DecodedPicture again = comb.combine(m, a, Avc444Version::V2, kW, all, true, &err);
    CHECK(again.surface != shown_id && (again.surface == b || again.surface == c));
    IOSurfaceDecrementUseCount(shown);
    CFRelease(shown);
    // pictures of two sizes in turns (a desktop's bands): each size's buffers
    // come again, none made anew
    const DecodedPicture wide = comb.combine(m, a, Avc444Version::V2, kW, all, true, &err);
    const uint64_t w1 = wide.surface;
    DecodedPicture sm = m, sa = a;
    sm.height = sa.height = kH / 2;
    ChromaMask top;
    top.resize(kW, kH / 2);
    top.set(0, 0, kW, kH / 2, true);
    const uint64_t s1 = comb.combine(sm, sa, Avc444Version::V2, kW, top, true, &err).surface;
    CHECK(s1 && s1 != w1);
    CHECK_EQ(comb.combine(sm, sa, Avc444Version::V2, kW, top, true, &err).surface, s1);
}

}  // namespace

int main()
{
    @autoreleasepool {
        std::string err;
        auto comb = make_avc444_combiner(&err);
        CHECK(comb != nullptr);
        if (!comb) {
            std::fprintf(stderr, "no combiner: %s\n", err.c_str());
            return test::result();
        }
        std::printf("combiner: %s\n", comb->name().c_str());
        struct Dec
        {
            DecoderChoice choice;
            const char* name;
        };
        std::vector<Dec> decs = {{DecoderChoice::Software, "sw"}};
        if (make_platform_decoder(&err))
            decs.push_back({DecoderChoice::Hardware, "hw"});
        for (const Dec& d : decs)
            for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2}) {
                const Result r = run(*comb, d.choice, d.name, v);
                // the chroma detail back: far above AVC420's
                CHECK(r.psnr444 > 35);
                CHECK(r.psnr444 > r.psnr420 + 15);
            }
        test_outputs(*comb);
    }
    return test::result();
}
