// SPDX-License-Identifier: GPL-3.0-or-later
// Presents at most once per display refresh.
//
// With vsync the display takes one picture per refresh, and the presenting
// side has a few drawables (Metal: three). Pictures that come faster than
// the refresh (the compositor at 144 Hz, a display at 60) fill them up, and
// the next present then blocks the UI thread until a refresh frees one -
// up to a whole refresh period every time, with input waiting meanwhile
// (a drag felt a frame or two behind). Presenting no more often than the
// refresh keeps one drawable free: present never blocks, and a picture that
// comes before its turn is replaced by a newer one if that comes first.
#pragma once

#include <algorithm>

namespace urdpc {

// A token bucket: time earns presenting credit at the refresh rate, up to a
// little more than one present, so presents that come late let the next one
// go a bit sooner (the wakeups have jitter) while over any stretch there are
// no more presents than refreshes.
class PresentPacer
{
public:
    // ms until a present is allowed, 0 if now
    double wait_ms(double now_ms, double refresh_hz) const
    {
        if (!presented_ || refresh_hz <= 0)
            return 0;
        const double interval = 1000.0 / refresh_hz;
        const double credit = credit_at(now_ms, interval);
        return credit >= interval ? 0 : interval - credit;
    }

    // a present at now_ms (allowed by wait_ms() with this refresh rate)
    void presented(double now_ms, double refresh_hz)
    {
        if (refresh_hz <= 0) {
            presented_ = false;
            return;
        }
        const double interval = 1000.0 / refresh_hz;
        credit_ = presented_ ? std::max(0.0, credit_at(now_ms, interval) - interval) : 0;
        last_ms_ = now_ms;
        presented_ = true;
    }

    // the most credit kept, in refresh periods
    static constexpr double kBurst = 1.25;

private:
    double credit_at(double now_ms, double interval) const
    {
        return std::min(kBurst * interval, credit_ + std::max(0.0, now_ms - last_ms_));
    }

    double last_ms_ = 0;
    double credit_ = 0;
    bool presented_ = false;
};

}  // namespace urdpc
