// SPDX-License-Identifier: GPL-3.0-or-later
// ArrivalJitter: the sound's arrival spread, on made-up arrival times.
#include "app/arrival_jitter.h"

#include "check.h"

using namespace urdpc;

namespace {

// even sound: 10 ms blocks every 10 ms, give or take 1 ms
void test_even()
{
    ArrivalJitter j;
    uint64_t t = 1000;
    for (int i = 0; i < 300; i++) {
        j.arrived(t + (i % 3 == 0 ? 1 : 0), 10'000);
        if (i == 50)
            CHECK_EQ(j.spread_ms(), 0u);  // under 1 s: not told yet
        t += 10;
    }
    CHECK(j.spread_ms() <= 1);
}

// The bug this guards (2026-11-28): the client's network thread held up by
// 50 ms at a time, the sound came five blocks at once; the spread tells it
// (the player's threshold grows by it instead of dropping each burst).
void test_bursts()
{
    ArrivalJitter j;
    uint64_t t = 1000;
    for (int burst = 0; burst < 100; burst++) {
        for (int i = 0; i < 5; i++)
            j.arrived(t, 10'000);
        t += 50;
    }
    CHECK(j.spread_ms() >= 38 && j.spread_ms() <= 42);
}

// one late block in a minute is under the 99th percentile; the clocks'
// drift (here 300 ppm: 3 ms over the 10 s window) adds no more than itself
void test_rare_and_drift()
{
    ArrivalJitter j;
    double t = 1000;
    for (int i = 0; i < 6000; i++) {
        const uint64_t at = static_cast<uint64_t>(t) + (i == 3000 ? 80 : 0);
        j.arrived(at, 10'000);
        t += 10.003;
    }
    CHECK(j.spread_ms() <= 4);
}

// the largest spread in the window: the rare late block too, at once, and
// forgotten 10 s later (the player's drop threshold follows it: a rare burst
// was dropped, a click, 2026-12-02)
void test_max_spread()
{
    ArrivalJitter j;
    uint64_t t = 1000;
    for (int i = 0; i < 200; i++, t += 10)
        j.arrived(t, 10'000);
    CHECK(j.max_spread_ms() <= 1);
    j.arrived(t + 70, 10'000);  // 70 ms late
    t += 10;
    CHECK(j.max_spread_ms() >= 69 && j.max_spread_ms() <= 71);
    for (int i = 0; i < 500; i++, t += 10)
        j.arrived(t, 10'000);
    CHECK(j.max_spread_ms() >= 69 && j.spread_ms() <= 2);
    for (int i = 0; i < 600; i++, t += 10)
        j.arrived(t, 10'000);
    CHECK(j.max_spread_ms() <= 1);
    // under 1 s of sound: not told yet, as the percentile
    ArrivalJitter k;
    k.arrived(1000, 10'000);
    k.arrived(1100, 10'000);
    CHECK_EQ(k.max_spread_ms(), 0u);
}

// the sound stopped (no block for over 0.5 s): measured anew, the gap is no
// lateness
void test_gap_starts_over()
{
    ArrivalJitter j;
    uint64_t t = 1000;
    for (int i = 0; i < 200; i++, t += 10)
        j.arrived(t, 10'000);
    t += 5000;
    for (int i = 0; i < 200; i++, t += 10)
        j.arrived(t, 10'000);
    CHECK_EQ(j.spread_ms(), 0u);
}

}  // namespace

int main()
{
    test_even();
    test_bursts();
    test_rare_and_drift();
    test_max_spread();
    test_gap_starts_over();
    return test::result();
}
