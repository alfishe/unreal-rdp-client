// SPDX-License-Identifier: GPL-3.0-or-later
// Calls into a driver that may never return, made on a thread of their own
// and waited for up to a deadline (Linux: the hardware decoders).
//
// A call not done in time leaves the worker dead: run() fails from then on.
// With `cancel`, the thread is cancelled (pthread_cancel): it unwinds where
// the call waits at a cancellation point (pthread_cond_wait, poll) and frees
// what its job holds; elsewhere the cancel stays pending. Without it, the
// thread stays in the call for good: for libraries whose locks a cancelled
// thread could leave taken (CUDA), so that their other users go on.
//
// A job must own everything it touches (copies, shared_ptr): after a
// timeout the caller's stack is gone while the job may still run.
#pragma once

#include <pthread.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace urdpc {

class DeadlineWorker
{
public:
    // `name`: the thread's (15 characters at most, as the kernel keeps)
    DeadlineWorker(const char* name, bool cancel) : st_(std::make_shared<State>()), cancel_(cancel)
    {
        std::thread t([st = st_, n = std::string(name)] {
            pthread_setname_np(pthread_self(), n.c_str());
            std::unique_lock lk(st->mx);
            for (;;) {
                st->cv.wait(lk, [&] { return st->stop || st->job; });
                if (st->stop)
                    return;
                std::function<void()> job = std::move(st->job);
                st->job = nullptr;
                lk.unlock();
                job();
                job = nullptr;  // what it holds, freed before the caller hears
                lk.lock();
                st->done = true;
                st->cv.notify_all();
            }
        });
        // valid while the thread lives: it ends only when told (stop) or cancelled
        thread_ = t.native_handle();
        t.detach();
    }
    ~DeadlineWorker()
    {
        std::lock_guard lk(st_->mx);
        st_->stop = true;
        st_->cv.notify_all();
    }
    DeadlineWorker(const DeadlineWorker&) = delete;
    DeadlineWorker& operator=(const DeadlineWorker&) = delete;

    // false: not done within `deadline` (the worker is dead from now on), or
    // dead before
    bool run(std::function<void()> job, std::chrono::milliseconds deadline)
    {
        std::unique_lock lk(st_->mx);
        if (dead_)
            return false;
        st_->job = std::move(job);
        st_->done = false;
        st_->cv.notify_all();
        if (st_->cv.wait_for(lk, deadline, [&] { return st_->done; }))
            return true;
        dead_ = true;
        st_->stop = true;  // asked nothing again
        if (cancel_)
            pthread_cancel(thread_);
        return false;
    }
    bool dead() const { return dead_; }

private:
    struct State
    {
        std::mutex mx;
        std::condition_variable cv;
        std::function<void()> job;
        bool done = false, stop = false;
    };
    std::shared_ptr<State> st_;  // the thread's too: it may outlive us
    pthread_t thread_{};
    bool cancel_;
    bool dead_ = false;
};

}  // namespace urdpc
