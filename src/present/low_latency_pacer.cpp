// SPDX-License-Identifier: GPL-3.0-or-later
#include "present/low_latency_pacer.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>

namespace urdpc {

void LowLatencyPacer::refresh(int64_t at_ns, int64_t period_ns)
{
    if (period_ns > 0)
        period_ns_ = period_ns;
    anchor_ns_ = grid_ ? std::max(anchor_ns_, at_ns) : at_ns;
    grid_ = true;
}

int64_t LowLatencyPacer::grid_at_or_after(int64_t t) const
{
    const int64_t d = t - anchor_ns_;
    const int64_t k = d >= 0 ? (d + period_ns_ - 1) / period_ns_ : -(-d / period_ns_);
    return anchor_ns_ + k * period_ns_;
}

std::optional<LowLatencyPacer::Slot> LowLatencyPacer::slot(int64_t now_ns) const
{
    return slot(now_ns, std::nullopt);
}

std::optional<LowLatencyPacer::Slot> LowLatencyPacer::slot(int64_t now_ns, const std::optional<Slot>& promised) const
{
    if (!grid_ || period_ns_ <= 0 || now_ns - anchor_ns_ > kGridMaxAge)
        return std::nullopt;
    const int64_t p = period_ns_;
    // the first refresh a present handed over now makes...
    int64_t earliest = now_ns - kGrace + lead_ns();
    // ...or the one promised, while there is a refresh's time before it
    if (promised && now_ns < promised->refresh_ns - p)
        earliest = std::min(earliest, promised->refresh_ns - p / 4);
    // ...that has no present yet (half a refresh of slack for the grid's
    // jitter), past the ones left out to drain. An untimed present takes the
    // first refresh a lead after it was handed over.
    if (handed_) {
        const int64_t taken = last_timed_ ? last_refresh_ns_ : grid_at_or_after(last_hand_ns_ + lead_ns());
        earliest = std::max(earliest, taken + (1 + skip_) * p - p / 2);
    }
    const int64_t r = grid_at_or_after(earliest);
    return Slot{r, r - lead_ns(), r - p / 2};
}

void LowLatencyPacer::grow_margin()
{
    if (shrunk_)
        shrink_after_ = std::min(kOnTimeToShrinkMax, shrink_after_ * 2);  // the floor found: try less often
    shrunk_ = false;
    margin_ns_ = std::min(kMarginMax, margin_ns_ + kMs);
}

void LowLatencyPacer::leave_edge(bool dropped, bool on_time)
{
    edge_ = (edge_ << 1 | uint32_t{last_dropped_ && on_time}) & ((1u << kEdgeWindow) - 1);
    last_dropped_ = dropped;
    const int64_t middle = std::clamp(period_ns_ / 2, kMarginMin, kMarginMax);
    if (std::popcount(edge_) < kEdgeDrops)
        return;
    edge_ = 0;
    if (std::abs(margin_ns_ - middle) < kMs)
        return;  // there already: something else drops them
    if (shrunk_)
        shrink_after_ = std::min(kOnTimeToShrinkMax, shrink_after_ * 2);
    shrunk_ = false;
    margin_ns_ = middle;
    on_time_run_ = 0;
    stats_.edges++;
}

uint64_t LowLatencyPacer::presented(const std::optional<Slot>& slot, int64_t now_ns)
{
    presents_++;
    stats_.presents++;
    handed_ = true;
    last_timed_ = slot.has_value();
    last_refresh_ns_ = slot ? slot->refresh_ns : 0;
    last_hand_ns_ = now_ns;
    skip_ = 0;
    if (!slot)
        stats_.untimed++;
    pending_.push_back({presents_, slot ? slot->refresh_ns : 0, now_ns});
    while (pending_.size() > kPendingMax)
        pending_.pop_front();
    return presents_;
}

void LowLatencyPacer::shown(uint64_t number, int64_t on_screen_ns)
{
    while (!pending_.empty() && pending_.front().number < number)
        pending_.pop_front();  // their screen times did not come
    if (pending_.empty() || pending_.front().number != number)
        return;
    const Pending p = pending_.front();
    pending_.pop_front();
    int lag = 1;
    if (on_screen_ns == 0) {
        stats_.dropped++;
        // replaced before it was shown: it missed its refresh, the newer one
        // made the next (as a late one would have been shown at it)
        if (queued_ || p.refresh_ns == 0 || period_ns_ <= 0)
            return;
    } else {
        stats_.shown++;
        refresh(on_screen_ns, 0);  // a refresh too: keeps the grid fresh
        if (p.refresh_ns == 0 || period_ns_ <= 0)
            return;  // untimed: nothing asked for
        lag = static_cast<int>(
            std::lround(static_cast<double>(on_screen_ns - p.refresh_ns) / static_cast<double>(period_ns_)));
    }
    if (!queued_)
        leave_edge(on_screen_ns == 0, lag <= 0);
    if (lag <= 0) {
        last_on_time_ = number;
        late_run_ = 0;
        late_lead_max_ = 0;
        jump_over_ = kJumpOver;
        on_time_leads_.push_back(p.refresh_ns - p.hand_ns);
        if (on_time_leads_.size() > kOnTimeLeads)
            on_time_leads_.pop_front();
        if (++on_time_run_ >= shrink_after_ && margin_ns_ > kMarginMin) {
            margin_ns_ -= kMs;
            shrunk_ = true;
            on_time_run_ = 0;
        }
        return;
    }
    stats_.late++;
    on_time_run_ = 0;
    if (++late_run_ % kLateToGrow == 0)
        grow_margin();
    if (!queued_) {
        late_lead_max_ = std::max(late_lead_max_, p.refresh_ns - p.hand_ns);
        if (late_run_ % kLateToJump == 0) {
            const int64_t want = std::min(kMarginMax, late_lead_max_ + jump_over_ - period_ns_);
            if (want > margin_ns_) {
                if (shrunk_)
                    shrink_after_ = std::min(kOnTimeToShrinkMax, shrink_after_ * 2);
                shrunk_ = false;
                margin_ns_ = want;
                jump_over_ *= 2;
            }
            late_lead_max_ = 0;
        }
    }
    if (number <= drained_after_)
        return;  // handed over before the last drain: the same late run
    // the compositor behind: presents after the drain late as well, none on
    // time since, and the lag no greater; draining again would not help
    if (drained_after_ != 0 && last_on_time_ <= drained_after_ && lag <= drain_lag_ && margin_ns_ == drain_margin_)
        return;
    // a presenter that replaces the waiting present has no queue to drain
    skip_ = queued_ ? lag : 0;
    drained_after_ = presents_;
    drain_lag_ = lag;
    stats_.drains += queued_;
    // Handed over with as much time before its refresh as a present that was
    // on time lately: the compositor missed a refresh (now and then, under
    // load); more lead would not have helped. Growing on those took the
    // margin to its most for nothing.
    if (!worked_with(p.refresh_ns - p.hand_ns))
        grow_margin();
    drain_margin_ = margin_ns_;
}

bool LowLatencyPacer::worked_with(int64_t lead) const
{
    for (const int64_t l : on_time_leads_)
        if (l <= lead)
            return true;
    return false;
}

}  // namespace urdpc
