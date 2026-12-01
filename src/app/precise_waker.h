// SPDX-License-Identifier: GPL-3.0-or-later
// Wakes the UI thread at a time to the tenth of a millisecond.
//
// The UI thread waits for events with a timeout in whole milliseconds, and
// the run loop's timers wake it up to several ms late under load. A present
// handed over 4 ms late missed the refresh it was for, the next one replaced
// it in the same refresh (macOS: presentedTime 0, a picture lost): measured
// 2026-11-27, 212 of 5556 presents, every one of them handed over late with
// its picture waiting. This thread sleeps until the hand-over and wakes the
// UI thread then (`wake` posts an event to it).
//
// Timers on macOS: a thread's timed waits (a run loop timer, a condition
// variable, SDL_WaitEventTimeout) have slack, the kernel coalesces them to
// save power, and under load they come up to several ms late, whatever the
// thread's QoS (user-interactive included). Only a real-time thread
// (THREAD_TIME_CONSTRAINT_POLICY, what audio and video threads have) is
// woken on time. Known in unreal-ng long before (ThreadHelper::
// setRealtimePriority, docs/emulator/design/core/speed-control.md); this
// client lost days to it.
//
// This thread is a real-time one and waits the last millisecond with
// mach_wait_until (either alone was precise on an idle enough machine; the
// real-time policy is what holds under contention): measured 2026-11-27 at load average 25, p50 5-9 us, max
// under 0.1 ms late (a plain condition variable: p50 over 0.5 ms). A
// real-time thread that works longer than its computation budget is
// throttled by the kernel (unreal-ng found it): this one only posts an
// event, nothing else may run on it.
//
// One time at a time: arm() replaces the time armed; a time in the past
// wakes at once. Thread safe.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#endif

namespace urdpc {

class PreciseWaker
{
public:
    // `computation_ns` within `constraint_ns` of a wake: the work `wake` does
    // on this real-time thread (the default: posting an event). More work
    // than asked for and the kernel throttles the thread.
    explicit PreciseWaker(std::function<void()> wake, int64_t computation_ns = 200'000,
                          int64_t constraint_ns = 1'000'000)
        : wake_(std::move(wake)), computation_ns_(computation_ns), constraint_ns_(constraint_ns),
          thread_([this] { run(); })
    {
    }

    ~PreciseWaker()
    {
        {
            std::lock_guard lk(mx_);
            stop_ = true;
        }
        cv_.notify_one();
        thread_.join();
    }

    PreciseWaker(const PreciseWaker&) = delete;
    PreciseWaker& operator=(const PreciseWaker&) = delete;

    // wake at `at_ns` (steady clock), instead of any time armed before
    void arm(int64_t at_ns)
    {
        {
            std::lock_guard lk(mx_);
            at_ns_ = at_ns;
            armed_ = true;
        }
        cv_.notify_one();
    }

    void cancel()
    {
        std::lock_guard lk(mx_);
        armed_ = false;
    }

    // the thread has the real-time policy (macOS): asked of the kernel
    bool real_time()
    {
#if defined(__APPLE__)
        thread_time_constraint_policy_data_t p{};
        mach_msg_type_number_t n = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
        boolean_t is_default = FALSE;  // in: the current policy, not the default; out: it is the default
        const kern_return_t r = thread_policy_get(pthread_mach_thread_np(thread_.native_handle()),
                                                  THREAD_TIME_CONSTRAINT_POLICY,
                                                  reinterpret_cast<thread_policy_t>(&p), &n, &is_default);
        return r == KERN_SUCCESS && !is_default;
#else
        return false;
#endif
    }

    // when it last woke the UI thread (steady ns; the frame log)
    int64_t last_wake_ns() const
    {
        std::lock_guard lk(mx_);
        return last_wake_ns_;
    }

    uint64_t wakes() const
    {
        std::lock_guard lk(mx_);
        return wakes_;
    }

private:
    using Clock = std::chrono::steady_clock;

    std::function<void()> wake_;
    int64_t computation_ns_;
    int64_t constraint_ns_;
    mutable std::mutex mx_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool armed_ = false;
    int64_t at_ns_ = 0;
    uint64_t wakes_ = 0;
    int64_t last_wake_ns_ = 0;
#if defined(__APPLE__)
    // set by the thread itself (make_real_time); declared before it, or its
    // initializer would run after the thread started and zero what it set
    mach_timebase_info_data_t tb_{};
#endif
    std::thread thread_;  // last: starts after the rest is set

    static constexpr int64_t kLastStretch = 1'000'000;  // waited without the condition variable

#if defined(__APPLE__)
    uint64_t to_abs(int64_t ns) const { return static_cast<uint64_t>(ns) * tb_.denom / tb_.numer; }

    // a real-time thread: the work asked for within its constraint of a wake
    bool make_real_time()
    {
        mach_timebase_info(&tb_);
        thread_time_constraint_policy_data_t p{};
        p.period = 0;
        p.computation = static_cast<uint32_t>(to_abs(computation_ns_));
        p.constraint = static_cast<uint32_t>(to_abs(constraint_ns_));
        p.preemptible = 1;
        return thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                 reinterpret_cast<thread_policy_t>(&p), THREAD_TIME_CONSTRAINT_POLICY_COUNT) ==
               KERN_SUCCESS;
    }

    // until `at_ns` (steady clock): the time left measured on it, waited in
    // mach units
    void sleep_until(int64_t at_ns)
    {
        const int64_t left = at_ns - now();
        if (left > 0)
            mach_wait_until(mach_absolute_time() + to_abs(left));
    }
#else
    bool make_real_time() { return false; }
    void sleep_until(int64_t at_ns) { std::this_thread::sleep_until(Clock::time_point{std::chrono::nanoseconds(at_ns)}); }
#endif

    static int64_t now()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    }

    void run()
    {
        make_real_time();
        std::unique_lock lk(mx_);
        while (!stop_) {
            if (!armed_) {
                cv_.wait(lk);
                continue;
            }
            const int64_t at = at_ns_;
            if (now() < at - kLastStretch) {
                cv_.wait_until(lk, Clock::time_point{std::chrono::nanoseconds(at - kLastStretch)});
                continue;  // woken early (re-armed, cancelled, spurious): look again
            }
            if (now() < at) {
                lk.unlock();
                sleep_until(at);  // the last stretch, precise (a re-arm meanwhile is seen after it)
                lk.lock();
                continue;
            }
            armed_ = false;
            wakes_++;
            last_wake_ns_ = now();
            lk.unlock();
            wake_();
            lk.lock();
        }
    }
};

}  // namespace urdpc
