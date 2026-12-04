// SPDX-License-Identifier: GPL-3.0-or-later
// Pictures in step with the sound.
//
// The server stamps both with the time they were played on its side (ms
// since its local midnight): pictures in the graphics Start Frame, sound in
// Wave2. The client knows which sound is heard now (AudioClock: the blocks
// queued, minus what is still waiting in the queue and in the device), and
// shows each picture when the sound of the same moment is heard
// (FrameScheduler). Without sound, or without timestamps, pictures are
// shown as they come.
#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace urdpc {

constexpr uint32_t kDayMs = 86'400'000;
// b - a on a clock that wraps at midnight, in -12 h .. +12 h
int32_t day_diff(uint32_t a, uint32_t b);
uint32_t day_add(uint32_t t, int64_t ms);
// [MS-RDPEGFX] 2.2.2.11: hours:minutes:seconds:ms packed -> ms of the day
uint32_t gfx_timestamp_to_day_ms(uint32_t ts);

// The server time heard at screen_ns (steady clock), `clock` being the one
// heard at now_ns: the `timed` policy picks the picture for a refresh by the
// sound heard when that refresh reaches the screen.
std::optional<uint32_t> clock_at(std::optional<uint32_t> clock, int64_t now_ns, int64_t screen_ns);

// Which server time is heard now.
class AudioClock
{
public:
    // A block went into the playback queue: `frames` frames at `rate`, the
    // first played on the server at ts (ms of day); no ts: not stamped
    // (Wave), the clock is not valid while it plays.
    void queued(std::optional<uint32_t> ts, uint32_t frames, uint32_t rate);
    // The playback queue holds `waiting` frames that have not been played
    // (in the queue, and in the device's buffer: its latency); now is the
    // local time in ms. Updates the estimate.
    void observe(uint64_t now_ms, uint64_t waiting);
    // The server time heard at now_ms, if known.
    std::optional<uint32_t> now(uint64_t now_ms) const;
    // Everything queued was dropped (stream closed, flushed).
    void reset();
    uint64_t total_frames() const { return total_; }

private:
    struct Segment
    {
        uint64_t first;  // index of its first frame among all queued
        uint32_t frames;
        uint32_t rate;
        std::optional<uint32_t> ts;
    };
    std::deque<Segment> segs_;
    uint64_t total_ = 0;
    // server time - local time, smoothed: the device takes sound in
    // chunks, so a single reading jumps by a chunk's length
    std::optional<double> offset_;
    uint64_t last_now_ = 0;
};

class FrameScheduler
{
public:
    struct Config
    {
        // shown this much early (the next refresh is later than the check)
        int32_t lead_ms = 4;
        // a picture further ahead of the sound than this is shown anyway:
        // the clocks disagree, better a picture out of step than none
        int32_t max_wait_ms = 400;
    };
    struct Decision
    {
        std::optional<size_t> show;  // index into the frames given: show it
        size_t drop = 0;             // frames before `show` (or before the
                                     // first waiting one): replaced, never shown
        std::optional<int32_t> wait_ms;  // the next one is due in this long
    };

    FrameScheduler() = default;
    explicit FrameScheduler(Config c) : cfg_(c) {}
    // frames: timestamps (ms of day) of the waiting pictures, oldest first;
    // clock: the server time heard now, nullopt without sound.
    Decision decide(const std::vector<std::optional<uint32_t>>& frames, std::optional<uint32_t> clock) const
    {
        return decide(frames, clock, cfg_.lead_ms);
    }
    // the same with another lead: half a refresh when the clock is the
    // refresh's own (clock_at), the refresh shows the picture nearest to it
    Decision decide(const std::vector<std::optional<uint32_t>>& frames, std::optional<uint32_t> clock,
                    int32_t lead_ms) const;

private:
    Config cfg_;
};

}  // namespace urdpc
