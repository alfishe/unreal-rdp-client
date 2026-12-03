// SPDX-License-Identifier: GPL-3.0-or-later
// How unevenly the sound arrives: how much later than the earliest a block
// came, the 99th percentile over the last 10 s, as the video's jitter buffer
// measures the pictures.
//
// Each block's lateness is when it came less how much sound came before it
// (ms of sound). Sound sent evenly over an even network keeps it flat; a
// block held back (the network, the server's or this side's threads) comes
// late and the blocks queued behind it come at once, a burst. The spread is
// a block's lateness over the least of the window: what a queue must hold
// beyond its cushion for a burst not to look like too much sound. The
// clocks' drift adds at most itself over the window (100 ppm: 1 ms).
//
// The player's drop threshold (AudioPlayer, max_ms) follows the largest
// spread in the window (max_spread_ms): with even sound it stays at its
// floor, the delay does not grow for nothing; a rare burst above the 99th
// percentile is not dropped either (Windows' AAC: a block dropped, a click,
// every minute or so, 2026-12-02). The cushion follows the percentile.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <vector>

namespace urdpc {

class ArrivalJitter
{
public:
    static constexpr uint64_t kWindowMs = 10'000;
    static constexpr uint64_t kGapMs = 500;  // no sound this long: it stopped, start over

    // a block of `duration_us` of sound came at `now_ms`
    void arrived(uint64_t now_ms, uint64_t duration_us)
    {
        if (have_ && now_ms > last_ms_ + kGapMs)
            reset();
        if (!have_) {
            have_ = true;
            base_ms_ = now_ms;
            sound_us_ = 0;
        }
        last_ms_ = now_ms;
        // ms later than the sound before it would have it, may be < 0 (early)
        const int64_t late =
            static_cast<int64_t>(now_ms - base_ms_) - static_cast<int64_t>(sound_us_ / 1000);
        sound_us_ += duration_us;
        samples_.push_back({now_ms, late});
        while (!samples_.empty() && samples_.front().at + kWindowMs < now_ms)
            samples_.pop_front();
        // the least lateness in the window, kept in a rising queue
        while (!least_.empty() && least_.back().late >= late)
            least_.pop_back();
        least_.push_back({now_ms, late});
        while (least_.front().at + kWindowMs < now_ms)
            least_.pop_front();
        // and the most, in a falling one: the largest spread at once, the
        // burst's own block included
        while (!most_.empty() && most_.back().late <= late)
            most_.pop_back();
        most_.push_back({now_ms, late});
        while (most_.front().at + kWindowMs < now_ms)
            most_.pop_front();
        if (samples_.back().at - samples_.front().at >= 1000 || told_)
            max_spread_ms_ = static_cast<uint32_t>(std::max<int64_t>(most_.front().late - least_.front().late, 0));
        if (now_ms >= next_ms_) {
            next_ms_ = now_ms + 250;
            update();
        }
    }

    // ms: the spread's 99th percentile over the window; 0 before 1 s of sound
    uint32_t spread_ms() const { return spread_ms_; }
    // ms: the largest spread in the window, at once; 0 before 1 s of sound
    uint32_t max_spread_ms() const { return max_spread_ms_; }

    void reset()
    {
        have_ = false;
        samples_.clear();
        least_.clear();
        most_.clear();
        spread_ms_ = max_spread_ms_ = 0;
        told_ = false;
        next_ms_ = 0;
    }

private:
    struct Sample
    {
        uint64_t at;
        int64_t late;
    };

    void update()
    {
        if (samples_.empty() || samples_.back().at - samples_.front().at < 1000)
            return;  // too few to tell
        told_ = true;
        const int64_t least = least_.front().late;
        spread_.clear();
        for (const Sample& s : samples_)
            spread_.push_back(s.late - least);
        const size_t k = spread_.size() * 99 / 100;
        std::nth_element(spread_.begin(), spread_.begin() + static_cast<std::ptrdiff_t>(k), spread_.end());
        spread_ms_ = static_cast<uint32_t>(std::max<int64_t>(spread_[k], 0));
    }

    bool have_ = false;
    uint64_t base_ms_ = 0, last_ms_ = 0, next_ms_ = 0;
    uint64_t sound_us_ = 0;
    std::deque<Sample> samples_, least_, most_;
    std::vector<int64_t> spread_;
    uint32_t spread_ms_ = 0, max_spread_ms_ = 0;
    bool told_ = false;
};

}  // namespace urdpc
