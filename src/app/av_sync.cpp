// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/av_sync.h"

#include <cmath>

namespace urdpc {

int32_t day_diff(uint32_t a, uint32_t b)
{
    int64_t d = (static_cast<int64_t>(b) - static_cast<int64_t>(a)) % kDayMs;
    if (d > kDayMs / 2)
        d -= kDayMs;
    else if (d < -static_cast<int64_t>(kDayMs / 2))
        d += kDayMs;
    return static_cast<int32_t>(d);
}

uint32_t day_add(uint32_t t, int64_t ms)
{
    int64_t v = (static_cast<int64_t>(t) + ms) % kDayMs;
    if (v < 0)
        v += kDayMs;
    return static_cast<uint32_t>(v);
}

uint32_t gfx_timestamp_to_day_ms(uint32_t ts)
{
    const uint32_t h = ts >> 22, m = (ts >> 16) & 0x3F, s = (ts >> 10) & 0x3F, ms = ts & 0x3FF;
    return (((h * 60 + m) * 60 + s) * 1000 + ms) % kDayMs;
}

std::optional<uint32_t> clock_at(std::optional<uint32_t> clock, int64_t now_ns, int64_t screen_ns)
{
    if (!clock)
        return std::nullopt;
    return day_add(*clock, std::llround(static_cast<double>(screen_ns - now_ns) / 1e6));
}

void AudioClock::queued(std::optional<uint32_t> ts, uint32_t frames, uint32_t rate)
{
    if (!frames || !rate)
        return;
    segs_.push_back({total_, frames, rate, ts});
    total_ += frames;
}

void AudioClock::observe(uint64_t now_ms, uint64_t waiting)
{
    if (segs_.empty()) {
        offset_.reset();
        return;
    }
    // the frame heard now; before the first one (the output's delay is
    // longer than what was played so far) it is negative, and the time is
    // counted back from the first block's
    const int64_t heard = static_cast<int64_t>(total_) - static_cast<int64_t>(waiting);
    while (segs_.size() > 1 && static_cast<int64_t>(segs_[1].first) <= heard)
        segs_.pop_front();
    const Segment& s = segs_.front();
    if (!s.ts) {
        offset_.reset();
        return;
    }
    const double at = static_cast<double>(*s.ts) +
                      static_cast<double>(heard - static_cast<int64_t>(s.first)) * 1000.0 / s.rate;
    // server time - local time, unwrapped against the last estimate
    double off = at - static_cast<double>(now_ms % kDayMs);
    if (offset_) {
        while (off - *offset_ > kDayMs / 2.0)
            off -= kDayMs;
        while (*offset_ - off > kDayMs / 2.0)
            off += kDayMs;
    }
    // a jump (a gap in the sound, another stream): take it as it is;
    // otherwise follow slowly - the readings jump by the device's chunks
    if (!offset_ || std::fabs(off - *offset_) > 60.0)
        offset_ = off;
    else
        offset_ = *offset_ + (off - *offset_) * 0.1;
    last_now_ = now_ms;
}

std::optional<uint32_t> AudioClock::now(uint64_t now_ms) const
{
    if (!offset_)
        return std::nullopt;
    return day_add(static_cast<uint32_t>(now_ms % kDayMs), std::llround(*offset_));
}

void AudioClock::reset()
{
    segs_.clear();
    total_ = 0;
    offset_.reset();
}

FrameScheduler::Decision FrameScheduler::decide(const std::vector<std::optional<uint32_t>>& frames,
                                                std::optional<uint32_t> clock, int32_t lead_ms) const
{
    Decision d;
    if (frames.empty())
        return d;
    if (!clock) {
        d.show = frames.size() - 1;  // no sound: the newest, now
        d.drop = frames.size() - 1;
        return d;
    }
    std::optional<size_t> due;
    for (size_t i = 0; i < frames.size(); i++) {
        const auto& ts = frames[i];
        // unstamped, or far ahead (the clocks disagree): due now
        if (!ts) {
            due = i;
            continue;
        }
        const int32_t ahead = day_diff(*clock, *ts);
        if (ahead <= lead_ms || ahead > cfg_.max_wait_ms || ahead < -static_cast<int32_t>(kDayMs / 4)) {
            due = i;
            continue;
        }
        if (!d.wait_ms)
            d.wait_ms = ahead - lead_ms;
    }
    if (due) {
        d.show = *due;
        d.drop = *due;
        // what is left waits for its time
        d.wait_ms.reset();
        for (size_t i = *due + 1; i < frames.size(); i++)
            if (frames[i]) {
                d.wait_ms = day_diff(*clock, *frames[i]) - lead_ms;
                break;
            }
    }
    return d;
}

}  // namespace urdpc
