// SPDX-License-Identifier: GPL-3.0-or-later
// DecodePool: each lane's units in order and on one thread at a time,
// different lanes side by side, the unit buffers reused, the inline mode
// (0 threads) on the caller's thread. Every test runs with each pool size
// from 0 (inline) to max_threads(): 8, or half the cores if fewer.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <thread>

#include "app/decode_pool.h"
#include "check.h"

using namespace urdpc;

namespace {

// Records what it was given; a unit's first byte: 0xFF fails, 0 holds the
// picture back, 0xFE waits (up to 2 s) until `meet` such units have come
// (to any decoder): with the other one held up by this one, unless they are
// decoded at the same time. The picture's width is the unit's first byte.
struct Probe
{
    std::mutex mx;
    std::vector<int> order;
    std::set<const uint8_t*> buffers;
    std::set<std::thread::id> threads;
    std::atomic<int> inside{0};
    std::atomic<int> overlaps{0};  // a decoder entered twice at once
    std::atomic<int> met{0};
    int meet = 0;
};

std::atomic<int> arrived{0};

class ProbeDecoder : public VideoDecoder
{
public:
    explicit ProbeDecoder(Probe* p) : p_(p) {}
    bool decode(ByteView unit, DecodedPicture* out) override
    {
        if (p_->inside++ != 0)
            p_->overlaps++;
        {
            std::lock_guard lock(p_->mx);
            p_->order.push_back(unit.empty() ? -1 : unit[0]);
            p_->buffers.insert(unit.data());
            p_->threads.insert(std::this_thread::get_id());
        }
        bool ok = !unit.empty() && unit[0] != 0xFF;
        if (ok && unit[0] == 0xFE) {
            arrived++;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (arrived.load() < p_->meet && std::chrono::steady_clock::now() < until)
                std::this_thread::yield();
            if (arrived.load() >= p_->meet)
                p_->met++;
        }
        if (ok && unit[0] != 0) {
            out->kind = DecodedPicture::Kind::None;
            out->handle = std::make_shared<int>(unit[0]);
            out->width = unit[0];
            out->height = 1;
        }
        p_->inside--;
        return ok;
    }
    std::string name() const override { return "probe"; }

private:
    Probe* p_;
};

Bytes unit(uint8_t first, size_t size = 64)
{
    Bytes b(size, 0x55);
    b[0] = first;
    return b;
}

void test_order_and_counts(int threads)
{
    Probe probe;
    DecodePool pool(threads);
    CHECK_EQ(pool.threads(), threads);
    DecodeLane lane(std::make_unique<ProbeDecoder>(&probe));
    // many units at once: decoded in order, the picture is the last one's
    for (int i = 1; i <= 200; i++)
        pool.submit(lane, unit(static_cast<uint8_t>(1 + i % 200)));
    pool.submit(lane, unit(0));     // held back: the picture stays
    pool.submit(lane, unit(0xFF));  // fails: counted, the picture stays
    pool.wait();
    CHECK_EQ(probe.order.size(), size_t{202});
    bool in_order = true;
    for (int i = 1; i <= 200; i++)
        in_order = in_order && probe.order[static_cast<size_t>(i - 1)] == 1 + i % 200;
    CHECK(in_order);
    CHECK(lane.picture() && lane.picture().width == 1);  // 1 + 200 % 200
    uint64_t errors = 0, us = 0;
    lane.take_counts(&errors, &us);
    CHECK_EQ(errors, uint64_t{1});
    errors = 0;
    lane.take_counts(&errors, &us);
    CHECK_EQ(errors, uint64_t{0});  // taken
    // the inline mode decodes on the caller's thread, the pool never does
    const bool here = probe.threads.count(std::this_thread::get_id()) == 1;
    CHECK(threads == 0 ? here : !here);
    CHECK_EQ(probe.overlaps.load(), 0);
}

int max_threads()
{
    const int half = static_cast<int>(std::thread::hardware_concurrency() / 2);
    return std::clamp(half, 1, 8);
}

// One unit per lane per frame, then wait (End Frame), as the session does:
// the frame's lanes decode at the same time, as many at once as there are
// threads, on exactly that many threads.
void test_side_by_side(int threads, int lanes)
{
    arrived = 0;
    std::vector<Probe> probes(static_cast<size_t>(lanes));
    // fewer than two threads: two must meet, and cannot (the first waits
    // in vain)
    const int meet = lanes == 1 ? 1 : std::max(2, std::min(threads, lanes));
    for (auto& p : probes)
        p.meet = meet;
    DecodePool pool(threads);
    std::vector<std::unique_ptr<DecodeLane>> ls;
    for (auto& p : probes)
        ls.push_back(std::make_unique<DecodeLane>(std::make_unique<ProbeDecoder>(&p)));
    for (auto& l : ls)
        pool.submit(*l, unit(0xFE));
    pool.wait();
    std::set<std::thread::id> used;
    int met = 0;
    for (size_t i = 0; i < probes.size(); i++) {
        met += probes[i].met;
        used.insert(probes[i].threads.begin(), probes[i].threads.end());
        CHECK(ls[i]->picture());
        CHECK_EQ(probes[i].overlaps.load(), 0);
    }
    if (threads >= 2) {
        // `meet` of them were in a decoder at once, on as many threads
        CHECK_EQ(met, lanes);
        CHECK_EQ(used.size(), static_cast<size_t>(std::min(threads, lanes)));
    } else {
        // one after the other: the first timed out (inline: the caller's thread)
        CHECK_EQ(met, lanes == 1 ? 1 : lanes - 1);
        CHECK_EQ(used.size(), size_t{1});
        CHECK((threads == 0) == (used.count(std::this_thread::get_id()) == 1));
    }
}

// Several lanes, more threads than lanes, units submitted while the lanes
// are being decoded: never one decoder on two threads, every unit decoded,
// each lane's in order.
void test_one_thread_per_lane(int threads, int kLanes)
{
    std::vector<Probe> probes(static_cast<size_t>(kLanes));
    DecodePool pool(threads);
    std::vector<std::unique_ptr<DecodeLane>> lanes;
    for (auto& p : probes)
        lanes.push_back(std::make_unique<DecodeLane>(std::make_unique<ProbeDecoder>(&p)));
    for (int frame = 0; frame < 300; frame++) {
        for (int k = 0; k < 3; k++)
            for (int l = 0; l < kLanes; l++)
                pool.submit(*lanes[static_cast<size_t>(l)], unit(static_cast<uint8_t>(1 + (frame * 3 + k) % 250)));
        if (frame % 7 == 0)
            pool.wait();
    }
    pool.wait();
    for (auto& p : probes) {
        CHECK_EQ(p.overlaps.load(), 0);
        CHECK_EQ(p.order.size(), size_t{900});
        bool in_order = p.order.size() == 900;
        for (size_t i = 0; in_order && i < 900; i++)
            in_order = p.order[i] == 1 + static_cast<int>(i % 250);
        CHECK(in_order);
    }
}

// No allocations once warm: one unit per frame per lane uses the same
// buffers over and over (two at most: one decoding, one being filled).
void test_buffers_reused(int threads)
{
    Probe a, b;
    DecodePool pool(threads);
    DecodeLane la(std::make_unique<ProbeDecoder>(&a)), lb(std::make_unique<ProbeDecoder>(&b));
    pool.submit(la, unit(9, 100000));  // the largest first: capacity enough after
    pool.submit(lb, unit(9, 100000));
    pool.wait();
    for (int frame = 0; frame < 500; frame++) {
        pool.submit(la, unit(10, 1000 + static_cast<size_t>(frame * 37 % 90000)));
        pool.submit(lb, unit(11, 1000 + static_cast<size_t>(frame * 53 % 90000)));
        pool.wait();
    }
    CHECK(a.order.size() == 501 && b.order.size() == 501);
    CHECK(a.buffers.size() <= 2 && b.buffers.size() <= 2);
    if (threads == 0)
        CHECK(a.buffers.size() == 1 && b.buffers.size() == 1);
}

// Going away with units still queued: no hang, no crash (the threads stop
// after the unit they decode).
void test_destroy_busy(int threads)
{
    Probe a, b;
    auto la = std::make_unique<DecodeLane>(std::make_unique<ProbeDecoder>(&a));
    auto lb = std::make_unique<DecodeLane>(std::make_unique<ProbeDecoder>(&b));
    {
        DecodePool pool(threads);
        for (int i = 0; i < 1000; i++) {
            pool.submit(*la, unit(1, 4096));
            pool.submit(*lb, unit(2, 4096));
        }
    }
    CHECK(a.order.size() <= 1000 && b.order.size() <= 1000);
    if (threads == 0)
        CHECK(a.order.size() == 1000 && b.order.size() == 1000);
    // a pool with nothing to do waits for nothing
    DecodePool idle(threads);
    idle.wait();
}

// A mark runs in the lane's order: after the units before it, before the
// ones after; it sees the lane's picture and counts as of that point, without
// the submitting thread waiting (the session's End Frame, 2026-11-28: the I/O
// thread waiting for the decoding held the sound back).
void test_marks(int threads)
{
    Probe probe;
    DecodePool pool(threads);
    DecodeLane lane(std::make_unique<ProbeDecoder>(&probe));
    std::mutex mx;
    std::vector<int> seen;  // each mark's picture width, then its error count
    for (int frame = 1; frame <= 50; frame++) {
        pool.submit(lane, unit(static_cast<uint8_t>(frame)));
        if (frame % 10 == 0)
            pool.submit(lane, unit(0xFF));
        pool.mark(lane, [&](DecodeLane& l) {
            uint64_t errors = 0, us = 0;
            l.take_counts(&errors, &us);
            std::lock_guard lk(mx);
            seen.push_back(static_cast<int>(l.picture().width));
            seen.push_back(static_cast<int>(errors));
        });
    }
    pool.wait();
    CHECK_EQ(seen.size(), size_t{100});
    bool right = seen.size() == 100;
    for (int frame = 1; right && frame <= 50; frame++)
        right = seen[static_cast<size_t>(2 * (frame - 1))] == frame &&
                seen[static_cast<size_t>(2 * frame - 1)] == (frame % 10 == 0 ? 1 : 0);
    CHECK(right);
    // marks on two lanes, each after its own units; the buffers still reused
    Probe probe2;  // a decoder of its own: the lanes may decode at once
    DecodeLane other(std::make_unique<ProbeDecoder>(&probe2));
    std::atomic<int> ran{0};
    for (int i = 0; i < 20; i++) {
        pool.submit(lane, unit(7));
        pool.submit(other, unit(9));
        pool.mark(lane, [&](DecodeLane& l) { ran += l.picture().width == 7; });
        pool.mark(other, [&](DecodeLane& l) { ran += l.picture().width == 9; });
    }
    pool.wait();
    CHECK_EQ(ran.load(), 40);
    CHECK_EQ(probe.overlaps.load(), 0);
    CHECK_EQ(probe2.overlaps.load(), 0);
}

void test_auto()
{
    CHECK(DecodePool::auto_threads() >= 1 && DecodePool::auto_threads() <= 4);
    DecodePool autop;
    CHECK_EQ(autop.threads(), DecodePool::auto_threads());
}

}  // namespace

int main()
{
    for (int threads = 0; threads <= max_threads(); threads++) {
        test_order_and_counts(threads);
        for (int lanes : {1, 2, 3, 8, 12})
            if (threads >= 2 || lanes <= 3)  // else each waits 2 s for nothing
                test_side_by_side(threads, lanes);
        for (int lanes : {1, 3, 8})
            test_one_thread_per_lane(threads, lanes);
        test_buffers_reused(threads);
        test_destroy_busy(threads);
        test_marks(threads);
    }
    test_auto();
    return test::result();
}
