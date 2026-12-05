// SPDX-License-Identifier: GPL-3.0-or-later
// Decoded pictures drawn with Vulkan (the Linux presenter and its
// snapshots, vulkan_draw.cpp): the hardware decoders' and the GPU
// combiner's on the device as they are (Kind::Vulkan, vulkan_pictures.h);
// the software decoder's I420, and the CPU combine's B G R A loaded into
// images once per picture; Y'CbCr converted to R'G'B' in the
// fragment shader with the picture's matrix and range
// (present/yuv_convert.h), the chroma sampled where H.264 sites it (left,
// with the even columns; centred between the rows), as the Direct3D and
// Metal renderers do. Checked against the CPU's conversion in
// tests/test_vulkan_draw.cpp.
//
// One frame in flight: record() waits for the previous frame's work (the
// GPU part of a frame is a fraction of a refresh), so images loaded for it
// are free to load again and its pictures can go.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "app/vulkan_api.h"
#include "present/picture.h"
#include "present/viewport.h"

namespace urdpc {

class VulkanDraw
{
public:
    // The pipelines for targets of `format` (B8G8R8A8_UNORM: the shader
    // writes R'G'B' as it is); null with *err.
    static std::unique_ptr<VulkanDraw> make(const vk::Device& dev, VkFormat format, std::string* err);
    virtual ~VulkanDraw() = default;

    // Starts a frame: waits for the previous one, returns the command buffer
    // to record into (begun). Null on failure.
    virtual VkCommandBuffer begin() = 0;

    // Records the layers, placed by `vp`, over black into `image` (w x h,
    // its view `view`, in layout UNDEFINED: its contents are not kept), left
    // in `final_layout`. Pictures it cannot draw are left out (counted in
    // skipped()). The pictures are kept until the frame is done.
    virtual void record(VkCommandBuffer cmd, VkImage image, VkImageView view, uint32_t w, uint32_t h,
                        const std::vector<Layer>& layers, const Viewport& vp, VkImageLayout final_layout) = 0;

    // Ends and submits the frame (waiting on `wait` before drawing into the
    // image, signalling `signal` after, both optional). False on failure.
    virtual bool submit(VkSemaphore wait, VkSemaphore signal) = 0;
    // waits for the submitted frame's work, up to vk::OneShot::kDeadlineNs;
    // not done by then: stuck
    virtual void finish() = 0;
    // A frame's work was not done in time (a device or driver that hangs):
    // nothing is drawn from now on (begin() fails), and what that frame
    // uses is never freed (the GPU's still).
    virtual bool stuck() const = 0;

    // The layers drawn offscreen into w x h, read back: B G R A bytes, rows
    // of w * 4 (snapshots, tests). False on failure.
    virtual bool draw_to_memory(uint32_t w, uint32_t h, const std::vector<Layer>& layers, const Viewport& vp,
                                std::vector<uint8_t>* bgra) = 0;

    // Records a copy of `image` (w x h, B8G8R8A8, in `layout`, left so) into
    // a buffer read after finish() by read_back() (a present's snapshot).
    virtual bool record_read_back(VkCommandBuffer cmd, VkImage image, VkImageLayout layout, uint32_t w,
                                  uint32_t h) = 0;
    virtual bool read_back(std::vector<uint8_t>* bgra) = 0;

    virtual uint64_t skipped() const = 0;
    // images made for pictures in memory, and held now (stats)
    virtual std::string stats_text() const = 0;
};

}  // namespace urdpc
