// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/resize_policy.h"

#include <algorithm>

#include "proto/disp.h"

namespace urdpc {

Size ResizePolicy::normalize(Size s)
{
    s.width = std::clamp(s.width, kDispMinSize, kDispMaxSize) & ~1u;
    s.height = std::clamp(s.height, kDispMinSize, kDispMaxSize);
    return s;
}

bool ResizePolicy::wanted() const
{
    if (!available_ || window_.width == 0 || window_.height == 0)
        return false;
    const Size t = normalize(window_);
    return t != remote_ && t != requested_;
}

void ResizePolicy::set_available(bool on, uint64_t now_ms)
{
    available_ = on;
    if (!on) {
        pending_ = false;
        requested_.reset();
        return;
    }
    // the window may already differ from the desktop: ask right away
    pending_ = wanted();
    due_ = now_ms;
}

void ResizePolicy::remote_size(Size s)
{
    remote_ = s;
    pending_ = pending_ && wanted();
}

void ResizePolicy::window_size(Size s, uint64_t now_ms, bool immediate)
{
    const bool changed = s != window_;
    window_ = s;
    // once the window leaves the size asked for last, that size may be
    // asked for again later
    if (requested_ && normalize(s) != *requested_)
        requested_.reset();
    if (!wanted()) {
        pending_ = false;
        return;
    }
    // a settling change keeps postponing; an immediate one does not wait,
    // and a repeated report of the same size keeps the old deadline
    if (immediate)
        due_ = pending_ ? std::min(due_, now_ms) : now_ms;
    else if (changed || !pending_)
        due_ = now_ms + settle_;
    pending_ = true;
}

std::optional<uint64_t> ResizePolicy::due() const
{
    if (!pending_)
        return std::nullopt;
    if (last_request_)
        return std::max(due_, *last_request_ + interval_);
    return due_;
}

std::optional<Size> ResizePolicy::poll(uint64_t now_ms)
{
    const auto d = due();
    if (!d || now_ms < *d)
        return std::nullopt;
    pending_ = false;
    if (!wanted())
        return std::nullopt;
    requested_ = normalize(window_);
    last_request_ = now_ms;
    return requested_;
}

}  // namespace urdpc
