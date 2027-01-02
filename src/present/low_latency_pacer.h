// SPDX-License-Identifier: GPL-3.0-or-later
// The low-latency policy on a fixed display:
// each refresh shows the newest picture there is in time for it.
//
// The display's refreshes form a grid (the refresh clock's ticks, the screen
// times of presents). A present is handed over a lead before the refresh it
// is for, timed for that refresh (half a refresh before it, so the system
// rounds it to that one). Until then a newer picture replaces the waiting one:
// the newest picture there is at the hand-over goes. One present per refresh.
//
// The lead is a refresh plus a margin: the compositor composes a refresh
// ahead and wants the present before that. The margin starts at 6 ms and
// grows by 1 ms with each late run (a present shown a refresh or more after
// the one asked for) and every 60 late presents while it lasts, up to 20 ms;
// it shrinks by 1 ms after 600 presents on time in a row, down to 4 ms, and
// waits twice as long before the next try each time a shrink made presents
// late (the margin found its floor). A late present handed over as long before
// its refresh as one that was on time lately (of the last 120) does not grow
// it: the compositor missed a refresh (now and then, under load), and more
// lead would not have helped; growing on those took the margin to its most
// for nothing. A
// short lead and a compositor that is behind look the same (every present a
// refresh late): only more lead tells them apart, and it costs little (the
// picture is older by the margin, not shown later).
//
// Late presents. A presenter that queues presents (Metal's drawables) shows each after
// the one before: once one is shown a refresh late, all after it are late
// too while one goes every refresh. Leaving as many refreshes without a
// present as it was late drains the queue. When the compositor itself is
// behind (presents handed over after a drain are late as well), draining
// again would only leave refreshes out: the pacer keeps the lag until it
// grows or the lead does (a longer lead may be what was missing).
//
// Every other present dropped, the ones between on time (nothing queued):
// the hand-over sits at the edge where the compositor takes presents for a
// refresh, and two go into one. Seen on macOS's second display, whose
// refreshes drift against the main one's: for a third of each 40 s beat with
// a margin of 4, 15 or 20 ms (60 Hz), not with 6 to 12. More lead only leads
// to the next edge; the margin goes to half a refresh, the middle between two.
//
// Single-threaded: the refreshes and screen times reach it through the thread
// that presents. Times are steady-clock nanoseconds.
#pragma once

#include <cstdint>
#include <deque>
#include <optional>

namespace urdpc {

class LowLatencyPacer
{
public:
    // A refresh of the display at `at_ns`, `period_ns` apart (a tick of the
    // refresh clock). Screen times count as refreshes too.
    void refresh(int64_t at_ns, int64_t period_ns);

    // the refresh a present goes to and when
    struct Slot
    {
        int64_t refresh_ns;     // the refresh it is for
        int64_t hand_at_ns;     // hand the newest picture over from then on
        int64_t present_at_ns;  // the time to ask the presenter for
    };

    // The next refresh a present handed over now (or soon) can make and that
    // has none yet. None while there is no grid (no refresh seen, or the last
    // a second ago: the clock stopped): present at once, untimed.
    std::optional<Slot> slot(int64_t now_ns) const;
    // The same, for a picture that got `promised` when it came and waits for
    // its hand-over: that slot still, while a present handed over now has
    // a refresh before it (the margin) - the thread that presents wakes a
    // few ms late at times (timer coalescing), and a new slot then would be
    // a refresh later: the next picture, coming meanwhile, would replace
    // this one (a picture never shown, the one before it shown twice).
    std::optional<Slot> slot(int64_t now_ns, const std::optional<Slot>& promised) const;

    // A picture was handed over at `now_ns` for `slot` (none: untimed).
    // Returns its number (1, 2, ...), to match the screen time with shown().
    uint64_t presented(const std::optional<Slot>& slot, int64_t now_ns);

    // Present `number` reached the screen at `on_screen_ns`; 0: dropped.
    void shown(uint64_t number, int64_t on_screen_ns);

    int64_t period_ns() const { return period_ns_; }
    int64_t lead_ns() const { return period_ns_ + (fixed_margin_ns_ ? fixed_margin_ns_ : margin_ns_); }
    // A/B: this margin instead of the adaptive one (0: adaptive)
    void fix_margin(int64_t ns) { fixed_margin_ns_ = ns; }
    int64_t margin_ns() const { return margin_ns_; }
    // The presenter shows presents in order, each at a refresh (true, the
    // default: Metal's drawables), or a newer one replaces one not shown yet
    // (Core Animation transactions): then nothing queues, and a late present
    // is not followed by more; no refresh is left out to drain. A present
    // replaced before it was shown (dropped) missed its refresh: it counts as
    // late for the margin (a short lead shows so).
    void set_queued(bool queued) { queued_ = queued; }

    struct Stats
    {
        uint64_t presents = 0;
        uint64_t untimed = 0;  // handed over without a grid
        uint64_t shown = 0;
        uint64_t dropped = 0;
        uint64_t late = 0;    // shown a refresh or more after the one asked for
        uint64_t drains = 0;  // refreshes left out to drain the queue
        uint64_t edges = 0;   // times the margin left the compositor's edge
    };
    const Stats& stats() const { return stats_; }

    static constexpr int64_t kMs = 1'000'000;
    static constexpr int64_t kMarginStart = 6 * kMs;
    static constexpr int64_t kMarginMin = 4 * kMs;
    static constexpr int64_t kMarginMax = 20 * kMs;
    static constexpr int kOnTimeToShrink = 600;
    static constexpr int kOnTimeToShrinkMax = 600 * 64;
    static constexpr int kLateToGrow = 60;
    // Nothing queued: this many late in a row is no missed refresh (that
    // makes one late) but a compositor that wants more lead now (macOS's
    // window server, under load, takes a refresh more from commit to
    // screen for a while): the margin goes at once to what the late ones
    // had and a little more (2 ms, twice as much each time while the run
    // lasts: the screen times come refreshes later, more late ones are on
    // the way meanwhile), not 1 ms a second.
    static constexpr int kLateToJump = 3;
    static constexpr int64_t kJumpOver = 2 * kMs;
    // nothing queued: this many of the last presents dropped, each with the
    // next one on time, are the edge (above), not a lack of lead
    static constexpr int kEdgeWindow = 16;
    static constexpr int kEdgeDrops = 6;
    // a hand-over this much after its time still goes to its refresh (the
    // thread that presents wakes a little late)
    static constexpr int64_t kGrace = 2 * kMs;
    static constexpr int64_t kGridMaxAge = 1000 * kMs;
    static constexpr size_t kPendingMax = 120;
    static constexpr size_t kOnTimeLeads = 120;  // screen times that never come do not pile up

private:
    struct Pending
    {
        uint64_t number;
        int64_t refresh_ns;  // 0: untimed
        int64_t hand_ns;
    };

    bool grid_ = false;
    int64_t anchor_ns_ = 0;  // the newest refresh seen
    int64_t period_ns_ = 0;
    int64_t margin_ns_ = kMarginStart;
    int64_t fixed_margin_ns_ = 0;
    bool queued_ = true;

    uint64_t presents_ = 0;
    void grow_margin();
    // the first refresh on the grid at or after `t`
    int64_t grid_at_or_after(int64_t t) const;

    bool handed_ = false;          // a present was handed over
    bool last_timed_ = false;      // the last one was timed
    int64_t last_refresh_ns_ = 0;  // the refresh the last one was for (timed)
    int64_t last_hand_ns_ = 0;     // when the last one was handed over
    int skip_ = 0;                 // refreshes to leave out (a drain)

    std::deque<Pending> pending_;

    int on_time_run_ = 0;
    int shrink_after_ = kOnTimeToShrink;  // on time in a row before the next shrink
    bool shrunk_ = false;                 // the last change of the margin was a shrink
    int late_run_ = 0;
    int64_t late_lead_max_ = 0;  // the most lead of the late run so far (nothing queued)
    int64_t jump_over_ = kJumpOver;  // over it, the next jump of this late run
    uint64_t drained_after_ = 0;  // presents handed over before the last drain
    int drain_lag_ = 0;           // the lag (refreshes) that caused it
    int64_t drain_margin_ = 0;    // the margin then
    std::deque<int64_t> on_time_leads_;  // hand-over to refresh of the last presents on time
    // a present on time lately had at most `lead` before its refresh
    bool worked_with(int64_t lead) const;
    uint64_t last_on_time_ = 0;   // number of the newest present shown on time
    uint32_t edge_ = 0;           // the last kEdgeWindow presents: 1 on time right after a dropped one
    bool last_dropped_ = false;   // the present before was dropped
    // on the edge: the margin to half a refresh
    void leave_edge(bool dropped, bool on_time);

    Stats stats_;
};

}  // namespace urdpc
