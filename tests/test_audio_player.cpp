// SPDX-License-Identifier: GPL-3.0-or-later
// AudioPlayer on an output the test moves itself, in made up time: the
// cushion, the clock, dropping and the switches, the same on every run.
// CMakeLists.txt gives the player's SDL calls for the device and the time
// the stepped_* names; those are here, the audio stream is SDL's own.
// (Until 2026-12-26 on SDL's "dummy" output in real time: a busy machine
// held up the test or the output, and checks failed now and then.
// test_audio_player_sdl.cpp still plays on it.)
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <vector>

#include "app/audio_player.h"
#include "check.h"

using namespace urdpc;

namespace {

// An open output: takes a period of sound from its stream every time one
// has passed, paused or not, as a device does.
struct Output
{
    SDL_AudioStream* stream;
    SDL_AudioSpec spec;
    bool paused = true;
    double due = 0;  // frames
};
constexpr int kPeriod = 256;  // frames, what urdpc asks for
std::vector<Output*> outputs;
uint64_t time_ms = 1'000'000;
double speed = 1;  // the outputs' clock against ours

void SDLCALL output_gone(void*, void* o)
{
    std::erase(outputs, static_cast<Output*>(o));
    delete static_cast<Output*>(o);
}

void sleep_ms(int ms)
{
    for (; ms > 0; ms--) {
        time_ms++;
        for (Output* o : outputs) {
            o->due += o->spec.freq * speed / 1000;
            for (; o->due >= kPeriod; o->due -= kPeriod) {
                uint8_t buf[kPeriod * 8];
                if (!o->paused)
                    SDL_GetAudioStreamData(o->stream, buf, kPeriod * SDL_AUDIO_FRAMESIZE(o->spec));
            }
        }
    }
}

bool set_paused(SDL_AudioStream* s, bool on)
{
    for (Output* o : outputs)
        if (o->stream == s)
            o->paused = on;
    return true;
}

}  // namespace

extern "C" {
Uint64 SDLCALL stepped_ticks(void)
{
    return time_ms;
}
SDL_AudioStream* SDLCALL stepped_open(SDL_AudioDeviceID, const SDL_AudioSpec* spec, SDL_AudioStreamCallback, void*)
{
    SDL_AudioStream* s = SDL_CreateAudioStream(spec, spec);
    auto* o = new Output{s, *spec};
    outputs.push_back(o);
    SDL_SetPointerPropertyWithCleanup(SDL_GetAudioStreamProperties(s), "test.output", o, &output_gone, nullptr);
    return s;
}
bool SDLCALL stepped_format(SDL_AudioDeviceID, SDL_AudioSpec* spec, int* frames)
{
    *spec = outputs.back()->spec;
    *frames = kPeriod;
    return true;
}
bool SDLCALL stepped_pause(SDL_AudioStream* s)
{
    return set_paused(s, true);
}
bool SDLCALL stepped_resume(SDL_AudioStream* s)
{
    return set_paused(s, false);
}
}

namespace {

AudioFormat pcm(uint32_t rate)
{
    AudioFormat f;
    f.tag = kWaveFormatPcm;
    f.channels = 2;
    f.rate = rate;
    f.bits = 16;
    f.block_align = 4;
    f.avg_bytes_per_sec = rate * 4;
    return f;
}

uint64_t now_ms()
{
    return SDL_GetTicks();
}

struct Feed
{
    AudioFormat format;
    uint32_t ts;  // server time of the next block
    Bytes data;
    explicit Feed(uint32_t rate, uint32_t start = 50'000'000) : format(pcm(rate)), ts(start), data(rate / 100 * 4, 0)
    {
    }
    SoundBlock next(bool stamped = true)
    {
        SoundBlock b;
        b.format = &format;
        b.data = data;
        if (stamped)
            b.audio_timestamp = ts;
        ts += 10;
        return b;
    }
};

void test_cushion_and_clock()
{
    // never over the threshold: that is test_catch_up_to_cushion's
    AudioSettings wide;
    wide.max_ms = 300;
    AudioPlayer p(wide);
    Feed f(48000);
    CHECK(!p.clock(now_ms()));
    // below the 40 ms cushion: not playing yet, no clock
    for (int i = 0; i < 3; i++)
        p.play(f.next());
    CHECK(!p.clock(now_ms()));
    CHECK(p.stats().blocks == 3 && p.stats().queued_ms == 30);
    // fed in real time from here on: 10 ms every 10 ms
    std::optional<uint32_t> first;
    uint64_t first_at = 0;
    int64_t first_played = 0;
    // what the output has taken so far, in server time: sent less queued
    auto played = [&] { return static_cast<int64_t>(f.ts) - static_cast<int64_t>(p.stats().queued_ms); };
    const uint64_t t0 = now_ms();
    const int64_t played_at_t0 = played();
    uint32_t delay = 0;
    while (now_ms() - t0 < 1000) {
        // a little ahead of what the output takes, as a server is of a real one
        while (p.stats().queued_ms < 60)
            delay = p.play(f.next());
        sleep_ms(5);
        const uint64_t n = now_ms();
        const int64_t pl = played();
        // once the output has played 100 ms: the clock has settled
        if (const auto c = p.clock(n); c && !first && pl - played_at_t0 > 100) {
            first = c;
            first_at = n;
            first_played = pl;
        }
    }
    CHECK(delay > 0 && delay < 300);
    const int64_t pl = played();
    const uint64_t n = now_ms();
    const auto c = p.clock(n);
    CHECK(first && c);
    if (first && c) {
        // the clock runs with what the output plays, at its speed
        const int32_t ran = day_diff(*first, *c);
        const int64_t wall = static_cast<int64_t>(n - first_at);
        const int64_t play = pl - first_played;
        std::fprintf(stderr, "clock ran %d ms, the output played %lld ms, in %lld ms\n", ran,
                     static_cast<long long>(play), static_cast<long long>(wall));
        CHECK(std::abs(ran - play) < 15);
        CHECK(ran > wall / 2 && ran < wall + wall / 10 + 20);  // it runs, and not far ahead of time
        // and is behind what was sent by the queue's length
        const int32_t behind = day_diff(*c, f.ts);
        CHECK(behind > 0 && behind < 300);
    }
    const AudioStats st = p.stats();
    CHECK(st.dropped_blocks == 0 && st.underruns == 0 && st.ratio == 1.0);
}

void test_underrun_and_drop()
{
    AudioSettings s;
    s.max_ms = 100;
    AudioPlayer p(s);
    Feed f(48000);
    // a burst of 300 ms: what is over 100 ms is dropped
    for (int i = 0; i < 30; i++)
        p.play(f.next());
    CHECK(p.stats().dropped_blocks >= 15);
    CHECK(p.clock(now_ms()));
    // nothing for a while: played out, no clock (pictures need not wait)
    sleep_ms(400);
    CHECK(!p.clock(now_ms()));
    // sound again: a new cushion, counted as running dry
    p.play(f.next());
    CHECK(p.stats().underruns == 1);
    CHECK(!p.clock(now_ms()));
    sleep_ms(50);
    CHECK_EQ(p.stats().queued_ms, 10u);  // kept for the cushion, not played
    for (int i = 0; i < 5; i++)
        p.play(f.next());
    CHECK(p.clock(now_ms()));
}

void test_catch_up_to_cushion()
{
    // a burst leaves the queue long; it must come back to the cushion, not
    // stay at max_ms (that kept ~150 ms of sound, and pictures in step
    // with it, behind for good). Compared with a player fed the same sound
    // without the burst. Fed as fast as the output takes the sound, at any
    // speed of it; the blocks are said to arrive every 10 ms, as a server
    // sends them.
    AudioSettings s;
    s.max_ms = 100;
    s.prebuffer_ms = 40;
    AudioPlayer p(s), calm(s);
    Feed f(48000), g(48000);
    for (int i = 0; i < 30; i++)
        p.play(f.next());
    const uint64_t burst_dropped = p.stats().dropped_blocks;
    CHECK(burst_dropped >= 15);
    for (int i = 0; i < 4; i++)
        calm.play(g.next());  // the same cushion to start from
    uint32_t most = 0, most_calm = 0;
    const uint64_t t0 = now_ms();
    for (int i = 0; i < 60; i++) {
        const uint64_t at = t0 + 10 * static_cast<uint64_t>(i);
        const uint32_t w = p.play(f.next(), at);
        const uint32_t wc = calm.play(g.next(), at);
        if (i >= 30) {
            most = std::max(most, w);
            most_calm = std::max(most_calm, wc);
        }
        // the next block once the output has taken this one: the calm
        // player's queue back at the cushion (at most 300 ms)
        const uint64_t waited = now_ms();
        while (calm.stats().queued_ms > s.prebuffer_ms && now_ms() < waited + 300)
            sleep_ms(1);
    }
    std::printf("catch up: dropped %llu after the burst; waiting at most %u ms, %u ms without the burst\n",
                static_cast<unsigned long long>(p.stats().dropped_blocks - burst_dropped), most, most_calm);
    CHECK(p.stats().dropped_blocks > burst_dropped);  // it caught up
    CHECK(most <= most_calm + 15);                     // to the cushion, not to max_ms
    CHECK(most < s.max_ms);
    CHECK_EQ(calm.stats().dropped_blocks, uint64_t{0});
    CHECK_EQ(p.stats().underruns, uint64_t{0});
}

// The bug this guards (2026-11-28, the sound stuttered with 4K video): the
// sound came in bursts of 50 ms (the network thread held up), the fixed 60 ms
// threshold cut every one. The threshold follows the arrival spread (with it
// fixed, the A/B switch, it stays); even sound keeps it. Blocks dropped are
// checked only with the output as fast as the server: a few % slow, the
// queue grows by that and even sound gets dropped after a second or two
// (ArrivalJitter's own test checks the spread; the effect was measured on
// real sound).
void test_threshold_follows_spread()
{
    AudioSettings s;
    s.max_ms = 60;
    s.prebuffer_ms = 40;
    s.drc = true;
    s.drc_target_ms = 40;
    AudioSettings adaptive = s;
    adaptive.max_cap_ms = 150;
    AudioPlayer p(adaptive), fixed(s), even(adaptive);
    Feed f(48000), g(48000), h(48000);
    const uint64_t t0 = now_ms();
    uint64_t dropped_at_1s = 0, fixed_at_1s = 0, underruns_at_1s = 0;
    // 3 s: five blocks every 50 ms to two players, one every 10 ms to the third
    for (int tick = 0; tick < 300; tick++) {
        const uint64_t at = t0 + 10 * static_cast<uint64_t>(tick);
        while (now_ms() < at)
            sleep_ms(1);
        if (tick % 5 == 4) {
            for (int i = 0; i < 5; i++) {
                p.play(f.next(), at);
                fixed.play(g.next(), at);
            }
        }
        even.play(h.next(), at);
        if (tick == 110)
            underruns_at_1s = p.stats().underruns;
        if (tick == 150) {
            dropped_at_1s = p.stats().dropped_blocks;
            fixed_at_1s = fixed.stats().dropped_blocks;
        }
    }
    const AudioStats a = p.stats(), b = fixed.stats(), e = even.stats();
    std::printf("bursts: spread %u ms, threshold %u ms, dropped %llu/%llu at 1.5 s (fixed: %llu/%llu); even: spread %u, "
                "threshold %u, dropped %llu, queued %u\n",
                a.spread_ms, a.threshold_ms, static_cast<unsigned long long>(a.dropped_blocks),
                static_cast<unsigned long long>(dropped_at_1s), static_cast<unsigned long long>(b.dropped_blocks),
                static_cast<unsigned long long>(fixed_at_1s), e.spread_ms, e.threshold_ms,
                static_cast<unsigned long long>(e.dropped_blocks), e.queued_ms);
    CHECK(a.spread_ms >= 35 && a.threshold_ms >= 85 && a.threshold_ms <= 150);
    CHECK_EQ(b.threshold_ms, 60u);
    CHECK(e.spread_ms <= 5 && e.threshold_ms == 60);
    // once the spread is known: one at most, the queue runs dry once and
    // collects the larger cushion (the drift correction would take seconds
    // to grow it), then none. Before, bursts find the queue empty (a 40 ms
    // cushion, 50 ms bursts: on Linux each one)
    CHECK(a.underruns <= underruns_at_1s + 1);
    if (speed == 1) {
        CHECK_EQ(a.dropped_blocks, dropped_at_1s);
        CHECK_EQ(e.dropped_blocks, uint64_t{0});
        CHECK_EQ(e.underruns, uint64_t{0});
    }

    // one block 70 ms late in even sound: the threshold follows the largest
    // spread, not its 99th percentile (Windows' AAC: such a rare burst was
    // dropped, a click, 2026-12-02). Arrival times made up: no waiting
    AudioPlayer rare(adaptive);
    Feed r(48000);
    uint64_t t = 1'000'000;
    for (int i = 0; i < 200; i++, t += 10)
        rare.play(r.next(), t);
    rare.play(r.next(), t + 70);
    t += 10;
    for (int i = 0; i < 50; i++, t += 10)
        rare.play(r.next(), t);
    const AudioStats q = rare.stats();
    std::printf("a rare late block: spread %u ms, threshold %u ms\n", q.spread_ms, q.threshold_ms);
    CHECK(q.spread_ms <= 2 && q.threshold_ms >= 115);
}

void test_format_change_and_unstamped()
{
    AudioPlayer p(AudioSettings{});
    Feed a(48000), b(44100);
    for (int i = 0; i < 6; i++)
        p.play(a.next());
    CHECK(p.clock(now_ms()));
    // another format: the output is opened again, the clock starts over
    p.play(b.next());
    CHECK(!p.clock(now_ms()));
    for (int i = 0; i < 6; i++)
        p.play(b.next());
    const auto c = p.clock(now_ms());
    CHECK(c && day_diff(*c, b.ts) > 0 && day_diff(*c, b.ts) < 200);
    // sound without timestamps: played, but no clock
    AudioPlayer u(AudioSettings{});
    for (int i = 0; i < 6; i++)
        u.play(a.next(false));
    CHECK(u.stats().blocks == 6 && !u.clock(now_ms()));
    // nothing to play
    SoundBlock empty;
    CHECK(u.play(empty) == 0 && u.stats().blocks == 6);
}

void test_switches()
{
    // extra latency: the same sound is heard that much later
    AudioSettings late;
    late.extra_latency_ms = 100;
    AudioPlayer p(AudioSettings{}), q(late);
    Feed f(48000), g(48000);
    for (int i = 0; i < 10; i++) {
        p.play(f.next());
        q.play(g.next());
    }
    sleep_ms(50);
    const uint64_t n = now_ms();
    const auto a = p.clock(n), b = q.clock(n);
    CHECK(a && b);
    // the two outputs take the sound in chunks (21 ms here), each at its
    // own moment
    if (a && b) {
        std::fprintf(stderr, "extra latency 100 ms: heard %d ms later\n", day_diff(*b, *a));
        CHECK(std::abs(day_diff(*b, *a) - 100) <= 25);
    }
    // drift correction: off by default; on, within +-0.5 %
    AudioSettings d;
    d.drc = true;
    d.drc_target_ms = 40;
    AudioPlayer r(d);
    for (int i = 0; i < 25; i++)
        r.play(f.next());
    CHECK(r.stats().ratio > 1.0 && r.stats().ratio <= 1.005);
    CHECK(p.stats().ratio == 1.0);
}

}  // namespace

// Blocks far longer than the cushion (Windows: 8192 frames, 186 ms, every
// 186 ms). Regression: playing waited for the cushion over one block, the
// drop threshold (60 ms) took the queue of the first block for a burst and
// dropped every later block before the output ever started: no sound. Now
// it plays from the second block on and drops nothing.
void test_long_blocks()
{
    AudioSettings s;  // as urdpc
    s.prebuffer_ms = 40;
    s.max_ms = 60;
    s.max_cap_ms = 150;
    s.drc = true;
    s.drc_target_ms = 40;
    AudioPlayer p(s);
    AudioFormat fmt = pcm(44100);
    const Bytes data(8192 * 4, 0);
    uint32_t ts = 50'000'000;
    const uint64_t t0 = now_ms();
    bool playing_after_two = false;
    for (int i = 0; i < 8; i++) {
        const uint64_t at = t0 + 186 * static_cast<uint64_t>(i);
        while (now_ms() < at)
            sleep_ms(1);
        SoundBlock b;
        b.format = &fmt;
        b.data = data;
        b.audio_timestamp = ts;
        ts += 186;
        p.play(b, at);
        if (i == 2)
            playing_after_two = p.clock(now_ms()).has_value();
    }
    const AudioStats st = p.stats();
    std::printf("long blocks: %llu dropped, %llu underruns, queued %u ms, playing after two: %d\n",
                static_cast<unsigned long long>(st.dropped_blocks), static_cast<unsigned long long>(st.underruns),
                st.queued_ms, playing_after_two);
    CHECK(playing_after_two);
    // the bug dropped 7 of 8 (a slow output: the queue really is too long once)
    CHECK(st.dropped_blocks <= (speed < 1 ? 1u : 0u));
    // the low point kept: half the cushion above the block and how late
    // blocks come (a Windows block came 59 ms late and the queue ran dry,
    // 2026-12-02)
    CHECK_EQ(cushion_after(10, 40), 40u);
    CHECK_EQ(cushion_after(10, 40, 5), 40u);
    CHECK_EQ(cushion_after(46, 40), 66u);
    CHECK_EQ(cushion_after(186, 40, 59), 265u);
    CHECK_EQ(cushion_after(10, 40, 40), 70u);  // 50 ms bursts
    CHECK(drc_ratio(265, 186, 40, 59) == 1.0 && drc_ratio(265, 186, 40) > 1.0);
    CHECK(p.clock(now_ms()).has_value());
}

// A pause in the sound, then more (Windows: a sound per click, a tone after
// a pause). The queue played out leaves a few frames in the resampler (the
// drift correction's ratio is not 1): it is empty all the same, and the
// next sound collects its cushion again. Regression: it started at once with
// one block queued and ran dry before the next (two gaps in its first half
// second, 2026-12-02).
// A dropped block's place: the queued sound went on into it, the next block
// starts elsewhere. Faded over from the dropped one, the step at the seam is
// gone (2026-12-02: each drop a click, Windows at each sound's start).
void test_crossfade_after_drop()
{
    constexpr double kPi = 3.14159265358979323846;
    // a 1 kHz sine at 48 kHz, stereo: the queue ends at frame 480, the
    // dropped block goes on from there, the next starts 4.1 ms further
    auto sine = [](int from, int frames) {
        Bytes b(static_cast<size_t>(frames) * 4);
        for (int i = 0; i < frames; i++) {
            const auto v = static_cast<int16_t>(std::lround(8000 * std::sin(2 * kPi * 1000 * (from + i) / 48000.0)));
            for (int c = 0; c < 2; c++) {
                b[static_cast<size_t>(i) * 4 + 2 * c] = static_cast<uint8_t>(v & 0xFF);
                b[static_cast<size_t>(i) * 4 + 2 * c + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            }
        }
        return b;
    };
    auto sample = [](const Bytes& b, size_t f) { return static_cast<int16_t>(b[f * 4] | (b[f * 4 + 1] << 8)); };
    const Bytes queued = sine(0, 480), dropped = sine(480, 480);
    // the largest step from one sample to the next, the seam included
    auto worst = [&](const Bytes& next) {
        int w = std::abs(sample(next, 0) - sample(queued, 479));
        for (size_t f = 1; f < next.size() / 4; f++)
            w = std::max(w, std::abs(sample(next, f) - sample(next, f - 1)));
        return w;
    };
    const Bytes plain = sine(677, 480);
    Bytes faded = plain;
    crossfade_s16(dropped.data(), dropped.size(), faded.data(), faded.size(), 2, 240);
    const int natural = static_cast<int>(std::ceil(8000 * 2 * kPi * 1000 / 48000.0));  // the sine's own steepest
    std::printf("crossfade: step at the seam %d without, %d with (the sine's own %d)\n", worst(plain), worst(faded),
                natural);
    CHECK(worst(plain) > 4 * natural);
    CHECK(worst(faded) <= natural + natural / 4);
    // past the fade the block is as it came; less than a fade's worth: as much as both have
    CHECK(std::equal(faded.begin() + 240 * 4, faded.end(), plain.begin() + 240 * 4));
    Bytes short_into = sine(677, 10);
    crossfade_s16(dropped.data(), 8, short_into.data(), short_into.size(), 2, 240);  // 2 frames of it
    CHECK(std::equal(short_into.begin() + 8, short_into.end(), sine(677, 10).begin() + 8));

    // the player: drops, then the next block played is faded in, once per run
    // of drops (arrival times made up)
    AudioSettings s;
    s.prebuffer_ms = 40;
    s.max_ms = 60;
    s.drc = true;
    s.drc_target_ms = 40;
    AudioPlayer p(s);
    Feed f(48000);
    for (int i = 0; i < 6; i++)
        p.play(f.next(), 1000);
    for (int i = 0; i < 20; i++)  // a burst: over the threshold
        p.play(f.next(), 1010);
    const AudioStats st = p.stats();
    std::printf("crossfade: %llu dropped, %llu faded in\n", static_cast<unsigned long long>(st.dropped_blocks),
                static_cast<unsigned long long>(st.crossfades));
    CHECK(st.dropped_blocks > 0);
    CHECK_EQ(st.crossfades, uint64_t{0});  // all dropped since: none played after a drop yet
    const uint64_t t = now_ms();
    while (p.stats().queued_ms > 30 && now_ms() - t < 2000)
        sleep_ms(2);
    p.play(f.next(), 1100);
    CHECK_EQ(p.stats().crossfades, uint64_t{1});
    p.play(f.next(), 1110);
    CHECK_EQ(p.stats().crossfades, uint64_t{1});
}

// SDL's output counts its gaps too (Linux, Windows): the queue played out
// with a part of a device period left is one
void test_sdl_gaps()
{
    AudioSettings s;
    s.prebuffer_ms = 40;
    s.max_ms = 300;
    AudioPlayer p(s);
    AudioFormat fmt = pcm(48000);
    const Bytes data(337 * 4, 0);  // 7 ms and a frame: no whole device period at the end
    uint32_t ts = 70'000'000;
    for (int i = 0; i < 12; i++) {
        SoundBlock b;
        b.format = &fmt;
        b.data = data;
        b.audio_timestamp = ts;
        ts += 7;
        p.play(b);
    }
    const uint64_t t = now_ms();
    while (p.stats().queued_ms > 0 && now_ms() - t < 2000)
        sleep_ms(2);
    sleep_ms(100);
    std::printf("sdl gaps: %llu after the sound played out\n", static_cast<unsigned long long>(p.stats().gaps));
    CHECK(p.stats().gaps >= 1);
}

void test_restart_after_pause()
{
    AudioSettings s;
    s.prebuffer_ms = 40;
    s.max_ms = 60;
    s.max_cap_ms = 150;
    s.drc = true;
    s.drc_target_ms = 40;
    AudioPlayer p(s);
    AudioFormat fmt = pcm(44100);
    const Bytes data(8192 * 4, 0);
    uint32_t ts = 60'000'000;
    auto feed = [&](int n) {
        const uint64_t t0 = now_ms();
        for (int i = 0; i < n; i++) {
            const uint64_t at = t0 + 186 * static_cast<uint64_t>(i);
            while (now_ms() < at)
                sleep_ms(1);
            SoundBlock b;
            b.format = &fmt;
            b.data = data;
            b.audio_timestamp = ts;
            ts += 186;
            p.play(b, at);
        }
    };
    feed(4);
    // the queue was long: the correction plays it faster, the ratio is not 1
    CHECK(p.stats().ratio != 1.0);
    const uint64_t t = now_ms();
    while (p.clock(now_ms()) && now_ms() - t < 2000)
        sleep_ms(5);
    sleep_ms(300);  // the pause
    feed(1);
    // one long block queued after the pause: not playing yet, waiting for its cushion
    std::printf("after a pause: queued %u ms, playing %d\n", p.stats().queued_ms, p.clock(now_ms()).has_value());
    CHECK(!p.clock(now_ms()).has_value());
    feed(1);
    CHECK(p.clock(now_ms()).has_value());
}

// The drift correction against blocks as long as its target. Regression:
// xrdp's 46 ms blocks (2048 frames at 44.1 kHz) with the 40 ms target: the
// speed was set for 40 ms right after a block, so the queue was empty
// before the next one; after ~10 s of the cushion the output played a short
// silence every few blocks, rhythmic clicks. Simulated: blocks come evenly,
// the output plays at the ratio (and 300 ppm fast); the queue's low point
// must stay above empty, and short blocks keep the delay they had.
double low_point(double block_ms, double device_ppm)
{
    const uint32_t target = 40, prebuffer = 40;
    double queued = 0, low = 1e9, ratio = 1.0;
    bool started = false;
    for (int i = 0; i < static_cast<int>(60'000 / block_ms); i++) {
        if (started) {
            queued -= block_ms * ratio * (1 + device_ppm / 1e6);  // played since the last block
            low = std::min(low, queued);
            queued = std::max(queued, 0.0);
        }
        queued += block_ms;
        started = started || queued >= cushion_after(static_cast<uint32_t>(block_ms), prebuffer);
        if (started)
            ratio = drc_ratio(static_cast<uint32_t>(queued), static_cast<uint32_t>(block_ms), target);
    }
    return low;
}

void test_drift_correction_long_blocks()
{
    const double xrdp = low_point(2048 * 1000.0 / 44100, 300), even = low_point(10, 300), slow = low_point(46.44, -300);
    std::printf("drift correction: low point %.1f ms with 46 ms blocks (%.1f with the device slow), %.1f ms with 10 ms\n",
                xrdp, slow, even);
    CHECK(xrdp >= 10 && slow >= 10);
    CHECK(even >= 25 && even <= 35);  // as before: 40 ms right after a block
}

int main()
{
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");  // what urdpc asks for
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    // as fast as the server, and a real device's clock off by far more than any is
    for (const double v : {1.0, 0.97, 1.03}) {
        speed = v;
        std::printf("the output at %.2f of the server's speed\n", speed);
        test_cushion_and_clock();
        test_underrun_and_drop();
        test_catch_up_to_cushion();
        test_threshold_follows_spread();
        test_format_change_and_unstamped();
        test_switches();
        test_drift_correction_long_blocks();
        test_long_blocks();
        test_restart_after_pause();
        test_crossfade_after_drop();
        test_sdl_gaps();
    }
    SDL_Quit();
    return test::result();
}
