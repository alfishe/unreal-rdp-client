// SPDX-License-Identifier: GPL-3.0-or-later
// Round trip from input to screen, as the user feels it: press a key, wait
// for the picture to change, release it, wait for it to change back. The
// server side runs an application that turns the screen white while a key
// is down and black when it is up (unreal-rdp tests/bench/apps/react.py);
// the client reads the brightness of one point of every decoded picture.
//
// Each edge gives three times from sending the key: until the changed
// picture was decoded here, until it was presented, and until it reached the
// screen (where the presenter reports screen times).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace urdpc {

class LatencyProbe
{
public:
    struct Sample
    {
        bool press;          // the key went down (picture to white)
        double decoded_ms;   // sending to the changed picture decoded
        double presented_ms; // sending to it presented
        double screen_ms;    // sending to it on screen, -1: not known
    };
    enum class Send { None, Press, Release };

    // count: edges to measure; gap_ms: wait after an edge before the next;
    // timeout_ms: an edge that shows no change by then counts as lost
    explicit LatencyProbe(int count, double gap_ms = 300, double timeout_ms = 2000)
        : count_(count), gap_ms_(gap_ms), timeout_ms_(timeout_ms)
    {
    }

    // what to send now (once per call that returns it)
    Send poll(double now_ms)
    {
        if (done())
            return Send::None;
        if (waiting_ && now_ms - sent_ms_ > timeout_ms_) {
            lost_++;
            waiting_ = false;
            press_ = !press_;  // the same edge again next time
            seen_ = false;
            shown_ = false;
            next_ms_ = now_ms + gap_ms_;
        }
        if (waiting_ || now_ms < next_ms_)
            return Send::None;
        press_ = !press_;
        waiting_ = true;
        seen_ = false;
        sent_ms_ = now_ms;
        return press_ ? Send::Press : Send::Release;
    }

    // a decoded picture with brightness `luma` (0..255) at the point
    // a decoded picture (frame `id`) with brightness `luma` (0..255) at the
    // point, -1 if unreadable
    void decoded(double now_ms, uint32_t id, int luma)
    {
        if (!waiting_ || seen_ || luma < 0)
            return;
        const bool white = luma >= 128;
        if (white != press_)
            return;
        seen_ = true;
        frame_ = id;
        decoded_ms_ = now_ms;
    }

    // frame `id` was replaced by the newer `by` before being shown (a
    // display waiting for its refresh): the newer one shows the change too
    void replaced(uint32_t id, uint32_t by)
    {
        if (seen_ && id == frame_)
            frame_ = by;
    }

    // frame `id` goes to the screen with the next present
    void shown(uint32_t id)
    {
        if (seen_ && id == frame_)
            shown_ = true;
    }

    // The screen was presented. True if this present carried the change
    // (its screen time goes to on_screen()).
    bool presented(double now_ms)
    {
        if (!waiting_ || !seen_ || !shown_)
            return false;
        shown_ = false;
        samples_.push_back({press_, decoded_ms_ - sent_ms_, now_ms - sent_ms_, -1});
        presented_at_ms_ = now_ms;
        waiting_ = false;
        seen_ = false;
        next_ms_ = now_ms + gap_ms_;
        return true;
    }

    // the present that carried the last change reached the screen at `at_ms`
    void on_screen(double at_ms)
    {
        if (!samples_.empty() && samples_.back().screen_ms < 0)
            samples_.back().screen_ms = samples_.back().presented_ms + (at_ms - presented_at_ms_);
    }

    bool done() const { return static_cast<int>(samples_.size()) + lost_ >= count_; }
    const std::vector<Sample>& samples() const { return samples_; }
    int lost() const { return lost_; }

    static double percentile(std::vector<double> v, double p)
    {
        if (v.empty())
            return 0;
        std::sort(v.begin(), v.end());
        const size_t i = static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5);
        return v[std::min(i, v.size() - 1)];
    }

    std::string summary() const
    {
        std::vector<double> d, p, sc;
        for (const auto& s : samples_) {
            d.push_back(s.decoded_ms);
            p.push_back(s.presented_ms);
            if (s.screen_ms >= 0)
                sc.push_back(s.screen_ms);
        }
        char buf[384];
        int n = std::snprintf(buf, sizeof buf,
                              "latency: %zu edges, %d lost; input to decoded p50 %.1f p95 %.1f max %.1f ms; "
                              "to presented p50 %.1f p95 %.1f max %.1f ms",
                              samples_.size(), lost_, percentile(d, 0.5), percentile(d, 0.95), percentile(d, 1.0),
                              percentile(p, 0.5), percentile(p, 0.95), percentile(p, 1.0));
        if (!sc.empty() && n > 0 && static_cast<size_t>(n) < sizeof buf)
            std::snprintf(buf + n, sizeof buf - static_cast<size_t>(n), "; to screen (%zu) p50 %.1f p95 %.1f max %.1f ms",
                          sc.size(), percentile(sc, 0.5), percentile(sc, 0.95), percentile(sc, 1.0));
        return buf;
    }

private:
    const int count_;
    const double gap_ms_;
    const double timeout_ms_;
    bool press_ = false;
    bool waiting_ = false;
    bool seen_ = false;
    bool shown_ = false;
    uint32_t frame_ = 0;
    double sent_ms_ = 0;
    double decoded_ms_ = 0;
    double presented_at_ms_ = 0;
    double next_ms_ = 0;
    int lost_ = 0;
    std::vector<Sample> samples_;
};

}  // namespace urdpc
