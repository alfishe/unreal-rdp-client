// SPDX-License-Identifier: GPL-3.0-or-later
// Window changes that go to the screen with a picture.
//
// On macOS every change to a window (its title, a view, a layer) is a window
// update for WindowServer. A change made on its own, between two presents,
// is an update of its own; the present that came right after it was dropped
// now and then (presentedTime 0, a picture lost: a jerk). Anything that
// changes the window while pictures play (the title's statistics, a HUD, an
// on-screen keyboard, a cursor of our own) posts it here instead, with the
// phase of the present it goes with:
//
//   InTransaction  cheap changes (a layer's contents, frame, visibility):
//                  inside the present's own transaction, one window update
//                  with the picture.
//   AfterPresent   expensive ones (AppKit redraws: the title bar, 4-5 ms):
//                  right after the picture is committed, in the idle part of
//                  the frame. Inside the transaction they made the commit
//                  miss the window server's deadline: every dropped present
//                  of a run (80 of 80, 2026-11-27) carried the title.
//
// When no picture comes (the desktop stands still), a change runs on its own
// after at most max_wait: nothing waits for ever.
//
// Portable, no platform calls: the UI thread posts and runs (not thread
// safe; other threads post through the UI thread's queue).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace urdpc {

class FrameSync
{
public:
    using Change = std::function<void()>;
    enum class Phase { InTransaction, AfterPresent };
    static constexpr int64_t kMaxWait = 100'000'000;  // 100 ms, six pictures at 60 Hz

    // `key`: a change posted with a key replaces the one with that key still
    // waiting (only the newest title matters) and goes to the end of the
    // queue; an empty key never replaces. `now_ns`: steady clock.
    void post(std::string key, Change change, int64_t now_ns, int64_t max_wait_ns = kMaxWait,
              Phase phase = Phase::InTransaction)
    {
        if (!key.empty())
            for (auto it = waiting_.begin(); it != waiting_.end(); ++it)
                if (it->key == key) {
                    waiting_.erase(it);
                    break;
                }
        waiting_.push_back({std::move(key), std::move(change), now_ns + max_wait_ns, phase});
    }

    // In the present's transaction, before the picture goes: every
    // InTransaction change waiting, in the order posted. A change posted while
    // these run waits for the next present. Returns how many ran.
    size_t run_with_present() { return run_phase(Phase::InTransaction); }

    // Right after the picture was committed: every AfterPresent change.
    size_t run_after_present() { return run_phase(Phase::AfterPresent); }

    // No present came in time: the changes overdue, with every change
    // posted before them (the order kept). Returns how many ran.
    size_t run_overdue(int64_t now_ns)
    {
        size_t n = 0;
        for (size_t i = 0; i < waiting_.size(); i++)
            if (waiting_[i].due_ns <= now_ns)
                n = i + 1;
        return run(n);
    }

    // when run_overdue has something to run (the main loop's wake)
    std::optional<int64_t> next_due_ns() const
    {
        std::optional<int64_t> d;
        for (const auto& w : waiting_)
            if (!d || w.due_ns < *d)
                d = w.due_ns;
        return d;
    }

    size_t waiting() const { return waiting_.size(); }
    size_t waiting(Phase phase) const
    {
        size_t n = 0;
        for (const auto& w : waiting_)
            n += w.phase == phase;
        return n;
    }

private:
    struct Waiting
    {
        std::string key;
        Change change;
        int64_t due_ns;
        Phase phase;
    };
    std::vector<Waiting> waiting_;

    size_t run_phase(Phase phase)
    {
        std::vector<Waiting> now, keep;
        for (auto& w : waiting_)
            (w.phase == phase ? now : keep).push_back(std::move(w));
        waiting_ = std::move(keep);
        for (auto& w : now)
            w.change();  // may post: those wait
        return now.size();
    }

    size_t run(size_t n)
    {
        if (!n)
            return 0;
        std::vector<Waiting> now(std::make_move_iterator(waiting_.begin()),
                                 std::make_move_iterator(waiting_.begin() + static_cast<std::ptrdiff_t>(n)));
        waiting_.erase(waiting_.begin(), waiting_.begin() + static_cast<std::ptrdiff_t>(n));
        for (auto& w : now)
            w.change();  // may post: those wait
        return n;
    }
};

}  // namespace urdpc
