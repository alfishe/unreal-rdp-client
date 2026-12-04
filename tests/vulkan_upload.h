// SPDX-License-Identifier: GPL-3.0-or-later
// Tests' pictures on the Vulkan device (app/vulkan_pictures.h): bytes copied
// into a pool picture's plane through a buffer, as a decoder's copy would
// write it, and I420 in memory as such an NV12 picture larger than the view
// (as the decoders' may be), the rest a padding value.
#pragma once

#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include "app/vulkan_pictures.h"
#include "check.h"

namespace urdpc::vktest {

inline void upload(const vk::Device& dev, vk::Picture& pic, int plane, const std::vector<uint8_t>& bytes, uint32_t w,
                   uint32_t h)
{
    VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size = bytes.size();
    bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    CHECK(dev.vkCreateBuffer(dev.dev, &bc, nullptr, &buf) == VK_SUCCESS);
    VkMemoryRequirements mr{};
    dev.vkGetBufferMemoryRequirements(dev.dev, buf, &mr);
    VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ma.allocationSize = mr.size;
    ma.memoryTypeIndex = static_cast<uint32_t>(dev.memory_type(
        mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
    CHECK(dev.vkAllocateMemory(dev.dev, &ma, nullptr, &mem) == VK_SUCCESS);
    CHECK(dev.vkBindBufferMemory(dev.dev, buf, mem, 0) == VK_SUCCESS);
    CHECK(dev.vkMapMemory(dev.dev, mem, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS);
    std::memcpy(map, bytes.data(), bytes.size());
    vk::OneShot shot(dev);
    CHECK(shot.run([&](VkCommandBuffer cmd) {
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        dev.vkCmdCopyBufferToImage(cmd, buf, pic.image[plane], VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }));
    dev.vkDestroyBuffer(dev.dev, buf, nullptr);
    dev.vkFreeMemory(dev.dev, mem, nullptr);
}

// I420 planes (w x h, tight) into an NV12 picture of tw x th from `pools`
// (one per size), the rest `padding`; the DecodedPicture's other fields
// from `like`
inline DecodedPicture nv12_on_device(const vk::Device& dev,
                                     std::map<uint64_t, std::shared_ptr<vk::PicturePool>>& pools,
                                     const uint8_t* const plane[3], uint32_t w, uint32_t h, uint32_t tw, uint32_t th,
                                     uint8_t padding, const DecodedPicture& like)
{
    auto& pool = pools[uint64_t{tw} << 32 | th];
    if (!pool)
        pool = std::make_shared<vk::PicturePool>(dev, vk::Picture::Format::Nv12, false);
    std::shared_ptr<vk::Picture> pic = pool->take(tw, th);
    CHECK(pic != nullptr);
    if (!pic)
        return {};
    const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2, tcw = (tw + 1) / 2, tch = (th + 1) / 2;
    std::vector<uint8_t> y(static_cast<size_t>(tw) * th, padding), uv(static_cast<size_t>(tcw) * tch * 2, padding);
    for (uint32_t r = 0; r < h; r++)
        std::memcpy(&y[static_cast<size_t>(r) * tw], plane[0] + static_cast<size_t>(r) * w, w);
    for (uint32_t r = 0; r < ch; r++)
        for (uint32_t x = 0; x < cw; x++) {
            uv[(static_cast<size_t>(r) * tcw + x) * 2] = plane[1][static_cast<size_t>(r) * cw + x];
            uv[(static_cast<size_t>(r) * tcw + x) * 2 + 1] = plane[2][static_cast<size_t>(r) * cw + x];
        }
    upload(dev, *pic, 0, y, tw, th);
    upload(dev, *pic, 1, uv, tcw, tch);
    return vk::decoded(std::move(pic), w, h, like.surface, like.full_range, like.bt601);
}

}  // namespace urdpc::vktest
