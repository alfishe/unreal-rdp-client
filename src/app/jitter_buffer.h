// SPDX-License-Identifier: GPL-3.0-or-later
// Pictures shown in the server's rhythm during steady motion.
//
// The server sends a video at the display's rate, evenly; the pictures come
// unevenly (encoding, the network: up to two periods late). Shown as they
// come, a late one misses its refresh: the one before stays a refresh
// longer, then two go in one (a jerk). JitterBuffer shows each picture a
// fixed delay after it was made on the server (its timestamp), the delay
// the pictures took at most lately (their p99.5 over 10 s), never more than
// max_ms: late ones still make their refresh, and the content moves in even
// steps. A picture later still is replaced by the next one as it comes, the
// one before stays a refresh longer: the only repeat left is a picture that
// did not come in time.
//
// The p95 over 2 s it took first was too little (2026-11-28, 60 fps, 207 s):
// the delay settled at 6-7 ms while 470 pictures a minute came later than
// 7 ms, 103 later than 10 ms; p99.5 was 12.4 ms. Each of those was a jerk.
//
// Only in steady motion: pictures coming at a video's rate (over the last
// 2 s). Smoothness first: input does not turn it off (input_quiet_ms 0); a
// slower or stopped picture stream does (a still desktop), each picture is
// shown as it comes then.
//
// Its clock is a FrameScheduler clock (av_sync.h): the server time whose
// pictures are due now. With the presents' hand-over times known (what a
// refresh shows is the newest picture then), the delay is made up to put
// the moments pictures fall due midway between them: near one the
// timestamps' rounding (1 ms) and timer wakeups made a
// picture make one refresh and the next one miss its own (a step of 0,
// then of two pictures). Moved only when they drift near a refresh again.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

#include "app/av_sync.h"

namespace urdpc {

class JitterBuffer
{
public:
    struct Config
    {
        uint32_t window_ms = 10'000;  // the delays looked at
        uint32_t quantile_pm = 995;   // the delay covered, per mille of them
        uint32_t steady_ms = 2000;    // the rate is looked at over this
        int32_t max_ms = 50;          // the most added (3 periods at 60 Hz)
        uint32_t min_fps = 30;        // slower is not a video: as they come
        uint32_t input_quiet_ms = 0;  // after input: as they come (0: input ignored)
        int32_t lead_ms = 4;        // FrameScheduler's: due this much early
    };

    JitterBuffer() = default;
    explicit JitterBuffer(Config c) : cfg_(c) {}

    // A picture made on the server at ts (ms of day) came at now (local ms).
    void arrived(uint32_t ts, uint64_t now_ms)
    {
        last_ts_ = ts;
        if (!base_)
            base_ = Base{ts, now_ms};
        // its delay against the first one's: local time taken minus server
        // time passed (a constant offset between the clocks cancels out)
        const int64_t server = day_diff(base_->ts, ts);
        const int64_t local = static_cast<int64_t>(now_ms - base_->now_ms);
        samples_.push_back({now_ms, local - server});
        while (!samples_.empty() && now_ms - samples_.front().at_ms > cfg_.window_ms)
            samples_.pop_front();
    }

    // The moments that decide what a refresh shows (the presents' hand-over
    // times: tick_ms, every period_ms), on the local clock of the other
    // calls; period 0: unknown.
    void refresh(double tick_ms, double period_ms)
    {
        tick_ms_ = tick_ms;
        period_ms_ = period_ms;
    }

    // Input from the user at now: the next pictures as they come.
    void input(uint64_t now_ms) { input_ms_ = now_ms; }

    // The server time due at now, or none: show as they come.
    std::optional<uint32_t> clock(uint64_t now_ms) const
    {
        const std::optional<int32_t> d = delay_ms(now_ms);
        if (!d || !base_)
            return std::nullopt;
        // now in server time, as the least delayed picture saw it, then the
        // delay later: (now - base.now) - (min - 0) - d after base.ts
        const int64_t local = static_cast<int64_t>(now_ms - base_->now_ms);
        int64_t delay = min_ + *d;
        if (period_ms_ > 0 && last_ts_) {
            // when the newest picture falls due, against the refreshes
            const double due = static_cast<double>(base_->now_ms) + day_diff(base_->ts, *last_ts_) +
                               static_cast<double>(delay) + extra_ms_ - cfg_.lead_ms;
            const double p = period_ms_;
            double frac = std::fmod(due - tick_ms_, p);
            if (frac < 0)
                frac += p;
            if (frac < p / 4 || frac > p * 3 / 4) {
                extra_ms_ = std::fmod(extra_ms_ + p / 2 - frac, p);
                if (extra_ms_ < 0)
                    extra_ms_ += p;
            }
            delay += std::lround(extra_ms_);
        }
        return day_add(base_->ts, local - delay);
    }

    // The delay added at now, none when not in steady motion (also stats).
    std::optional<int32_t> delay_ms(uint64_t now_ms) const
    {
        if (cfg_.input_quiet_ms && input_ms_ && now_ms - *input_ms_ < cfg_.input_quiet_ms)
            return std::nullopt;
        const uint64_t last = samples_.empty() ? 0 : samples_.back().at_ms;
        if (samples_.size() < 2 || (now_ms > last && now_ms - last > 1000 / cfg_.min_fps * 2))
            return std::nullopt;  // pictures stopped
        // the rate over the last steady_ms only: a video counts 2 s after
        // it started, not after the whole window
        // (arrival times are not quite in order: compared without wrapping)
        size_t recent = 0;
        uint64_t first = last;
        for (auto it = samples_.rbegin(); it != samples_.rend() && it->at_ms + cfg_.steady_ms >= last; ++it) {
            recent++;
            first = std::min(first, it->at_ms);
        }
        const uint64_t span = last - first;
        if (span < 250 || (recent - 1) * 1000 < span * cfg_.min_fps)
            return std::nullopt;
        std::vector<int64_t> v;
        v.reserve(samples_.size());
        for (const auto& s : samples_)
            v.push_back(s.delay);
        std::sort(v.begin(), v.end());
        min_ = v.front();
        const int64_t q = v[(v.size() - 1) * cfg_.quantile_pm / 1000];
        const int32_t want = static_cast<int32_t>(std::clamp<int64_t>(q - min_, 0, cfg_.max_ms));
        // up at once (pictures are late now), down only once the lower
        // delay has held for the whole window: each change is a jerk
        if (!held_ || want >= held_->ms || now_ms - held_->needed_ms >= cfg_.window_ms)
            held_ = Held{want, now_ms};
        return held_->ms;
    }

    void reset()
    {
        samples_.clear();
        base_.reset();
        input_ms_.reset();
        last_ts_.reset();
        extra_ms_ = 0;
        held_.reset();
    }

private:
    struct Sample
    {
        uint64_t at_ms;
        int64_t delay;
    };
    struct Base
    {
        uint32_t ts;
        uint64_t now_ms;
    };
    Config cfg_;
    std::deque<Sample> samples_;
    std::optional<Base> base_;
    std::optional<uint64_t> input_ms_;
    mutable int64_t min_ = 0;
    std::optional<uint32_t> last_ts_;
    double tick_ms_ = 0;
    double period_ms_ = 0;
    mutable double extra_ms_ = 0;  // added to put due times midway
    struct Held
    {
        int32_t ms;
        uint64_t needed_ms;  // when it was last wanted
    };
    mutable std::optional<Held> held_;
};

}  // namespace urdpc
