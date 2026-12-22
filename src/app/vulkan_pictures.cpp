// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/vulkan_pictures.h"

#include <cstdio>
#include <cstring>

namespace urdpc::vk {

namespace {

std::atomic<bool> g_gpu_pictures{false};
std::atomic<uint64_t> g_serial{1};

VkFormat plane_format(Picture::Format f, int plane)
{
    if (f == Picture::Format::Bgra)
        return VK_FORMAT_B8G8R8A8_UNORM;
    return plane ? VK_FORMAT_R8G8_UNORM : VK_FORMAT_R8_UNORM;
}

struct MemI420 : PlanarPicture
{
    std::vector<uint8_t> data;
};

struct MemRgb : RgbPicture
{
    std::vector<uint8_t> bytes;
};

void destroy_picture(const Device& d, Picture* p)
{
    p->interop.reset();  // CUDA lets go of the memory first
    for (int i = 0; i < 2; i++) {
        if (p->view[i])
            d.vkDestroyImageView(d.dev, p->view[i], nullptr);
        if (p->image[i])
            d.vkDestroyImage(d.dev, p->image[i], nullptr);
        if (p->mem[i])
            d.vkFreeMemory(d.dev, p->mem[i], nullptr);
    }
    delete p;
}

}  // namespace

void set_gpu_pictures(bool on)
{
    g_gpu_pictures = on;
}

bool gpu_pictures()
{
    return g_gpu_pictures;
}

void image_barrier(const Device& d, VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                   VkPipelineStageFlags src_stage, VkAccessFlags src_access, VkPipelineStageFlags dst_stage,
                   VkAccessFlags dst_access, uint32_t src_family, uint32_t dst_family)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = src_family;
    b.dstQueueFamilyIndex = dst_family;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d.vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

OneShot::~OneShot()
{
    if (stuck_)
        return;  // the command buffer may still be pending: left as it is
    if (fence_)
        d_.vkDestroyFence(d_.dev, fence_, nullptr);
    if (pool_)
        d_.vkDestroyCommandPool(d_.dev, pool_, nullptr);
}

bool OneShot::run(const std::function<void(VkCommandBuffer)>& fill)
{
    if (stuck_)
        return false;
    if (!pool_) {
        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pc.queueFamilyIndex = d_.family;
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (d_.vkCreateCommandPool(d_.dev, &pc, nullptr, &pool_) != VK_SUCCESS) {
            pool_ = VK_NULL_HANDLE;
            return false;
        }
        ca.commandPool = pool_;
        if (d_.vkAllocateCommandBuffers(d_.dev, &ca, &cmd_) != VK_SUCCESS ||
            d_.vkCreateFence(d_.dev, &fc, nullptr, &fence_) != VK_SUCCESS)
            return false;
    }
    d_.vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d_.vkBeginCommandBuffer(cmd_, &bi) != VK_SUCCESS)
        return false;
    fill(cmd_);
    if (d_.vkEndCommandBuffer(cmd_) != VK_SUCCESS)
        return false;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    VkResult r;
    {
        std::lock_guard lk(d_.work_queue_mx());
        r = d_.vkQueueSubmit(d_.work_queue, 1, &si, fence_);
    }
    if (r != VK_SUCCESS)
        return false;
    r = d_.vkWaitForFences(d_.dev, 1, &fence_, VK_TRUE, kDeadlineNs);
    if (r == VK_TIMEOUT) {
        std::fprintf(stderr, "urdpc: Vulkan: GPU work not done in %d s (%s hangs): not waited for again\n",
                     static_cast<int>(kDeadlineNs / 1'000'000'000), d_.name.c_str());
        stuck_ = true;
        return false;
    }
    d_.vkResetFences(d_.dev, 1, &fence_);
    return r == VK_SUCCESS;
}

bool queue_done(const Device& d, uint64_t deadline_ns)
{
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    if (d.vkCreateFence(d.dev, &fc, nullptr, &fence) != VK_SUCCESS)
        return false;
    VkResult r;
    {
        std::lock_guard lk(d.queue_mx);
        r = d.vkQueueSubmit(d.queue, 0, nullptr, fence);
    }
    if (r == VK_SUCCESS)
        r = d.vkWaitForFences(d.dev, 1, &fence, VK_TRUE, deadline_ns);
    if (r == VK_TIMEOUT) {
        std::fprintf(stderr, "urdpc: Vulkan: the queue's work not done in %.1f s (%s hangs)\n",
                     static_cast<double>(deadline_ns) / 1e9, d.name.c_str());
        return false;  // the fence is the GPU's still
    }
    d.vkDestroyFence(d.dev, fence, nullptr);
    return r == VK_SUCCESS;
}

PicturePool::~PicturePool()
{
    for (Picture* p : free_)
        destroy(p);
}

std::shared_ptr<Picture> PicturePool::take(uint32_t w, uint32_t h)
{
    Picture* p = nullptr;
    {
        std::lock_guard lk(mx_);
        if (w != w_ || h != h_) {
            for (Picture* f : free_)
                destroy(f);
            free_.clear();
            w_ = w, h_ = h;
        }
        if (!free_.empty()) {
            p = free_.back();
            free_.pop_back();
        }
    }
    if (!p)
        p = make(w, h);
    if (!p)
        return nullptr;
    p->serial = g_serial++;
    std::weak_ptr<PicturePool> self = weak_from_this();
    const Device* dev = &d_;
    return std::shared_ptr<Picture>(p, [self, dev](Picture* q) {
        if (auto pool = self.lock())
            pool->give_back(q);
        else
            destroy_picture(*dev, q);  // the pool's gone (its decoder); the device is the process's
    });
}

void PicturePool::give_back(Picture* p)
{
    std::lock_guard lk(mx_);
    // a few kept for the next takes; more (back after a burst of pictures
    // held at once) are freed, not kept for ever
    if (p->width != w_ || p->height != h_ || free_.size() >= kKeepFree) {
        destroy(p);
        return;
    }
    free_.push_back(p);
}

void PicturePool::destroy(Picture* p)
{
    destroy_picture(d_, p);
}

Picture* PicturePool::make(uint32_t w, uint32_t h)
{
    auto* p = new Picture;
    p->format = format_;
    p->width = w, p->height = h;
    p->exportable = exportable_ && d_.external_fd;
    bool ok = true;
    for (int i = 0; i < p->planes() && ok; i++) {
        const uint32_t pw = i ? (w + 1) / 2 : w, ph = i ? (h + 1) / 2 : h;
        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ic.pNext = p->exportable ? &ext : nullptr;
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = plane_format(format_, i);
        ic.extent = {pw, ph, 1};
        ic.mipLevels = 1;
        ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   (format_ == Picture::Format::Bgra ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (d_.vkCreateImage(d_.dev, &ic, nullptr, &p->image[i]) != VK_SUCCESS) {
            p->image[i] = VK_NULL_HANDLE;
            ok = false;
            break;
        }
        VkMemoryRequirements mr{};
        d_.vkGetImageMemoryRequirements(d_.dev, p->image[i], &mr);
        // CUDA imports an image's memory as a dedicated allocation
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = p->image[i];
        VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        exp.pNext = &ded;
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ma.pNext = p->exportable ? &exp : nullptr;
        ma.allocationSize = mr.size;
        int type = d_.memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0)
            type = d_.memory_type(mr.memoryTypeBits, 0);
        ma.memoryTypeIndex = static_cast<uint32_t>(type);
        if (type < 0 || d_.vkAllocateMemory(d_.dev, &ma, nullptr, &p->mem[i]) != VK_SUCCESS) {
            p->mem[i] = VK_NULL_HANDLE;
            ok = false;
            break;
        }
        p->size[i] = mr.size;
        VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vc.image = p->image[i];
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = ic.format;
        vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (d_.vkBindImageMemory(d_.dev, p->image[i], p->mem[i], 0) != VK_SUCCESS ||
            d_.vkCreateImageView(d_.dev, &vc, nullptr, &p->view[i]) != VK_SUCCESS) {
            p->view[i] = VK_NULL_HANDLE;
            ok = false;
        }
    }
    // into GENERAL once, for good
    if (ok) {
        std::lock_guard lk(mx_);
        if (!one_shot_)
            one_shot_ = std::make_unique<OneShot>(d_);
        ok = one_shot_->run([&](VkCommandBuffer cmd) {
            for (int i = 0; i < p->planes(); i++)
                image_barrier(d_, cmd, p->image[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        });
    }
    if (!ok) {
        destroy(p);
        return nullptr;
    }
    return p;
}

DecodedPicture decoded(std::shared_ptr<Picture> p, uint32_t width, uint32_t height, uint64_t surface, bool full_range,
                       bool bt601)
{
    DecodedPicture d;
    d.kind = DecodedPicture::Kind::Vulkan;
    d.width = width;
    d.height = height;
    d.surface = surface;
    d.full_range = full_range;
    d.bt601 = bt601;
    d.handle = std::static_pointer_cast<void>(std::move(p));
    return d;
}

DecodedPicture in_memory(const DecodedPicture& in)
{
    if (in.kind != DecodedPicture::Kind::Vulkan)
        return in;
    const Device* d = device_if_made();
    const auto* p = static_cast<const Picture*>(in.handle.get());
    if (!d || !p)
        return {};
    // one buffer and one command buffer for every caller, in turn
    static std::mutex mx;
    static VkBuffer buf = VK_NULL_HANDLE;
    static VkDeviceMemory mem = VK_NULL_HANDLE;
    static void* map = nullptr;
    static VkDeviceSize have = 0;
    static std::unique_ptr<OneShot> shot;
    std::lock_guard lk(mx);
    const uint32_t cw = (p->width + 1) / 2, ch = (p->height + 1) / 2;
    const VkDeviceSize luma = static_cast<VkDeviceSize>(p->width) * p->height;
    const VkDeviceSize need =
        p->format == Picture::Format::Bgra ? luma * 4 : luma + static_cast<VkDeviceSize>(cw) * ch * 2;
    if (have < need) {
        if (map)
            d->vkUnmapMemory(d->dev, mem);
        if (buf)
            d->vkDestroyBuffer(d->dev, buf, nullptr);
        if (mem)
            d->vkFreeMemory(d->dev, mem, nullptr);
        buf = VK_NULL_HANDLE, mem = VK_NULL_HANDLE, map = nullptr, have = 0;
        VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bc.size = need;
        bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (d->vkCreateBuffer(d->dev, &bc, nullptr, &buf) != VK_SUCCESS)
            return {};
        VkMemoryRequirements mr{};
        d->vkGetBufferMemoryRequirements(d->dev, buf, &mr);
        const VkMemoryPropertyFlags base = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        int type = d->memory_type(mr.memoryTypeBits, base | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (type < 0)
            type = d->memory_type(mr.memoryTypeBits, base);
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ma.allocationSize = mr.size;
        ma.memoryTypeIndex = static_cast<uint32_t>(type);
        if (type < 0 || d->vkAllocateMemory(d->dev, &ma, nullptr, &mem) != VK_SUCCESS ||
            d->vkBindBufferMemory(d->dev, buf, mem, 0) != VK_SUCCESS ||
            d->vkMapMemory(d->dev, mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
            map = nullptr;
            return {};
        }
        have = need;
    }
    if (!shot)
        shot = std::make_unique<OneShot>(*d);
    const bool ok = shot->run([&](VkCommandBuffer cmd) {
        for (int i = 0; i < p->planes(); i++) {
            // the writes before (copies, the combiner's draw) done
            image_barrier(*d, cmd, p->image[i], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy c{};
            c.bufferOffset = i ? luma : 0;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {i ? cw : p->width, i ? ch : p->height, 1};
            d->vkCmdCopyImageToBuffer(cmd, p->image[i], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
        }
    });
    if (!ok)
        return {};
    const auto* src = static_cast<const uint8_t*>(map);
    const uint32_t w = in.width, h = in.height;  // the picture's part of the images
    DecodedPicture out = in;
    if (p->format == Picture::Format::Bgra) {
        auto f = std::make_shared<MemRgb>();
        f->bytes.resize(static_cast<size_t>(w) * h * 4);
        for (uint32_t y = 0; y < h; y++)
            std::memcpy(&f->bytes[static_cast<size_t>(y) * w * 4], src + static_cast<size_t>(y) * p->width * 4,
                        static_cast<size_t>(w) * 4);
        f->data = f->bytes.data();
        f->stride = static_cast<int>(w * 4);
        f->serial = p->serial;
        out.kind = DecodedPicture::Kind::Rgb;
        out.handle = std::static_pointer_cast<void>(std::static_pointer_cast<RgbPicture>(f));
        return out;
    }
    const uint32_t ocw = (w + 1) / 2, och = (h + 1) / 2;
    auto f = std::make_shared<MemI420>();
    f->data.resize(static_cast<size_t>(w) * h + 2 * static_cast<size_t>(ocw) * och);
    uint8_t* y = f->data.data();
    uint8_t* u = y + static_cast<size_t>(w) * h;
    uint8_t* v = u + static_cast<size_t>(ocw) * och;
    for (uint32_t r = 0; r < h; r++)
        std::memcpy(y + static_cast<size_t>(r) * w, src + static_cast<size_t>(r) * p->width, w);
    const uint8_t* uv = src + luma;
    for (uint32_t r = 0; r < och; r++)
        for (uint32_t x = 0; x < ocw; x++) {
            u[static_cast<size_t>(r) * ocw + x] = uv[(static_cast<size_t>(r) * cw + x) * 2];
            v[static_cast<size_t>(r) * ocw + x] = uv[(static_cast<size_t>(r) * cw + x) * 2 + 1];
        }
    f->plane[0] = y, f->plane[1] = u, f->plane[2] = v;
    f->stride[0] = static_cast<int>(w);
    f->stride[1] = f->stride[2] = static_cast<int>(ocw);
    f->serial = p->serial;
    out.kind = DecodedPicture::Kind::I420;
    out.handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
    return out;
}

}  // namespace urdpc::vk
