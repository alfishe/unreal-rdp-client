// SPDX-License-Identifier: GPL-3.0-or-later
// How much later the server should send (proto/vsync_channel.h): from when
// pictures come against the moments a refresh takes the newest picture
// (the presents' hand-overs).
//
// A video sent evenly comes at a steady place between two hand-overs, give
// or take its jitter. A picture that comes just after a hand-over waits a
// whole refresh, while the next one may make the next: one picture shows
// twice, the one before it never. Its late end just before a hand-over
// (the least waiting) was tried: the jitter's tail (a picture 2-3 ms late
// now and then) still crossed it, a jerk every few seconds. So the middle
// of the pictures (their median) goes half way between two hand-overs:
// half a period of room either way, for half a period of waiting at most.
//
// The places wrap around (a hand-over every period): they are read from
// the widest empty stretch on, so a cluster across the wrap stays one.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace urdpc {

class PhaseLock
{
public:
    struct Config
    {
        double deadband_ms = 1;     // closer than this: nothing to ask
        uint64_t report_ms = 500;   // asks at most this often
        size_t min_samples = 20;
    };

    PhaseLock() = default;
    explicit PhaseLock(Config c) : cfg_(c) {}

    // A hand-over at hand_ms, every period_ms (the local clock of arrived()).
    void hand_over(double hand_ms, double period_ms)
    {
        hand_ms_ = hand_ms;
        period_ms_ = period_ms;
    }

    // A picture came at now_ms; steady: in steady motion (else forgotten:
    // input, a still desktop come at other places).
    void arrived(double now_ms, bool steady)
    {
        if (!steady || period_ms_ <= 0) {
            places_.clear();
            return;
        }
        double p = std::fmod(now_ms - hand_ms_, period_ms_);
        if (p < 0)
            p += period_ms_;
        places_.push_back(p);
        while (places_.size() > 120)
            places_.pop_front();
    }

    // The shift to ask for at now_ms (us), if it is time and one is needed.
    // The places so far are dropped once asked: they move with the shift.
    std::optional<int32_t> report(uint64_t now_ms)
    {
        if (places_.size() < cfg_.min_samples || now_ms - last_report_ms_ < cfg_.report_ms)
            return std::nullopt;
        const std::optional<double> s = shift_ms();
        if (!s)
            return std::nullopt;
        last_report_ms_ = now_ms;
        places_.clear();
        return static_cast<int32_t>(std::lround(*s * 1000));
    }

    // The shift (ms) the places so far ask for, none within the deadband.
    std::optional<double> shift_ms() const
    {
        if (places_.size() < 2 || period_ms_ <= 0)
            return std::nullopt;
        const double p = period_ms_;
        std::vector<double> v(places_.begin(), places_.end());
        std::sort(v.begin(), v.end());
        // start after the widest gap (the one across the wrap included)
        size_t start = 0;
        double widest = v.front() + p - v.back();
        for (size_t i = 1; i < v.size(); i++)
            if (v[i] - v[i - 1] > widest) {
                widest = v[i] - v[i - 1];
                start = i;
            }
        std::vector<double> u;
        u.reserve(v.size());
        for (size_t i = 0; i < v.size(); i++) {
            const size_t j = (start + i) % v.size();
            u.push_back(j < start ? v[j] + p : v[j]);
        }
        const double mid = u[(u.size() - 1) / 2];
        double s = std::fmod(p / 2 - mid, p);
        if (s >= p / 2)
            s -= p;
        else if (s < -p / 2)
            s += p;
        if (std::abs(s) < cfg_.deadband_ms)
            return std::nullopt;
        return s;
    }

private:
    Config cfg_;
    double hand_ms_ = 0;
    double period_ms_ = 0;
    std::deque<double> places_;
    uint64_t last_report_ms_ = 0;
};

}  // namespace urdpc
