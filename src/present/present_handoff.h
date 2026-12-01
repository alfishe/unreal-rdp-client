// SPDX-License-Identifier: GPL-3.0-or-later
// Presents handed from the UI thread to the thread that presents them at
// their hand-over time.
//
// The UI thread got its event up to 6 ms late and spent up to 7 ms more in
// the present itself under load (the Mac at load average 12-16, 2026-11-28):
// every present of a run that macOS dropped (presentedTime 0) was one handed
// over 4-7.5 ms late, the real-time waker itself on time to 0.01 ms. So the
// present runs on the real-time thread, at the hand-over: the UI thread only
// picks the slot and hands over the newest picture, as often as a newer one
// comes before the hand-over.
//
// One job at a time: arm() replaces the job armed (a newer picture for the
// same slot). A slot is its refresh (`refresh_ns`), not its hand-over: the
// pacer moves a promised slot's hand-over a little with each tick of the
// refresh clock, and the refresh itself by some us as the grid follows the
// ticks: refreshes closer than half a period (set_period) are one slot.
// take() gives the job to the presenting thread and marks its
// slot taken; a slot taken is not armed again (the pacer may still offer it to
// the UI thread, that picture goes to the next slot). Results go back to the
// UI thread through results(). Thread safe.
#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "present/picture.h"

namespace urdpc {

class PresentHandoff
{
public:
    struct Job
    {
        std::vector<Layer> layers;
        uint64_t number = 0;         // the pacer's, to match the screen time
        int64_t hand_at_ns = 0;      // the slot's hand-over (steady clock)
        int64_t present_at_ns = 0;   // the time asked of the presenter
        int64_t refresh_ns = 0;      // the refresh it is for: the slot's key
        uint32_t frame = 0;          // the frame log
        std::optional<uint32_t> ts;  // the picture's content time
        int width = 0;               // the window in pixels
        int height = 0;
    };

    struct Result
    {
        bool ok = false;  // false: nothing presented (no drawable)
        uint64_t number = 0;
        int64_t hand_at_ns = 0;
        int64_t refresh_ns = 0;
        uint32_t frame = 0;
        std::optional<uint32_t> ts;
        int64_t woke_ns = 0;  // the presenting thread woke
        int64_t drawable_ns = 0;
        int64_t scheduled_ns = 0;
        int64_t committed_ns = 0;
    };

    // the refresh period: refreshes closer than half of it are one slot
    void set_period(int64_t period_ns)
    {
        std::lock_guard lk(mx_);
        half_period_ns_ = period_ns / 2;
    }

    // UI thread: the newest picture for its slot. False if that slot's
    // present was taken already (nothing armed).
    bool arm(Job job)
    {
        std::lock_guard lk(mx_);
        if (taken_ && same(job.refresh_ns, taken_refresh_ns_))
            return false;
        job_ = std::move(job);
        return true;
    }

    // UI thread: the present for the refresh at `refresh_ns` went to the
    // presenting thread already
    bool taken(int64_t refresh_ns) const
    {
        std::lock_guard lk(mx_);
        return taken_ && same(refresh_ns, taken_refresh_ns_);
    }

    // UI thread: the job armed is not wanted (presented on the UI thread)
    void cancel()
    {
        std::lock_guard lk(mx_);
        job_.reset();
    }

    bool armed() const
    {
        std::lock_guard lk(mx_);
        return job_.has_value();
    }

    // UI thread: the slot (refresh, hand-over) of the job armed and not taken
    // yet, if any. A newer picture goes in that slot, not in the next one.
    //
    // The bug this guards (2026-11-28, the picture stood still for 1-4 s):
    // the present is counted for its slot when armed, so the pacer offers the
    // next slot to the next picture; a picture that came before the hand-over
    // moved the job a refresh on and the presenting thread's wake with it.
    // With pictures coming a few ms before the hand-overs, every one moved it
    // again and the thread never woke, until the phase drifted.
    std::optional<std::pair<int64_t, int64_t>> armed_slot() const
    {
        std::lock_guard lk(mx_);
        if (!job_)
            return std::nullopt;
        return std::pair{job_->refresh_ns, job_->hand_at_ns};
    }

    // presenting thread: the job armed, if any; its slot is taken from now
    std::optional<Job> take()
    {
        std::lock_guard lk(mx_);
        if (!job_)
            return std::nullopt;
        std::optional<Job> j = std::move(job_);
        job_.reset();
        taken_ = true;
        taken_refresh_ns_ = j->refresh_ns;
        return j;
    }

    // presenting thread: how it went
    void done(Result r)
    {
        std::lock_guard lk(mx_);
        results_.push_back(std::move(r));
    }

    // UI thread: the presents done since the last call, in order
    std::vector<Result> results()
    {
        std::lock_guard lk(mx_);
        return std::exchange(results_, {});
    }

    // one slot: refreshes closer than half a period
    static bool same_slot(int64_t a, int64_t b, int64_t half_period_ns)
    {
        return (a > b ? a - b : b - a) < (half_period_ns > 0 ? half_period_ns : 1);
    }

private:
    bool same(int64_t a, int64_t b) const { return same_slot(a, b, half_period_ns_); }

    mutable std::mutex mx_;
    int64_t half_period_ns_ = 0;  // 0: the same refresh exactly
    std::optional<Job> job_;
    bool taken_ = false;
    int64_t taken_refresh_ns_ = 0;
    std::vector<Result> results_;
};

}  // namespace urdpc
