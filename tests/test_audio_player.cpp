// SPDX-License-Identifier: GPL-3.0-or-later
// AudioPlayer on SDL's "dummy" output: no device, but it takes the sound at
// the real rate, so the cushion, the clock, dropping and the switches can
// be checked in real time (about two seconds).
#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <thread>

#include "app/audio_player.h"
#include "check.h"

using namespace urdpc;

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

void sleep_ms(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void test_cushion_and_clock()
{
    // the dummy output plays a few % slow: the queue grows over the second,
    // which is not what this checks (test_catch_up_to_cushion is)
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
        // a little ahead of what the output takes, as a server is of a real
        // one. Not in step with the wall clock: the dummy output plays a few
        // % slow on macOS, and on Linux starts some 300 ms late (the queue
        // passed 300 ms and blocks were dropped)
        while (p.stats().queued_ms < 60)
            delay = p.play(f.next());
        sleep_ms(5);
        const uint64_t n = now_ms();
        const int64_t pl = played();
        // once the output has played 100 ms: the clock has settled after its
        // start (late on Linux, above)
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
        // the clock runs with what the output plays. Not with the wall
        // clock: the dummy output sleeps whole ms and plays a few % slow on
        // macOS, under load up to 12 % (the test failed on that), and some
        // 5 % fast on Linux (failed on that too)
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
    for (int i = 0; i < 5; i++)
        p.play(f.next());
    CHECK(p.clock(now_ms()));
}

void test_catch_up_to_cushion()
{
    // a burst leaves the queue long; it must come back to the cushion, not
    // stay at max_ms (that kept ~150 ms of sound, and pictures in step
    // with it, behind for good). Compared with a player fed the same sound
    // without the burst. Fed as fast as the dummy output takes the sound,
    // not by the wall clock: its rate is a few % off, and under load (load
    // average 100+) far slower, so the queue grew past max_ms and even the
    // player without the burst dropped (the test failed on that). The
    // blocks are still said to arrive every 10 ms, as a server sends them.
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
// fixed, the A/B switch, it stays); even sound keeps it. Whether blocks are
// dropped is not checked here: the dummy output plays a few % slow, the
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
    uint64_t dropped_at_1s = 0, fixed_at_1s = 0;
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
    CHECK_EQ(a.underruns, uint64_t{0});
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

int main()
{
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");  // what urdpc asks for
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    test_cushion_and_clock();
    test_underrun_and_drop();
    test_catch_up_to_cushion();
    test_threshold_follows_spread();
    test_format_change_and_unstamped();
    test_switches();
    SDL_Quit();
    return test::result();
}
