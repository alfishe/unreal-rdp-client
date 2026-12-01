// SPDX-License-Identifier: GPL-3.0-or-later
// The decode pool with the real decoders: five streams of tests/data/h264
// (sizes, profiles, CABAC and CAVLC, weighted prediction, three references)
// on five lanes, as five surfaces of a desktop, with every decoder (sw,
// sw-c, sw with copies, hw where there is one) and every pool size from 0
// (inline) to 8 or half the cores, whichever is lower. Every picture of
// every lane must be what one decoder alone, on this thread, gives (the
// software one, checked against ffmpeg in test_openh264_decoder.cpp; H.264
// decoding is exact, so the hardware one too).
//
// The frames come as the session gets them: each lane's unit, then End
// Frame (wait) and the pictures read; the last two pictures of each lane
// are held meanwhile, as the presenter holds what it shows, and must not
// change while the lanes go on. Then all units in one go, one wait: the
// last pictures. Then units with waits at odd places.
//
// AVC444: both views in one stream (tests/data/avc444/one_stream_v2.h264,
// from the unreal-rdp server's NVENC: main and auxiliary pictures in turn,
// each view referring to its own long-term reference) on one lane, a frame's
// two units then End Frame: each view's picture is its own unit's, the main
// one not overwritten by the auxiliary one decoded after it.
#include <algorithm>
#include <cstdio>
#include <deque>
#include <thread>

#include "app/decode_pool.h"
#include "app/video_decoder.h"
#include "check.h"
#include "codec/h264.h"

#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#endif

using namespace urdpc;

namespace {

Bytes read_file(const std::string& name, const char* dir = "/h264/")
{
    Bytes b;
    FILE* f = std::fopen((std::string(URDPC_TEST_DATA_DIR) + dir + name).c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

// FNV-1a 64 of the picture as I420 rows: Y, then U, then V
uint64_t digest(const DecodedPicture& p)
{
    uint64_t h = 0xcbf29ce484222325ull;
    auto add = [&](uint8_t v) { h = (h ^ v) * 0x100000001b3ull; };
    const uint32_t w = p.width, ht = p.height, cw = (w + 1) / 2, ch = (ht + 1) / 2;
    if (const PlanarPicture* pp = p.planar()) {
        for (uint32_t r = 0; r < ht; r++)
            for (uint32_t x = 0; x < w; x++)
                add(pp->plane[0][static_cast<size_t>(r) * static_cast<size_t>(pp->stride[0]) + x]);
        for (int k = 1; k < 3; k++)
            for (uint32_t r = 0; r < ch; r++)
                for (uint32_t x = 0; x < cw; x++)
                    add(pp->plane[k][static_cast<size_t>(r) * static_cast<size_t>(pp->stride[k]) + x]);
        return h;
    }
#if defined(__APPLE__)
    if (p.kind == DecodedPicture::Kind::CVPixelBuffer) {
        auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
            return 0;
        const auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (uint32_t r = 0; r < ht; r++)
            for (uint32_t x = 0; x < w; x++)
                add(y[r * ys + x]);
        for (int k = 0; k < 2; k++)  // NV12: U and V interleaved
            for (uint32_t r = 0; r < ch; r++)
                for (uint32_t x = 0; x < cw; x++)
                    add(uv[r * uvs + 2 * x + static_cast<uint32_t>(k)]);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        return h;
    }
#endif
    return 0;
}

struct Stream
{
    const char* file;
    uint32_t w, h;
    std::vector<Bytes> aus;
    std::vector<uint64_t> want;  // per picture
};

std::vector<Stream> streams;

int max_threads()
{
    const int half = static_cast<int>(std::thread::hardware_concurrency() / 2);
    return std::clamp(half, 1, 8);
}

void load()
{
    streams = {{"high_200x120.h264", 200, 120, {}, {}},
               {"baseline_176x144.h264", 176, 144, {}, {}},
               {"fade_200x120.h264", 200, 120, {}, {}},
               {"motion4x4_320x240.h264", 320, 240, {}, {}},
               {"motion8x8_320x240.h264", 320, 240, {}, {}}};
    for (auto& s : streams) {
        s.aus = split_access_units(read_file(s.file));
        CHECK(s.aus.size() >= 12);
        // the reference: the software decoder alone, with copies
        set_software_zero_copy(false);
        std::string err;
        auto d = make_software_decoder(&err);
        set_software_zero_copy(true);
        for (const auto& au : s.aus) {
            DecodedPicture p;
            CHECK(d && d->decode(au, &p) && p && p.width == s.w && p.height == s.h);
            s.want.push_back(p ? digest(p) : 0);
        }
    }
}

struct Mode
{
    const char* name;
    DecoderChoice choice;
    bool zero_copy;
};

std::vector<std::unique_ptr<DecodeLane>> make_lanes(const Mode& m)
{
    std::vector<std::unique_ptr<DecodeLane>> lanes;
    set_software_zero_copy(m.zero_copy);
    for (size_t i = 0; i < streams.size(); i++) {
        std::string err;
        auto d = make_video_decoder(m.choice, VideoRange::Auto, &err);
        CHECK(d != nullptr);
        if (!d)
            break;
        lanes.push_back(std::make_unique<DecodeLane>(std::move(d)));
    }
    set_software_zero_copy(true);
    return lanes;
}

size_t frames()
{
    size_t n = 0;
    for (const auto& s : streams)
        n = std::max(n, s.aus.size());
    return n;
}

uint64_t take_errors(std::vector<std::unique_ptr<DecodeLane>>& lanes)
{
    uint64_t errors = 0, us = 0;
    for (auto& l : lanes)
        l->take_counts(&errors, &us);
    return errors;
}

// one unit per lane, End Frame, pictures read; two held per lane
void frame_by_frame(const Mode& m, int threads)
{
    auto lanes = make_lanes(m);
    if (lanes.size() != streams.size())
        return;
    DecodePool pool(threads);
    struct Held
    {
        DecodedPicture p;
        uint64_t digest;
    };
    std::vector<std::deque<Held>> held(lanes.size());
    int wrong = 0, changed = 0, missing = 0;
    for (size_t f = 0; f < frames(); f++) {
        for (size_t i = 0; i < lanes.size(); i++)
            if (f < streams[i].aus.size())
                pool.submit(*lanes[i], streams[i].aus[f]);
        pool.wait();
        for (size_t i = 0; i < lanes.size(); i++) {
            if (f >= streams[i].aus.size())
                continue;
            const DecodedPicture& p = lanes[i]->picture();
            if (!p) {
                missing++;
                continue;
            }
            const uint64_t d = digest(p);
            wrong += d != streams[i].want[f];
            // what is still shown has not changed meanwhile
            for (const Held& h : held[i])
                changed += digest(h.p) != h.digest;
            held[i].push_back({p, d});
            if (held[i].size() > 2)
                held[i].pop_front();
        }
    }
    if (wrong || changed || missing)
        std::fprintf(stderr, "%s, %d threads: %d wrong, %d changed, %d missing\n", m.name, threads, wrong, changed,
                     missing);
    CHECK_EQ(wrong, 0);
    CHECK_EQ(changed, 0);
    CHECK_EQ(missing, 0);
    CHECK_EQ(take_errors(lanes), uint64_t{0});
}

// all the units in one go, one wait: each lane's last picture
void all_at_once(const Mode& m, int threads)
{
    auto lanes = make_lanes(m);
    if (lanes.size() != streams.size())
        return;
    DecodePool pool(threads);
    for (size_t f = 0; f < frames(); f++)
        for (size_t i = 0; i < lanes.size(); i++)
            if (f < streams[i].aus.size())
                pool.submit(*lanes[i], streams[i].aus[f]);
    pool.wait();
    for (size_t i = 0; i < lanes.size(); i++)
        CHECK(lanes[i]->picture() && digest(lanes[i]->picture()) == streams[i].want.back());
    CHECK_EQ(take_errors(lanes), uint64_t{0});
}

// a lane per stream, its units in runs of 1 to 4 with a wait after some
// runs (as frames with several bands of one surface): each wait's picture
// is the last submitted one's
void uneven(const Mode& m, int threads)
{
    auto lanes = make_lanes(m);
    if (lanes.size() != streams.size())
        return;
    DecodePool pool(threads);
    std::vector<size_t> next(lanes.size(), 0);
    int wrong = 0;
    for (unsigned step = 0;; step++) {
        bool any = false;
        for (size_t i = 0; i < lanes.size(); i++) {
            const size_t run = 1 + (step * 7 + i * 3) % 4;
            for (size_t k = 0; k < run && next[i] < streams[i].aus.size(); k++, next[i]++) {
                pool.submit(*lanes[i], streams[i].aus[next[i]]);
                any = true;
            }
        }
        if (!any)
            break;
        if (step % 3 == 2)
            continue;  // no End Frame this time
        pool.wait();
        for (size_t i = 0; i < lanes.size(); i++)
            if (next[i] > 0)
                wrong += !lanes[i]->picture() || digest(lanes[i]->picture()) != streams[i].want[next[i] - 1];
    }
    pool.wait();
    CHECK_EQ(wrong, 0);
    CHECK_EQ(take_errors(lanes), uint64_t{0});
}

// the reference: the software decoder alone, with copies
std::vector<uint64_t> reference(const std::vector<Bytes>& aus, uint32_t w, uint32_t h)
{
    std::vector<uint64_t> want;
    set_software_zero_copy(false);
    std::string err;
    auto d = make_software_decoder(&err);
    set_software_zero_copy(true);
    for (const auto& au : aus) {
        DecodedPicture p;
        CHECK(d && d->decode(au, &p) && p && p.width == w && p.height == h);
        want.push_back(p ? digest(p) : 0);
    }
    return want;
}

void avc444_one_stream(const Mode& m, int threads)
{
    static const std::vector<Bytes> aus = split_access_units(read_file("one_stream_v2.h264", "/avc444/"));
    static const std::vector<uint64_t> want = reference(aus, 1008, 128);
    CHECK(aus.size() == 16);
    // the views differ (else a mix-up would pass)
    CHECK(want.size() == 16 && want[0] != want[1]);
    set_software_zero_copy(m.zero_copy);
    std::string err;
    auto d = make_video_decoder(m.choice, VideoRange::Auto, &err);
    CHECK(d != nullptr);
    if (!d || want.size() != aus.size())
        return;
    DecodeLane lane(std::move(d));
    DecodePool pool(threads);
    int wrong = 0;
    for (size_t f = 0; f + 1 < aus.size(); f += 2) {
        pool.submit(lane, aus[f], DecodeLane::kMain);
        pool.submit(lane, aus[f + 1], DecodeLane::kAux);
        pool.wait();
        const DecodedPicture& main = lane.picture(DecodeLane::kMain);
        const DecodedPicture& aux = lane.picture(DecodeLane::kAux);
        wrong += !main || digest(main) != want[f];
        wrong += !aux || digest(aux) != want[f + 1];
    }
    if (wrong)
        std::fprintf(stderr, "AVC444 one stream, %s, %d threads: %d pictures wrong\n", m.name, threads, wrong);
    CHECK_EQ(wrong, 0);
    uint64_t errors = 0, us = 0;
    lane.take_counts(&errors, &us);
    CHECK_EQ(errors, uint64_t{0});
}

}  // namespace

int main()
{
    load();
    std::vector<Mode> modes = {{"sw", DecoderChoice::Software, true},
                               {"sw-c", DecoderChoice::SoftwareC, true},
                               {"sw, copies", DecoderChoice::Software, false}};
    {
        std::string err;
        if (make_platform_decoder(&err))
            modes.push_back({"hw", DecoderChoice::Hardware, true});
        else
            std::fprintf(stderr, "no hardware decoder here: not tested (%s)\n", err.c_str());
    }
    for (const Mode& m : modes)
        for (int threads = 0; threads <= max_threads(); threads++) {
            frame_by_frame(m, threads);
            all_at_once(m, threads);
            uneven(m, threads);
            avc444_one_stream(m, threads);
        }
    std::printf("modes %zu, pool sizes 0..%d\n", modes.size(), max_threads());
    return test::result();
}
