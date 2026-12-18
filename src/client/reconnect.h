// SPDX-License-Identifier: GPL-3.0-or-later
// Whether a connection that ended is made again, and when.
//
// Only what the network did is repaired: no answer any more, no route. A
// server that closed the connection meant it (another client took the
// session over, the user logged off; older servers give no reason), and
// connecting again would take the session back from where the user is now.
// Once at it, a server not reachable or not up yet is tried again, with
// growing pauses, until kGiveUpMs after the loss.
#pragma once

#include <cstdint>
#include <optional>

namespace urdpc {

// How NativeConnection::run() ended.
enum class ConnectionEnd
{
    Finished,     // stopped, the session's regular end, a protocol error, a refusal
    NoConnection, // the server was not reached
    PeerClosed,   // the server (or its system) closed the connection
    NetworkLost,  // nothing came through any more
};

class ReconnectPolicy
{
public:
    static constexpr uint64_t kFirstMs = 500;
    static constexpr uint64_t kMaxMs = 10000;
    static constexpr uint64_t kGiveUpMs = 10 * 60 * 1000;

    // The desktop shows: the next loss starts from the beginning.
    void up() { lost_at_.reset(); }
    // Between a loss and up().
    bool active() const { return lost_at_.has_value(); }

    // The connection ended; was_up: its desktop showed. Returns how long to
    // wait before the next one, or nothing: the session is over.
    std::optional<uint64_t> ended(ConnectionEnd how, bool was_up, uint64_t now_ms)
    {
        if (was_up)
            up();
        const bool again = was_up ? how == ConnectionEnd::NetworkLost
                                  : active() && how != ConnectionEnd::Finished;
        if (!again || (active() && now_ms - *lost_at_ >= kGiveUpMs)) {
            up();
            return std::nullopt;
        }
        if (!active()) {
            lost_at_ = now_ms;
            delay_ = kFirstMs;
        }
        const uint64_t d = delay_;
        delay_ = delay_ * 2 < kMaxMs ? delay_ * 2 : kMaxMs;
        return d;
    }

private:
    std::optional<uint64_t> lost_at_;
    uint64_t delay_ = kFirstMs;
};

}  // namespace urdpc
