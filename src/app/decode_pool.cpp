// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/decode_pool.h"

#include <algorithm>
#include <chrono>

#if defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#elif defined(__linux__)
#include <pthread.h>
#endif

namespace urdpc {

namespace {
// units' buffers kept per lane for the next ones, and the largest kept
constexpr size_t kMaxSpare = 4;
constexpr size_t kMaxSpareBytes = size_t{1} << 20;
}  // namespace

void DecodeLane::run(const Bytes& unit, int view)
{
    const auto t0 = std::chrono::steady_clock::now();
    DecodedPicture p;
    const bool ok = decoder_->decode(unit, &p);
    decode_us_ += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    if (!ok)
        errors_++;
    else if (p)
        picture_[view] = std::move(p);
}

int DecodePool::auto_threads()
{
    // a 4K desktop comes in a few bands; more threads than that wait idle
    const unsigned n = std::thread::hardware_concurrency();
    return static_cast<int>(std::clamp(n > 1 ? n - 1 : 1u, 1u, 4u));
}

DecodePool::DecodePool(int threads)
{
    if (threads < 0)
        threads = auto_threads();
    ready_.reserve(16);
    workers_.reserve(static_cast<size_t>(threads));
    for (int i = 0; i < threads; i++)
        workers_.emplace_back([this] { work(); });
}

DecodePool::~DecodePool()
{
    {
        std::lock_guard lock(mx_);
        stop_ = true;
    }
    work_cv_.notify_all();
    for (auto& t : workers_)
        t.join();
}

void DecodePool::submit(DecodeLane& lane, ByteView unit, int view)
{
    if (workers_.empty()) {
        // the buffer is kept for the next unit as well
        if (lane.spare_.empty())
            lane.spare_.emplace_back();
        lane.spare_[0].assign(unit.begin(), unit.end());
        lane.run(lane.spare_[0], view);
        return;
    }
    {
        std::lock_guard lock(mx_);
        Bytes b;
        if (!lane.spare_.empty()) {
            b = std::move(lane.spare_.back());
            lane.spare_.pop_back();
        }
        b.assign(unit.begin(), unit.end());
        lane.queue_.push_back(std::move(b));
        lane.views_.push_back(view);
        pending_++;
        if (!lane.queued_) {
            lane.queued_ = true;
            ready_.push_back(&lane);
        } else {
            return;  // a thread has it or it waits in the list: no one to wake
        }
    }
    work_cv_.notify_one();
}

void DecodePool::mark(DecodeLane& lane, std::function<void(DecodeLane&)> fn)
{
    if (workers_.empty()) {
        fn(lane);
        return;
    }
    {
        std::lock_guard lock(mx_);
        lane.queue_.emplace_back();  // no unit: the mark's place in the order
        lane.views_.push_back(DecodeLane::kMark);
        lane.marks_.push_back(std::move(fn));
        pending_++;
        if (!lane.queued_) {
            lane.queued_ = true;
            ready_.push_back(&lane);
        } else {
            return;
        }
    }
    work_cv_.notify_one();
}

void DecodePool::wait()
{
    if (workers_.empty())
        return;
    std::unique_lock lock(mx_);
    idle_cv_.wait(lock, [this] { return pending_ == 0; });
}

void DecodePool::work()
{
#if defined(__APPLE__)
    // decoding is on the way to the screen: performance cores first, the
    // efficiency ones when the system finds them enough
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_setname_np("urdpc decode");
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "urdpc decode");
#endif
    std::unique_lock lock(mx_);
    for (;;) {
        work_cv_.wait(lock, [this] { return stop_ || ready_head_ < ready_.size(); });
        if (stop_)
            return;
        DecodeLane* lane = ready_[ready_head_++];
        if (ready_head_ == ready_.size()) {
            ready_.clear();  // keeps the capacity
            ready_head_ = 0;
        } else {
            // more lanes wait: wake another thread for them as well (cheap;
            // submit() notifies once per lane already, this only makes sure
            // no lane waits for another one's thread)
            work_cv_.notify_one();
        }
        // the lane's units, in order, while it has any: no other thread
        // takes it meanwhile (queued_ stays set)
        while (lane->head_ < lane->queue_.size()) {
            const int view = lane->views_[lane->head_];
            Bytes unit = std::move(lane->queue_[lane->head_++]);
            std::function<void(DecodeLane&)> fn;
            if (view == DecodeLane::kMark)
                fn = std::move(lane->marks_[lane->mark_head_++]);
            lock.unlock();
            if (fn)
                fn(*lane);
            else
                lane->run(unit, view);
            fn = nullptr;  // what it holds goes before the lock is taken
            lock.lock();
            // a few kept for the next units; after a burst (many queued)
            // the rest go, and a big one's memory with it
            if (view != DecodeLane::kMark && lane->spare_.size() < kMaxSpare && unit.capacity() <= kMaxSpareBytes)
                lane->spare_.push_back(std::move(unit));
            pending_--;
        }
        lane->queue_.clear();
        lane->views_.clear();
        lane->head_ = 0;
        lane->marks_.clear();
        lane->mark_head_ = 0;
        lane->queued_ = false;
        if (pending_ == 0)
            idle_cv_.notify_all();
    }
}

}  // namespace urdpc
