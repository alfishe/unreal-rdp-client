// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/precise_waker.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <thread>
#include <vector>

#include "check.h"

using namespace urdpc;

namespace {

int64_t now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

constexpr int64_t kMs = 1'000'000;

void test_wakes_once_not_before()
{
    std::atomic<int64_t> woke{0};
    std::atomic<int> n{0};
    PreciseWaker w([&] {
        woke = now_ns();
        n++;
    });
    const int64_t at = now_ns() + 5 * kMs;
    w.arm(at);
    wait_ms(60);
    CHECK_EQ(n.load(), 1);
    CHECK(woke.load() >= at);
    CHECK(woke.load() < at + 40 * kMs);  // generous: a loaded machine
}

void test_rearm_replaces()
{
    std::atomic<int> n{0};
    std::atomic<int64_t> woke{0};
    PreciseWaker w([&] {
        woke = now_ns();
        n++;
    });
    const int64_t t0 = now_ns();
    w.arm(t0 + 300 * kMs);
    w.arm(t0 + 5 * kMs);  // sooner: the thread waiting for the later one wakes for it
    wait_ms(80);
    CHECK_EQ(n.load(), 1);
    CHECK(woke.load() < t0 + 80 * kMs);
    w.arm(now_ns() + 5 * kMs);
    w.arm(now_ns() + 400 * kMs);  // later: the sooner one is gone
    wait_ms(80);
    CHECK_EQ(n.load(), 1);
}

void test_cancel_and_past()
{
    std::atomic<int> n{0};
    PreciseWaker w([&] { n++; });
    w.arm(now_ns() + 20 * kMs);
    w.cancel();
    wait_ms(60);
    CHECK_EQ(n.load(), 0);
    w.arm(now_ns() - kMs);  // past: at once
    wait_ms(30);
    CHECK_EQ(n.load(), 1);
    CHECK_EQ(w.wakes(), uint64_t{1});
}

// the point of it: well under the event wait's millisecond (p50; the tail is
// the machine's load)
void test_precise()
{
    {
        PreciseWaker w([] {});
        wait_ms(20);  // the thread set itself up
#if defined(__APPLE__) || defined(_WIN32)
        CHECK(w.real_time());
#endif
    }
    std::atomic<int64_t> woke{0};
    PreciseWaker w([&] { woke = now_ns(); });
    std::vector<int64_t> late;
    for (int i = 0; i < 40; i++) {
        woke = 0;
        const int64_t at = now_ns() + 3 * kMs;
        w.arm(at);
        while (!woke.load())
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        late.push_back(woke.load() - at);
    }
    std::sort(late.begin(), late.end());
    std::printf("precise_waker: late p50 %.3f p90 %.3f max %.3f ms, real time %d\n", late[late.size() / 2] / 1e6,
                late[late.size() * 9 / 10] / 1e6, late.back() / 1e6, w.real_time());
    CHECK(late.front() >= 0);
    CHECK(late[late.size() / 2] < kMs / 5);
#if defined(__APPLE__) || defined(_WIN32)
    CHECK(w.real_time());
#endif
}

}  // namespace

int main()
{
    test_wakes_once_not_before();
    test_rearm_replaces();
    test_cancel_and_past();
    test_precise();
    return test::result();
}
