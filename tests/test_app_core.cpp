// SPDX-License-Identifier: GPL-3.0-or-later
// Platform-free parts of the application: the resize policy and the key map.
#include <iterator>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_scancode.h>

#include "app/cadence.h"
#include "app/quit_signals.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <thread>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sys/stat.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "app/av_sync.h"
#include "app/jitter_buffer.h"
#include "app/phase_lock.h"
#include "app/bitrate.h"
#include "app/config.h"
#include "app/credentials.h"
#include "app/flat_json.h"
#include "app/login.h"
#include "app/web_dialog.h"
#include "app/known_hosts.h"
#include "app/keymap.h"
#include "app/mac_input.h"
#include "app/options.h"
#include "app/quality.h"
#include "app/resize_policy.h"
#include "app/sdl_hints.h"
#include "app/latency_probe.h"
#include "app/present_pacer.h"
#include "app/refresh_clock.h"
#include "app/texture_cache.h"
#include "check.h"

using namespace urdpc;

// sets (null: removes) an environment variable
static void set_env(const char* name, const char* value)
{
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value)
        ::setenv(name, value, 1);
    else
        ::unsetenv(name);
#endif
}

static void test_normalize()
{
    CHECK(ResizePolicy::normalize({1001, 701}) == (Size{1000, 701}));
    CHECK(ResizePolicy::normalize({0, 0}) == (Size{200, 200}));
    CHECK(ResizePolicy::normalize({9000, 9000}) == (Size{8192, 8192}));
    CHECK(ResizePolicy::normalize({201, 8193}) == (Size{200, 8192}));
}

static void test_settle()
{
    ResizePolicy p(200, 500);
    p.remote_size({1280, 720});
    p.set_available(true, 0);
    CHECK(!p.due() && !p.poll(0));
    // a drag: every change moves the deadline
    p.window_size({1300, 720}, 1000);
    CHECK(p.due() == 1200u);
    p.window_size({1400, 720}, 1100);
    CHECK(p.due() == 1300u);
    CHECK(!p.poll(1299));
    // the same size reported again keeps the deadline
    p.window_size({1400, 720}, 1250);
    CHECK(p.due() == 1300u);
    const auto r = p.poll(1300);
    CHECK(r && *r == (Size{1400, 720}));
    CHECK(!p.due() && !p.poll(5000));
    // the server follows: nothing more to do
    p.remote_size({1400, 720});
    p.window_size({1400, 720}, 6000);
    CHECK(!p.due());
}

static void test_immediate_and_interval()
{
    ResizePolicy p(200, 500);
    p.remote_size({1280, 720});
    p.set_available(true, 0);
    // full screen: no settling
    p.window_size({2560, 1440}, 1000, true);
    CHECK(p.due() == 1000u);
    auto r = p.poll(1000);
    CHECK(r && *r == (Size{2560, 1440}));
    // back to the window right after: the minimum interval holds it
    p.window_size({1280, 720}, 1100, true);
    CHECK(!p.due());  // the server still has 1280x720
    p.window_size({1290, 720}, 1100, true);
    CHECK(p.due() == 1500u);
    CHECK(!p.poll(1499));
    r = p.poll(1500);
    CHECK(r && *r == (Size{1290, 720}));
    // a settling change, then an immediate one: the earlier deadline wins
    p.window_size({1300, 720}, 3000);
    CHECK(p.due() == 3200u);
    p.window_size({1310, 720}, 3050, true);
    CHECK(p.due() == 3050u);
    // an immediate one, then a settling one: the settling one postpones
    p.window_size({1320, 720}, 4000, true);
    p.window_size({1330, 720}, 4010);
    CHECK(p.due() == 4210u);
}

static void test_no_repeats()
{
    ResizePolicy p(0, 0);
    p.remote_size({1280, 720});
    p.set_available(true, 0);
    // odd widths become even: 1281 is what the server already has
    p.window_size({1281, 720}, 10);
    CHECK(!p.due());
    p.window_size({1025, 777}, 10);
    auto r = p.poll(10);
    CHECK(r && *r == (Size{1024, 777}));
    // the server gives something else (its limits): no new request for the same window
    p.remote_size({1024, 768});
    p.window_size({1024, 777}, 20);
    CHECK(!p.due() && !p.poll(20));
    // the window moves away and back: asked again
    p.window_size({900, 700}, 30);
    r = p.poll(30);
    CHECK(r && *r == (Size{900, 700}));
    p.window_size({1024, 777}, 40);
    r = p.poll(40);
    CHECK(r && *r == (Size{1024, 777}));
    // the window goes back to the remote size before the deadline: nothing
    ResizePolicy q(200, 0);
    q.remote_size({1280, 720});
    q.set_available(true, 0);
    q.window_size({1300, 720}, 0);
    CHECK(q.due());
    q.window_size({1280, 720}, 100);
    CHECK(!q.due() && !q.poll(1000));
    // the server changes size on its own to what is pending: dropped
    q.window_size({1300, 720}, 2000);
    q.remote_size({1300, 720});
    CHECK(!q.due() && !q.poll(3000));
    // and to something else: still pending
    q.window_size({1400, 720}, 4000);
    q.remote_size({1350, 720});
    CHECK(q.due() == 4200u);
}

static void test_availability()
{
    ResizePolicy p(200, 500);
    p.remote_size({1280, 720});
    // no display control: changes are only remembered
    p.window_size({1600, 900}, 100);
    CHECK(!p.due() && !p.poll(10000));
    // it becomes available: the current window size goes out at once
    p.set_available(true, 20000);
    CHECK(p.due() == 20000u);
    auto r = p.poll(20000);
    CHECK(r && *r == (Size{1600, 900}));
    // it goes away: pending changes are dropped, and when it returns the
    // last request counts for nothing
    p.window_size({1700, 900}, 30000);
    p.set_available(false, 30001);
    CHECK(!p.due() && !p.poll(40000));
    p.set_available(true, 50000);
    r = p.poll(50000);
    CHECK(r && *r == (Size{1700, 900}));
    p.set_available(false, 60000);
    p.window_size({1600, 900}, 60000);
    p.set_available(true, 60000);
    r = p.poll(60000);
    CHECK(r && *r == (Size{1600, 900}));
    // available, but the window matches: nothing
    ResizePolicy q;
    q.remote_size({800, 600});
    q.window_size({800, 600}, 0);
    q.set_available(true, 0);
    CHECK(!q.due());
    // an empty window (minimized) asks for nothing
    q.window_size({0, 0}, 10, true);
    CHECK(!q.due() && !q.poll(10000));
}

static void test_keymap()
{
    auto k = [](int sc) { return rdp_key_from_sdl(sc); };
    auto is = [&](int sc, uint8_t code, bool ext) { return k(sc).code == code && k(sc).extended == ext; };
    CHECK(is(SDL_SCANCODE_A, 0x1E, false));
    CHECK(is(SDL_SCANCODE_Z, 0x2C, false));
    CHECK(is(SDL_SCANCODE_Q, 0x10, false));
    CHECK(is(SDL_SCANCODE_1, 0x02, false));
    CHECK(is(SDL_SCANCODE_0, 0x0B, false));
    CHECK(is(SDL_SCANCODE_RETURN, 0x1C, false));
    CHECK(is(SDL_SCANCODE_KP_ENTER, 0x1C, true));
    CHECK(is(SDL_SCANCODE_LCTRL, 0x1D, false));
    CHECK(is(SDL_SCANCODE_RCTRL, 0x1D, true));
    CHECK(is(SDL_SCANCODE_LALT, 0x38, false));
    CHECK(is(SDL_SCANCODE_RALT, 0x38, true));
    CHECK(is(SDL_SCANCODE_LGUI, 0x5B, true));
    CHECK(is(SDL_SCANCODE_RGUI, 0x5C, true));
    CHECK(is(SDL_SCANCODE_F1, 0x3B, false));
    CHECK(is(SDL_SCANCODE_F10, 0x44, false));
    CHECK(is(SDL_SCANCODE_F11, 0x57, false));
    CHECK(is(SDL_SCANCODE_F12, 0x58, false));
    CHECK(is(SDL_SCANCODE_F13, 0x64, false));
    CHECK(is(SDL_SCANCODE_F24, 0x76, false));
    CHECK(is(SDL_SCANCODE_UP, 0x48, true));
    CHECK(is(SDL_SCANCODE_KP_8, 0x48, false));
    CHECK(is(SDL_SCANCODE_DELETE, 0x53, true));
    CHECK(is(SDL_SCANCODE_KP_PERIOD, 0x53, false));
    CHECK(is(SDL_SCANCODE_KP_DIVIDE, 0x35, true));
    CHECK(is(SDL_SCANCODE_SLASH, 0x35, false));
    CHECK(is(SDL_SCANCODE_PRINTSCREEN, 0x37, true));
    CHECK(is(SDL_SCANCODE_KP_MULTIPLY, 0x37, false));
    CHECK(is(SDL_SCANCODE_NONUSBACKSLASH, 0x56, false));
    CHECK(is(SDL_SCANCODE_GRAVE, 0x29, false));
    CHECK(is(SDL_SCANCODE_APPLICATION, 0x5D, true));
    CHECK(is(SDL_SCANCODE_INTERNATIONAL3, 0x7D, false));
    CHECK(is(SDL_SCANCODE_MUTE, 0x20, true));
    CHECK(is(SDL_SCANCODE_MEDIA_PLAY_PAUSE, 0x22, true));
    CHECK(is(SDL_SCANCODE_MEDIA_NEXT_TRACK, 0x19, true));
    CHECK(is(SDL_SCANCODE_AC_BACK, 0x6A, true));
    // no code
    for (int sc : {0, 1, 2, 3, int(SDL_SCANCODE_PAUSE), 116, 232, 257, 511, 512, -1, 100000})
        CHECK_EQ(k(sc).code, 0);
    // every code is used once, except the keys that share a position
    std::set<int> seen;
    int dups = 0;
    for (int sc = 0; sc < SDL_SCANCODE_COUNT; sc++) {
        const RdpKey r = k(sc);
        if (r.code && !seen.insert(r.code | (r.extended ? 0x100 : 0)).second)
            dups++;
    }
    CHECK_EQ(dups, 3);  // non-US # = backslash, media play and pause = play/pause
}

static void test_key_events()
{
    auto e = key_events(SDL_SCANCODE_A, true);
    CHECK(e.size() == 1 && e[0].kind == InputEvent::Kind::Scancode && e[0].code == 0x1E && e[0].flags == 0);
    e = key_events(SDL_SCANCODE_A, false);
    CHECK(e.size() == 1 && e[0].code == 0x1E && e[0].flags == kKbdRelease);
    e = key_events(SDL_SCANCODE_RIGHT, true);
    CHECK(e.size() == 1 && e[0].code == 0x4D && e[0].flags == kKbdExtended);
    e = key_events(SDL_SCANCODE_RIGHT, false);
    CHECK(e.size() == 1 && e[0].flags == (kKbdExtended | kKbdRelease));
    // pause: E1 1D 45
    e = key_events(SDL_SCANCODE_PAUSE, true);
    CHECK(e.size() == 2 && e[0].code == 0x1D && e[0].flags == kKbdExtended1 && e[1].code == 0x45 && e[1].flags == 0);
    e = key_events(SDL_SCANCODE_PAUSE, false);
    CHECK(e.size() == 2 && e[0].flags == (kKbdExtended1 | kKbdRelease) && e[1].flags == kKbdRelease);
    CHECK(key_events(SDL_SCANCODE_UNKNOWN, true).empty());
    CHECK(key_events(1000, false).empty());
}

// Fake textures: numbered, destroyed ones recorded.
struct FakeTextures
{
    int next = 1;
    std::vector<int> destroyed;
    TextureCache::Create make()
    {
        return [this]() -> void* { return reinterpret_cast<void*>(static_cast<intptr_t>(next++)); };
    }
    bool gone(void* t) const
    {
        const int id = static_cast<int>(reinterpret_cast<intptr_t>(t));
        return std::find(destroyed.begin(), destroyed.end(), id) != destroyed.end();
    }
};

static void test_texture_cache_reuse()
{
    FakeTextures f;
    TextureCache c(8, 100, [&f](void* t) { f.destroyed.push_back(static_cast<int>(reinterpret_cast<intptr_t>(t))); });
    const TextureCache::Key a{7, 64, 48}, b{8, 64, 48};
    void* ta = c.get(a, f.make());
    void* tb = c.get(b, f.make());
    CHECK(ta != tb);
    c.presented();
    for (int i = 0; i < 50; i++) {  // a decoder pool of two surfaces
        CHECK(c.get(i % 2 ? b : a, f.make()) == (i % 2 ? tb : ta));
        c.presented();
    }
    CHECK_EQ(c.created(), 2u);
    CHECK(f.destroyed.empty());
    // same surface with another size: new texture, the old one ages out
    void* ta2 = c.get({7, 128, 48}, f.make());
    CHECK(ta2 != ta);
    CHECK_EQ(c.size(), 3u);
    c.clear();
    CHECK_EQ(f.destroyed.size(), 3u);
    CHECK_EQ(c.size(), 0u);
}

static void test_texture_cache_failure()
{
    FakeTextures f;
    TextureCache c(8, 100, [&f](void* t) { f.destroyed.push_back(static_cast<int>(reinterpret_cast<intptr_t>(t))); });
    CHECK(c.get({1, 2, 2}, [] { return static_cast<void*>(nullptr); }) == nullptr);
    CHECK_EQ(c.size(), 0u);
    CHECK_EQ(c.created(), 0u);
    // a later call retries
    CHECK(c.get({1, 2, 2}, f.make()) != nullptr);
}

static void test_texture_cache_uncached()
{
    FakeTextures f;
    TextureCache c(8, 100, [&f](void* t) { f.destroyed.push_back(static_cast<int>(reinterpret_cast<intptr_t>(t))); });
    void* t1 = c.get({0, 4, 4}, f.make());
    void* t2 = c.get({0, 4, 4}, f.make());
    CHECK(t1 != t2);  // surface 0: never shared
    c.presented();     // drawn in this present: the GPU may still read them
    CHECK(f.destroyed.empty());
    void* t3 = c.get({0, 4, 4}, f.make());
    c.presented();     // one more present: t1 and t2 go, t3 stays
    CHECK(f.gone(t1) && f.gone(t2));
    CHECK(!f.gone(t3));
    c.presented();
    CHECK(f.gone(t3));
    CHECK_EQ(c.size(), 0u);
}

static void test_texture_cache_idle_and_capacity()
{
    FakeTextures f;
    TextureCache c(2, 3, [&f](void* t) { f.destroyed.push_back(static_cast<int>(reinterpret_cast<intptr_t>(t))); });
    void* a = c.get({1, 8, 8}, f.make());
    c.presented();
    c.presented();
    c.presented();
    CHECK(!f.gone(a));  // idle 3 presents: kept
    c.presented();
    CHECK(f.gone(a));   // idle 4: dropped

    // capacity 2: the third surface evicts the least recently used one,
    // but never one drawn in this or the previous present
    void* x = c.get({10, 8, 8}, f.make());
    c.presented();
    void* y = c.get({11, 8, 8}, f.make());
    c.presented();
    c.presented();
    void* z = c.get({12, 8, 8}, f.make());
    CHECK(f.gone(x));
    CHECK(!f.gone(y) && !f.gone(z));
    CHECK_EQ(c.size(), 2u);

    // y is not busy and goes; then all are busy: the cache goes over
    // capacity rather than pull a texture the GPU may be reading
    void* p = c.get({20, 8, 8}, f.make());
    CHECK(f.gone(y));
    void* q = c.get({21, 8, 8}, f.make());
    CHECK(!f.gone(p) && !f.gone(q) && !f.gone(z));
    CHECK_EQ(c.size(), 3u);
    c.presented();
    CHECK_EQ(c.size(), 3u);  // previous present: still busy
    c.presented();
    CHECK_EQ(c.size(), 2u);
}

void test_bitrate()
{
    CHECK(format_bitrate(0, 1000) == "0 kbit/s");
    CHECK(format_bitrate(1000, 0) == "0 kbit/s");
    CHECK(format_bitrate(6250, 1000) == "50 kbit/s");  // was "0.1 Mbit/s", 6 kB/s showed "0.0"
    CHECK(format_bitrate(105750, 1000) == "846 kbit/s");
    CHECK(format_bitrate(105750, 2000) == "423 kbit/s");  // per second, whatever the interval
    CHECK(format_bitrate(124937, 1000) == "999 kbit/s");
    CHECK(format_bitrate(124938, 1000) == "1.0 Mbit/s");
    CHECK(format_bitrate(912500, 1000) == "7.3 Mbit/s");
}

bool parse(std::vector<const char*> args, Options* o)
{
    args.insert(args.begin(), "urdpc");
    return parse_options(static_cast<int>(args.size()), args.data(), o);
}

void test_options()
{
    Options o;
    CHECK(parse({"host"}, &o));
    CHECK(o.host == "host" && o.port == 3389);
    CHECK(o.vsync);  // default: no tearing
    CHECK(o.remote_resize && !o.fullscreen && !o.stats);

    Options n;
    CHECK(parse({"--no-vsync", "-f", "--stats", "-s", "1600x900", "h:3390"}, &n));
    CHECK(!n.vsync && n.fullscreen && n.stats && n.width == 1600 && n.height == 900);
    CHECK(n.host == "h" && n.port == 3390);
    Options v;
    CHECK(parse({"--no-vsync", "--vsync", "h"}, &v) && v.vsync);  // the last one wins
    CHECK(o.present_pace);
    Options np;
    CHECK(parse({"--no-present-pace", "h"}, &np) && !np.present_pace && np.vsync);
    CHECK(o.native_presenter);
    Options ps;
    CHECK(parse({"--presenter", "sdl", "h"}, &ps) && !ps.native_presenter);
    CHECK(parse({"--presenter", "native", "h"}, &ps) && ps.native_presenter && ps.native_mode == NativeMode::Auto);
    Options fo;
    CHECK(parse({"h"}, &fo) && fo.scale_filter == ScaleFilter::Nearest && fo.window_filter == ScaleFilter::Linear &&
          !fo.integer_scale);
    CHECK(parse({"--scale-filter", "linear", "--window-filter", "sharp", "--integer-scale", "h"}, &fo) &&
          fo.scale_filter == ScaleFilter::Linear && fo.window_filter == ScaleFilter::Sharp && fo.integer_scale);
    CHECK(!parse({"--scale-filter", "cubic", "h"}, &fo) && !parse({"--window-filter"}, &fo));
    CHECK(parse({"--presenter", "layers", "h"}, &ps) && ps.native_presenter && ps.native_mode == NativeMode::Layers);
    CHECK(parse({"--presenter", "render", "h"}, &ps) && ps.native_presenter && ps.native_mode == NativeMode::Render);
    CHECK(parse({"--presenter", "sdl", "h"}, &ps) && !ps.native_presenter);
    CHECK(!parse({"--presenter", "metal", "h"}, &ps));
    CHECK(!parse({"h", "--presenter"}, &ps));

    CHECK(target_label(o) == "host:3389");
    CHECK(target_label(n) == "h:3390");
    Options six;
    six.host = "::1";
    six.port = 3394;
    CHECK(target_label(six) == "[::1]:3394");

    CHECK_EQ(o.refresh, 0u);  // auto
    Options rf;
    CHECK(parse({"--refresh", "144", "h"}, &rf) && rf.refresh == 144);
    CHECK(parse({"--refresh", "1", "h"}, &rf) && rf.refresh == 1);
    CHECK(parse({"--refresh", "999", "h"}, &rf) && rf.refresh == 999);
    CHECK(parse({"--refresh", "auto", "h"}, &rf) && rf.refresh == 0);
    CHECK(!parse({"--refresh", "0", "h"}, &rf));
    CHECK(!parse({"--refresh", "1000", "h"}, &rf));
    CHECK(!parse({"--refresh", "60x", "h"}, &rf));
    CHECK(!parse({"--refresh"}, &rf));
    CHECK(o.quality == "ultimate");  // the default
    Options qo;
    CHECK(parse({"--quality", "high", "h"}, &qo) && qo.quality == "high");
    CHECK(parse({"--quality", "ultimate", "h"}, &qo) && qo.quality == "ultimate");
    CHECK(!parse({"--quality", "minimal", "h"}, &qo));  // the server's old profiles
    CHECK(!parse({"--quality", "medium", "h"}, &qo));
    CHECK(!parse({"--quality", "best", "h"}, &qo));
    CHECK(!parse({"--quality", "", "h"}, &qo));
    CHECK(!parse({"--quality"}, &qo));

    CHECK(o.audio_codecs.size() == std::size(kAllAudioCodecs));
    Options ac;
    CHECK(parse({"--audio-codecs", "ms-adpcm,pcm", "h"}, &ac));
    CHECK(ac.audio_codecs == (std::vector<AudioCodec>{AudioCodec::MsAdpcm, AudioCodec::Pcm}));
    CHECK(!parse({"--audio-codecs", "wma", "h"}, &ac));
    CHECK(!parse({"--audio-codecs"}, &ac));

    CHECK(!o.trust_any_cert && o.known_hosts.empty() && o.config.empty());
    Options t;
    CHECK(parse({"--trust-any-cert", "--known-hosts", "kh", "--config", "c.conf", "h"}, &t));
    CHECK(t.trust_any_cert == true && t.known_hosts == "kh" && t.config == "c.conf");
    Options tv;
    CHECK(parse({"--trust-any-cert", "--verify-cert", "h"}, &tv) && tv.trust_any_cert == false);

    CHECK(o.video_range == VideoRange::Auto);
    Options vr;
    CHECK(parse({"--video-range", "limited", "h"}, &vr) && vr.video_range == VideoRange::Limited);
    CHECK(parse({"--video-range", "full", "h"}, &vr) && vr.video_range == VideoRange::Full);
    CHECK(parse({"--video-range", "auto", "h"}, &vr) && vr.video_range == VideoRange::Auto);
    CHECK(o.decoder == DecoderChoice::Auto);
    CHECK(parse({"--decoder", "sw", "h"}, &vr) && vr.decoder == DecoderChoice::Software);
    CHECK(parse({"--decoder", "hw", "h"}, &vr) && vr.decoder == DecoderChoice::Hardware);
    CHECK(parse({"--decoder", "sw-c", "h"}, &vr) && vr.decoder == DecoderChoice::SoftwareC);
    CHECK(parse({"--decoder", "auto", "h"}, &vr) && vr.decoder == DecoderChoice::Auto);
    CHECK(!parse({"--decoder", "gpu", "h"}, &vr));
    CHECK(o.dump_h264.empty());
    CHECK(parse({"--dump-h264", "s.h264", "h"}, &vr) && vr.dump_h264 == "s.h264");
    CHECK(o.decode_threads == -1);
    CHECK(parse({"--decode-threads", "0", "h"}, &vr) && vr.decode_threads == 0);
    CHECK(parse({"--decode-threads", "3", "h"}, &vr) && vr.decode_threads == 3);
    CHECK(parse({"--decode-threads", "auto", "h"}, &vr) && vr.decode_threads == -1);
    CHECK(!parse({"--decode-threads", "-1", "h"}, &vr));
    CHECK(!parse({"--decode-threads", "2x", "h"}, &vr));
    CHECK(!parse({"--decode-threads", "", "h"}, &vr));
    CHECK(o.sw_zero_copy);
    CHECK(parse({"--no-sw-zero-copy", "h"}, &vr) && !vr.sw_zero_copy);
    CHECK(!parse({"--dump-h264", "", "h"}, &vr));
    CHECK(!parse({"--video-range", "pc", "h"}, &vr));
    CHECK(!parse({"h", "--video-range"}, &vr));

    Options bad;
    CHECK(!parse({"h", "--known-hosts"}, &bad));
    CHECK(!parse({}, &bad));
    CHECK(!parse({"h", "--bogus"}, &bad));
    CHECK(!parse({"-s", "10x10", "h"}, &bad));
    CHECK(!parse({"h:0"}, &bad));
    CHECK(!parse({"h:70000"}, &bad));
    CHECK(!parse({"-u"}, &bad));
    CHECK(!parse({"--script", "1:explode", "h"}, &bad));
    Options s;
    CHECK(parse({"--script", "1.5:size=800x600,3:quit", "h"}, &s));
    std::vector<Action> acts;
    CHECK(parse_script(s.script, &acts) && acts.size() == 2);
    CHECK(acts[0].at_ms == 1500 && acts[0].what == "size" && acts[0].arg == "800x600" && acts[1].what == "quit");

    // sound: on, pictures as soon as decoded (no wait for the sound), no
    // a short queue and output buffer, by default: what a burst leaves over
    // 60 ms is dropped at once (the sound must not lag the pictures)
    CHECK(o.audio && !o.av_sync && o.audio_latency_ms == 0 && o.audio_prebuffer_ms == 40);
    CHECK(o.audio_max_ms == 60 && o.audio_device_frames == 256);
    Options sy;
    CHECK(parse({"--av-sync", "--audio-max", "250", "--audio-device-frames", "0", "h"}, &sy));
    CHECK(sy.av_sync && sy.audio_max_ms == 250 && sy.audio_device_frames == 0);
    CHECK(parse({"--av-sync", "--no-av-sync", "--audio-device-frames", "16", "h"}, &sy) && !sy.av_sync);
    CHECK(sy.audio_device_frames == 16);
    CHECK(parse({"--audio-max", "20", "--audio-device-frames", "8192", "h"}, &sy));
    CHECK(sy.audio_max_ms == 20 && sy.audio_device_frames == 8192);
    for (const char* v : {"19", "1001", "", "50ms"})
        CHECK(!parse({"--audio-max", v, "h"}, &bad));
    for (const char* v : {"15", "8193", "-1", "", "x"})
        CHECK(!parse({"--audio-device-frames", v, "h"}, &bad));
    CHECK(!parse({"--audio-max"}, &bad));
    Options a;
    CHECK(parse({"--no-audio", "--no-av-sync", "--audio-latency", "-120", "--audio-prebuffer", "80",
                 "h"},
                &a));
    CHECK(!a.audio && !a.av_sync && a.audio_latency_ms == -120 && a.audio_prebuffer_ms == 80);
    CHECK(!o.ack_on_present);
    Options k;
    CHECK(parse({"--ack-on-present", "h"}, &k) && k.ack_on_present);
    CHECK(!parse({"--audio-latency", "501", "h"}, &bad));
    CHECK(!parse({"--audio-latency", "-501", "h"}, &bad));
    CHECK(!parse({"--audio-latency", "12x", "h"}, &bad));
    CHECK(!parse({"--audio-latency", "", "h"}, &bad));
    CHECK(!parse({"--audio-prebuffer", "9", "h"}, &bad));
    CHECK(!parse({"--audio-prebuffer", "501", "h"}, &bad));
    CHECK(!parse({"h", "--audio-prebuffer"}, &bad));
}

static void test_day_time()
{
    CHECK(day_diff(1000, 1500) == 500 && day_diff(1500, 1000) == -500);
    CHECK(day_diff(kDayMs - 100, 50) == 150 && day_diff(50, kDayMs - 100) == -150);
    CHECK(day_add(kDayMs - 10, 25) == 15 && day_add(5, -10) == kDayMs - 5 && day_add(7, 0) == 7);
    // 13:45:07.123 packed as in Start Frame
    CHECK(gfx_timestamp_to_day_ms((13u << 22) | (45u << 16) | (7u << 10) | 123u) ==
          ((13u * 60 + 45) * 60 + 7) * 1000 + 123);
}

static void test_audio_clock()
{
    AudioClock c;
    CHECK(!c.now(0));
    c.observe(0, 0);
    CHECK(!c.now(0));  // nothing queued
    // 10 ms blocks at 48 kHz stamped 1000, 1010, ...
    for (uint32_t i = 0; i < 10; i++)
        c.queued(1000 + 10 * i, 480, 48000);
    CHECK(c.total_frames() == 4800);
    {
        // nothing heard yet (the output's delay is longer than what was
        // queued): counted back from the first block
        AudioClock e;
        e.queued(1000, 4800, 48000);
        e.observe(5000, 4800 + 960);
        CHECK(e.now(5000) == 980u);
    }
    // 25 ms played: server time 1025, local 5000
    c.observe(5000, 4800 - 1200);
    CHECK(c.now(5000) == 1025u && c.now(5010) == 1035u);
    // readings jump by the device's chunks; the estimate follows slowly
    c.observe(5011, 4800 - 1200 - 512);  // 1025 + 10.67 = 1035.67 at 5011: 0.33 early
    const auto n = c.now(5011);
    CHECK(n && (*n == 1035u || *n == 1036u));
    // a gap in the sound: the next block's own time counts
    c.queued(9000, 480, 48000);
    c.observe(6000, 240);  // half of the last block played
    CHECK(c.now(6000) == 9005u);
    // unstamped sound (Wave): unknown while it plays
    c.queued(std::nullopt, 4800, 48000);
    c.observe(6100, 4800 - 480);
    CHECK(!c.now(6100));
    // other rates
    AudioClock r;
    r.queued(500, 441, 44100);
    r.queued(510, 441, 44100);
    r.observe(100, 441);  // the first block played
    CHECK(r.now(100) == 510u);
    // across midnight
    AudioClock m;
    m.queued(kDayMs - 5, 480, 48000);
    m.observe(kDayMs + 1000, 0 + 240);  // 5 ms into it
    CHECK(m.now(kDayMs + 1000) == 0u);
    m.reset();
    CHECK(!m.now(0) && m.total_frames() == 0);
}

static void test_frame_scheduler()
{
    FrameScheduler s;
    using V = std::vector<std::optional<uint32_t>>;
    CHECK(!s.decide({}, 100).show);
    // no sound: the newest at once, the others replaced
    auto d = s.decide(V{100, 110, 120}, std::nullopt);
    CHECK(d.show == 2u && d.drop == 2 && !d.wait_ms);
    // with sound at 105: 100 is due (and late), 110 waits 5 ms less the lead
    d = s.decide(V{100, 110, 120}, 105);
    CHECK(d.show == 0u && d.drop == 0 && d.wait_ms == 1);
    // at 117: 110 is due (within the lead of 4), 100 replaced, 120 waits
    d = s.decide(V{100, 110, 120}, 107);
    CHECK(d.show == 1u && d.drop == 1 && d.wait_ms == 9);
    // all ahead: nothing yet
    d = s.decide(V{200, 210}, 150);
    CHECK(!d.show && d.drop == 0 && d.wait_ms == 46);
    // far ahead of the sound (the clocks disagree): shown anyway
    d = s.decide(V{2000}, 100);
    CHECK(d.show == 0u);
    // unstamped (graphics reset): at once
    d = s.decide(V{std::nullopt, 500}, 100);
    CHECK(d.show == 0u && d.drop == 0 && d.wait_ms == 396);
    // across midnight
    d = s.decide(V{kDayMs - 2, 3}, kDayMs - 3);
    CHECK(d.show == 0u && d.wait_ms == 2);
    d = s.decide(V{kDayMs - 2, 3}, 0);
    CHECK(d.show == 1u);
}

// timed: a 60 fps video with its sound, shown at
// 60 Hz with each picture handed over a lead (a refresh and 7 ms) before its
// refresh. Picked by the sound heard at the hand-over, a picture reaches the
// screen the lead after its sound; picked by the sound heard when the
// refresh reaches the screen, within half a refresh of it.
static double av_screen_late(bool timed, double phase_ms, int32_t* worst)
{
    FrameScheduler sched;
    const double period = 1000.0 / 60, lead = period + 7;
    const uint32_t ts0 = 40'000'000;  // ms of the server's day
    auto heard = [&](double t) { return day_add(ts0, std::llround(t - 70)); };  // the sound 70 ms behind
    std::vector<std::optional<uint32_t>> waiting;
    int next = 0;
    double sum = 0;
    int n = 0;
    *worst = 0;
    for (int k = 10; k < 300; k++) {
        const double refresh = phase_ms + k * period, hand = refresh - lead;
        // pictures come 20 ms after they were drawn, well before their sound
        while (next * 1000.0 / 60 + 20 <= hand)
            waiting.push_back(ts0 + static_cast<uint32_t>(std::lround(next++ * 1000.0 / 60)));
        std::optional<uint32_t> clock = heard(hand);
        int32_t lead_ms = 4;
        if (timed) {
            clock = clock_at(clock, std::llround(hand * 1e6), std::llround(refresh * 1e6));
            lead_ms = static_cast<int32_t>(period / 2);
        }
        const FrameScheduler::Decision d = sched.decide(waiting, clock, lead_ms);
        waiting.erase(waiting.begin(), waiting.begin() + static_cast<long>(d.drop));
        if (!d.show)
            continue;
        const int32_t late = day_diff(*waiting.front(), heard(refresh));
        waiting.erase(waiting.begin());
        if (k > 20) {
            sum += late;
            n++;
            *worst = std::max(*worst, std::abs(late));
        }
    }
    return n ? sum / n : 1e9;
}

static void test_timed_av_sync()
{
    CHECK(!clock_at(std::nullopt, 0, 5'000'000));
    CHECK(clock_at(1000u, 0, 25'000'000) == 1025u);
    CHECK(clock_at(1000u, 30'000'000, 5'000'000) == 975u);  // a screen time gone by
    CHECK(clock_at(kDayMs - 10, 0, 25'000'000) == 15u);      // across midnight
    for (const double phase : {0.0, 4.0, 9.5, 15.0}) {
        int32_t worst_now = 0, worst_timed = 0;
        const double now = av_screen_late(false, phase, &worst_now);
        const double timed = av_screen_late(true, phase, &worst_timed);
        CHECK(now > 15);  // a lead after the sound
        // the nearest picture: within half a refresh (and a ms of rounding),
        // the average set by the phase of the pictures against the refreshes
        CHECK(worst_timed <= 9);
        CHECK(std::fabs(timed) <= 9);
    }
}

// the cadence meter: an even 60 fps, a frame missing (a gap) and two close
// together (bunched), idle intervals and a clock going back left out
// --quality: what is offered the server (app/quality.h)
void test_quality_offer()
{
    using urdpc::AudioCodec;
    Options o;  // ultimate
    QualityOffer u = quality_offer(o, true);
    CHECK(u.avc444);
    CHECK(u.audio_codecs == std::vector<AudioCodec>{AudioCodec::Pcm});
    // AVC444 only where this client can show it
    CHECK(!quality_offer(o, false).avc444);
    o.quality = "high";
    QualityOffer h = quality_offer(o, true);
    CHECK(!h.avc444);
    CHECK(h.audio_codecs.size() == std::size(kAllAudioCodecs) - 1);
    CHECK(std::find(h.audio_codecs.begin(), h.audio_codecs.end(), AudioCodec::Pcm) == h.audio_codecs.end());
    CHECK(std::find(h.audio_codecs.begin(), h.audio_codecs.end(), AudioCodec::Opus) != h.audio_codecs.end());
    // --audio-codecs wins over the preset, either way
    Options g;
    CHECK(parse({"--quality", "high", "--audio-codecs", "pcm,alaw", "h"}, &g));
    CHECK(quality_offer(g, true).audio_codecs == (std::vector<AudioCodec>{AudioCodec::Pcm, AudioCodec::Alaw}));
    Options g2;
    CHECK(parse({"--audio-codecs", "opus", "h"}, &g2));
    CHECK(quality_offer(g2, true).audio_codecs == std::vector<AudioCodec>{AudioCodec::Opus});
    CHECK(quality_offer(g2, true).avc444);
    // the default without --audio-codecs is the preset's
    Options d;
    CHECK(parse({"h"}, &d) && !d.audio_codecs_given);
}

void test_cadence()
{
    {
        // nobody takes them (no --stats): they do not pile up
        Cadence idle;
        for (uint64_t t = 1; t <= 10000; t++)
            idle.add(t * 16'666'667);
        CHECK(idle.pending() == Cadence::kMaxIntervals);
    }
    constexpr uint64_t kMs = 1'000'000ULL, kFrame = 16'666'667ULL;
    urdpc::Cadence c;
    uint64_t t = 1000 * kMs;
    for (int i = 0; i < 30; i++) {
        c.add(t);
        t += i == 10 ? 2 * kFrame : i == 20 ? 1 * kMs : kFrame;
    }
    auto s = c.take(200 * kMs);
    CHECK_EQ(s.intervals, 29u);
    CHECK_EQ(s.min_ns, 1 * kMs);
    CHECK_EQ(s.p50_ns, kFrame);
    CHECK_EQ(s.max_ns, 2 * kFrame);
    CHECK_EQ(s.gaps, 1u);
    CHECK_EQ(s.bunched, 1u);
    CHECK_EQ(c.take(200 * kMs).intervals, 0u);
    // exactly 1.5 times and half: neither
    c.restart();
    for (int i = 0; i < 9; i++)
        c.add(t), t += 10 * kMs;
    c.add(t + 5 * kMs);
    c.add(t + 10 * kMs);
    s = c.take(200 * kMs);
    CHECK_EQ(s.gaps, 0u);
    CHECK_EQ(s.bunched, 0u);
    // idle, restart, back
    c.add(t + 2000 * kMs);  // 2 s: idle
    c.add(t + 2000 * kMs + kFrame);
    c.restart();
    c.add(t + 5000 * kMs);
    c.add(t + 4000 * kMs);
    c.add(t + 4000 * kMs + kFrame);
    s = c.take(200 * kMs);
    CHECK_EQ(s.intervals, 2u);
    CHECK_EQ(s.max_ns, kFrame);
}

// the presenter's refresh clock (app/refresh_clock.h): a period after the
// previous due time, on the screen's phase when one comes, never two ticks
// within half a period
void test_refresh_clock()
{
    const int64_t T = 16'666'667;  // 60 Hz
    // the first tick: a period from now
    CHECK(next_tick_due(0, 0, 1000, 0, T) == 1000 + T);
    // on time: a period after the previous due time, not after the wake-up
    CHECK(next_tick_due(1000, 1000 + 300'000, 1000 + 400'000, 0, T) == 1000 + T);
    // after a stall longer than a period: from now
    CHECK(next_tick_due(1000, 1000, 1000 + 3 * T, 0, T) == 1000 + 4 * T);
    // the wake-up late by 0.7 of a period (the thread not run): the next due
    // time would be 0.3 of a period after it, two ticks for one refresh; the
    // one after instead
    const int64_t late = 1000 + T * 7 / 10;
    const int64_t d = next_tick_due(1000, late, late + 10'000, 0, T);
    CHECK(d - late >= T / 2);
    CHECK(d == 1000 + 2 * T);  // still on the old due times' phase
    // late by less than half a period: kept
    CHECK(next_tick_due(1000, 1000 + T / 3, 1000 + T / 3, 0, T) == 1000 + T);
    // a phase: the next refresh after now on it
    CHECK(next_tick_due(1000, 1000, 1000 + 100, 500, T) == 500 + T);
    // the phase moved back a little: not right after the last tick
    // (its next refresh 1 ms after the last tick): the one after
    CHECK(next_tick_due(1000, 1000, 1000 + 100, 1000 - T + 1'000'000, T) == 1000 + 1'000'000 + T);
}

void test_present_pacer()
{
    const double p60 = 1000.0 / 60;
    PresentPacer p;
    CHECK(p.wait_ms(100, 60) == 0);  // the first one at once
    p.presented(100, 60);
    CHECK(std::fabs(p.wait_ms(105, 60) - (p60 - 5)) < 1e-9);
    CHECK(p.wait_ms(100 + p60 - 0.01, 60) > 0);
    CHECK(p.wait_ms(100 + p60, 60) == 0);
    // late by 4 ms: the next may go 4 ms sooner, but no more than the burst
    p.presented(100 + p60 + 4, 60);
    CHECK(std::fabs(p.wait_ms(100 + p60 + 4, 60) - (p60 - 4)) < 1e-9);
    p.presented(1000, 60);  // long after: credit capped at the burst
    CHECK(std::fabs(p.wait_ms(1000, 60) - (p60 - (PresentPacer::kBurst - 1) * p60)) < 1e-9);
    // 144 Hz allows them closer
    PresentPacer q;
    q.presented(0, 144);
    CHECK(q.wait_ms(7, 144) == 0 && q.wait_ms(6, 144) > 0);
    // refresh unknown: no pacing
    CHECK(q.wait_ms(1, 0) == 0);
    // a loop presenting whenever allowed, waking when told, with up to 1 ms
    // of wakeup jitter and pictures coming at 144 Hz: one present for each
    // refresh, never more
    for (const double hz : {60.0, 59.94, 120.0}) {
        PresentPacer s;
        int presents = 0;
        double t = 0;
        double next_pic = 0;
        bool dirty = false;
        int jitter = 0;
        while (t < 10000) {
            if (t >= next_pic) {
                dirty = true;
                next_pic += 1000.0 / 144;
            }
            const double w = s.wait_ms(t, hz);
            if (dirty && w == 0) {
                s.presented(t, hz);
                presents++;
                dirty = false;
            }
            const double wake = std::min(next_pic, dirty && w > 0 ? t + w : next_pic);
            t = std::max(wake, t) + (jitter++ % 5) * 0.25;  // late by 0..1 ms
        }
        const double refreshes = 10 * hz;
        CHECK(presents <= refreshes + 2);
        CHECK(presents >= refreshes * 0.97);
    }
}

void test_latency_probe()
{
    LatencyProbe p(4, 100, 1000);
    CHECK(p.poll(0) == LatencyProbe::Send::Press);
    CHECK(p.poll(1) == LatencyProbe::Send::None);  // waiting for the change
    p.decoded(10, 1, 0);                            // still black: not it
    p.decoded(11, 2, -1);                           // unreadable
    p.decoded(40, 3, 250);                          // white: frame 3 at 40 ms
    p.decoded(41, 4, 250);                          // only the first one counts
    CHECK(!p.presented(42));                        // frame 3 not shown yet
    CHECK(p.samples().empty());
    p.shown(4);                                     // another frame: not it
    CHECK(!p.presented(43));
    CHECK(p.samples().empty());
    p.on_screen(44);                                // no sample yet: nothing
    p.shown(3);
    CHECK(p.presented(48));                         // this present carried it
    CHECK(p.samples().size() == 1);
    p.on_screen(70);                                // its screen time
    p.on_screen(90);                                // only the first counts
    CHECK(p.poll(100) == LatencyProbe::Send::None);  // the gap
    CHECK(p.poll(148) == LatencyProbe::Send::Release);
    p.decoded(150, 5, 255);                          // white is not the change now
    p.decoded(170, 6, 5);
    // frame 6 replaced by 7 while the display waited: 7 shows the change
    p.replaced(6, 7);
    p.shown(7);
    CHECK(p.presented(175));
    CHECK(p.samples().size() == 2);                 // no screen time for it
    // a lost edge: no change within the timeout
    CHECK(p.poll(275) == LatencyProbe::Send::Press);
    CHECK(p.poll(1200) == LatencyProbe::Send::None);  // still within the timeout
    CHECK(p.lost() == 0);
    CHECK(p.poll(1300) == LatencyProbe::Send::None);  // timed out, then the gap
    CHECK(p.lost() == 1);
    CHECK(p.poll(1400) == LatencyProbe::Send::Press);  // the same edge again
    p.decoded(1430, 8, 200);
    p.replaced(1, 8);                                  // another frame replaced: no effect
    p.shown(8);
    CHECK(p.presented(1440));
    p.on_screen(1466);
    CHECK(p.done());
    CHECK(p.poll(5000) == LatencyProbe::Send::None);
    const auto& s = p.samples();
    CHECK(s.size() == 3);
    CHECK(s[0].press && s[0].decoded_ms == 40 && s[0].presented_ms == 48 && s[0].screen_ms == 70);
    CHECK(!s[1].press && s[1].decoded_ms == 22 && s[1].presented_ms == 27 && s[1].screen_ms < 0);
    CHECK(s[2].press && s[2].decoded_ms == 30 && s[2].presented_ms == 40 && s[2].screen_ms == 66);
    CHECK(p.summary().find("3 edges, 1 lost") != std::string::npos);
    CHECK(p.summary().find("to screen (2) p50 70.0") != std::string::npos);  // 66 and 70: the upper
    // no screen times at all: not in the summary
    LatencyProbe q(1, 100, 1000);
    q.poll(0);
    q.decoded(5, 1, 255);
    q.shown(1);
    CHECK(q.presented(9));
    CHECK(q.summary().find("to screen") == std::string::npos);
    CHECK(LatencyProbe::percentile({5, 1, 3}, 0.5) == 3);
    CHECK(LatencyProbe::percentile({}, 0.5) == 0);
    // the script knows it
    std::vector<Action> acts;
    CHECK(parse_script("2:latency=30,9:quit", &acts) && acts[0].what == "latency" && acts[0].arg == "30");
    acts.clear();
    CHECK(parse_script("2:latency-move=30", &acts) && acts[0].what == "latency-move");
}

void test_sdl_hints()
{
    CHECK(windowless_video_driver("dummy") && windowless_video_driver("offscreen"));
    for (const char* shows : {"cocoa", "x11", "wayland", "windows", ""})
        CHECK(!windowless_video_driver(shows));
    CHECK(!windowless_video_driver(nullptr));  // the native frontend: SDL without video
    // full screen keeps the macOS menu bar and window buttons reachable
    bool menu = false;
    for (const auto& [name, value] : sdl_hints())
        menu = menu || (std::string(name) == SDL_HINT_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY && std::string(value) == "1");
    CHECK(menu);
    // SDL's signal handlers off: they would only queue an SDL quit event
    bool no_handlers = false;
    for (const auto& [name, value] : sdl_hints())
        no_handlers = no_handlers || (std::string(name) == SDL_HINT_NO_SIGNAL_HANDLERS && std::string(value) == "1");
    CHECK(no_handlers);
    // the window's icon: Linux finds urdpc.desktop by the app id, Windows
    // takes the executable's icon resource 1 (src/app/urdpc.rc)
    int icon = 0;
    for (const auto& [name, value] : sdl_hints()) {
        const std::string n = name, v = value;
        icon += (n == SDL_HINT_APP_ID && v == "urdpc") + (n == SDL_HINT_WINDOWS_INTRESOURCE_ICON && v == "1") +
                (n == SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL && v == "1");
    }
    CHECK(icon == 3);
}

#if !defined(_WIN32)
// In a child (start() wants no other thread yet): `signals` sent to itself
// from a thread started after start(), with a handler or none; the child's
// exit status (128 + a signal when it died of one).
static int quit_child(bool handler, std::vector<int> signals)
{
    const pid_t pid = fork();
    if (pid == 0) {
        if (!urdpc::quit_signals::start())
            _exit(90);
        std::atomic<int> handled{0};
        if (handler)
            urdpc::quit_signals::set_handler([&handled] { handled++; });
        std::thread([signals] {
            for (const int s : signals) {
                kill(getpid(), s);
                usleep(100'000);
            }
        }).join();
        for (int i = 0; i < 100 && handled.load() == 0; i++)
            usleep(10'000);
        urdpc::quit_signals::set_handler(nullptr);
        if (handled.load() != 1)
            _exit(91);
        _exit(urdpc::quit_signals::received() == signals.front() ? 0 : 92);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

void test_quit_signals()
{
    CHECK(urdpc::quit_signals::received() == 0);
    // a session's handler runs once, the process stays
    CHECK(quit_child(true, {SIGTERM}) == 0);
    CHECK(quit_child(true, {SIGINT}) == 0);
    CHECK(quit_child(true, {SIGHUP}) == 0);
    // no session: the process ends as by the signal
    CHECK(quit_child(false, {SIGTERM}) == 128 + SIGTERM);
    // a second signal while quitting ends it at once
    CHECK(quit_child(true, {SIGTERM, SIGINT}) == 128 + SIGINT);
}
#else
// Windows: a child in its own process group (Ctrl+Break reaches only it),
// started as "test_app_core quit-child <handler 0/1>"; `breaks` Ctrl+Break
// events sent to it; its exit code.
static const char* g_self = nullptr;

static int quit_child_main(bool handler)
{
    if (!urdpc::quit_signals::start())
        return 90;
    std::atomic<int> handled{0};
    if (handler)
        urdpc::quit_signals::set_handler([&handled] { handled++; });
    std::printf("ready\n");
    std::fflush(stdout);
    for (int i = 0; i < 300 && handled.load() == 0; i++)
        Sleep(10);
    if (handler)
        Sleep(400);  // a second event, if one comes, ends the process meanwhile
    urdpc::quit_signals::set_handler(nullptr);
    if (handled.load() != 1)
        return 91;
    return urdpc::quit_signals::received() == SIGBREAK ? 0 : 92;
}

static int quit_child(bool handler, int breaks)
{
    std::string cmd = std::string("\"") + g_self + "\" quit-child " + (handler ? "1" : "0");
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si,
                        &pi))
        return -1;
    Sleep(500);  // started, handler set
    for (int i = 0; i < breaks; i++) {
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pi.dwProcessId);
        Sleep(100);
    }
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

void test_quit_signals()
{
    CHECK(urdpc::quit_signals::received() == 0);
    // a session's handler runs once, the process stays
    CHECK(quit_child(true, 1) == 0);
    // no session: the process ends
    CHECK(quit_child(false, 1) == 128 + SIGBREAK);
    // a second event while quitting ends it at once
    CHECK(quit_child(true, 2) == 128 + SIGBREAK);
}
#endif

// files in the working directory (ctest: the build directory)
static void test_known_hosts()
{
    const std::string path = "test_known_hosts.d/known_hosts";
    std::remove(path.c_str());
    KnownHosts k(path);
    const std::string a = "AA:bb:01", b = "cc:dd:02";
    CHECK(k.check("Host", 3389, a) == CertCheck::New);
    CHECK(k.remember("Host", 3389, a));  // creates the directory
    CHECK(k.check("host", 3389, "aabb01") == CertCheck::Known);  // case and separators do not matter
    CHECK(k.check("host", 3390, a) == CertCheck::New);           // another port, another server
    std::string stored;
    CHECK(k.check("host", 3389, b, &stored) == CertCheck::Changed && stored == "aabb01");
    CHECK(k.remember("other", 3389, b));
    CHECK(k.remember("host", 3389, b));  // replaces, keeps the others
    CHECK(k.check("host", 3389, b) == CertCheck::Known);
    CHECK(k.check("other", 3389, b) == CertCheck::Known);
    {
        std::ifstream in(path);
        int lines = 0;
        for (std::string l; std::getline(in, l);)
            lines++;
        CHECK(lines == 2);
    }
    {
        std::ofstream out(path, std::ios::app);
        out << "# comment\n\n  spaced:1   ee  # trailing\n";
    }
    CHECK(k.check("spaced", 1, "EE") == CertCheck::Known);
    CHECK(KnownHosts("no-such-dir/known_hosts").check("h", 1, a) == CertCheck::New);  // no file
    std::remove(path.c_str());
    std::remove("test_known_hosts.d");

    CHECK(decide_cert(false, CertCheck::Known) == CertDecision::Accept);
    CHECK(decide_cert(false, CertCheck::New) == CertDecision::AcceptAndRemember);
    CHECK(decide_cert(false, CertCheck::Changed) == CertDecision::Refuse);
    for (auto c : {CertCheck::Known, CertCheck::New, CertCheck::Changed})
        CHECK(decide_cert(true, c) == CertDecision::Accept);  // trust any: nothing checked or stored
}

static void test_verify_server_cert()
{
    const std::string path = "test_verify_cert.known_hosts";
    std::remove(path.c_str());
    KnownHosts k(path);
    std::string err, note;
    CHECK(verify_server_cert(false, k, "h", 1, "aa", &err, &note));
    CHECK(note.find("remembered") != std::string::npos && err.empty());
    note.clear();
    CHECK(verify_server_cert(false, k, "h", 1, "aa", &err, &note) && note.empty());
    CHECK(!verify_server_cert(false, k, "h", 1, "bb", &err, &note));
    CHECK(err.find("changed") != std::string::npos && err.find(path) != std::string::npos);
    // what changed, for the question to the user
    CertChange change;
    CHECK(!verify_server_cert(false, k, "h", 1, "B:B", &err, &note, &change));
    CHECK(change.known == "aa" && change.now == "bb");
    const std::string q = changed_cert_question("H", 1, change);
    CHECK(q.find("h:1") != std::string::npos && q.find("aa") != std::string::npos && q.find("bb") != std::string::npos);
    // not trusted: nothing written, still refused
    std::string asked;
    CHECK(!trust_changed_cert(k, "h", 1, change, [&](const std::string& s) { asked = s; return false; }, &note));
    CHECK(asked == q && k.check("h", 1, "aa") == CertCheck::Known);
    // nothing to ask about (no change recorded): not asked
    asked.clear();
    CHECK(!trust_changed_cert(k, "h", 1, CertChange{}, [&](const std::string& s) { asked = s; return true; }, &note));
    CHECK(asked.empty());
    // trusted: the new one replaces the old one, the next connection is let in
    CHECK(trust_changed_cert(k, "h", 1, change, [](const std::string&) { return true; }, &note));
    CHECK(note.find("trusted") != std::string::npos);
    CHECK(k.check("h", 1, "bb") == CertCheck::Known && k.check("h", 1, "aa") == CertCheck::Changed);
    CHECK(verify_server_cert(false, k, "h", 1, "bb", &err, &note));
    CHECK(!verify_server_cert(false, k, "h", 1, "aa", &err, &note));
    // the old one is refused again from here
    CHECK(k.remember("h", 1, "aa"));
    // trust any: accepted, nothing written
    err.clear();
    note.clear();
    CHECK(verify_server_cert(true, k, "h", 1, "bb", &err, &note) && err.empty());
    CHECK(note.find("not checked") != std::string::npos);
    CHECK(verify_server_cert(true, k, "new", 1, "cc", &err, &note));
    CHECK(k.check("h", 1, "aa") == CertCheck::Known && k.check("new", 1, "cc") == CertCheck::New);
    std::remove(path.c_str());
}

static void test_settings()
{
    std::vector<std::string> w;
    Settings s = parse_settings("", &w);
    CHECK(!s.trust_any_certificate && w.empty());
    s = parse_settings("# home\n  trust-any-certificate = yes  # lan\n", &w);
    CHECK(s.trust_any_certificate == true && w.empty());
    s = parse_settings("trust-any-certificate=off\n", &w);
    CHECK(s.trust_any_certificate == false && w.empty());
    s = parse_settings("trust-any-certificate = maybe\nbogus = 1\n", &w);
    CHECK(!s.trust_any_certificate && w.size() == 2);
    CHECK(w[0].find("line 1") == 0 && w[1].find("line 2") == 0);
    w.clear();
    s = load_settings("no-such-urdpc.conf", &w);
    CHECK(!s.trust_any_certificate && w.empty());
    {
        std::ofstream out("test_settings.conf");
        out << "trust-any-certificate = true\nnope\n";
    }
    s = load_settings("test_settings.conf", &w);
    CHECK(s.trust_any_certificate && w.size() == 1);
    std::remove("test_settings.conf");
    // the configuration directory: URDPC_CONFIG_DIR first
    const char* old = std::getenv("URDPC_CONFIG_DIR");
    const std::string saved = old ? old : "";
    set_env("URDPC_CONFIG_DIR", "/some/dir");
    CHECK(config_dir() == "/some/dir");
    set_env("URDPC_CONFIG_DIR", nullptr);
    const std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
#if defined(__APPLE__)
    CHECK(config_dir() == home + "/Library/Application Support/urdpc");
#elif !defined(_WIN32)
    if (!std::getenv("XDG_CONFIG_HOME"))
        CHECK(config_dir() == home + "/.config/urdpc");
#endif
    if (old)
        set_env("URDPC_CONFIG_DIR", saved.c_str());
}

static void test_credentials()
{
    const std::string path = "test_credentials.d/logins";
    std::remove(path.c_str());
    CredentialStore st(path);
    CHECK(!st.find("host", 3389));
    CHECK(st.forget("host", 3389));  // nothing to forget is fine
    const Login odd{"DOM\\user\tx", "p\\a\ts\ns\rw ord ünï"};
    CHECK(st.save("Host", 3389, odd));  // creates the directory
#if !defined(_WIN32)
    struct stat sb{};
    CHECK(::stat(path.c_str(), &sb) == 0 && (sb.st_mode & 0777) == 0600);
#endif
    auto got = st.find("host", 3389);  // host names in any case
    CHECK(got && got->user == odd.user && got->password == odd.password);
    CHECK(!st.find("host", 3390));
    CHECK(st.save("other", 1, {"u", "p"}));
    CHECK(st.save("host", 3389, {"u2", "p2"}));  // replaces, keeps the others
    got = st.find("host", 3389);
    CHECK(got && got->user == "u2" && got->password == "p2");
    CHECK(st.find("other", 1));
    {
        std::ifstream in(path);
        int lines = 0;
        for (std::string l; std::getline(in, l);)
            lines++;
        CHECK(lines == 2);
    }
    CHECK(st.forget("HOST", 3389));
    CHECK(!st.find("host", 3389) && st.find("other", 1));
    {
        std::ofstream out(path, std::ios::app);
        out << "garbage line\n\tonly\ttabs\textra\n";
    }
    CHECK(st.find("other", 1) && !st.find("garbage line", 0));
    std::remove(path.c_str());
    std::remove("test_credentials.d");
#if !defined(_WIN32)
    // cannot be written (its directory is a file): save says so
    {
        std::ofstream("test_credentials.f") << "x";
    }
    CredentialStore ro("test_credentials.f/logins");
    CHECK(!ro.save("h", 1, {"u", "p"}) && !ro.find("h", 1));
    std::remove("test_credentials.f");
#endif
}

static void test_flat_json()
{
    auto v = parse_flat_json(R"( { "a" : "x\"y\\z\n\u00e9\ud83d\ude00\/" , "b":true,"c" :false } )");
    CHECK(v && v->strings["a"] == "x\"y\\z\n\xc3\xa9\xf0\x9f\x98\x80/" && v->flags["b"] && !v->flags["c"]);
    CHECK(parse_flat_json("{}") && parse_flat_json("{}")->strings.empty());
    for (const char* bad : {"", "{", "}", "{\"a\"}", "{\"a\":1}", "{\"a\":\"x\",}", "{\"a\":\"x\"} x", "[]",
                            "{\"a\":\"\\ud800\"}", "{\"a\":\"\\udc00\"}", "{\"a\":\"\\q\"}", "{\"a\":\"\x01\"}",
                            "{\"a\":\"\\u12\"}", "{\"a\":tru}", "{\"a\":\"open"})
        CHECK(!parse_flat_json(bad));
    FlatJson j;
    j.strings["s"] = "</script><b>&\"\\\n\x01";
    j.flags["f"] = true;
    const std::string t = to_json(j);
    CHECK(t.find('<') == std::string::npos && t.find('>') == std::string::npos);
    auto back = parse_flat_json(t);
    CHECK(back && back->strings["s"] == j.strings["s"] && back->flags["f"]);
    // the other escapes, both ways; 3-byte UTF-8, upper case hex
    auto e = parse_flat_json("{\"e\":\"\\b\\f\\r\\t\\u20AC\\u00E9\"}");
    CHECK(e && e->strings["e"] == "\b\f\r\t\xe2\x82\xac\xc3\xa9");
    FlatJson k;
    k.strings["k"] = "\r\t\b\f";
    const std::string kt = to_json(k);
    CHECK(kt.find('\r') == std::string::npos && kt.find('\t') == std::string::npos);
    CHECK(kt.find(R"(\r)") != std::string::npos && kt.find(R"(\t)") != std::string::npos);
    auto kb = parse_flat_json(kt);
    CHECK(kb && kb->strings["k"] == k.strings["k"]);
    // a lone low surrogate after a high one, a bad hex digit, an unknown name
    for (const char* bad : {"{\"a\":\"\\ud83d\\u0041\"}", "{\"a\":\"\\u00g0\"}", "{a:true}"})
        CHECK(!parse_flat_json(bad));
}

static void test_login_page()
{
    FlatJson init;
    init.strings["server"] = "</script><script>alert(1)</script>";
    init.strings["user"] = "me";
    const std::string page = login_page(init);
    CHECK(page.find("/*INIT*/") == std::string::npos);  // the values are in
    CHECK(page.find("\"user\":\"me\"") != std::string::npos);
    CHECK(page.find("<script>alert") == std::string::npos);  // cannot leave the script element
    CHECK(page.find("prefers-color-scheme: dark") != std::string::npos);
    CHECK(page.find("urdpc_answer(") != std::string::npos);
}

// the pages embedded (in pieces, web_pages.cpp.in) are the files byte for byte
static void test_embedded_pages()
{
    auto file = [](const char* name) {
        std::ifstream f(std::string(URDPC_UI_DIR) + "/" + name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    };
    const std::string manager = file("manager.html");
    CHECK(manager.size() > 16000);  // more than one piece
    CHECK(manager_page() == manager);
    const std::string login = file("login.html");
    const auto at = login.find("/*INIT*/{}");
    CHECK(at != std::string::npos);
    CHECK(login_page(FlatJson{}) == login.substr(0, at) + "{}" + login.substr(at + 10));
}

static void test_login_choice()
{
    const std::string path = "test_login.d/logins";
    std::remove(path.c_str());
    CredentialStore st(path);
    std::vector<FlatJson> shown;
    std::optional<FlatJson> answer;
    LoginContext c;
    c.host = "h";
    c.port = 3390;
    c.store = &st;
    c.form = [&](const FlatJson& init) {
        shown.push_back(init);
        return answer;
    };
    int prompts = 0;
    c.terminal = [&](const std::string&, std::string* p) {
        prompts++;
        *p = "tty";
        return true;
    };
    FlatJson connect;
    connect.strings = {{"action", "connect"}, {"user", "me"}, {"password", "pw"}};
    connect.flags["remember"] = true;

    // given on the command line: no questions
    c.password = "given";
    auto l = choose_login(c, "", nullptr);
    CHECK(l && l->source == LoginSource::Given && l->password == "given" && shown.empty());
    c.password.clear();

    // nothing stored: the form, with the server and no error
    answer = connect;
    l = choose_login(c, "", nullptr);
    CHECK(l && l->source == LoginSource::Asked && l->user == "me" && l->password == "pw" && l->remember);
    CHECK(shown.size() == 1 && shown[0].strings["server"] == "h:3390" && !shown[0].strings.count("error"));
    after_login(c, *l, false, true);  // refused: nothing stored
    CHECK(!st.find("h", 3390));
    after_login(c, *l, true, false);  // let in: remembered
    CHECK(st.find("h", 3390) && st.find("h", 3390)->password == "pw");

    // next time: the stored one, no form
    l = choose_login(c, "", nullptr);
    CHECK(l && l->source == LoginSource::Stored && l->password == "pw" && shown.size() == 1);
    // another user on the command line: not the stored password
    c.user = "someone";
    l = choose_login(c, "", nullptr);
    CHECK(l && l->source == LoginSource::Asked && shown.size() == 2 && shown[1].strings["user"] == "someone");
    c.user.clear();
    // the stored one refused: forgotten; the retry shows the form with the
    // reason and the remembered user name
    l = choose_login(c, "", nullptr);
    after_login(c, *l, false, true);
    CHECK(!st.find("h", 3390));
    st.save("h", 3390, {"me", ""});
    l = choose_login(c, "bad password", &*l);
    CHECK(l && l->source == LoginSource::Asked && shown.back().strings["error"] == "bad password");
    CHECK(shown.back().strings["user"] == "me");

    // remember unticked: let in, and an old stored login is forgotten
    st.save("h", 3390, {"me", "old"});
    answer->flags["remember"] = false;
    l = choose_login(c, "", &*l);
    after_login(c, *l, true, false);
    CHECK(!st.find("h", 3390));

    // a given password refused (an old one in a script): the stored login
    // next, unless it is the refused one; after that the form
    st.save("h", 3390, {"me", "pw"});
    answer->strings["action"] = "connect";
    const LoginChoice given{"me", "old", LoginSource::Given, false};
    l = choose_login(c, "refused", &given);
    CHECK(l && l->source == LoginSource::Stored && l->password == "pw");
    const size_t forms = shown.size();
    l = choose_login(c, "refused", &*l);
    CHECK(l && l->source == LoginSource::Asked && shown.size() == forms + 1);
    const LoginChoice same{"me", "pw", LoginSource::Given, false};
    l = choose_login(c, "refused", &same);
    CHECK(l && l->source == LoginSource::Asked && shown.size() == forms + 2);
    c.user = "someone";  // the stored login is another user's
    l = choose_login(c, "refused", &given);
    CHECK(l && l->source == LoginSource::Asked);
    c.user.clear();
    const LoginChoice asked{"me", "typed", LoginSource::Asked, false};
    l = choose_login(c, "refused", &asked);  // a typed one refused: the form again
    CHECK(l && l->source == LoginSource::Asked && shown.size() == forms + 4);
    st.forget("h", 3390);

    // cancelled: nothing
    answer->strings["action"] = "cancel";
    CHECK(!choose_login(c, "", nullptr));
    // the window closed: as cancel, not on to the terminal
    answer.reset();
    CHECK(!choose_login(c, "", nullptr));
    CHECK(!choose_login(c, "refused", &asked));
    CHECK(prompts == 0);
    // no form available at all: the terminal
    c.form = nullptr;
    l = choose_login(c, "", nullptr);
    CHECK(l && l->source == LoginSource::Terminal && l->password == "tty" && prompts == 1);
    after_login(c, *l, true, false);  // typed on the terminal: never stored
    CHECK(!st.find("h", 3390));
    // neither form nor terminal: try without a password, but no retries
    c.terminal = nullptr;
    l = choose_login(c, "", nullptr);
    CHECK(l && l->password.empty());
    CHECK(!choose_login(c, "refused", &asked));
    // the terminal fails (no tty): without a password, but not on a retry
    int fails = 0;
    c.terminal = [&](const std::string& prompt, std::string*) {
        fails++;
        CHECK(prompt == "password for h: ");
        return false;
    };
    l = choose_login(c, "", nullptr);
    CHECK(l && l->source == LoginSource::Terminal && l->password.empty() && fails == 1);
    CHECK(!choose_login(c, "refused", &asked) && fails == 2);
    // nobody looks (a windowless SDL video driver): no form at the start,
    // and nothing after a refusal, not even the stored login
    {
        LoginContext u = c;
        u.unattended = true;
        u.form = [&](const FlatJson& init) {
            shown.push_back(init);
            return std::optional<FlatJson>(connect);
        };
        const size_t before = shown.size();
        l = choose_login(u, "", nullptr);
        CHECK(l && l->source == LoginSource::Terminal && l->password.empty() && fails == 3);
        st.save("h", 3390, {"me", "pw"});
        l = choose_login(u, "", nullptr);
        CHECK(l && l->source == LoginSource::Stored && l->password == "pw");
        CHECK(!choose_login(u, "refused", &given));
        CHECK(!choose_login(u, "refused", &*l));
        CHECK(shown.size() == before && fails == 3);
        st.forget("h", 3390);
    }
    // no store: nothing remembered, nothing forgotten
    LoginContext bare;
    bare.host = "h";
    bare.port = 3389;
    l = choose_login(bare, "", nullptr);
    CHECK(l && l->source == LoginSource::Given && l->password.empty());
    after_login(bare, *l, true, false);
    std::remove(path.c_str());
    std::remove("test_login.d");
}

// A 60 fps video sent evenly, coming with delays (a few ms, now and then
// 18 or 25 ms late), shown at 60 Hz refreshes: the content shown at each
// refresh. With the jitter buffer every step is one picture (16 or 17 ms)
// but for one picture shown twice where the delay grows;
// as they come, late ones make steps of 0 and 33 ms.
static int uneven_steps(bool buffered, double phase_ms, int32_t* delay = nullptr)
{
    JitterBuffer jb;
    FrameScheduler sched;
    const uint32_t ts0 = 40'000'000;  // ms of the server's day
    const uint64_t t0 = 1'000'000;     // local ms
    jb.refresh(static_cast<double>(t0) + phase_ms, 1000.0 / 60);
    struct F
    {
        uint32_t ts;
        uint64_t at;
    };
    std::vector<F> frames;
    for (int i = 0; i < 300; i++) {
        const uint32_t ts = ts0 + static_cast<uint32_t>(std::lround(i * 1000.0 / 60));
        int jitter = i % 3;
        if (i % 7 == 0)
            jitter = 18;
        if (i % 13 == 0)
            jitter = 25;
        frames.push_back({ts, t0 + (ts - ts0) + 30 + static_cast<uint64_t>(jitter)});
    }
    std::vector<std::optional<uint32_t>> waiting;
    size_t next = 0;
    std::optional<uint32_t> shown;
    int uneven = 0;
    int32_t last_delay = -1;
    int raises = 0;  // each costs a picture shown twice
    for (int k = 0; k < 290; k++) {
        const uint64_t now = t0 + static_cast<uint64_t>(std::lround(phase_ms + k * 1000.0 / 60));
        while (next < frames.size() && frames[next].at <= now) {
            jb.arrived(frames[next].ts, frames[next].at);
            waiting.push_back(frames[next].ts);
            next++;
        }
        const auto clock = buffered ? jb.clock(now) : std::nullopt;
        const FrameScheduler::Decision d = sched.decide(waiting, clock);
        waiting.erase(waiting.begin(), waiting.begin() + static_cast<long>(d.drop));
        if (d.show) {
            const uint32_t ts = *waiting.front();
            waiting.erase(waiting.begin());
            if (shown && k > 30) {  // after half a second: the buffer has its delays
                const int32_t step = day_diff(*shown, ts);
                uneven += step < 16 || step > 17;
            }
            shown = ts;
        } else if (k > 30) {
            uneven++;  // the same picture again
        }
        if (buffered && k > 30) {
            // the delay only grows while the pictures are as late as before
            const int32_t d = jb.delay_ms(now).value_or(-1);
            CHECK(d >= last_delay);
            raises += last_delay >= 0 && d > last_delay;
            last_delay = d;
        }
        if (delay && k == 200)
            *delay = jb.delay_ms(now).value_or(-1);
    }
    CHECK(raises <= 1);
    return std::max(0, uneven - raises);
}

static void test_jitter_buffer()
{
    for (double phase = 0; phase < 17; phase += 2.5) {
        int32_t delay = 0;
        CHECK_EQ(uneven_steps(true, phase, &delay), 0);
        CHECK(delay >= 20 && delay <= 25);
        CHECK(uneven_steps(false, phase) > 20);
    }
    // input does not turn it off (smoothness first) unless asked to
    {
        JitterBuffer jb;
        const uint32_t ts0 = 1'000'000;
        for (int i = 0; i < 60; i++)
            jb.arrived(ts0 + i * 16, 5000 + i * 16 + (i % 5) * 4);
        const uint64_t now = 5000 + 59 * 16 + 1;
        jb.input(now);
        CHECK(jb.clock(now + 10).has_value());
    }
    // not in steady motion (input_quiet_ms set: after input): as they come
    JitterBuffer::Config quiet;
    quiet.input_quiet_ms = 500;
    JitterBuffer jb(quiet);
    const uint32_t ts0 = 1'000'000;
    for (int i = 0; i < 60; i++)
        jb.arrived(ts0 + i * 16, 5000 + i * 16 + (i % 5) * 4);
    const uint64_t now = 5000 + 59 * 16 + 1;
    CHECK(jb.delay_ms(now).has_value());
    CHECK(jb.clock(now).has_value());
    jb.input(now);  // typing, pictures still coming
    for (int i = 60; i < 120; i++) {
        const uint64_t at = 5000 + static_cast<uint64_t>(i) * 16;
        jb.arrived(ts0 + i * 16, at);
        CHECK_EQ(jb.clock(at).has_value(), at - now >= 500);
    }
    CHECK(!jb.clock(5000 + 119 * 16 + 200).has_value());  // pictures stopped
    // slow pictures (10 fps): not a video
    JitterBuffer slow;
    for (int i = 0; i < 30; i++)
        slow.arrived(ts0 + i * 100, 5000 + i * 100 + (i % 2) * 20);
    CHECK(!slow.clock(5000 + 29 * 100 + 1).has_value());
    // very late ones: at most max_ms added
    JitterBuffer late;
    for (int i = 0; i < 120; i++)
        late.arrived(ts0 + i * 16, 5000 + i * 16 + (i % 2) * 80);
    CHECK_EQ(late.delay_ms(5000 + 119 * 16 + 1).value_or(-1), 50);
    // the delay goes down only after the window without late pictures
    const int win = 10'000 / 16;
    for (int i = 120; i < 120 + 3 * win; i++) {
        const uint64_t at = 5000 + static_cast<uint64_t>(i) * 16;
        late.arrived(ts0 + i * 16, at);
        const int32_t d = late.delay_ms(at).value_or(-1);
        if (i < 120 + win)
            CHECK_EQ(d, 50);
        else if (i > 120 + 2 * win)
            CHECK_EQ(d, 0);
    }
    // The bug this guards (2026-11-28): rare late pictures, 1 in 100 by
    // 12 ms, the rest within 4 ms; the delay was their p95 (4 ms) and each
    // late one made a jerk. It covers them now.
    {
        JitterBuffer rare;
        for (int i = 0; i < 600; i++)
            rare.arrived(ts0 + i * 16, 5000 + i * 16 + (i % 100 == 50 ? 12 : i % 5));
        const int32_t d = rare.delay_ms(5000 + 599 * 16 + 1).value_or(-1);
        CHECK(d >= 12);
    }
    // a video that starts after a still while: steady once it has played
    // for the rate's 2 s, not the delays' 10 s window
    {
        JitterBuffer start;
        for (int i = 0; i < 5; i++)
            start.arrived(ts0 + i * 1000, 5000 + i * 1000);  // a still desktop
        const uint32_t v0 = ts0 + 5000;
        for (int i = 0; i < 140; i++)
            start.arrived(v0 + i * 16, 10'000 + i * 16 + (i % 3));
        CHECK(start.clock(10'000 + 139 * 16 + 1).has_value());
    }
    // the clock goes at the server's pace, its delay behind the least delayed
    JitterBuffer even;
    for (int i = 0; i < 120; i++)
        even.arrived(ts0 + i * 16, 5000 + i * 16 + 7);
    const auto c = even.clock(5000 + 119 * 16 + 7);
    CHECK(c && *c == ts0 + 119 * 16);  // no jitter: no delay
    CHECK_EQ(day_diff(*c, *even.clock(5000 + 119 * 16 + 17)), 10);
}

// pictures coming evenly at some place between hand-overs (with jitter):
// the shift asked for puts their middle half way between two hand-overs,
// also when they cluster across a hand-over; none when close already;
// unsteady pictures are forgotten
static void test_phase_lock()
{
    const double P = 1000.0 / 60;
    auto shift_for = [&](double place, double spread) {
        PhaseLock pl;
        pl.hand_over(5000.0, P);
        for (int i = 0; i < 60; i++)
            pl.arrived(5000.0 + i * P + place + (i % 10) * spread / 9, true);
        return pl.shift_ms();
    };
    // at 2..6 ms after a hand-over: their middle (4) goes to P / 2
    auto s = shift_for(2, 4);
    CHECK(s && std::abs(*s - (P / 2 - 4)) < 0.3);
    // across the wrap: P - 2 .. P + 2, the middle (the hand-over) to P / 2:
    // either way the same, half a period
    s = shift_for(P - 2, 4);
    CHECK(s && std::abs(std::abs(*s) - P / 2) < 0.3);
    // already there (middle at P / 2 + 0.5): within the deadband
    CHECK(!shift_for(P / 2 - 1.5, 4));
    // just past the middle (middle at P - 4): 4 earlier... the shorter way
    s = shift_for(P - 6, 4);
    CHECK(s && std::abs(*s - (P / 2 - (P - 4))) < 0.3);
    // middle 3 ms after a hand-over: later, not a period earlier
    s = shift_for(1, 4);
    CHECK(s && std::abs(*s - (P / 2 - 3)) < 0.3);
    // report: after enough pictures, at most every 500 ms, places dropped
    PhaseLock pl;
    pl.hand_over(5000.0, P);
    for (int i = 0; i < 19; i++)
        pl.arrived(5000.0 + i * P + 2, true);
    CHECK(!pl.report(6000));
    pl.arrived(5000.0 + 19 * P + 2, true);
    const auto r = pl.report(6000);
    CHECK(r && std::abs(*r - static_cast<int32_t>((P / 2 - 2) * 1000)) < 300);
    for (int i = 0; i < 30; i++)
        pl.arrived(6000.0 + i * P + 2, true);
    CHECK(!pl.report(6400));  // too soon
    CHECK(pl.report(6600).has_value());
    // the server moved: pictures now half way; the places before the
    // shift are gone, nothing more to ask
    for (int i = 0; i < 30; i++)
        pl.arrived(7000.0 + i * P + P / 2 - 2 + (i % 10) * 4.0 / 9, true);
    CHECK(!pl.report(7200));
    // unsteady (input): forgotten
    for (int i = 0; i < 30; i++)
        pl.arrived(8000.0 + i * P + 2, true);
    pl.arrived(8600.0, false);
    CHECK(!pl.report(9000));
    // no hand-overs known: nothing
    PhaseLock none;
    for (int i = 0; i < 30; i++)
        none.arrived(5000.0 + i * P, true);
    CHECK(!none.report(9000));
}

// the macOS frontend's keys: SDL's Cocoa table and its event rules
static void test_mac_scancodes()
{
    CHECK_EQ(mac_scancode(0, false), SDL_SCANCODE_A);
    CHECK_EQ(mac_scancode(36, false), SDL_SCANCODE_RETURN);
    CHECK_EQ(mac_scancode(55, false), SDL_SCANCODE_LGUI);
    CHECK_EQ(mac_scancode(54, false), SDL_SCANCODE_RGUI);
    CHECK_EQ(mac_scancode(123, false), SDL_SCANCODE_LEFT);
    CHECK_EQ(mac_scancode(76, false), SDL_SCANCODE_KP_ENTER);
    CHECK_EQ(mac_scancode(66, false), 0);  // no key
    CHECK_EQ(mac_scancode(200, false), 0);
    // ISO: the section key and the grave key trade places
    CHECK_EQ(mac_scancode(10, false), SDL_SCANCODE_NONUSBACKSLASH);
    CHECK_EQ(mac_scancode(50, false), SDL_SCANCODE_GRAVE);
    CHECK_EQ(mac_scancode(10, true), SDL_SCANCODE_GRAVE);
    CHECK_EQ(mac_scancode(50, true), SDL_SCANCODE_NONUSBACKSLASH);
    CHECK_EQ(mac_scancode(0, true), SDL_SCANCODE_A);
}

static void test_mac_wheel()
{
    // a wheel: one notch an event whatever macOS scaled it to, x negated
    WheelNotches w = mac_wheel(false, 0.2, -0.3, 0, 0);
    CHECK_EQ(w.x, -1.0f);
    CHECK_EQ(w.y, -1.0f);
    w = mac_wheel(false, -2.5, 8.7, 0, 0);
    CHECK_EQ(w.x, 1.0f);
    CHECK_EQ(w.y, 1.0f);
    w = mac_wheel(false, 0, -12.0, 0, 0);
    CHECK_EQ(w.x, 0.0f);
    CHECK_EQ(w.y, -1.0f);
    // A/B: the scaled delta in whole notches away from zero
    w = mac_wheel(false, -2.5, 1.0, 0, 0, true);
    CHECK_EQ(w.x, 3.0f);
    CHECK_EQ(w.y, 1.0f);
    w = mac_wheel(false, 0.2, -0.3, 0, 0, true);
    CHECK_EQ(w.x, -1.0f);
    CHECK_EQ(w.y, -1.0f);
    w = mac_wheel(false, 0, 0, 5, 5);
    CHECK_EQ(w.x, 0.0f);
    CHECK_EQ(w.y, 0.0f);
    // a trackpad: a tenth of the precise deltas, fractions kept
    w = mac_wheel(true, 9, 9, 3, -4);
    CHECK(std::fabs(w.x + 0.3f) < 1e-6f);
    CHECK(std::fabs(w.y + 0.4f) < 1e-6f);
}

static void test_mac_keys()
{
    std::vector<UiEvent> ev;
    MacKeys k([&](const UiEvent& u) { ev.push_back(u); });
    // a press, a held press (a repeat), a release, a stray release
    k.key(SDL_SCANCODE_A, true);
    k.key(SDL_SCANCODE_A, true);
    k.key(SDL_SCANCODE_A, false);
    k.key(SDL_SCANCODE_A, false);
    CHECK_EQ(ev.size(), size_t{3});
    CHECK(ev[0].down && !ev[0].repeat);
    CHECK(ev[1].down && ev[1].repeat);
    CHECK(!ev[2].down);
    k.key(0, true);  // unknown keys are dropped
    CHECK_EQ(ev.size(), size_t{3});

    // left Control then right Option: each once, mods include the key itself
    ev.clear();
    k.flags_changed(kMacControl | kMacDevLCtl);
    k.flags_changed(kMacControl | kMacDevLCtl);
    k.flags_changed(kMacControl | kMacDevLCtl | kMacOption | kMacDevRAlt);
    CHECK_EQ(ev.size(), size_t{2});
    CHECK_EQ(ev[0].scancode, SDL_SCANCODE_LCTRL);
    CHECK_EQ(ev[0].mods, uint32_t{kModCtrl});
    CHECK_EQ(ev[1].scancode, SDL_SCANCODE_RALT);
    CHECK_EQ(ev[1].mods, uint32_t{kModCtrl | kModAlt});
    k.key(SDL_SCANCODE_RETURN, true);
    CHECK_EQ(ev.back().mods, uint32_t{kModCtrl | kModAlt});  // Ctrl+Alt+Enter is seen as such
    // device bits that disagree with the flag: the flag wins (SDL)
    ev.clear();
    k.flags_changed(kMacDevLShift);  // Control and Option gone from the flags: released
    CHECK(!k.held(SDL_SCANCODE_LCTRL) && !k.held(SDL_SCANCODE_RALT));
    CHECK(!k.held(SDL_SCANCODE_LSHIFT));
    k.flags_changed(kMacShift);
    CHECK(k.held(SDL_SCANCODE_LSHIFT) && k.held(SDL_SCANCODE_RSHIFT));
    // focus lost: every held key released, nothing left
    ev.clear();
    k.release_all();
    CHECK_EQ(ev.size(), size_t{3});  // RETURN, LSHIFT, RSHIFT, each once
    for (const auto& u : ev)
        CHECK(!u.down);
    CHECK_EQ(k.mods(), uint32_t{0});

    // caps lock: its state only, a press and release when it changes
    ev.clear();
    k.flags_changed(kMacCapsLock);
    CHECK_EQ(ev.size(), size_t{2});
    CHECK(ev[0].down && ev[0].scancode == SDL_SCANCODE_CAPSLOCK && !ev[1].down);
    CHECK_EQ(k.lock_mods(), uint32_t{kModCaps});
    k.flags_changed(kMacCapsLock);
    CHECK_EQ(ev.size(), size_t{2});
    k.flags_changed(0);
    CHECK_EQ(ev.size(), size_t{4});
    CHECK_EQ(k.lock_mods(), uint32_t{0});
    // caps lock held by a key event when the flags change: still in step
    ev.clear();
    k.key(SDL_SCANCODE_CAPSLOCK, true);  // toggles on
    CHECK_EQ(k.lock_mods(), uint32_t{kModCaps});
    k.flags_changed(0);  // the system says off
    CHECK_EQ(k.lock_mods(), uint32_t{0});
    CHECK(!k.held(SDL_SCANCODE_CAPSLOCK));
    k.flags_changed(kMacCapsLock);
    CHECK_EQ(k.lock_mods(), uint32_t{kModCaps});
    k.flags_changed(0);
    // the keypad's Clear toggles num lock, as SDL
    k.key(SDL_SCANCODE_NUMLOCKCLEAR, true);
    k.key(SDL_SCANCODE_NUMLOCKCLEAR, false);
    CHECK_EQ(k.lock_mods(), uint32_t{kModNum});
}

int main(int argc, char** argv)
{
#if defined(_WIN32)
    g_self = argv[0];
    if (argc == 3 && std::string(argv[1]) == "quit-child")
        return quit_child_main(std::string(argv[2]) == "1");
#else
    (void)argc;
    (void)argv;
#endif
    test_phase_lock();
    test_jitter_buffer();
    test_day_time();
    test_audio_clock();
    test_frame_scheduler();
    test_timed_av_sync();
    test_credentials();
    test_flat_json();
    test_login_page();
    test_embedded_pages();
    test_login_choice();
    test_known_hosts();
    test_settings();
    test_verify_server_cert();
    test_sdl_hints();
    test_quit_signals();
    test_latency_probe();
    test_present_pacer();
    test_refresh_clock();
    test_cadence();
    test_options();
    test_quality_offer();
    test_bitrate();
    test_normalize();
    test_settle();
    test_immediate_and_interval();
    test_no_repeats();
    test_availability();
    test_keymap();
    test_key_events();
    test_mac_scancodes();
    test_mac_wheel();
    test_mac_keys();
    test_texture_cache_reuse();
    test_texture_cache_failure();
    test_texture_cache_uncached();
    test_texture_cache_idle_and_capacity();
    return test::result();
}
