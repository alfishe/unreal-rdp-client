// SPDX-License-Identifier: GPL-3.0-or-later
// Pictures on the Linux presenter's Vulkan device (Kind::Vulkan,
// vulkan_pictures.cpp): the hardware decoders copy what they decode into
// them on the GPU (NVDEC through CUDA's external memory, VA-API from its
// surfaces imported as DMA-BUFs), the AVC444 combiner writes its result into
// one, and the presenter draws them, nothing through the CPU on the way. As
// on Windows (d3d11_device.h) the decoder's own surfaces are free again at
// once.
//
// A picture's images stay in VK_IMAGE_LAYOUT_GENERAL: written by copies and
// by other APIs, sampled by the presenter. Whoever writes one waits for the
// write before handing the picture over (a fence, or CUDA's synchronous
// copy); the presenter's later submission on the same queue then sees it.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "app/vulkan_api.h"
#include "present/picture.h"

namespace urdpc::vk {

// Whether decoders made from now on hand out pictures on the device
// (Kind::Vulkan) rather than copies in memory: the Vulkan presenter wants
// them while it lives.
void set_gpu_pictures(bool on);
bool gpu_pictures();

struct Picture
{
    enum class Format { Nv12, Bgra };
    Format format = Format::Nv12;
    uint32_t width = 0, height = 0;  // the images' (luma; chroma half, rounded up)
    // NV12: plane 0 R8 (luma), plane 1 R8G8 (Cb Cr); B G R A: plane 0 B8G8R8A8
    VkImage image[2] = {};
    VkDeviceMemory mem[2] = {};
    VkImageView view[2] = {};
    VkDeviceSize size[2] = {};  // the memories' sizes
    bool exportable = false;    // memory exportable as opaque file descriptors
    // a producer's state for this picture (CUDA's imported memory), freed
    // with it, before its images
    std::shared_ptr<void> interop;
    uint64_t serial = 0;  // a new one each time it is handed out
    int planes() const { return format == Format::Nv12 ? 2 : 1; }
};

class OneShot;

// Pictures of one size and format, reused as they come back.
class PicturePool : public std::enable_shared_from_this<PicturePool>
{
public:
    PicturePool(const Device& d, Picture::Format format, bool exportable)
        : d_(d), format_(format), exportable_(exportable)
    {
    }
    ~PicturePool();
    // a picture of w x h, null on failure
    std::shared_ptr<Picture> take(uint32_t w, uint32_t h);

    // pictures kept for the next takes (tests)
    size_t free_count()
    {
        std::lock_guard lk(mx_);
        return free_.size();
    }

private:
    void give_back(Picture* p);
    Picture* make(uint32_t w, uint32_t h);
    void destroy(Picture* p);
    const Device& d_;
    Picture::Format format_;
    bool exportable_;
    std::mutex mx_;
    uint32_t w_ = 0, h_ = 0;
    std::vector<Picture*> free_;
    static constexpr size_t kKeepFree = 4;
    std::unique_ptr<OneShot> one_shot_;  // the new pictures' first barrier
};

// One-shot GPU work from a thread of its own (a decoder's): records with
// `fill` into a command buffer of this object's pool, submits on the shared
// queue and waits. One per thread (not shared). Work not done within
// kDeadline (a device or driver that hangs) fails, and so does every run
// after it: its command buffer is still the GPU's, never touched again
// (the callers go on through memory, or without the picture).
class OneShot
{
public:
    static constexpr uint64_t kDeadlineNs = 3'000'000'000;

    explicit OneShot(const Device& d) : d_(d) {}
    ~OneShot();
    bool run(const std::function<void(VkCommandBuffer)>& fill);
    bool stuck() const { return stuck_; }

private:
    const Device& d_;
    bool stuck_ = false;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
};

// vkQueueWaitIdle of the presenter's queue (d.queue), with a deadline
// (OneShot's unless given): an empty batch's fence signals once everything
// submitted before it is done. False: not done in time (a device or driver
// that hangs; the fence is left to the GPU) or failed.
bool queue_done(const Device& d, uint64_t deadline_ns = OneShot::kDeadlineNs);

// a memory barrier on an image (one mip, one layer, colour)
void image_barrier(const Device& d, VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                   VkPipelineStageFlags src_stage, VkAccessFlags src_access, VkPipelineStageFlags dst_stage,
                   VkAccessFlags dst_access, uint32_t src_family = VK_QUEUE_FAMILY_IGNORED,
                   uint32_t dst_family = VK_QUEUE_FAMILY_IGNORED);

// A Vulkan picture's pixels in memory: I420 (NV12; Kind::I420) or B G R A
// (Kind::Rgb), copied back through a buffer. Kind::None on failure. Every
// other picture as it is. For the CPU's AVC444 combine, the canvas and
// measurements; drawing takes the images.
DecodedPicture in_memory(const DecodedPicture& p);

// a DecodedPicture of a pool's picture
DecodedPicture decoded(std::shared_ptr<Picture> p, uint32_t width, uint32_t height, uint64_t surface, bool full_range,
                       bool bt601);

}  // namespace urdpc::vk
