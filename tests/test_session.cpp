// SPDX-License-Identifier: GPL-3.0-or-later
// Session: what the connection thread hands to the UI. A fake decoder
// stands in for the real ones (make_video_decoder is defined here), and a
// fake AVC444 combiner for the GPU's (make_avc444_combiner), so this runs on
// every platform without a GPU. Canvases are published by a fake too
// (make_canvas_publisher: the image itself), and video goes into a canvas
// as a fill with the fake picture's value (picture_to_canvas).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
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

// published canvases: the image, in a picture of no kind; the damage told
// (as "l,t,r,b " each, "all" for null)
int publishes = 0;
std::string last_damage;
class FakePublisher : public CanvasPublisher
{
public:
    DecodedPicture publish(const Image& im, const std::vector<GfxRect>* damage, std::string*) override
    {
        publishes++;
        last_damage.clear();
        if (!damage)
            last_damage = "all";
        else
            for (const GfxRect& r : *damage)
                last_damage += std::to_string(r.left) + "," + std::to_string(r.top) + "," + std::to_string(r.right) +
                               "," + std::to_string(r.bottom) + " ";
        DecodedPicture r;
        r.kind = DecodedPicture::Kind::None;
        r.handle = std::make_shared<Image>(im);
        r.width = im.width;
        r.height = im.height;
        return r;
    }
};

// video into a canvas: its rectangles filled with the fake picture's value
// (blue), and what was asked
std::vector<std::vector<GfxRect>> to_canvas;

}  // namespace

namespace urdpc {
std::unique_ptr<CanvasPublisher> make_canvas_publisher(int)
{
    return std::make_unique<FakePublisher>();
}
bool picture_to_canvas(const DecodedPicture& pic, const std::vector<GfxRect>& rects, Canvas* dst, std::string*)
{
    to_canvas.push_back(rects);
    for (const GfxRect& r : rects)
        dst->fill(r, static_cast<uint32_t>(*static_cast<int*>(pic.handle.get())));
    return true;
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
    CHECK(u.frames.size() == 4 && u.frame_ids.empty());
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
    // the UI takes nothing for a while: at most 4 wait (each holds its
    // pictures), the rest are handed back for acknowledgement
    for (uint32_t i = 1; i <= 40; i++)
        s.on_end_frame(i);
    s.flush();
    Update u = s.take();
    CHECK(u.frames.size() == 4 && u.frames.front().id == 37u && u.frames.back().id == 40u);
    CHECK(u.frame_ids.size() == 36 && u.frame_ids.front() == 1 && u.frame_ids.back() == 36);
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

// a canvas layer's pixel as 0xAARRGGBB
uint32_t pixel(const Layer& l, uint32_t x, uint32_t y)
{
    const auto* im = static_cast<const Image*>(l.picture.handle.get());
    if (!im || x >= im->width || y >= im->height)
        return 0;
    const uint8_t* p = im->px.data() + (static_cast<size_t>(y) * im->width + x) * 4;
    return static_cast<uint32_t>(p[3]) << 24 | p[2] << 16 | p[1] << 8 | p[0];
}

// Surfaces drawn with more than video (Windows): fills, copies, the bitmap
// cache, CPU codecs and video into canvases, run in the order they came at
// End Frame and published when changed
void test_canvas(int threads)
{
    publishes = 0;
    to_canvas.clear();
    Session s([] {});
    s.set_decode_threads(threads);
    s.on_active(64, 96);
    s.on_create_surface({1, 64, 32, 0x20});
    s.on_create_surface({2, 16, 16, 0x20});  // offscreen
    s.on_map_surface({1, 0, 0});
    auto frame = [&](uint32_t id, const std::function<void()>& draw) {
        s.on_start_frame({0, id});
        draw();
        s.on_end_frame(id);
        s.flush();
        Update u = s.take();
        CHECK(u.frames.size() == 1);
        return u.frames.empty() ? std::vector<Layer>{} : u.frames[0].layers;
    };
    auto fill = [&](uint16_t surface, GfxRect r, uint32_t bgra) { s.on_solid_fill({surface, bgra, {r}}); };
    const uint8_t raw[8] = {1, 2, 3, 0, 4, 5, 6, 0};  // two X R G B pixels, X 0
    std::vector<Layer> ls = frame(1, [&] {
        fill(1, {0, 0, 8, 8}, 0x00112233);
        fill(2, {0, 0, 16, 16}, 0x00445566);
        s.on_surface_to_surface({2, 1, {0, 0, 4, 4}, {{10, 0}}});
        GfxWireToSurface1 w = wire(1, {}, kCodecUncompressed);
        w.dest = {20, 0, 22, 1};
        w.bitmap = ByteView(raw, sizeof raw);
        s.on_wire_to_surface1(w);
    });
    CHECK(ls.size() == 1 && publishes == 1);  // the offscreen surface not shown
    CHECK(last_damage == "all");              // a new canvas
    if (ls.size() == 1) {
        CHECK(ls[0].src_width == 64 && ls[0].src_height == 32);
        CHECK(pixel(ls[0], 0, 0) == 0xFF112233 && pixel(ls[0], 7, 7) == 0xFF112233);
        CHECK(pixel(ls[0], 10, 0) == 0xFF445566 && pixel(ls[0], 13, 3) == 0xFF445566 &&
              pixel(ls[0], 14, 0) == 0xFF000000);
        CHECK(pixel(ls[0], 20, 0) == 0xFF030201 && pixel(ls[0], 21, 0) == 0xFF060504);
        CHECK(pixel(ls[0], 30, 20) == 0xFF000000);  // a new canvas: black, opaque
    }
    // nothing drawn: the same picture, not published again
    const DecodedPicture shown = ls.empty() ? DecodedPicture{} : ls[0].picture;
    ls = frame(2, [] {});
    CHECK(ls.size() == 1 && publishes == 1 && !ls.empty() && ls[0].picture.handle == shown.handle);
    // the cache: taken before the fill over it (the slot's older pixels
    // replaced), put back after it
    ls = frame(3, [&] {
        s.on_surface_to_cache({1, 0, 5, {30, 20, 38, 28}});
        s.on_surface_to_cache({1, 0, 5, {0, 0, 8, 8}});
        fill(1, {0, 0, 8, 8}, 0x00FF0000);
        s.on_cache_to_surface({5, 1, {{40, 10}, {50, 20}}});
        // the same pixels again: only the damage they make
        s.on_surface_to_surface({2, 1, {0, 0, 4, 4}, {{10, 0}}});
        GfxWireToSurface1 w = wire(1, {}, kCodecUncompressed);
        w.dest = {20, 0, 22, 1};
        w.bitmap = ByteView(raw, sizeof raw);
        s.on_wire_to_surface1(w);
    });
    CHECK(ls.size() == 1 && publishes == 2);
    // what changed since the last publish (the cache taken: nothing)
    CHECK(last_damage == "0,0,8,8 40,10,48,18 50,20,58,28 10,0,14,4 20,0,22,1 ");
    if (ls.size() == 1) {
        CHECK(pixel(ls[0], 0, 0) == 0xFFFF0000);
        CHECK(pixel(ls[0], 40, 10) == 0xFF112233 && pixel(ls[0], 47, 17) == 0xFF112233 &&
              pixel(ls[0], 48, 10) == 0xFF000000);
        CHECK(pixel(ls[0], 50, 20) == 0xFF112233 && pixel(ls[0], 57, 27) == 0xFF112233);  // clipped at the bottom
    }
    // evicted: the slot is empty, an error, nothing drawn
    uint64_t errors = s.stats().decode_errors;
    frame(4, [&] {
        s.on_evict_cache_entry(5);
        s.on_cache_to_surface({5, 1, {{0, 0}}});
    });
    CHECK(s.stats().decode_errors == errors + 1);
    // ClearCodec draws over the pixels under it: one raw subcodec pixel at
    // (1, 1) of a 4x4 bitmap at (4, 4), the rest as it was
    Writer cw;
    cw.u8(0);  // flags
    cw.u8(0);  // sequence
    cw.u32le(0);
    cw.u32le(0);
    cw.u32le(16);
    cw.u16le(1);
    cw.u16le(1);
    cw.u16le(1);
    cw.u16le(1);
    cw.u32le(3);
    cw.u8(0);
    cw.u8(0x0A);
    cw.u8(0x0B);
    cw.u8(0x0C);
    const Bytes clear = cw.take();
    ls = frame(5, [&] {
        fill(1, {0, 0, 64, 32}, 0x00303030);
        GfxWireToSurface1 w = wire(1, clear, kCodecClearCodec);
        w.dest = {4, 4, 8, 8};
        s.on_wire_to_surface1(w);
    });
    CHECK(ls.size() == 1);
    if (ls.size() == 1) {
        CHECK(pixel(ls[0], 5, 5) == 0xFF0C0B0A);
        CHECK(pixel(ls[0], 4, 4) == 0xFF303030 && pixel(ls[0], 6, 5) == 0xFF303030);
    }
    // video on a canvas: its regions into it, after the operations before it
    // and before those after it
    ls = frame(6, [&] {
        fill(1, {0, 0, 8, 8}, 0x00FF0000);
        s.on_wire_to_surface1(wire(1, avc_regions(8, {{0, 0, 4, 4}})));
        fill(1, {2, 2, 4, 4}, 0x0000FF00);
    });
    CHECK(to_canvas.size() == 1 && !to_canvas.empty() && to_canvas[0].size() == 1);
    CHECK(last_damage == "0,0,8,8 0,0,4,4 2,2,4,4 ");
    CHECK(ls.size() == 1);
    if (ls.size() == 1) {
        CHECK(pixel(ls[0], 0, 0) == 0xFF000008);  // the picture's "value"
        CHECK(pixel(ls[0], 3, 3) == 0xFF00FF00);
        CHECK(pixel(ls[0], 5, 5) == 0xFFFF0000);
    }
    // video first, drawn on later: the canvas starts with the video's
    // picture over all of it
    s.on_create_surface({3, 32, 32, 0x20});
    s.on_map_surface({3, 0, 32});
    ls = frame(7, [&] { s.on_wire_to_surface1(wire(3, avc(4))); });
    CHECK(ls.size() == 2);  // a canvas and a video surface
    to_canvas.clear();
    ls = frame(8, [&] { fill(3, {0, 0, 1, 1}, 0x00FFFFFF); });
    CHECK(to_canvas.size() == 1 && !to_canvas.empty() && to_canvas[0].size() == 1 &&
          to_canvas[0][0].right == 32 && to_canvas[0][0].bottom == 32);
    CHECK(ls.size() == 2);
    if (ls.size() == 2) {
        CHECK(pixel(ls[1], 0, 0) == 0xFFFFFFFF && pixel(ls[1], 1, 0) == 0xFF000004 &&
              pixel(ls[1], 31, 31) == 0xFF000004);
    }
    // deleted and made again: a new, black canvas
    s.on_delete_surface(1);
    s.on_create_surface({1, 64, 32, 0x20});
    s.on_map_surface({1, 0, 0});
    ls = frame(9, [&] { fill(1, {0, 0, 1, 1}, 0x00FFFFFF); });
    CHECK(last_damage == "all");
    CHECK(ls.size() == 2);
    if (ls.size() == 2) {
        CHECK(pixel(ls[0], 0, 0) == 0xFFFFFFFF && pixel(ls[0], 5, 5) == 0xFF000000);
    }
    // a reset: the canvases go, the cache stays
    errors = s.stats().decode_errors;
    ls = frame(10, [&] { s.on_surface_to_cache({1, 0, 7, {0, 0, 2, 1}}); });
    s.on_reset_graphics({64, 32, {}});
    s.flush();
    CHECK(s.take().desktop.has_value());
    s.on_create_surface({1, 64, 32, 0x20});
    s.on_map_surface({1, 0, 0});
    ls = frame(11, [&] { s.on_cache_to_surface({7, 1, {{10, 10}}}); });
    CHECK(s.stats().decode_errors == errors);
    CHECK(ls.size() == 1);
    if (ls.size() == 1) {
        CHECK(pixel(ls[0], 10, 10) == 0xFFFFFFFF && pixel(ls[0], 11, 10) == 0xFF000000 &&
              pixel(ls[0], 0, 0) == 0xFF000000);
    }
}

// Progressive tiles of one frame in two bitmaps: the second one's region is
// covered by the tile the first one brought; not so in the next frame
void test_progressive_frame(int threads)
{
    // one region: rectangle x, w (the surface's height), and (0, 0)'s tile, gray
    auto region = [](uint16_t x, uint16_t w, bool tile) {
        Writer b;
        b.u8(64);
        b.u16le(1);  // rectangles
        b.u8(1);     // quantizers
        b.u8(0);
        b.u8(1);  // reduce extrapolate
        b.u16le(tile ? 1 : 0);
        b.u32le(tile ? 22 : 0);
        b.u16le(x);
        b.u16le(0);
        b.u16le(w);
        b.u16le(32);
        b.bytes(Bytes(5, 0x66));
        if (tile) {
            b.u16le(0xCCC5);
            b.u32le(22);
            b.bytes(Bytes(16, 0));  // no coefficients: gray 128
        }
        const Bytes body = b.take();
        Writer o;
        o.u16le(0xCCC4);
        o.u32le(static_cast<uint32_t>(body.size() + 6));
        o.bytes(body);
        return o.take();
    };
    const Bytes first = region(0, 16, true), second = region(16, 16, false), late = region(40, 16, false);
    Session s([] {});
    s.set_decode_threads(threads);
    s.on_active(64, 32);
    s.on_create_surface({1, 64, 32, 0x20});
    s.on_map_surface({1, 0, 0});
    auto frame = [&](uint32_t id, const std::vector<const Bytes*>& bitmaps) {
        s.on_start_frame({0, id});
        for (const Bytes* b : bitmaps) {
            GfxWireToSurface2 w;
            w.surface = 1;
            w.codec = kCodecProgressive;
            w.bitmap = *b;
            s.on_wire_to_surface2(w);
        }
        s.on_end_frame(id);
        s.flush();
        Update u = s.take();
        return u.frames.empty() ? std::vector<Layer>{} : u.frames[0].layers;
    };
    std::vector<Layer> ls = frame(1, {&first, &second});
    CHECK(ls.size() == 1);
    if (ls.size() == 1) {
        CHECK(pixel(ls[0], 15, 31) == 0xFF808080 && pixel(ls[0], 16, 0) == 0xFF808080);
        CHECK(pixel(ls[0], 31, 31) == 0xFF808080 && pixel(ls[0], 32, 0) == 0xFF000000);
    }
    ls = frame(2, {&late});
    CHECK(ls.size() == 1 && pixel(ls[0], 40, 0) == 0xFF000000);
    CHECK(s.stats().decode_errors == 0);
}

// [MS-RDPEGFX] 2.2.2.22, a surface mapped to a target of another size: the
// layer shows all of the surface over the target; mapped again (another
// target, then without scaling) it moves with the next frame, also when that
// frame draws nothing; canvases and video alike
void test_scaled_mapping(int threads)
{
    Session s([] {});
    s.set_decode_threads(threads);
    s.on_active(800, 600);
    s.on_create_surface({1, 64, 32, 0x20});   // a canvas
    s.on_create_surface({2, 100, 60, 0x20});  // video, its picture padded to 104x64
    s.on_map_surface_scaled({1, 10, 20, 640, 240});
    s.on_map_surface_scaled({2, 400, 300, 50, 15});  // smaller, another aspect ratio
    s.on_map_surface_scaled({9, 0, 0, 10, 10});      // no such surface: ignored
    auto frame = [&](uint32_t id, const std::function<void()>& draw) {
        s.on_start_frame({0, id});
        draw();
        s.on_end_frame(id);
        s.flush();
        Update u = s.take();
        CHECK(u.frames.size() == 1);
        std::vector<Layer> ls = u.frames.empty() ? std::vector<Layer>{} : u.frames[0].layers;
        CHECK(ls.size() == 2);
        ls.resize(2);
        return ls;
    };
    auto is = [](const Layer& l, uint32_t sw, uint32_t sh, int32_t x, int32_t y, uint32_t w, uint32_t h) {
        return l.picture && l.src_width == sw && l.src_height == sh && l.x == x && l.y == y && l.width == w &&
               l.height == h;
    };
    std::vector<Layer> ls = frame(1, [&] {
        s.on_solid_fill({1, 0x00112233, {{0, 0, 64, 32}}});
        s.on_wire_to_surface1(wire(2, avc(13)));
    });
    CHECK(is(ls[0], 64, 32, 10, 20, 640, 240));
    CHECK(is(ls[1], 100, 60, 400, 300, 50, 15));  // not the padding
    const DecodedPicture canvas = ls[0].picture, video = ls[1].picture;
    // other targets, nothing drawn: the same pictures there
    s.on_map_surface_scaled({1, 0, 0, 32, 16});
    s.on_map_surface_scaled({2, 1, 2, 300, 180});
    ls = frame(2, [] {});
    CHECK(is(ls[0], 64, 32, 0, 0, 32, 16) && ls[0].picture.handle == canvas.handle);
    CHECK(is(ls[1], 100, 60, 1, 2, 300, 180) && ls[1].picture.handle == video.handle);
    // mapped without scaling: its own size again
    s.on_map_surface({1, 5, 6});
    s.on_map_surface({2, 7, 8});
    ls = frame(3, [] {});
    CHECK(is(ls[0], 64, 32, 5, 6, 64, 32));
    CHECK(is(ls[1], 100, 60, 7, 8, 100, 60));
    // and scaled again, in the middle of a frame that draws on it
    ls = frame(4, [&] {
        s.on_solid_fill({1, 0x00445566, {{0, 0, 64, 32}}});
        s.on_map_surface_scaled({1, 0, 0, 800, 600});
        s.on_wire_to_surface1(wire(2, avc(13)));
    });
    CHECK(is(ls[0], 64, 32, 0, 0, 800, 600) && pixel(ls[0], 63, 31) == 0xFF445566);
    CHECK(is(ls[1], 100, 60, 7, 8, 100, 60));
    // the filters: the server's enlarging nearest unless asked otherwise,
    // the window's linear
    CHECK(ls[0].filter == ScaleFilter::Nearest && ls[1].filter == ScaleFilter::Linear);
    s.set_filters(ScaleFilter::Sharp, ScaleFilter::Nearest);
    // a surface made again starts unmapped, without the old target
    s.on_delete_surface(1);
    s.on_create_surface({1, 64, 32, 0x20});
    s.on_map_surface({1, 0, 0});
    ls = frame(5, [&] { s.on_solid_fill({1, 0x00112233, {{0, 0, 64, 32}}}); });
    CHECK(is(ls[0], 64, 32, 0, 0, 64, 32) && ls[0].filter == ScaleFilter::Nearest);
    s.on_map_surface_scaled({1, 0, 0, 128, 64});
    ls = frame(6, [] {});
    CHECK(ls[0].filter == ScaleFilter::Sharp && ls[1].filter == ScaleFilter::Nearest);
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
    test_canvas(0);
    test_progressive_frame(0);
    test_canvas(2);
    test_progressive_frame(2);
    test_scaled_mapping(0);
    test_scaled_mapping(2);
    return test::result();
}
