// SPDX-License-Identifier: GPL-3.0-or-later
// When a lost connection is made again (client/reconnect.h).
#include "check.h"
#include "client/reconnect.h"

using namespace urdpc;
using End = ConnectionEnd;

int main()
{
    {
        // the first connection: a failure is told, not repeated
        ReconnectPolicy p;
        for (const End e : {End::Finished, End::NoConnection, End::PeerClosed, End::NetworkLost})
            CHECK(!p.ended(e, false, 1000));
        CHECK(!p.active());
    }
    {
        // a session up: only the network's loss; never against a server that
        // closed it (another client took over: the two would fight for it)
        ReconnectPolicy p;
        CHECK(!p.ended(End::Finished, true, 1000));
        CHECK(!p.ended(End::PeerClosed, true, 1000));
        CHECK(!p.ended(End::NoConnection, true, 1000));
        CHECK(p.ended(End::NetworkLost, true, 1000) == ReconnectPolicy::kFirstMs);
        CHECK(p.active());
        // the server's host starts again: not there, then not ready
        uint64_t last = ReconnectPolicy::kFirstMs;
        for (int i = 0; i < 8; i++) {
            const auto d = p.ended(i % 2 ? End::PeerClosed : End::NoConnection, false, 2000);
            CHECK(d && *d >= last && *d <= ReconnectPolicy::kMaxMs);
            last = d.value_or(0);
        }
        CHECK(last == ReconnectPolicy::kMaxMs);
        // up again, lost again: from the start
        p.up();
        CHECK(!p.active());
        CHECK(p.ended(End::NetworkLost, true, 5000) == ReconnectPolicy::kFirstMs);
        // refused while at it (the password, the certificate)
        CHECK(!p.ended(End::Finished, false, 6000));
        CHECK(!p.active());
    }
    {
        // not for ever
        ReconnectPolicy p;
        CHECK(p.ended(End::NetworkLost, true, 1000));
        CHECK(p.ended(End::NoConnection, false, 1000 + ReconnectPolicy::kGiveUpMs - 1));
        CHECK(!p.ended(End::NoConnection, false, 1000 + ReconnectPolicy::kGiveUpMs));
    }
    return test::result();
}
