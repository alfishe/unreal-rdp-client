// SPDX-License-Identifier: GPL-3.0-or-later
// Session: what the connection thread hands to the UI. A fake decoder
// stands in for the real ones (make_video_decoder is defined here), and a
// fake AVC444 combiner for the GPU's (make_avc444_combiner), so this runs on
// every platform without a GPU.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

#include "app/session.h"
#include "check.h"

using namespace urdpc;

namespace {

std::atomic<int> decoders{0};
// the units' first bytes, in the order the (last made) decoder took them;
// decoders run on the decode pool's threads, several at once
std::mutex fed_mx;
std::vector<int> fed;
bool no_decoder = false;
VideoRange last_range = VideoRange::Auto;  // what the session asked the decoder for
DecoderChoice last_choice = DecoderChoice::Auto;

// "decodes" an access unit whose first byte is the picture's width / 8;
// 0xFF fails, 0 holds the picture back, 0xFE waits until the gate opens
std::mutex gate_mx;
std::condition_variable gate_cv;
bool gate_open = true;
class FakeDecoder : public VideoDecoder
{
public:
    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        if (!annexb.empty()) {
            std::lock_guard lk(fed_mx);
            fed.push_back(annexb[0]);
        }
        if (!annexb.empty() && annexb[0] == 0xFE) {
            std::unique_lock lk(gate_mx);
            // at most 2 s: a session that waits for it fails, not hangs
            gate_cv.wait_for(lk, std::chrono::seconds(2), [] { return gate_open; });
        }
        if (annexb.empty() || annexb[0] == 0xFF)
            return false;
        if (annexb[0] == 0)
            return true;
        out->kind = DecodedPicture::Kind::None;
        out->handle = std::make_shared<int>(annexb[0]);
        out->width = annexb[0] * 8u;
        out->height = 64;
        return true;
    }
    std::string name() const override { return "fake"; }
};

}  // namespace

namespace urdpc {
std::unique_ptr<VideoDecoder> make_video_decoder(DecoderChoice choice, VideoRange range, std::string* err)
{
    last_range = range;
    last_choice = choice;
    if (no_decoder) {
        *err = "none here";
        return nullptr;
    }
    decoders++;
    return std::make_unique<FakeDecoder>();
}
}  // namespace urdpc

namespace {

bool no_combiner = false;

// "combines": a picture whose handle holds 1000 + the main picture's value,
// and what it was called with
struct CombineCall
{
    int main, aux;
    Avc444Version v;
    uint32_t layout_width;
    ChromaMask mask;
    bool filter;
};
std::vector<CombineCall> combines;

class FakeCombiner : public Avc444Combiner
{
public:
    std::string name() const override { return "fake"; }
    DecodedPicture combine(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                           uint32_t layout_width, const ChromaMask& mask, bool filter, std::string*) override
    {
        const int m = *static_cast<int*>(main.handle.get()), a = *static_cast<int*>(aux.handle.get());
        combines.push_back({m, a, v, layout_width, mask, filter});
        DecodedPicture r = main;
        r.kind = DecodedPicture::Kind::BGRA;
        r.handle = std::make_shared<int>(1000 + m);
        return r;
    }
};

}  // namespace

namespace urdpc {
std::unique_ptr<Avc444Combiner> make_avc444_combiner(std::string* err)
{
    if (no_combiner) {
        *err = "none here";
        return nullptr;
    }
    return std::make_unique<FakeCombiner>();
}
bool avc444_combiner_available()
{
    return !no_combiner;
}
}  // namespace urdpc

namespace {

// an AVC420 bitmap: no region rectangles, then the "bitstream"
Bytes avc(uint8_t first)
{
    Writer w;
    w.u32le(0);
    w.u8(first);
    w.u8(0);
    return w.take();
}

// an AVC420 metablock with region rectangles, then the "bitstream"
Bytes avc_regions(uint8_t first, const std::vector<GfxRect>& rects)
{
    Writer w;
    w.u32le(static_cast<uint32_t>(rects.size()));
    for (const GfxRect& r : rects) {
        w.u16le(r.left);
        w.u16le(r.top);
        w.u16le(r.right);
        w.u16le(r.bottom);
    }
    for (size_t i = 0; i < rects.size(); i++) {
        w.u8(22);
        w.u8(100);
    }
    w.u8(first);
    w.u8(0);
    return w.take();
}

// an AVC444 bitmap: LC, stream 1, and stream 2 if LC is 0
Bytes avc444(uint8_t lc, const Bytes& s1, const Bytes& s2 = {})
{
    Writer w;
    w.u32le(static_cast<uint32_t>(lc) << 30 | static_cast<uint32_t>(s1.size()));
    w.bytes(s1);
    if (lc == 0)
        w.bytes(s2);
    return w.take();
}

GfxWireToSurface1 wire(uint16_t surface, const Bytes& bitmap, uint16_t codec = kCodecAvc420)
{
    GfxWireToSurface1 v;
    v.surface = surface;
    v.codec = codec;
    v.bitmap = bitmap;
    return v;
}

uint32_t packed(uint32_t h, uint32_t m, uint32_t s, uint32_t ms)
{
    return h << 22 | m << 16 | s << 10 | ms;
}

// threads: the decode pool's (0: on this thread)
void test_frames(int threads)
{
    decoders = 0;
    int wakes = 0;
    Session s([&] { wakes++; }, nullptr, true);  // --ack-on-present
    s.set_decode_threads(threads);
    s.on_active(1280, 720);
    Update u = s.take();
    CHECK(u.desktop && u.desktop->width == 1280 && wakes == 1);
    CHECK(s.take().frames.empty());  // taken

    s.on_create_surface({1, 640, 64, 0x20});
    s.on_create_surface({2, 640, 64, 0x20});
    s.on_map_surface({1, 0, 0});
    s.on_map_surface_scaled({2, 0, 64, 1280, 128});
    const Bytes a = avc(80), b = avc(40);
    s.on_start_frame({packed(13, 45, 7, 123), 1});
    s.on_wire_to_surface1(wire(1, a));
    s.on_wire_to_surface1(wire(2, b));
    CHECK(!s.on_end_frame(1));  // acknowledged by the UI, not here
    s.flush();
    u = s.take();
    CHECK(u.frames.size() == 1);
    const Frame& f = u.frames[0];
    CHECK(f.id == 1u && f.ts == ((13u * 60 + 45) * 60 + 7) * 1000 + 123);
    CHECK(f.layers.size() == 2);
    // surface 1: a picture wider than the surface is cut to it
    CHECK(f.layers[0].src_width == 640 && f.layers[0].width == 640 && f.layers[0].x == 0);
    // surface 2: scaled, its picture narrower than the surface
    CHECK(f.layers[1].src_width == 320 && f.layers[1].width == 1280 && f.layers[1].height == 128 &&
          f.layers[1].y == 64);
    CHECK(decoders == 2 && s.stats().frames == 1 && s.stats().bytes == a.size() + b.size());
    CHECK(last_range == VideoRange::Auto);  // the stream decides unless told otherwise
    CHECK(last_choice == DecoderChoice::Auto);
    {
        // --video-range reaches the decoder
        Session r([] {});
        r.set_decode_threads(threads);
        r.set_video_range(VideoRange::Limited);
        r.set_decoder(DecoderChoice::Software);
        r.on_active(640, 64);
        r.on_create_surface({1, 640, 64, 0x20});
        r.on_start_frame({0, 1});
        r.on_wire_to_surface1(wire(1, avc(80)));
        CHECK(last_range == VideoRange::Limited);
        CHECK(last_choice == DecoderChoice::Software);
    }
    {
        // --dump-h264: the first surface's stream as received, the others not
        const char* path = "test_session_dump.h264";
        std::remove(path);
        {
            Session r([] {});
            r.set_decode_threads(threads);
            r.set_h264_dump(path);
            r.on_active(640, 64);
            r.on_create_surface({1, 640, 64, 0x20});
            r.on_create_surface({2, 640, 64, 0x20});
            r.on_start_frame({0, 1});
            r.on_wire_to_surface1(wire(1, avc(80)));
            r.on_wire_to_surface1(wire(2, avc(40)));
            r.on_wire_to_surface1(wire(1, avc(16)));
            // surface 1 gone (a resize): surface 2 goes on
            r.on_delete_surface(1);
            r.on_wire_to_surface1(wire(2, avc(24)));
        }
        FILE* f = std::fopen(path, "rb");
        CHECK(f != nullptr);
        if (f) {
            uint8_t got[8] = {};
            const size_t n = std::fread(got, 1, sizeof got, f);
            std::fclose(f);
            // each bitstream is two bytes: `first`, 0
            CHECK(n == 6 && got[0] == 80 && got[1] == 0 && got[2] == 16 && got[3] == 0 && got[4] == 24 && got[5] == 0);
        }
        std::remove(path);
    }

    // an unstamped frame; a picture held back keeps the previous one
    const Bytes held = avc(0);
    s.on_wire_to_surface1(wire(1, held));
    s.on_end_frame(2);
    s.flush();
    u = s.take();
    CHECK(u.frames.size() == 1 && !u.frames[0].ts && u.frames[0].layers.size() == 2);
    CHECK(u.frames[0].layers[0].src_width == 640);

    // errors: decode failure, broken AVC420, other codecs, unknown surface
    const Bytes bad = avc(0xFF), broken = {1, 0};
    s.on_wire_to_surface1(wire(1, bad));
    s.on_wire_to_surface1(wire(1, broken));
    s.on_wire_to_surface1(wire(9, a));
    s.on_wire_to_surface1(wire(1, a, 9));
    GfxWireToSurface2 w2;
    w2.bitmap = a;
    s.on_wire_to_surface2(w2);
    s.on_solid_fill({});
    s.on_surface_to_surface({});
    s.on_cache_to_surface({});
    s.on_end_frame(3);
    s.flush();
    CHECK(s.stats().decode_errors == 2);
    // unmapped and deleted surfaces are not drawn
    s.on_delete_surface(2);
    s.on_end_frame(4);
    s.flush();
    u = s.take();
    CHECK(u.frames.size() == 2 && u.frames[1].layers.size() == 1);

    // reset graphics: the surfaces are gone, an empty frame at once
    GfxResetGraphics r;
    r.width = 1920;
    r.height = 1080;
    r.monitors.resize(2);
    s.on_reset_graphics(r);
    s.flush();
    u = s.take();
    CHECK(u.desktop && u.desktop->width == 1920 && u.frames.size() == 1 && u.frames[0].layers.empty() &&
          !u.frames[0].id);
    s.on_end_frame(5);
    s.flush();
    CHECK(s.take().frames[0].layers.empty());
}

// Default: a frame is acknowledged once decoded, at the end of the frame,
// however long the UI holds it back for its sound. Regression: acknowledged
// only once shown, the A/V delay (~130 ms) looked like network delay and the
// server's flow control cut 60 fps video to ~40 (stutter in full screen video).
void test_ack_when_decoded()
{
    Session s([] {});
    std::vector<uint32_t> acked;  // the finishing thread's; read after flush()
    s.set_frame_ack([&](uint32_t id) { acked.push_back(id); });
    s.on_active(1280, 720);
    s.on_create_surface({1, 640, 64, 0x20});
    s.on_map_surface({1, 0, 0});
    s.on_start_frame({packed(13, 45, 7, 123), 7});
    s.on_wire_to_surface1(wire(1, avc(80)));
    CHECK(!s.on_end_frame(7));  // not by RdpClient at once: once decoded
    s.flush();
    CHECK(acked == std::vector<uint32_t>({7}));
    Update u = s.take();
    CHECK(u.frames.size() == 1 && !u.frames[0].id && u.frames[0].layers.size() == 1);
    // more than the UI keeps: replaced ones need no acknowledgement either;
    // every one acknowledged once decoded, in order
    for (uint32_t i = 0; i < 40; i++)
        s.on_end_frame(100 + i);
    s.flush();
    u = s.take();
    CHECK(u.frames.size() == 32 && u.frame_ids.empty());
    for (const auto& f : u.frames)
        CHECK(!f.id);
    CHECK(acked.size() == 41 && acked.back() == 139);
    bool ordered = true;
    for (size_t i = 1; i < acked.size(); i++)
        ordered = ordered && acked[i] > acked[i - 1];
    CHECK(ordered);
}

// The bug this guards (2026-11-28, the sound stuttered with 4K video): the
// I/O thread waited at every End Frame until the frame was decoded, and the
// sound it reads meanwhile came in bursts the player cut back. End Frame
// returns while the decoder is still busy; the frame comes once decoded.
void test_end_frame_does_not_wait_for_decoding()
{
    Session s([] {});
    s.set_decode_threads(2);
    s.on_active(640, 64);
    s.on_create_surface({1, 640, 64, 0x20});
    s.on_map_surface({1, 0, 0});
    {
        std::lock_guard lk(gate_mx);
        gate_open = false;  // the decoder holds the next unit until opened
    }
    s.on_start_frame({0, 1});
    s.on_wire_to_surface1(wire(1, avc(0xFE)));
    const auto t0 = std::chrono::steady_clock::now();
    s.on_end_frame(1);
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took < std::chrono::milliseconds(50));
    CHECK(s.take().frames.empty());  // not decoded yet: nothing to show
    {
        std::lock_guard lk(gate_mx);
        gate_open = true;
    }
    gate_cv.notify_all();
    s.flush();
    Update u = s.take();
    CHECK(u.frames.size() == 1 && u.frames[0].layers.size() == 1 && u.frames[0].layers[0].src_width == 640);
}

void test_bounded_queue()
{
    Session s([] {}, nullptr, true);  // --ack-on-present
    // the UI takes nothing for a while: at most 32 wait, the rest are
    // handed back for acknowledgement
    for (uint32_t i = 1; i <= 40; i++)
        s.on_end_frame(i);
    s.flush();
    Update u = s.take();
    CHECK(u.frames.size() == 32 && u.frames.front().id == 9u && u.frames.back().id == 40u);
    CHECK(u.frame_ids.size() == 8 && u.frame_ids.front() == 1 && u.frame_ids.back() == 8);
}

void test_no_decoder_and_rest()
{
    no_decoder = true;
    Session s([] {});
    s.on_create_surface({1, 64, 64, 0x20});
    s.on_map_surface({1, 0, 0});
    const Bytes a = avc(8);
    s.on_wire_to_surface1(wire(1, a));
    s.on_wire_to_surface1(wire(1, a));  // said once
    s.on_end_frame(1);
    s.flush();
    CHECK(s.take().frames[0].layers.empty());
    no_decoder = false;

    // pointer: positions in order, only the last shape
    PointerEvent pos, shape, hidden;
    pos.kind = PointerEvent::Kind::Position;
    shape.kind = PointerEvent::Kind::Shape;
    hidden.kind = PointerEvent::Kind::Hidden;
    pos.x = 1;
    s.on_pointer(pos);
    s.on_pointer(shape);
    pos.x = 2;
    s.on_pointer(pos);
    s.on_pointer(hidden);
    Update u = s.take();
    CHECK(u.pointers.size() == 3 && u.pointers[0].x == 1 && u.pointers[1].x == 2 &&
          u.pointers[2].kind == PointerEvent::Kind::Hidden);

    s.on_display_control({});
    CHECK(s.take().display_control == true);
    // sound without a player: nothing, no delay
    SoundBlock b;
    CHECK(s.on_sound(b) == 0);
    CHECK(s.stats().audio.empty());
    // the sound format for the title, at once (without pictures), and anew
    // when it changes
    AudioFormat opus{0x704F, 2, 48000, 16000, 1, 16, {}}, pcm{1, 2, 44100, 176400, 4, 16, {}};
    b.wire_format = &opus;
    s.on_sound(b);
    CHECK(s.stats().audio == "Opus 48 kHz");
    b.wire_format = &pcm;
    s.on_sound(b);
    CHECK(s.stats().audio == "PCM 44.1 kHz");
    AudioFormat odd{0x1234, 2, 8000, 0, 1, 16, {}};
    CHECK(audio_format_label(odd) == "? 8 kHz");
    b.wire_format = nullptr;
    s.on_sound_closed();
    s.ended("bye", true);
    u = s.take();
    CHECK(u.ended && u.failed);
}

}  // namespace

int value(const Layer& l)
{
    return l.picture.handle ? *static_cast<int*>(l.picture.handle.get()) : -1;
}

// AVC444: the two views (one H.264 stream, MS-RDPEGFX) on one decoder, the
// main view's unit first, each output that unit's view; combined at End Frame with the
// chroma of each 16x16 block fresh or not by the frames' regions (LC 0 and
// 2 make it fresh, LC 1 and AVC420 stale); not again without new video
void test_avc444(int threads)
{
    decoders = 0;
    combines.clear();
    Session s([] {});
    s.set_decode_threads(threads);
    s.on_active(640, 64);
    s.on_create_surface({1, 640, 64, 0x20});
    s.on_map_surface({1, 0, 0});
    const GfxRect all{0, 0, 640, 64}, first{0, 0, 16, 16}, odd{20, 17, 21, 18};
    auto frame = [&](uint32_t id, const Bytes& bitmap, uint16_t codec) {
        s.on_start_frame({0, id});
        if (!bitmap.empty())
            s.on_wire_to_surface1(wire(1, bitmap, codec));
        s.on_end_frame(id);
        s.flush();
        Update u = s.take();
        CHECK(u.frames.size() == 1 && u.frames[0].layers.size() == 1);
        return u.frames.empty() || u.frames[0].layers.empty() ? Layer{} : u.frames[0].layers[0];
    };
    // AVC420 first: one decoder, no combining
    CHECK(s.stats().video.empty());  // the title: nothing before a picture
    Layer l = frame(1, avc(10), kCodecAvc420);
    CHECK(value(l) == 10 && decoders == 1 && combines.empty());
    CHECK(s.stats().video == "AVC420");
    // LC 0, AVC444v2: both views through the same decoder, in the stream's
    // order, combined, all fresh
    fed.clear();
    l = frame(2, avc444(0, avc_regions(80, {all}), avc_regions(30, {all})), kCodecAvc444v2);
    CHECK(decoders == 1 && combines.size() == 1 && s.stats().video == "AVC444v2");
    CHECK(fed == std::vector<int>({80, 30}));
    CHECK(value(l) == 1080 && l.picture.kind == DecodedPicture::Kind::BGRA);
    CHECK(!combines.empty() && combines.back().main == 80 && combines.back().aux == 30 &&
          combines.back().v == Avc444Version::V2 && combines.back().layout_width == 640 && combines.back().filter);
    CHECK(!combines.empty() && combines.back().mask.cols == 40 && combines.back().mask.rows == 4 &&
          combines.back().mask.all());
    // nothing new: the combined picture again, not combined again
    l = frame(3, {}, 0);
    CHECK(value(l) == 1080 && combines.size() == 1);
    // LC 1 in the first block: its chroma stale, the rest fresh
    l = frame(4, avc444(1, avc_regions(72, {first})), kCodecAvc444v2);
    CHECK(combines.size() == 2 && value(l) == 1072);
    if (combines.size() == 2) {
        const ChromaMask& m = combines.back().mask;
        CHECK(m.fresh[0] == 0 && m.fresh[1] == 1 && m.fresh[40] == 1);
        CHECK(combines.back().aux == 30);  // the auxiliary view as it was
    }
    // LC 2 there: fresh again, the main view as it was
    l = frame(5, avc444(2, avc_regions(31, {first})), kCodecAvc444v2);
    CHECK(combines.size() == 3 && value(l) == 1072);
    if (combines.size() == 3)
        CHECK(combines.back().mask.all() && combines.back().main == 72 && combines.back().aux == 31);
    // AVC420 on the surface: chroma stale where it changed, a rectangle
    // inside a block makes the whole block stale (here 1,1)
    l = frame(6, avc_regions(64, {odd}), kCodecAvc420);
    CHECK(combines.size() == 4 && value(l) == 1064);
    if (combines.size() == 4) {
        const ChromaMask& m = combines.back().mask;
        CHECK(m.fresh[41] == 0 && m.fresh[40] == 1 && m.fresh[42] == 1 && m.fresh[1] == 1 && m.fresh[0] == 1);
    }
    // AVC444 (v1) with LC 0 over all of it
    l = frame(7, avc444(0, avc_regions(50, {all}), avc_regions(20, {all})), kCodecAvc444);
    CHECK(combines.size() == 5 && value(l) == 1050);
    if (combines.size() == 5)
        CHECK(combines.back().v == Avc444Version::V1 && combines.back().mask.all());
    CHECK(s.stats().video == "AVC444");
    // all stale: the main view alone, no combining
    l = frame(8, avc_regions(40, {all}), kCodecAvc420);
    CHECK(combines.size() == 5 && value(l) == 40 && l.picture.kind == DecodedPicture::Kind::None);
    CHECK(decoders == 1);
    // a bad LC 3 bitmap counts as an error
    const uint64_t errors = s.stats().decode_errors;
    frame(9, avc444(3, avc_regions(1, {all})), kCodecAvc444v2);
    CHECK(s.stats().decode_errors == errors + 1);
}

// no combiner here: the chroma is dropped, the main view shown
void test_avc444_no_combiner()
{
    no_combiner = true;
    decoders = 0;
    combines.clear();
    Session s([] {});
    s.set_decode_threads(0);
    s.on_active(640, 64);
    s.on_create_surface({1, 640, 64, 0x20});
    s.on_map_surface({1, 0, 0});
    s.on_start_frame({0, 1});
    s.on_wire_to_surface1(wire(1, avc444(0, avc(80), avc(30)), kCodecAvc444v2));
    s.on_end_frame(1);
    s.flush();
    Update u = s.take();
    CHECK(u.frames.size() == 1 && u.frames[0].layers.size() == 1 && value(u.frames[0].layers[0]) == 80);
    CHECK(decoders == 1 && combines.empty());
    no_combiner = false;
}

int main()
{
    test_frames(0);
    test_frames(2);
    test_frames(DecodePool::kAuto);
    test_ack_when_decoded();
    test_end_frame_does_not_wait_for_decoding();
    test_bounded_queue();
    test_no_decoder_and_rest();
    test_avc444(0);
    test_avc444(2);
    test_avc444_no_combiner();
    return test::result();
}
