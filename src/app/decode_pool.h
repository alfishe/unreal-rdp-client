// SPDX-License-Identifier: GPL-3.0-or-later
// Decoding on a few worker threads, so the load is spread over cores
// instead of one (the I/O thread's).
//
// Each graphics surface has a lane: its decoder, its latest picture and its
// queue of access units. A lane's units are decoded in order and by one
// thread at a time (a decoder is not thread-safe); different lanes are
// decoded at the same time. submit() returns at once, so the I/O thread
// reads the next PDU (the next band of the same frame) while the previous
// band decodes: a frame's bands are decoded side by side, not one after the
// other, and the frame is ready sooner. wait() is the barrier before the
// lanes' pictures are read (End Frame) or a lane goes away.
//
// No allocations once warm: the unit buffers go back to their lane and are
// reused (their capacity grows to the largest unit and stays), the threads
// are made once.
//
// A mark (mark()) runs a function in a lane's order, once the units
// submitted before it are decoded: the end of a frame takes the lane's
// pictures there, so the thread that submits (the I/O thread) need not wait
// for the decoding (wait()) and goes on reading, sound included.
//
// With 0 threads submit() decodes on the calling thread, as before the pool
// (--decode-threads 0, for A/B tests), and mark() runs at once.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "app/video_decoder.h"

namespace urdpc {

class DecodePool;

class DecodeLane
{
public:
    explicit DecodeLane(std::unique_ptr<VideoDecoder> d) : decoder_(std::move(d)) {}

    // A unit's picture goes to the view it was submitted for: AVC444 sends
    // both of its views in one H.264 stream (MS-RDPEGFX), the main view of a
    // frame and then its auxiliary one, so one decoder takes them in order
    // and each output is that unit's view.
    static constexpr int kMain = 0, kAux = 1;

    // After DecodePool::wait() only, in a mark's function, or with 0
    // threads.
    VideoDecoder* decoder() const { return decoder_.get(); }
    const DecodedPicture& picture(int view = kMain) const { return picture_[view]; }
    // the failed units and the decoder's time (summed) since the last call
    void take_counts(uint64_t* errors, uint64_t* decode_us)
    {
        *errors += errors_;
        *decode_us += decode_us_;
        errors_ = decode_us_ = 0;
    }

private:
    friend class DecodePool;
    void run(const Bytes& unit, int view);

    std::unique_ptr<VideoDecoder> decoder_;
    DecodedPicture picture_[2];
    uint64_t errors_ = 0;
    uint64_t decode_us_ = 0;

    // the pool's mutex guards these
    std::vector<Bytes> queue_;  // units to decode, from head_ on
    std::vector<int> views_;    // the view of each unit in queue_
    size_t head_ = 0;
    std::vector<Bytes> spare_;  // buffers to reuse
    bool queued_ = false;       // in the pool's ready list or being decoded
    // the marks' functions, in order (a view of kMark in views_ each)
    std::vector<std::function<void(DecodeLane&)>> marks_;
    size_t mark_head_ = 0;
    static constexpr int kMark = -1;
};

class DecodePool
{
public:
    // threads: 0 decodes in submit(); kAuto: a few, from the CPU count
    static constexpr int kAuto = -1;
    explicit DecodePool(int threads = kAuto);
    ~DecodePool();
    DecodePool(const DecodePool&) = delete;
    DecodePool& operator=(const DecodePool&) = delete;

    int threads() const { return static_cast<int>(workers_.size()); }
    static int auto_threads();

    // Copies the unit; the lane must stay until wait() returned.
    void submit(DecodeLane& lane, ByteView unit, int view = DecodeLane::kMain);
    // `fn` runs with the lane once the units submitted to it before are
    // decoded, on the thread that decodes them (with 0 threads: now, here);
    // the lane's pictures and counts are fn's to read then. The lane must
    // stay until wait() returned.
    void mark(DecodeLane& lane, std::function<void(DecodeLane&)> fn);
    // Until every submitted unit is decoded and every mark has run.
    void wait();

private:
    void work();

    std::mutex mx_;
    std::condition_variable work_cv_;
    std::condition_variable idle_cv_;
    std::vector<DecodeLane*> ready_;  // lanes with units and no thread on them
    size_t ready_head_ = 0;
    size_t pending_ = 0;  // units and marks submitted, not yet done
    bool stop_ = false;
    std::vector<std::thread> workers_;
};

}  // namespace urdpc
