// SPDX-License-Identifier: GPL-3.0-or-later
// The software decoder (OpenH264) on real streams, with its SIMD routines and
// without: H.264 decoding is exact, so both must give what ffmpeg's decoder
// gives, to the bit. The streams (tests/data/h264) were made with
//   ffmpeg -f lavfi -i testsrc2=size=200x120:rate=30 -frames:v 12 -c:v libx264
//          -profile:v high -preset medium -g 6 -bf 0 -x264-params keyint=6:ref=2
//   ffmpeg -f lavfi -i testsrc2=size=176x144:rate=30 -frames:v 12 -c:v libx264
//          -profile:v baseline -preset medium -g 12 -color_range pc
//          -x264-params fullrange=on
//   ffmpeg ... (as the first) -vf fade=in:0:6,fade=out:6:6
//          -x264-params keyint=12:weightp=2:ref=2
//   ffmpeg -f lavfi -i testsrc2=size=320x240:rate=30 -frames:v 24 -c:v libx264
//          -profile:v high -preset medium -bf 0 -crf 28
//          -x264-params keyint=24:ref=3:8x8dct=0:partitions=all (and 8x8dct=1
//          without partitions=all)
// (High: CABAC, 8x8 transforms, two references, a size that is not a whole
// number of macroblocks; Baseline: CAVLC, tagged full range; the fades:
// explicit weighted prediction; motion: moving content over three
// references, 4x4 transforms only and with 8x8 ones, for the deblocking
// strengths across macroblock edges). The expected
// hashes are FNV-1a 64 over ffmpeg's output in the stream's own format
// (-f rawvideo, no -pix_fmt: yuvj420p is not converted to yuv420p), all
// frames in a row.
//
// All of it twice: the pictures as I420 in the decoder's memory
// (as off macOS), and where there are system surfaces (macOS) decoded
// into IOSurfaces as NV12 CVPixelBuffers; the same pictures to the bit.
// Then what surfaces add: one the window server still shows is not decoded
// into, and the colour tags.
#include <cstdio>
#include <cstdlib>
#include <set>

#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#endif

#include "app/video_decoder.h"
#include "check.h"
#include "codec/h264.h"

using namespace urdpc;

namespace {

Bytes read_file(const std::string& name)
{
    Bytes b;
    FILE* f = std::fopen((std::string(URDPC_TEST_DATA_DIR) + "/h264/" + name).c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

struct Fnv
{
    uint64_t h = 0xcbf29ce484222325ull;
    void add(const uint8_t* p, size_t n)
    {
        for (size_t i = 0; i < n; i++)
            h = (h ^ p[i]) * 0x100000001b3ull;
    }
    // a plane's rows, without the stride's padding
    void add_plane(const uint8_t* p, int stride, uint32_t w, uint32_t h_rows)
    {
        for (uint32_t r = 0; r < h_rows; r++)
            add(p + static_cast<size_t>(r) * static_cast<size_t>(stride), w);
    }
};

bool surfaces = false;  // the pass: system surfaces, or I420

// the picture's planes, Y then U then V, each without the stride's padding
std::vector<uint8_t> yuv(const DecodedPicture& p)
{
    std::vector<uint8_t> v;
    const size_t w = p.width, h = p.height, cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (const PlanarPicture* pp = p.planar()) {
        for (size_t r = 0; r < h; r++)
            v.insert(v.end(), pp->plane[0] + r * static_cast<size_t>(pp->stride[0]),
                     pp->plane[0] + r * static_cast<size_t>(pp->stride[0]) + w);
        for (int k = 1; k < 3; k++)
            for (size_t r = 0; r < ch; r++) {
                const uint8_t* row = pp->plane[k] + r * static_cast<size_t>(pp->stride[k]);
                v.insert(v.end(), row, row + cw);
            }
        return v;
    }
#if defined(__APPLE__)
    if (p.kind == DecodedPicture::Kind::CVPixelBuffer) {
        auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        const auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (size_t r = 0; r < h; r++)
            v.insert(v.end(), y + r * ys, y + r * ys + w);
        for (size_t k = 0; k < 2; k++)
            for (size_t r = 0; r < ch; r++)
                for (size_t x = 0; x < cw; x++)
                    v.push_back(uv[r * uvs + 2 * x + k]);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }
#endif
    return v;
}

// the luma plane's stride: the decoder's own buffers are padded (32 each side)
size_t luma_stride(const DecodedPicture& p)
{
    if (const PlanarPicture* pp = p.planar())
        return static_cast<size_t>(pp->stride[0]);
#if defined(__APPLE__)
    if (p.kind == DecodedPicture::Kind::CVPixelBuffer)
        return CVPixelBufferGetBytesPerRowOfPlane(static_cast<CVPixelBufferRef>(p.handle.get()), 0);
#endif
    return 0;
}

bool held_by_decoder(const DecodedPicture& p)
{
    return luma_stride(p) >= p.width + 64;
}

DecodedPicture::Kind kind()
{
    return surfaces ? DecodedPicture::Kind::CVPixelBuffer : DecodedPicture::Kind::I420;
}

// the stream with each SPS's level_idc set to `level` (0: as it is)
Bytes with_level(Bytes s, uint8_t level)
{
    if (!level)
        return s;
    for (size_t i = 0; i + 7 < s.size(); i++) {
        // start code, SPS header, profile_idc, constraint flags, level_idc
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1 && (s[i + 3] & 0x1F) == kNalSps)
            s[i + 6] = level;
    }
    return s;
}

void check_stream(const char* file, uint32_t w, uint32_t h, uint64_t want, bool full, bool simd, uint8_t level = 0,
                  int frames = 12)
{
    const auto aus = split_access_units(with_level(read_file(file), level));
    CHECK_EQ(aus.size(), static_cast<size_t>(frames));
    std::string err;
    auto d = make_software_decoder(&err, VideoRange::Auto, simd);
    CHECK(d != nullptr);
    if (!d)
        return;
    CHECK(d->name().find(simd ? "OpenH264 (software, " : "OpenH264 (software, C++ only)") == 0);
    Fnv hash;
    int pictures = 0;
    std::set<uint64_t> serials, ids;
    for (const auto& au : aus) {
        DecodedPicture p;
        CHECK(d->decode(au, &p));
        // each access unit's picture comes out of it, not held back for
        // reordering (a frame of latency; the stream has no B slices)
        CHECK(p);
        if (!p)
            continue;
        pictures++;
        CHECK(p.kind == kind() && p.width == w && p.height == h && p.full_range == full);
        const std::vector<uint8_t> v = yuv(p);
        hash.add(v.data(), v.size());
        if (const PlanarPicture* pp = p.planar())
            serials.insert(pp->serial);
        ids.insert(p.surface);
    }
    CHECK_EQ(pictures, frames);
    if (hash.h != want)
        std::fprintf(stderr, "%s (%s): hash %016llx, want %016llx\n", file, simd ? "simd" : "c++",
                     static_cast<unsigned long long>(hash.h), static_cast<unsigned long long>(want));
    CHECK(hash.h == want);
    if (!surfaces) {
        CHECK(serials.size() == static_cast<size_t>(frames) && serials.count(0) == 0);  // a new serial per picture
        CHECK(ids.size() == 1 && *ids.begin() != 0);  // one texture per decoder
    } else {
        CHECK(ids.count(0) == 0 && ids.size() >= 2);  // the surfaces' own
    }
}

void test_streams()
{
    for (const bool simd : {true, false}) {
        // untagged: full range, as RDP has it
        check_stream("high_200x120.h264", 200, 120, 0xc6e57b3d6e4b8cefull, true, simd);
        check_stream("baseline_176x144.h264", 176, 144, 0x3ed48fea8fa6107dull, true, simd);
        // fades: explicit weighted prediction with weights that change samples
        check_stream("fade_200x120.h264", 200, 120, 0x0537f8e1b251942full, true, simd);
        // levels 6 to 6.2 (NVENC tags 4K streams 6.0): decoded the same
        check_stream("motion4x4_320x240.h264", 320, 240, 0x25c3a767ba000cffull, true, simd, 0, 24);
        check_stream("motion8x8_320x240.h264", 320, 240, 0x3a39a330b8c9a0baull, true, simd, 0, 24);
        for (const uint8_t level : {60, 61, 62})
            check_stream("high_200x120.h264", 200, 120, 0xc6e57b3d6e4b8cefull, true, simd, level);
    }
}

// The 128x96 pictures of test_vt_decoder.cpp: tagged full range, tagged
// limited range, untagged.
const char* kTaggedFull =
    "000000016742c00ada08369b808680a0000003002000000641e244d40000000168ce016f200000016588843a24c28000f4fc93c9c9c9"
    "090a0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";
const char* kTaggedLimited =
    "000000016742c00ada08369a808080a0000003002000000641e244d40000000168ce016f200000016588843a24c28000f4fc93c9c9c9"
    "090a0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";
const char* kUntagged =
    "000000016742c00ada083684000003000400000300c83c489a800000000168ce016f200000016588843a24c28000f4fc93c9c9c9090a"
    "0003d1d242727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d78";

void check_range(const char* stream, VideoRange mode, bool want_full)
{
    std::string err;
    auto d = make_software_decoder(&err, mode);
    DecodedPicture p;
    CHECK(d && d->decode(test::from_hex(stream), &p) && p);
    if (!p)
        return;
    CHECK_EQ(p.full_range, want_full);
    // the values as coded, whatever the range: Y 10 left, 245 right
    const std::vector<uint8_t> v = yuv(p);
    CHECK(v.size() >= 128 * 96 && v[48 * 128 + 5] == 10 && v[48 * 128 + 122] == 245);
#if defined(__APPLE__)
    if (surfaces) {
        // the surface's format says the range; untagged matrix: BT.709
        auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
        CHECK_EQ(CVPixelBufferGetPixelFormatType(pb), want_full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                                                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CFTypeRef m = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, nullptr);
        CHECK(m && CFEqual(m, kCVImageBufferYCbCrMatrix_ITU_R_709_2));
        CFTypeRef c = CVBufferCopyAttachment(pb, kCVImageBufferChromaLocationTopFieldKey, nullptr);
        CHECK(c && CFEqual(c, kCVImageBufferChromaLocation_Left));
        if (m)
            CFRelease(m);
        if (c)
            CFRelease(c);
    }
#endif
}

void test_range()
{
    check_range(kTaggedFull, VideoRange::Auto, true);
    check_range(kTaggedLimited, VideoRange::Auto, false);
    check_range(kUntagged, VideoRange::Auto, true);
    for (const char* s : {kTaggedFull, kTaggedLimited, kUntagged}) {
        check_range(s, VideoRange::Full, true);
        check_range(s, VideoRange::Limited, false);
    }
}

void test_errors_and_lifetime()
{
    const auto aus = split_access_units(read_file("high_200x120.h264"));
    if (aus.size() != 12)
        return;
    std::string err;
    auto d = make_software_decoder(&err);
    DecodedPicture p;
    // a P frame before any parameter set: an error, no picture
    CHECK(!d->decode(aus[1], &p) && !p);
    CHECK(!d->decode({}, &p) && !p);
    CHECK(d->decode(aus[0], &p) && p);
    // garbage: an error, no picture; the next IDR (frame 6) recovers
    CHECK(!d->decode(test::from_hex("00000001 65 ffffffffffffffff"), &p) && !p);
    CHECK(d->decode(aus[6], &p) && p);
    // pictures held (shown, queued) keep their content while the decoder
    // goes on: their buffers are not reused
    std::vector<DecodedPicture> held;
    std::vector<uint8_t> first;
    for (size_t i = 0; i < aus.size(); i++) {
        DecodedPicture q;
        CHECK(d->decode(aus[i], &q) && q);
        if (i == 0)
            first = yuv(q);
        held.push_back(q);
    }
    CHECK(yuv(held[0]) == first);
    // ...and outlive the decoder
    d.reset();
    CHECK(yuv(held[0]) == first);
    held.clear();
}


// Zero copy: pictures shown from the decoder's own buffers (padded rows:
// a stride wider than the picture), held while anyone holds them; a copy
// when every slot is taken or with zero copy off. Every held picture keeps
// its content whatever the decoder does meanwhile (goes on, fails, starts a
// stream of another size, goes away), as decoded with copies.
void test_zero_copy()
{
    const auto aus = split_access_units(read_file("motion4x4_320x240.h264"));
    const auto other = split_access_units(read_file("baseline_176x144.h264"));
    if (aus.size() != 24 || other.size() != 12)
        return;
    // the pictures as copies
    std::vector<std::vector<uint8_t>> want;
    {
        set_software_zero_copy(false);
        std::string err;
        auto d = make_software_decoder(&err);
        set_software_zero_copy(true);
        for (const auto& au : aus) {
            DecodedPicture p;
            CHECK(d->decode(au, &p) && p && !held_by_decoder(p));
            want.push_back(yuv(p));
        }
    }
    CHECK(software_zero_copy());
    std::string err;
    auto d = make_software_decoder(&err);
    // one at a time, let go at once: always the decoder's own
    for (size_t i = 0; i < 8; i++) {
        DecodedPicture p;
        CHECK(d->decode(aus[i], &p) && p && held_by_decoder(p));
        CHECK(yuv(p) == want[i]);
    }
    // all held: four slots, copies after; none changes while the rest decode
    std::vector<DecodedPicture> held;
    for (size_t i = 8; i < 24; i++) {
        DecodedPicture p;
        CHECK(d->decode(aus[i], &p) && p);
        CHECK(held_by_decoder(p) == (i < 12));
        held.push_back(p);
    }
    for (size_t i = 0; i < held.size(); i++)
        CHECK(yuv(held[i]) == want[8 + i]);
    // the slots come back once let go (two kept: two slots taken)
    DecodedPicture keep0 = held[0], keep1 = held[1];
    held.clear();
    for (size_t i = 0; i < 6; i++) {
        DecodedPicture p;
        CHECK(d->decode(aus[i], &p) && p);
        CHECK(held_by_decoder(p) == (i < 2));
        if (i < 2)
            held.push_back(p);  // the third and fourth slot
        else
            CHECK(yuv(p) == want[i]);
    }
    CHECK(yuv(keep0) == want[8] && yuv(keep1) == want[9]);
    CHECK(yuv(held[0]) == want[0] && yuv(held[1]) == want[1]);
    // a failed unit, then a stream of another size (the decoder's buffers
    // made again): the held pictures stay as they were
    DecodedPicture p;
    CHECK(!d->decode(test::from_hex("00000001 65 ffffffffffffffff"), &p) && !p);
    for (const auto& au : other)
        CHECK(d->decode(au, &p) && p && p.width == 176);
    CHECK(yuv(keep0) == want[8] && yuv(keep1) == want[9]);
    CHECK(yuv(held[0]) == want[0] && yuv(held[1]) == want[1]);
    // let go now, with the old buffers gone (freed then: the leak checkers
    // see it); the new size's pictures are the decoder's own again
    keep0 = {};
    held.clear();
    for (const auto& au : other)
        CHECK(d->decode(au, &p) && p && held_by_decoder(p));
    // and the last one outlives the decoder
    d.reset();
    CHECK(yuv(keep1) == want[9]);
}

#if defined(__APPLE__)
// A surface someone else still uses (the window server shows it until the
// next picture is on screen) does not go back to the decoder when the
// picture is let go: decoding goes on into others, and it keeps its content
// until it is free.
void test_surface_in_use()
{
    const auto aus = split_access_units(read_file("motion4x4_320x240.h264"));
    if (aus.size() != 24)
        return;
    std::string err;
    auto d = make_software_decoder(&err);
    DecodedPicture p;
    CHECK(d->decode(aus[0], &p) && p && held_by_decoder(p));
    const std::vector<uint8_t> shown = yuv(p);
    IOSurfaceRef s = CVPixelBufferGetIOSurface(static_cast<CVPixelBufferRef>(p.handle.get()));
    CFRetain(s);
    IOSurfaceIncrementUseCount(s);  // as the window server does
    p = {};
    std::set<uint32_t> ids;
    for (size_t i = 1; i < 20; i++) {
        DecodedPicture q;
        CHECK(d->decode(aus[i], &q) && q);
        ids.insert(static_cast<uint32_t>(q.surface));
    }
    std::vector<uint8_t> now;
    {
        CVPixelBufferRef pb = nullptr;
        CVPixelBufferCreateWithIOSurface(nullptr, s, nullptr, &pb);
        DecodedPicture view;
        view.kind = DecodedPicture::Kind::CVPixelBuffer;
        view.width = 320;
        view.height = 240;
        view.handle = std::shared_ptr<void>(pb, [](void* b) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(b)); });
        now = yuv(view);
    }
    CHECK(now == shown);
    CHECK(ids.count(IOSurfaceGetID(s)) == 0);
    // free again: it comes back
    IOSurfaceDecrementUseCount(s);
    int back = 0;
    for (size_t n = 0; n < 48 && !back; n++) {
        DecodedPicture q;
        CHECK(d->decode(aus[(20 + n) % aus.size()], &q) && q);
        if (q.surface == IOSurfaceGetID(s))
            back = static_cast<int>(n) + 1;
    }
    CFRelease(s);
    std::printf("in use: %zu other surfaces meanwhile; back after %d pictures\n", ids.size(), back);
    CHECK(back > 0);
}
#endif

void test_choice()
{
    std::string err;
    // software: FFmpeg's where its library is (test_lavc_decoder), else OpenH264 with SIMD
    auto sw = make_video_decoder(DecoderChoice::Software, VideoRange::Auto, &err);
    CHECK(sw && (sw->name().find("FFmpeg") == 0 || sw->name().find("OpenH264") == 0));
    auto oh = make_software_decoder(&err);
    CHECK(oh && oh->name().find("OpenH264") == 0 && oh->name().find("C++ only") == std::string::npos);
    auto c = make_video_decoder(DecoderChoice::SoftwareC, VideoRange::Auto, &err);
    CHECK(c && c->name() == "OpenH264 (software, C++ only)");
#ifndef __APPLE__
    // auto takes the hardware decoder where there is one (Linux: NVDEC on an
    // NVIDIA GPU), else the software one; hw fails where there is none
    std::string hw_err;
    const auto hw = make_platform_decoder(&hw_err);
    auto a = make_video_decoder(DecoderChoice::Auto, VideoRange::Auto, &err);
    CHECK(a && a->name() == (hw ? hw->name() : sw->name()));
    err.clear();
    auto h = make_video_decoder(DecoderChoice::Hardware, VideoRange::Auto, &err);
    CHECK(hw ? (h && h->name() == hw->name()) : (h == nullptr && !err.empty()));
#ifdef __linux__
    // NVDEC off (A/B): VA-API if there is one, else as where there is none
    setenv("URDPC_NO_NVDEC", "1", 1);
    std::string va_err;
    auto va = make_platform_decoder(&va_err);
    CHECK(!va || va->name().find("VA-API") == 0);
    auto off = make_video_decoder(DecoderChoice::Auto, VideoRange::Auto, &err);
    CHECK(off && off->name() == (va ? va->name() : sw->name()));
    // and VA-API off too: software only
    setenv("URDPC_NO_VAAPI", "1", 1);
    off = make_video_decoder(DecoderChoice::Auto, VideoRange::Auto, &err);
    CHECK(off && off->name() == sw->name());
    err.clear();
    CHECK(make_video_decoder(DecoderChoice::Hardware, VideoRange::Auto, &err) == nullptr && !err.empty());
    unsetenv("URDPC_NO_VAAPI");
    unsetenv("URDPC_NO_NVDEC");
#endif
#endif
}

}  // namespace

int main()
{
    for (const bool on : {false, true}) {
        set_software_surfaces(on);
        surfaces = software_surfaces();
        if (on && !surfaces) {
            std::printf("no system surfaces here: I420 only\n");
            break;
        }
        std::printf("%s\n", surfaces ? "system surfaces" : "I420");
        test_streams();
        test_range();
        test_errors_and_lifetime();
        test_zero_copy();
#if defined(__APPLE__)
        if (surfaces)
            test_surface_in_use();
#endif
    }
    set_software_surfaces(true);
    test_choice();
    return test::result();
}
