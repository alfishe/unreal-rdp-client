// SPDX-License-Identifier: GPL-3.0-or-later
// Buffers for decoded pictures in memory (the software and NVDEC decoders'
// copies): taken for a picture, back in the pool when its last holder lets
// go (on the UI thread, after it was shown).
#pragma once

#include <memory>
#include <mutex>
#include <vector>

#include "present/picture.h"

namespace urdpc {

struct Frame : PlanarPicture
{
    std::vector<uint8_t> data;
};

// Buffers for pictures; a picture's goes back when the last holder lets go
// (on the UI thread, after it was shown).
class FramePool : public std::enable_shared_from_this<FramePool>
{
public:
    std::shared_ptr<Frame> take(size_t bytes)
    {
        std::unique_ptr<Frame> f;
        {
            std::lock_guard lock(mutex_);
            if (!free_.empty()) {
                f = std::move(free_.back());
                free_.pop_back();
            }
        }
        if (!f)
            f = std::make_unique<Frame>();
        f->data.resize(bytes);
        std::weak_ptr<FramePool> pool = weak_from_this();
        return std::shared_ptr<Frame>(f.release(), [pool](Frame* p) {
            if (auto self = pool.lock())
                self->give_back(p);
            else
                delete p;
        });
    }

private:
    void give_back(Frame* p)
    {
        std::lock_guard lock(mutex_);
        if (free_.size() < kKeep)
            free_.emplace_back(p);
        else
            delete p;
    }

    static constexpr size_t kKeep = 4;
    std::mutex mutex_;
    std::vector<std::unique_ptr<Frame>> free_;
};

}  // namespace urdpc
