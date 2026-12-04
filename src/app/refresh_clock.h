// SPDX-License-Identifier: GPL-3.0-or-later
// When a presenter's refresh clock ticks next (app/vulkan_presenter.cpp's
// clock thread: ticks at the display's rate, their phase moved to the
// screen times present_wait reports).
#pragma once

#include <cstdint>

namespace urdpc {

// The next tick's time, all in ns on one clock:
//   due    the previous tick's due time (0: none yet)
//   last   when the previous tick really came (its wake-up; 0: none yet)
//   now    the time now
//   phase  a refresh's screen time just reported (0: none since)
//   period the refresh period
// On a phase: the next refresh after now on the screen's own phase. Else a
// period after the previous due time (not after the wake-up: late by the
// sleep's granularity, that would add up), from now after a pause or a stall.
// Either way never within half a period of the previous tick: a wake-up late
// by more than that (the thread not run, a phase moved back) would otherwise
// give two ticks at once, two presents for one refresh.
inline int64_t next_tick_due(int64_t due, int64_t last, int64_t now, int64_t phase, int64_t period)
{
    if (phase) {
        const int64_t k = (now - phase) / period + 1;
        due = phase + k * period;
    } else {
        due = due && due + period > now ? due + period : now + period;
    }
    if (last && due - last < period / 2)
        due += period;
    return due;
}

}  // namespace urdpc
