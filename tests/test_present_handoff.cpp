// SPDX-License-Identifier: GPL-3.0-or-later
#include "present/present_handoff.h"

#include <atomic>
#include <thread>

#include "check.h"

using namespace urdpc;

namespace {

PresentHandoff::Job job(int64_t refresh, uint32_t frame, uint64_t number = 1, int64_t hand_at = 0)
{
    PresentHandoff::Job j;
    j.refresh_ns = refresh;
    j.hand_at_ns = hand_at ? hand_at : refresh - 30;
    j.frame = frame;
    j.number = number;
    j.layers.resize(1);
    j.layers[0].picture.handle = std::make_shared<int>(static_cast<int>(frame));
    return j;
}

// a newer picture before the hand-over replaces the one armed: the newest goes
void test_newest_picture_goes()
{
    PresentHandoff h;
    CHECK(h.arm(job(100, 1)));
    CHECK(h.arm(job(100, 2)));
    const auto j = h.take();
    CHECK(j.has_value());
    CHECK_EQ(j->frame, 2u);
    CHECK(!h.take().has_value());  // one present per arm
}

// The bug this guards: the pacer offers the slot whose present the thread
// took already (the promised slot keeps its refresh for a while); armed
// again, the thread would present a second time for the same refresh and
// the newer picture would replace the first (a picture never shown).
void test_taken_slot_not_armed_again()
{
    PresentHandoff h;
    CHECK(h.arm(job(100, 1)));
    CHECK(h.take().has_value());
    CHECK(h.taken(100));
    CHECK(!h.arm(job(100, 2)));
    CHECK(!h.armed());
    CHECK(!h.taken(117));
    CHECK(h.arm(job(117, 2)));  // the next slot
    CHECK_EQ(h.take()->frame, 2u);
}

// The bug this guards (2026-11-28, the picture stood still): the slot's
// hand-over moves with each refresh tick while its refresh stays; keyed by
// the hand-over, the UI thread took every move for a new slot, counted a
// present that never was and armed again before the thread could take it.
// The key is the refresh: a moved hand-over is the same slot.
void test_slot_is_its_refresh()
{
    PresentHandoff h;
    CHECK(h.arm(job(1000, 1, 1, 970)));
    CHECK(h.arm(job(1000, 2, 1, 968)));  // the same refresh, the hand-over moved
    const auto j = h.take();
    CHECK_EQ(j->frame, 2u);
    CHECK_EQ(j->hand_at_ns, 968);
    CHECK(h.taken(1000));
    CHECK(!h.arm(job(1000, 3, 1, 966)));  // taken: not again, however it moved
}

// the refresh moves by some us as the grid follows the ticks: still one slot;
// a period on is the next
void test_refresh_jitter_same_slot()
{
    PresentHandoff h;
    h.set_period(16'667'000);
    CHECK(h.arm(job(1'000'000'000, 1)));
    CHECK(h.take().has_value());
    CHECK(h.taken(1'000'000'000 + 40'000));
    CHECK(!h.arm(job(1'000'000'000 - 25'000, 2)));
    CHECK(!h.taken(1'000'000'000 + 16'667'000));
    CHECK(h.arm(job(1'000'000'000 + 16'667'000, 2)));
}

// a job armed and not taken: its slot, for the next picture to go in; none
// once taken (the bug this guards: present_handoff.h, armed_slot)
void test_armed_slot_kept()
{
    PresentHandoff h;
    CHECK(!h.armed_slot().has_value());
    CHECK(h.arm(job(1000, 1, 1, 970)));
    auto a = h.armed_slot();
    CHECK(a && a->first == 1000 && a->second == 970);
    CHECK(h.arm(job(1000, 2, 1, 970)));  // the newer picture, the same slot
    a = h.armed_slot();
    CHECK(a && a->first == 1000);
    CHECK_EQ(h.take()->frame, 2u);
    CHECK(!h.armed_slot().has_value());
}

// presented on the UI thread instead (a window change in the transaction):
// the job armed goes away, its pictures with it
void test_cancel_releases_pictures()
{
    PresentHandoff h;
    PresentHandoff::Job j = job(100, 1);
    std::weak_ptr<void> pic = j.layers[0].picture.handle;
    CHECK(h.arm(std::move(j)));
    h.cancel();
    CHECK(!h.armed());
    CHECK(pic.expired());
    CHECK(!h.taken(100));
}

// results come back in order, once
void test_results_in_order()
{
    PresentHandoff h;
    for (uint64_t n = 1; n <= 3; n++) {
        PresentHandoff::Result r;
        r.number = n;
        r.ok = true;
        h.done(r);
    }
    const auto rs = h.results();
    CHECK_EQ(rs.size(), 3u);
    CHECK_EQ(rs[0].number, 1u);
    CHECK_EQ(rs[2].number, 3u);
    CHECK(h.results().empty());
}

// the UI thread arming while the presenting thread takes: every take gets a
// whole job, a slot is never presented twice
void test_threads()
{
    PresentHandoff h;
    std::atomic<bool> stop{false};
    std::atomic<int> taken{0}, twice{0};
    std::thread presenter([&] {
        int64_t last = -1;
        while (!stop) {
            if (auto j = h.take()) {
                if (j->refresh_ns == last)
                    twice++;
                last = j->refresh_ns;
                CHECK_EQ(j->layers.size(), 1u);
                taken++;
            }
        }
    });
    for (int64_t slot = 0; slot < 2000; slot++)
        for (uint32_t f = 0; f < 3; f++)
            h.arm(job(slot, f));
    while (h.armed())
        std::this_thread::yield();
    stop = true;
    presenter.join();
    CHECK_EQ(twice.load(), 0);
    CHECK(taken.load() > 0);
}

}  // namespace

int main()
{
    test_newest_picture_goes();
    test_taken_slot_not_armed_again();
    test_slot_is_its_refresh();
    test_refresh_jitter_same_slot();
    test_armed_slot_kept();
    test_cancel_releases_pictures();
    test_results_in_order();
    test_threads();
    return test::result();
}
