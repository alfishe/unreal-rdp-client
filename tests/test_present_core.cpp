// SPDX-License-Identifier: GPL-3.0-or-later
// The present core without a GPU: LowLatencyPacer against a model of a
// display and a compositor that queues presents (Metal's behaviour).
//
// The model: refreshes every period, the refresh clock ticks just after each.
// The compositor shows a present at a refresh if it was handed over a refresh
// plus `need` before it and its time asked for is not after it; it shows the
// queue's head only (first in, first out), one per refresh. The thread that
// presents wakes a little after the hand-over time (0-1.6 ms).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <optional>
#include <vector>

#include "check.h"
#include "present/low_latency_pacer.h"
#include "present/scale_filter.h"
#include "present/viewport.h"

using namespace urdpc;

namespace {

constexpr int64_t kMs = 1'000'000;
constexpr int64_t kPeriod = 16'666'667;  // 60 Hz

struct Model
{
    int64_t frame_period = 1'000'000'000 / 144;
    int64_t need = 3 * kMs;  // over a refresh, before the refresh
    int need_change_at = -1;  // from this refresh on, `need` is `need_after`...
    int64_t need_after = 0;
    int need_back_at = -1;    // ...and `need` again from this one on
    int skip_refresh = -1;    // the compositor shows nothing at this refresh
    int skip_every = 0;       // ...and at every this many refreshes (0: no)
    bool replaces = false;    // a new present replaces the one waiting (Core Animation)
    int64_t frame_offset = 0;  // the first picture's time
    int64_t wake_late = 0;     // every third picture: the wake for its slot this much later still
    bool promise = true;       // a waiting picture keeps the slot it got (slot(now, promised))
};

struct Run
{
    int refreshes = 0;
    int new_pictures = 0;   // refreshes that showed a new present
    int repeats = 0;        // refreshes that kept the picture before
    int replaced = 0;       // pictures replaced by a newer one before their hand-over
    size_t queue_max = 0;
    std::vector<int64_t> waits;  // picture ready to on screen, per shown present
    std::vector<int> late_at;    // refresh numbers of shown presents that were late
    int64_t margin_max = 0;
    std::vector<uint64_t> drains;  // the pacer's drains so far, per refresh
};

// what the compositor wants at refresh `k`: a present over a refresh and this before it
int64_t need_at(const Model& m, int k)
{
    const bool changed = m.need_change_at >= 0 && k >= m.need_change_at && (m.need_back_at < 0 || k < m.need_back_at);
    return changed ? m.need_after : m.need;
}

Run simulate(LowLatencyPacer& p, const Model& m, int refreshes)
{
    struct Queued
    {
        uint64_t number;
        int64_t handed;
        int64_t at;  // 0: at once
        int64_t ready;
        int64_t refresh;  // asked for, 0: untimed
    };
    std::deque<Queued> queue;
    Run r;
    bool dirty = false;
    int64_t ready_at = 0;
    int64_t next_frame = m.frame_offset;
    std::optional<LowLatencyPacer::Slot> promised;
    uint64_t pictures = 0;
    int k = 1;
    int64_t next_vsync = kPeriod;
    int64_t next_tick = kMs / 3;
    const int64_t step = kMs / 4;
    uint64_t wakes = 0;
    for (int64_t t = 0; k <= refreshes; t += step) {
        if (t >= next_frame) {
            if (dirty && ready_at > 0)
                r.replaced++;
            dirty = true;
            pictures++;
            ready_at = next_frame;
            next_frame += m.frame_period;
        }
        if (t >= next_tick) {
            p.refresh(next_tick - kMs / 3, kPeriod);
            next_tick += kPeriod;
        }
        if (dirty) {
            const std::optional<LowLatencyPacer::Slot> s = m.promise ? p.slot(t, promised) : p.slot(t);
            if (!promised)
                promised = s;
            // the late wake: the one for the slot the picture got when it came
            const bool late_wake = pictures % 3 == 0 && s && promised && s->refresh_ns == promised->refresh_ns;
            const int64_t jitter = static_cast<int64_t>(wakes * 7 % 5) * kMs * 2 / 5 + (late_wake ? m.wake_late : 0);
            if (!s || t >= s->hand_at_ns + jitter) {
                wakes++;
                promised.reset();
                queue.push_back({p.presented(s, t), t, s ? s->present_at_ns : 0, ready_at, s ? s->refresh_ns : 0});
                dirty = false;
                r.queue_max = std::max(r.queue_max, queue.size());
            }
        }
        if (t >= next_vsync) {
            const int64_t need = need_at(m, k);
            bool shown = false;
            const bool skip = k == m.skip_refresh || (m.skip_every > 0 && k % m.skip_every == 0);
            // replacing: the compositor takes the newest commit made by its
            // deadline; older ones are never shown
            while (m.replaces && !skip && queue.size() > 1 && queue[1].handed <= next_vsync - kPeriod - need &&
                   queue[1].at <= next_vsync) {
                p.shown(queue.front().number, 0);
                queue.pop_front();
            }
            if (!skip && !queue.empty() && queue.front().handed <= next_vsync - kPeriod - need &&
                queue.front().at <= next_vsync) {
                const Queued q = queue.front();
                queue.pop_front();
                p.shown(q.number, next_vsync);
                r.waits.push_back(next_vsync - q.ready);
                if (q.refresh && next_vsync - q.refresh > kPeriod / 2)
                    r.late_at.push_back(k);
                shown = true;
            }
            r.refreshes++;
            (shown ? r.new_pictures : r.repeats)++;
            r.margin_max = std::max(r.margin_max, p.margin_ns());
            r.drains.push_back(p.stats().drains);
            k++;
            next_vsync += kPeriod;
        }
    }
    return r;
}

// ready to on screen at most: the wait for the next hand-over (a refresh),
// the lead (a refresh and the margin), the wake's lateness
int64_t max_wait(const LowLatencyPacer& p)
{
    return 2 * kPeriod + p.margin_ns() + 2 * kMs;
}

size_t late_after(const Run& r, int refresh)
{
    size_t n = 0;
    for (const int k : r.late_at)
        n += k >= refresh;
    return n;
}

void print(const char* name, const LowLatencyPacer& p, const Run& r)
{
    double sum = 0;
    for (const int64_t w : r.waits)
        sum += static_cast<double>(w);
    std::printf("%s: %d new of %d, queue max %zu, late %llu, drains %llu, untimed %llu, margin %.0f ms (max %.0f), "
                "ready to screen avg %.1f ms\n",
                name, r.new_pictures, r.refreshes, r.queue_max, static_cast<unsigned long long>(p.stats().late),
                static_cast<unsigned long long>(p.stats().drains), static_cast<unsigned long long>(p.stats().untimed),
                static_cast<double>(p.margin_ns()) / kMs, static_cast<double>(r.margin_max) / kMs,
                r.waits.empty() ? 0.0 : sum / static_cast<double>(r.waits.size()) / kMs);
}

void test_steady_stream()
{
    // pictures at 144 Hz on a 60 Hz display, a compositor the lead suits: a
    // new picture every refresh, one present in flight, nothing late
    LowLatencyPacer p;
    const Run r = simulate(p, {}, 600);
    print("steady", p, r);
    CHECK(r.new_pictures >= r.refreshes - 3);
    CHECK(r.queue_max <= 2);
    CHECK_EQ(p.stats().late, uint64_t{0});
    CHECK_EQ(p.stats().drains, uint64_t{0});
    CHECK(p.stats().untimed <= 1);  // the first, before the clock ticked
    size_t over = 0;
    for (const int64_t w : r.waits)
        over += w > max_wait(p);
    CHECK_EQ(over, size_t{0});
}

// pictures at the display's rate, a wake 2.5 ms late every third time
// (more than the grace): each picture keeps its slot and goes to the
// refresh it was for, none replaced, at the phases away from the hand-over
// (a picture coming just around it goes one refresh or the next: what the
// server's phase lock keeps away from). With a new slot at each wake the
// late ones went a refresh later, and the next picture replaced them: at
// every phase.
void test_late_wake_keeps_slot()
{
    int good = 0, phases = 0;
    for (int64_t off = 0; off < kPeriod; off += kPeriod / 12) {
        phases++;
        Model m;
        m.frame_period = kPeriod;
        m.frame_offset = off + kMs / 7;
        m.wake_late = 2500 * 1000;  // past the grace, within what the margin leaves
        LowLatencyPacer p;
        const Run r = simulate(p, m, 600);
        if (r.replaced <= 3 && r.new_pictures >= r.refreshes - 6 && late_after(r, 100) <= 2)  // - the start
            good++;
        Model old = m;
        old.promise = false;
        LowLatencyPacer q;
        const Run o = simulate(q, old, 600);
        CHECK(o.replaced > 100);
        std::printf("late wakes, phase %4.1f ms: replaced %3d with the promise (new %d of %d, late %zu), %3d without\n",
                    static_cast<double>(off) / kMs, r.replaced, r.new_pictures, r.refreshes, late_after(r, 100),
                    o.replaced);
    }
    // the phases right after a hand-over: the next picture comes as soon
    // after the next one, a wake later than that gives it the refresh
    CHECK(good >= phases - 2);
    // the promise kept only while there is a refresh's time: past it, a new slot
    LowLatencyPacer p;
    for (int i = 0; i < 5; i++)
        p.refresh(i * kPeriod, kPeriod);
    const auto s = p.slot(4 * kPeriod + kMs);
    CHECK(s.has_value());
    if (s) {
        CHECK(p.slot(s->hand_at_ns + 4 * kMs, s)->refresh_ns == s->refresh_ns);
        CHECK(p.slot(s->refresh_ns - kPeriod + kMs, s)->refresh_ns > s->refresh_ns);
    }
}

void test_lead_grows()
{
    // the compositor wants presents 9 ms over a refresh ahead, the margin
    // starts at 6: late at first, then the margin covers it; later tries to
    // shrink it find the floor and come less and less often
    LowLatencyPacer p;
    Model m;
    m.need = 9 * kMs;
    const Run r = simulate(p, m, 6000);
    print("lead grows", p, r);
    CHECK(p.margin_ns() >= 10 * kMs && p.margin_ns() <= 12 * kMs);
    CHECK(r.drains[1000] <= 5);                        // finding the lead
    CHECK(r.drains.back() - r.drains[1000] <= 3);      // the tries after (600, 1200, 2400 on time)
    CHECK(late_after(r, 1000) <= 12);
    CHECK(r.new_pictures >= r.refreshes - 20);
}

void test_one_hiccup_drains()
{
    // the compositor misses one refresh: the queue grows by one and every
    // present after it is late until one refresh is left out
    LowLatencyPacer p;
    Model m;
    m.skip_refresh = 300;
    const Run r = simulate(p, m, 600);
    print("hiccup", p, r);
    CHECK_EQ(p.stats().drains, uint64_t{1});
    CHECK(p.stats().late <= 3);
    CHECK(r.repeats <= 5);  // the start, the miss, the refresh left out
    CHECK_EQ(late_after(r, 310), size_t{0});
}

void test_hiccups_under_load()
{
    // the compositor misses a refresh every 1.5 s (as on a loaded machine):
    // each is drained, and the margin does not grow (more lead would not
    // have helped; it grew by 1 ms each time, to its most, and the pictures
    // were older by that)
    LowLatencyPacer p;
    Model m;
    m.skip_every = 90;
    const Run r = simulate(p, m, 3600);
    print("hiccups", p, r);
    const uint64_t hiccups = 3600 / 90;
    CHECK_EQ(r.margin_max, LowLatencyPacer::kMarginStart);
    CHECK(p.stats().drains >= hiccups - 1 && p.stats().drains <= hiccups);
    CHECK(p.stats().late <= 3 * hiccups);
    CHECK(r.new_pictures >= r.refreshes - 2 * static_cast<int>(hiccups) - 3);
}

void test_hiccups_nothing_queued()
{
    // the same with a presenter that replaces the waiting present: a miss
    // makes one present late, none after it; leaving a refresh out to drain
    // would only show the picture before once more
    LowLatencyPacer p;
    p.set_queued(false);
    Model m;
    m.skip_every = 90;
    m.replaces = true;
    const Run r = simulate(p, m, 3600);
    print("hiccups, nothing queued", p, r);
    const int hiccups = 3600 / 90;
    CHECK_EQ(p.stats().drains, uint64_t{0});
    CHECK_EQ(r.margin_max, LowLatencyPacer::kMarginStart);
    CHECK(r.repeats <= hiccups + 2);
    CHECK(r.queue_max <= 3);
}

void test_lead_grows_nothing_queued()
{
    // a short lead with a replacing presenter: what misses its refresh is
    // replaced by the next present and never shown (dropped, not late); the
    // margin grows from those the same, and later shrinks find the floor
    LowLatencyPacer p;
    p.set_queued(false);
    Model m;
    m.need = 9 * kMs;
    m.replaces = true;
    const Run r = simulate(p, m, 6000);
    print("lead grows, nothing queued", p, r);
    CHECK(p.margin_ns() >= 10 * kMs && p.margin_ns() <= 12 * kMs);
    CHECK_EQ(p.stats().drains, uint64_t{0});
    CHECK(r.new_pictures >= r.refreshes - 40);
}

// nothing queued (the layers): the compositor wants 12 ms more lead from
// some refresh on (macOS's window server took a refresh more from commit to
// screen, under load): the margin goes there within a few presents, not 1 ms
// a second (13 s of pictures one refresh on time, the next late: jerks)
void test_lead_jumps_nothing_queued()
{
    LowLatencyPacer p;
    p.set_queued(false);
    Model m;
    m.replaces = true;
    m.frame_period = kPeriod;
    m.frame_offset = 5 * kMs;
    m.need_change_at = 300;
    m.need_after = 15 * kMs;
    const Run r = simulate(p, m, 1200);
    print("lead jumps, nothing queued", p, r);

    CHECK(p.margin_ns() >= 15 * kMs && p.margin_ns() <= 20 * kMs);
    CHECK(late_after(r, 300) - late_after(r, 330) >= 5);  // it was late...
    CHECK(late_after(r, 330) <= 3);                       // ...for half a second at most
    CHECK(r.new_pictures >= r.refreshes - 30);
    // a missed refresh now and then is no jump
    LowLatencyPacer q;
    q.set_queued(false);
    Model h;
    h.replaces = true;
    h.skip_every = 90;
    const Run hr = simulate(q, h, 1800);
    CHECK_EQ(hr.margin_max, LowLatencyPacer::kMarginStart);
}

void test_compositor_behind_a_while()
{
    // the compositor falls a refresh behind for 0.6 s (as under load):
    // presents are late whatever is done; draining on each would leave a
    // refresh out every few refreshes (a stutter), so it drains once and keeps
    // the lag; after the spell, one more drain and all on time again
    LowLatencyPacer p;
    Model m;
    m.need_change_at = 300;
    m.need_back_at = 336;
    m.need_after = 3 * kMs + kPeriod;
    const Run r = simulate(p, m, 900);
    print("behind 0.6 s", p, r);
    CHECK(p.stats().drains <= 2);
    CHECK(r.repeats <= 7);
    CHECK_EQ(late_after(r, 400), size_t{0});
}

void test_compositor_behind_for_good()
{
    // behind for good: the lead grows (a short lead looks the same) and each
    // step drains again, about once a second, until the margin is at its
    // most; then the lag stays and nothing is left out any more
    LowLatencyPacer p;
    Model m;
    m.need_change_at = 300;
    m.need_after = 3 * kMs + kPeriod;
    const Run r = simulate(p, m, 2400);
    print("behind for good", p, r);
    CHECK(p.margin_ns() == LowLatencyPacer::kMarginMax);
    const uint64_t steps = (LowLatencyPacer::kMarginMax - LowLatencyPacer::kMarginStart) / kMs;
    CHECK(p.stats().drains <= steps + 2);
    CHECK_EQ(r.drains.back() - r.drains[1500], uint64_t{0});
    CHECK(r.new_pictures >= r.refreshes - static_cast<int>(steps) - 6);
}

void test_margin_shrinks()
{
    // a slow spell grows the margin; on time for long after it, it comes back
    LowLatencyPacer p;
    Model m;
    m.need = 9 * kMs;
    m.need_change_at = 400;
    m.need_after = 2 * kMs;
    const Run r = simulate(p, m, 400 + 4 * LowLatencyPacer::kOnTimeToShrink);
    print("shrinks", p, r);
    CHECK(r.margin_max >= 9 * kMs);
    CHECK(p.margin_ns() <= r.margin_max - 3 * kMs);
    CHECK(p.margin_ns() >= LowLatencyPacer::kMarginMin);
    CHECK_EQ(late_after(r, 400), size_t{0});
}

void test_slots()
{
    LowLatencyPacer p;
    CHECK(!p.slot(0));  // no grid
    const uint64_t first = p.presented(std::nullopt, 0);
    CHECK(first == 1 && p.stats().untimed == 1);
    p.refresh(10 * kPeriod, kPeriod);
    // now at the tick: the refresh a lead (a refresh and 6 ms) away is the
    // second one; hand over 6 ms before the one before it
    const int64_t now = 10 * kPeriod;
    auto s = p.slot(now);
    CHECK(s && s->refresh_ns == 12 * kPeriod);
    CHECK(s->hand_at_ns == 12 * kPeriod - kPeriod - 6 * kMs);
    CHECK(s->present_at_ns == 12 * kPeriod - kPeriod / 2);
    // woken a little late: the same refresh; too late: the next
    CHECK(p.slot(s->hand_at_ns + 3 * kMs / 2)->refresh_ns == 12 * kPeriod);
    CHECK(p.slot(s->hand_at_ns + 3 * kMs)->refresh_ns == 13 * kPeriod);
    // one present per refresh
    p.presented(s, now);
    CHECK(p.slot(now)->refresh_ns == 13 * kPeriod);
    // a grid not fed for a second: none
    CHECK(!p.slot(10 * kPeriod + LowLatencyPacer::kGridMaxAge + kMs));
    // a screen time keeps it fresh
    p.shown(2, 12 * kPeriod);
    CHECK(p.slot(12 * kPeriod + LowLatencyPacer::kGridMaxAge - kMs).has_value());
}

void test_screen_times_bookkeeping()
{
    LowLatencyPacer p;
    p.refresh(kPeriod, kPeriod);
    const auto sa = p.slot(kPeriod);
    const uint64_t a = p.presented(sa, kPeriod);
    const auto sb = p.slot(kPeriod);
    const uint64_t b = p.presented(sb, kPeriod);
    const uint64_t c = p.presented(std::nullopt, kPeriod);
    p.shown(a, 0);                       // dropped
    p.shown(c, sb->refresh_ns + 5 * kPeriod);  // b's never came: skipped; c untimed: never late
    p.shown(b, sb->refresh_ns);          // too late to match: ignored
    p.shown(99, kPeriod);                // unknown: ignored
    CHECK_EQ(p.stats().presents, uint64_t{3});
    CHECK_EQ(p.stats().dropped, uint64_t{1});
    CHECK_EQ(p.stats().shown, uint64_t{1});
    CHECK_EQ(p.stats().late, uint64_t{0});
    // a presenter without screen times: the pending ones do not pile up, and
    // the late ones of a drain are judged against their own refresh
    LowLatencyPacer q;
    q.refresh(kPeriod, kPeriod);
    for (int i = 0; i < 10000; i++)
        q.presented(q.slot(kPeriod), kPeriod);
    CHECK_EQ(q.stats().presents, uint64_t{10000});
    q.shown(1, kPeriod);  // long gone from the pending list
    CHECK_EQ(q.stats().shown, uint64_t{0});
}

// a whole number of drawable pixels a desktop pixel; rectangles on whole ones
void test_whole_scale()
{
    // 704x576 in a full HD window: 1x (1.875 fits), black around it
    Viewport v = Viewport::fit(704, 576, 1920, 1080, Fit::Whole);
    CHECK(v.scale_x() == 1 && v.scale_y() == 1);
    CHECK(v.to_drawable_x(0) == 608 && v.to_drawable_y(0) == 252);
    // in 4K: 3x (3.75 fits), the odd pixel to one side
    v = Viewport::fit(704, 576, 3841, 2161, Fit::Whole);
    CHECK(v.scale_x() == 3 && v.to_drawable_x(0) == 864 && v.to_drawable_y(0) == 216);
    CHECK(v.to_desktop_x(864 + 3 * 100) == 100);
    // larger than the window: made smaller as ever
    v = Viewport::fit(704, 576, 352, 400, Fit::Whole);
    CHECK(v.scale_x() == 0.5f && v.to_drawable_y(0) == 56);
    CHECK(Viewport::fit(100, 100, 250, 200, Fit::Letterbox).scale_x() == 2);
    CHECK(Viewport::fit(100, 100, 250, 200, Fit::Stretch).scale_x() == 2.5f);
    // side by side in the desktop: side by side in pixels
    for (uint32_t w = 300; w < 420; w++) {
        v = Viewport::fit(303, 100, w, 200, Fit::Letterbox);
        const PixelRect a = v.pixels(0, 0, 101, 100, w, 200), b = v.pixels(101, 0, 101, 100, w, 200);
        CHECK(a.w > 0 && a.x + static_cast<int32_t>(a.w) == b.x);
    }
    CHECK(v.pixels(0, 0, 4e9f, 10, 1000, 1000).w == 0);  // a target no window shows
}

// where an output pixel reads the picture
void test_scale_filter()
{
    CHECK(filter_steepness(ScaleFilter::Linear, 3) == 1);
    // never where it is not enlarged
    for (const float s : {0.3f, 1.0f, 1.00001f})
        CHECK(filter_steepness(ScaleFilter::Nearest, s) == 1 && filter_steepness(ScaleFilter::Sharp, s) == 1);
    for (const float scale : {1.5f, 2.0f, 2.5f, 2.727f, 3.0f, 7.0f}) {
        const float nearest = filter_steepness(ScaleFilter::Nearest, scale);
        const float sharp = filter_steepness(ScaleFilter::Sharp, scale);
        const bool whole = scale == std::floor(scale);
        int inside = 0;
        for (int x = 0; x < 300; x++) {
            const float p = (static_cast<float>(x) + 0.5f) / scale;
            CHECK(filter_position(p, 1) == p);
            // a pixel's middle, and the interpolator's error changes nothing,
            // at an edge either (1.5: every third output pixel is on one)
            const float n = filter_position(p, nearest);
            CHECK(n == std::floor(p + 1e-3f) + 0.5f);
            CHECK(filter_position(p - 2e-4f, nearest) == n && filter_position(p + 2e-4f, nearest) == n);
            // the middle too unless the output pixel lies over an edge; there by
            // how much of it is on each side
            const float s = filter_position(p, sharp);
            const float edge = std::round(p), off = (p - edge) * scale;
            if (std::fabs(off) >= 0.5f - 1e-3f)
                CHECK(std::fabs(s - (std::floor(p) + 0.5f)) < 2e-3f);
            else
                CHECK(std::fabs(s - (edge + off)) < 1e-3f);
            inside += std::fabs(off) >= 0.5f - 1e-3f;
        }
        CHECK(!whole || inside == 300);  // a whole scale: exactly the nearest pixel
    }
}

void test_viewport()
{
    // 1:1
    Viewport a = Viewport::fit(1920, 1080, 1920, 1080, false);
    CHECK(a.scale_x() == 1 && a.to_drawable_x(10) == 10 && a.to_desktop_y(20) == 20);
    // letterbox: a 16:9 desktop in a 4:3 drawable, bars above and below
    Viewport b = Viewport::fit(1600, 900, 800, 600, false);
    CHECK(b.scale_x() == 0.5f && b.scale_y() == 0.5f);
    CHECK(b.to_drawable_x(0) == 0 && b.to_drawable_y(0) == 75);  // (600 - 450) / 2
    CHECK(b.to_drawable_y(900) == 525);
    CHECK(b.to_desktop_x(400) == 800 && b.to_desktop_y(300) == 450);  // the centre to the centre
    // pillarbox: bars left and right
    Viewport c = Viewport::fit(1000, 1000, 2000, 1000, false);
    CHECK(c.to_drawable_x(0) == 500 && c.to_drawable_x(1000) == 1500 && c.to_drawable_y(1000) == 1000);
    // stretch: each axis its own scale, no bars
    Viewport d = Viewport::fit(1600, 900, 800, 600, true);
    CHECK(d.scale_x() == 0.5f && std::fabs(d.scale_y() - 600.0f / 900) < 1e-6f);
    CHECK(d.to_drawable_y(0) == 0 && std::fabs(d.to_drawable_y(900) - 600) < 1e-3f);
    // a round trip
    CHECK(std::fabs(b.to_desktop_x(b.to_drawable_x(1234)) - 1234) < 1e-3f);
    // nothing to fit: identity, no division by zero
    Viewport e = Viewport::fit(0, 0, 800, 600, false);
    CHECK(e.scale_x() == 1 && e.to_desktop_x(5) == 5);
    // placements (a compositor's transform of a picture's pixels): a layer at
    // (100, 50) of 400x300 desktop pixels from a 200x150 picture, letterboxed
    // by b (0.5, 75 down): 2x the picture, then halved
    const Placement p = b.place(100, 50, 400, 300, 200, 150);
    CHECK(p.x == 50 && p.y == 100 && p.scale_x == 1 && p.scale_y == 1);
    // its corners where the viewport puts the layer's corners
    const Placement q = d.place(160, 90, 800, 450, 1000, 500);
    CHECK(std::fabs(q.x + 1000 * q.scale_x - d.to_drawable_x(960)) < 1e-3f);
    CHECK(std::fabs(q.y + 500 * q.scale_y - d.to_drawable_y(540)) < 1e-3f);
    // no picture: no scale
    CHECK(a.place(0, 0, 10, 10, 0, 0).scale_x == 1);
}

// nothing queued, a display whose refreshes drift against the compositor's
// (macOS's second display, measured): a margin near 4 or 15 ms and more is at
// the edge where two presents go into one refresh, every other one dropped.
// The margin goes to the middle, where none is, and stays there.
void test_edge_nothing_queued()
{
    struct Edge
    {
        LowLatencyPacer p;
        int64_t t = kPeriod;
        int odd = 0;
        // `n` presents, the screen time of each two presents later; returns
        // the dropped ones. late: each a refresh late; every: one in so many
        // dropped; neither: the edge outside 5-13 ms
        int run(int n, bool late, int every)
        {
            int dropped = 0;
            std::deque<std::pair<uint64_t, int64_t>> waiting;
            for (int i = 0; i < n; i++, t += kPeriod) {
                p.refresh(t, kPeriod);
                const auto s = p.slot(t);
                CHECK(s.has_value());
                const int64_t m = p.margin_ns();
                const uint64_t number = p.presented(s, s->hand_at_ns);
                int64_t screen = s->refresh_ns + (late ? kPeriod : 0);
                const bool edge = !late && !every && (m < 5 * kMs || m > 13 * kMs);
                if (edge && m > 13 * kMs)
                    screen -= kPeriod;  // a refresh early, as measured
                if ((edge && ++odd % 2 == 0) || (every && i % every == every - 1)) {
                    screen = 0;
                    dropped++;
                }
                waiting.emplace_back(number, screen);
                if (waiting.size() > 2) {
                    p.shown(waiting.front().first, waiting.front().second);
                    waiting.pop_front();
                }
            }
            return dropped;
        }
    };
    Edge e;
    e.p.set_queued(false);
    e.run(60, true, 0);  // a spell behind takes the margin up, into the edge
    CHECK(e.p.margin_ns() > 13 * kMs);
    const int dropped = e.run(3600, false, 0);
    std::printf("edge, nothing queued: %d dropped of 3600, margin %.1f ms\n", dropped,
                static_cast<double>(e.p.margin_ns()) / kMs);
    CHECK(dropped <= 20);  // a third of a second
    CHECK(e.p.margin_ns() >= 5 * kMs && e.p.margin_ns() <= 13 * kMs);
    CHECK(e.p.stats().edges >= 1);
    // one dropped now and then is no edge
    Edge f;
    f.p.set_queued(false);
    f.run(1800, false, 8);
    CHECK_EQ(f.p.stats().edges, uint64_t{0});
}

}  // namespace

int main()
{
    test_viewport();
    test_whole_scale();
    test_scale_filter();
    test_slots();
    test_screen_times_bookkeeping();
    test_steady_stream();
    test_late_wake_keeps_slot();
    test_lead_grows();
    test_one_hiccup_drains();
    test_hiccups_under_load();
    test_hiccups_nothing_queued();
    test_lead_grows_nothing_queued();
    test_lead_jumps_nothing_queued();
    test_edge_nothing_queued();
    test_compositor_behind_a_while();
    test_compositor_behind_for_good();
    test_margin_shrinks();
    return test::result();
}
