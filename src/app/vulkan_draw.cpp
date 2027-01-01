// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/vulkan_draw.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>

#include "app/vulkan_pictures.h"
#include "app/vulkan_shaders.h"
#include "present/yuv_convert.h"

namespace urdpc {

namespace {

// the shaders' push constants (shaders/present.vert)
struct Push
{
    float dst[4];
    float src[4];
    float m[3][4];
    float off[4];  // w: the chroma's sampling offset, x
    float lim[4];
    float tex[4];  // the texture's size, the filter's steepness (present/scale_filter.h)
};
static_assert(sizeof(Push) == 128, "the 128 bytes every device gives");

enum Kind { kNv12 = 0, kI420 = 1, kRgb = 2 };

// images unused this long go (a canvas's buffers each have one: those the
// ring let go after a burst go with them)
constexpr uint64_t kIdleDraws = 32;
constexpr uint32_t kSetsPerFrame = 64;

// an image with its own memory and a view
struct Image
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};

// a host-visible buffer, mapped
struct Buffer
{
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    VkDeviceSize size = 0;
};

// a picture in memory loaded into images (three planes or one B G R A),
// by its surface
struct Upload
{
    uint32_t w = 0, h = 0;
    bool rgb = false;
    Image plane[3];
    uint64_t serial = 0;
    uint64_t used = 0;
    bool loaded_once = false;  // in SHADER_READ_ONLY_OPTIMAL since
};

class Draw final : public VulkanDraw
{
public:
    Draw(const vk::Device& d, VkFormat format) : d_(d), format_(format) {}

    ~Draw() override
    {
        if (!d_.dev)
            return;
        finish();
        if (stuck_) {
            // with all the rest, left (kept where LeakSanitizer sees it)
            static auto* kept = new std::vector<std::vector<DecodedPicture>>;
            static std::mutex mx;
            std::lock_guard lk(mx);
            kept->push_back(std::move(held_));
            return;
        }
        for (auto& [k, u] : uploads_)
            free_upload(u);
        free_image(offscreen_);
        free_buffer(read_);
        free_buffer(staging_);
        for (Buffer& b : outgrown_)
            free_buffer(b);
        if (sampler_)
            d_.vkDestroySampler(d_.dev, sampler_, nullptr);
        for (VkPipeline p : pipe_)
            if (p)
                d_.vkDestroyPipeline(d_.dev, p, nullptr);
        if (layout_)
            d_.vkDestroyPipelineLayout(d_.dev, layout_, nullptr);
        if (pool_)
            d_.vkDestroyDescriptorPool(d_.dev, pool_, nullptr);
        if (set_layout_)
            d_.vkDestroyDescriptorSetLayout(d_.dev, set_layout_, nullptr);
        if (fence_)
            d_.vkDestroyFence(d_.dev, fence_, nullptr);
        if (cmd_pool_)
            d_.vkDestroyCommandPool(d_.dev, cmd_pool_, nullptr);
    }

    bool init(std::string* err)
    {
        auto fail = [&](const char* what, VkResult r) {
            *err = std::string(what) + ": " + vk::result_name(r);
            return false;
        };
        VkResult r;
        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pc.queueFamilyIndex = d_.family;
        if ((r = d_.vkCreateCommandPool(d_.dev, &pc, nullptr, &cmd_pool_)) != VK_SUCCESS)
            return fail("vkCreateCommandPool", r);
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = cmd_pool_;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        if ((r = d_.vkAllocateCommandBuffers(d_.dev, &ca, &cmd_)) != VK_SUCCESS)
            return fail("vkAllocateCommandBuffers", r);
        VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if ((r = d_.vkCreateFence(d_.dev, &fc, nullptr, &fence_)) != VK_SUCCESS)
            return fail("vkCreateFence", r);

        VkDescriptorSetLayoutBinding b[3]{};
        for (uint32_t i = 0; i < 3; i++) {
            b[i].binding = i;
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.bindingCount = 3;
        dl.pBindings = b;
        if ((r = d_.vkCreateDescriptorSetLayout(d_.dev, &dl, nullptr, &set_layout_)) != VK_SUCCESS)
            return fail("vkCreateDescriptorSetLayout", r);
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSetsPerFrame * 3};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kSetsPerFrame;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &ps;
        if ((r = d_.vkCreateDescriptorPool(d_.dev, &dp, nullptr, &pool_)) != VK_SUCCESS)
            return fail("vkCreateDescriptorPool", r);
        VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pr;
        if ((r = d_.vkCreatePipelineLayout(d_.dev, &pl, nullptr, &layout_)) != VK_SUCCESS)
            return fail("vkCreatePipelineLayout", r);
        VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
        sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if ((r = d_.vkCreateSampler(d_.dev, &sc, nullptr, &sampler_)) != VK_SUCCESS)
            return fail("vkCreateSampler", r);
        return make_pipelines(err);
    }

    VkCommandBuffer begin() override
    {
        finish();
        if (stuck_)
            return VK_NULL_HANDLE;
        held_.clear();
        staging_rewind();
        if (d_.vkResetFences(d_.dev, 1, &fence_) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        d_.vkResetDescriptorPool(d_.dev, pool_, 0);
        d_.vkResetCommandBuffer(cmd_, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (d_.vkBeginCommandBuffer(cmd_, &bi) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        pending_ = true;
        return cmd_;
    }

    void record(VkCommandBuffer cmd, VkImage image, VkImageView view, uint32_t w, uint32_t h,
                const std::vector<Layer>& layers, const Viewport& vp, VkImageLayout final_layout) override
    {
        draws_++;
        // the pictures' images loaded first (no copies inside rendering)
        struct Ready
        {
            const Layer* layer;
            Kind kind;
            VkImageView views[3];
            uint32_t tex_w, tex_h, chroma_w, chroma_h;
            VkImageLayout layout;
        };
        std::vector<Ready> ready;
        for (const Layer& l : layers) {
            const DecodedPicture& p = l.picture;
            if (p && p.kind == DecodedPicture::Kind::Vulkan && l.src_width && l.src_height) {
                // the decoders' and the combiner's, on this device: as they are
                const auto* pic = static_cast<const vk::Picture*>(p.handle.get());
                const bool nv12 = pic->format == vk::Picture::Format::Nv12;
                Ready rd{&l, nv12 ? kNv12 : kRgb, {pic->view[0], pic->view[nv12 ? 1 : 0], pic->view[nv12 ? 1 : 0]},
                         pic->width, pic->height, (pic->width + 1) / 2, (pic->height + 1) / 2, VK_IMAGE_LAYOUT_GENERAL};
                for (int i = 0; i < pic->planes(); i++)
                    barrier(cmd, pic->image[i], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
                ready.push_back(rd);
                held_.push_back(p);
                continue;
            }
            if (!p || !p.width || !p.height || !l.src_width || !l.src_height ||
                (p.kind != DecodedPicture::Kind::I420 && p.kind != DecodedPicture::Kind::Rgb)) {
                skipped_++;
                continue;
            }
            Upload* u = upload(cmd, p);
            if (!u) {
                skipped_++;
                continue;
            }
            Ready rd{&l, u->rgb ? kRgb : kI420, {}, p.width, p.height, (p.width + 1) / 2, (p.height + 1) / 2,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            for (int i = 0; i < 3; i++)
                rd.views[i] = u->rgb ? u->plane[0].view : u->plane[i].view;
            ready.push_back(rd);
            held_.push_back(p);
        }
        barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0, 0, 0, 1}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        d_.vkCmdBeginRendering(cmd, &ri);
        const VkViewport v{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        d_.vkCmdSetViewport(cmd, 0, 1, &v);
        const VkRect2D sc{{0, 0}, {w, h}};
        d_.vkCmdSetScissor(cmd, 0, 1, &sc);
        for (const Ready& rd : ready)
            draw_layer(cmd, rd.layer, rd.kind, rd.views, rd.layout, rd.tex_w, rd.tex_h, rd.chroma_w, rd.chroma_h, w,
                       h, vp);
        d_.vkCmdEndRendering(cmd);
        const bool to_read = final_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier(cmd, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, final_layout,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                to_read ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                to_read ? VK_ACCESS_TRANSFER_READ_BIT : 0);
        evict();
    }

    bool submit(VkSemaphore wait, VkSemaphore signal) override
    {
        if (!pending_ || d_.vkEndCommandBuffer(cmd_) != VK_SUCCESS)
            return false;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = wait ? 1 : 0;
        si.pWaitSemaphores = &wait;
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_;
        si.signalSemaphoreCount = signal ? 1 : 0;
        si.pSignalSemaphores = &signal;
        VkResult r;
        {
            std::lock_guard lk(d_.queue_mx);
            r = d_.vkQueueSubmit(d_.queue, 1, &si, fence_);
        }
        pending_ = false;
        submitted_ = r == VK_SUCCESS;
        return submitted_;
    }

    bool stuck() const override { return stuck_; }

    void finish() override
    {
        if (stuck_)
            return;
        if (pending_) {
            // begun, never submitted: closed empty, the fence signalled
            d_.vkEndCommandBuffer(cmd_);
            pending_ = false;
            std::lock_guard lk(d_.queue_mx);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            d_.vkQueueSubmit(d_.queue, 1, &si, fence_);
            submitted_ = true;
        }
        if (submitted_) {
            if (d_.vkWaitForFences(d_.dev, 1, &fence_, VK_TRUE, vk::OneShot::kDeadlineNs) == VK_TIMEOUT) {
                std::fprintf(stderr, "urdpc: Vulkan: a frame not drawn in %d s (%s hangs): nothing drawn again\n",
                             static_cast<int>(vk::OneShot::kDeadlineNs / 1'000'000'000), d_.name.c_str());
                stuck_ = true;
                return;
            }
            submitted_ = false;
        }
    }

    bool draw_to_memory(uint32_t w, uint32_t h, const std::vector<Layer>& layers, const Viewport& vp,
                        std::vector<uint8_t>* bgra) override
    {
        if (!w || !h)
            return false;
        if (offscreen_.w != w || offscreen_.h != h) {
            finish();
            free_image(offscreen_);
            if (!make_image(offscreen_, w, h, format_,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
                return false;
        }
        VkCommandBuffer cmd = begin();
        if (!cmd)
            return false;
        record(cmd, offscreen_.image, offscreen_.view, w, h, layers, vp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (!record_read_back(cmd, offscreen_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w, h) ||
            !submit(VK_NULL_HANDLE, VK_NULL_HANDLE))
            return false;
        finish();
        if (stuck_)
            return false;
        const bool ok = read_back(bgra);
        free_image(offscreen_);  // as large as the window, for a rare use
        return ok;
    }

    bool record_read_back(VkCommandBuffer cmd, VkImage image, VkImageLayout layout, uint32_t w, uint32_t h) override
    {
        const VkDeviceSize size = static_cast<VkDeviceSize>(w) * h * 4;
        if (read_.size < size) {
            free_buffer(read_);
            if (!make_buffer(read_, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT))
                return false;
        }
        const bool move = layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (move)
            barrier(cmd, image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        d_.vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read_.buf, 1, &c);
        if (move)
            barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        read_w_ = w, read_h_ = h;
        return true;
    }

    bool read_back(std::vector<uint8_t>* bgra) override
    {
        if (!read_.map || !read_w_ || stuck_)
            return false;
        bgra->assign(static_cast<const uint8_t*>(read_.map),
                     static_cast<const uint8_t*>(read_.map) + static_cast<size_t>(read_w_) * read_h_ * 4);
        free_buffer(read_);
        return true;
    }

    uint64_t skipped() const override { return skipped_; }

    std::string stats_text() const override
    {
        return "images " + std::to_string(created_) + "/" + std::to_string(uploads_.size()) + " staging " +
               std::to_string((staging_.size + 1023) / 1024) + " KB";
    }

private:
    bool make_pipelines(std::string* err)
    {
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo mc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mc.codeSize = sizeof kSpv_present_vert;
        mc.pCode = kSpv_present_vert;
        VkResult r = d_.vkCreateShaderModule(d_.dev, &mc, nullptr, &vs);
        mc.codeSize = sizeof kSpv_present_frag;
        mc.pCode = kSpv_present_frag;
        if (r == VK_SUCCESS)
            r = d_.vkCreateShaderModule(d_.dev, &mc, nullptr, &fs);
        for (int kind = 0; kind < 3 && r == VK_SUCCESS; kind++) {
            const int32_t value = kind;
            VkSpecializationMapEntry me{0, 0, sizeof value};
            VkSpecializationInfo spec{1, &me, sizeof value, &value};
            VkPipelineShaderStageCreateInfo st[2]{};
            st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            st[0].module = vs;
            st[0].pName = "main";
            st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            st[1].module = fs;
            st[1].pName = "main";
            st[1].pSpecializationInfo = &spec;
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
            VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vps.viewportCount = vps.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.lineWidth = 1;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState ba{};
            ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &ba;
            const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            ds.dynamicStateCount = 2;
            ds.pDynamicStates = dyn;
            VkPipelineRenderingCreateInfo rc{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            rc.colorAttachmentCount = 1;
            rc.pColorAttachmentFormats = &format_;
            VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gp.pNext = &rc;
            gp.stageCount = 2;
            gp.pStages = st;
            gp.pVertexInputState = &vi;
            gp.pInputAssemblyState = &ia;
            gp.pViewportState = &vps;
            gp.pRasterizationState = &rs;
            gp.pMultisampleState = &ms;
            gp.pColorBlendState = &cb;
            gp.pDynamicState = &ds;
            gp.layout = layout_;
            r = d_.vkCreateGraphicsPipelines(d_.dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe_[kind]);
        }
        if (vs)
            d_.vkDestroyShaderModule(d_.dev, vs, nullptr);
        if (fs)
            d_.vkDestroyShaderModule(d_.dev, fs, nullptr);
        if (r != VK_SUCCESS) {
            *err = std::string("pipelines: ") + vk::result_name(r);
            return false;
        }
        return true;
    }

    void draw_layer(VkCommandBuffer cmd, const Layer* l, Kind kind, const VkImageView views[3], VkImageLayout layout,
                    uint32_t tex_w,
                    uint32_t tex_h, uint32_t chroma_w, uint32_t chroma_h, uint32_t w, uint32_t h, const Viewport& vp)
    {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout_;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (d_.vkAllocateDescriptorSets(d_.dev, &ai, &set) != VK_SUCCESS) {
            skipped_++;
            return;
        }
        VkDescriptorImageInfo ii[3];
        VkWriteDescriptorSet wr[3]{};
        for (uint32_t i = 0; i < 3; i++) {
            ii[i] = {sampler_, views[i], layout};
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = set;
            wr[i].dstBinding = i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[i].pImageInfo = &ii[i];
        }
        d_.vkUpdateDescriptorSets(d_.dev, 3, wr, 0, nullptr);

        const DecodedPicture& p = l->picture;
        Push c{};
        const float x0 = vp.to_drawable_x(static_cast<float>(l->x));
        const float y0 = vp.to_drawable_y(static_cast<float>(l->y));
        const float x1 = vp.to_drawable_x(static_cast<float>(l->x) + static_cast<float>(l->width));
        const float y1 = vp.to_drawable_y(static_cast<float>(l->y) + static_cast<float>(l->height));
        // Vulkan's clip space has y down
        c.dst[0] = x0 / static_cast<float>(w) * 2 - 1;
        c.dst[1] = y0 / static_cast<float>(h) * 2 - 1;
        c.dst[2] = x1 / static_cast<float>(w) * 2 - 1;
        c.dst[3] = y1 / static_cast<float>(h) * 2 - 1;
        const float tw = static_cast<float>(tex_w), th = static_cast<float>(tex_h);
        const float cw = static_cast<float>(chroma_w), chh = static_cast<float>(chroma_h);
        c.src[2] = static_cast<float>(l->src_width) / tw;
        c.src[3] = static_cast<float>(l->src_height) / th;
        c.lim[0] = (static_cast<float>(l->src_width) - 0.5f) / tw;
        c.lim[1] = (static_cast<float>(l->src_height) - 0.5f) / th;
        c.lim[2] = (static_cast<float>((l->src_width + 1) / 2) - 0.5f) / cw;
        c.lim[3] = (static_cast<float>((l->src_height + 1) / 2) - 0.5f) / chh;
        c.tex[0] = tw, c.tex[1] = th;
        c.tex[2] = filter_steepness(l->filter, (x1 - x0) / static_cast<float>(l->src_width));
        c.tex[3] = filter_steepness(l->filter, (y1 - y0) / static_cast<float>(l->src_height));
        if (kind != kRgb) {
            const YuvConvert yc = YuvConvert::make(p.bt601, p.full_range);
            std::memcpy(c.m, yc.m, sizeof c.m);
            std::memcpy(c.off, yc.offset, sizeof(float) * 3);
            // left sited: a quarter of a chroma sample to the right of where
            // the luma's coordinate falls between them
            c.off[3] = 0.25f / cw;
        }
        d_.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_[kind]);
        d_.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
        d_.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof c,
                              &c);
        d_.vkCmdDraw(cmd, 4, 1, 0, 0);
    }

    Upload* upload(VkCommandBuffer cmd, const DecodedPicture& p)
    {
        const bool rgb = p.kind == DecodedPicture::Kind::Rgb;
        const uint64_t serial = rgb ? p.rgb()->serial : p.planar()->serial;
        const auto key = std::make_tuple(p.surface, p.width, p.height, rgb);
        auto it = uploads_.find(key);
        if (it == uploads_.end()) {
            Upload u;
            u.w = p.width, u.h = p.height, u.rgb = rgb;
            const uint32_t cw = (p.width + 1) / 2, ch = (p.height + 1) / 2;
            bool ok = true;
            if (rgb) {
                ok = make_image(u.plane[0], p.width, p.height, VK_FORMAT_B8G8R8A8_UNORM,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            } else {
                for (int i = 0; i < 3 && ok; i++)
                    ok = make_image(u.plane[i], i ? cw : p.width, i ? ch : p.height, VK_FORMAT_R8_UNORM,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            }
            if (!ok) {
                free_upload(u);
                return nullptr;
            }
            created_++;
            it = uploads_.emplace(key, u).first;
        }
        Upload& u = it->second;
        u.used = draws_;
        if (u.serial == serial)
            return &u;  // presented again: loaded already
        // into the staging buffer, planes packed; then copied into the images
        const int planes = rgb ? 1 : 3;
        VkDeviceSize total = 0;
        for (int i = 0; i < planes; i++)
            total += VkDeviceSize{u.plane[i].w} * u.plane[i].h * (rgb ? 4 : 1);
        VkDeviceSize start = 0;
        if (!staging_take(total, &start))
            return nullptr;
        uint8_t* dst = static_cast<uint8_t*>(staging_.map) + start;
        VkDeviceSize offset[3] = {};
        for (int i = 0; i < planes; i++) {
            const uint8_t* src = rgb ? p.rgb()->data : p.planar()->plane[i];
            const size_t stride = static_cast<size_t>(rgb ? p.rgb()->stride : p.planar()->stride[i]);
            const size_t rows = u.plane[i].h;
            const size_t bytes = rgb ? static_cast<size_t>(p.width) * 4 : u.plane[i].w;
            offset[i] = static_cast<VkDeviceSize>(dst - static_cast<uint8_t*>(staging_.map));
            for (size_t r = 0; r < rows; r++, dst += bytes)
                std::memcpy(dst, src + r * stride, bytes);
        }
        for (int i = 0; i < planes; i++) {
            barrier(cmd, u.plane[i].image,
                    u.loaded_once ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy c{};
            c.bufferOffset = offset[i];
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {u.plane[i].w, u.plane[i].h, 1};
            d_.vkCmdCopyBufferToImage(cmd, staging_.buf, u.plane[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                      &c);
            barrier(cmd, u.plane[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        u.loaded_once = true;
        u.serial = serial;
        return &u;
    }

    void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                 VkPipelineStageFlags src_stage, VkAccessFlags src_access, VkPipelineStageFlags dst_stage,
                 VkAccessFlags dst_access)
    {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = src_access;
        b.dstAccessMask = dst_access;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d_.vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    bool make_image(Image& im, uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage)
    {
        VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = format;
        ic.extent = {w, h, 1};
        ic.mipLevels = 1;
        ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = usage;
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (d_.vkCreateImage(d_.dev, &ic, nullptr, &im.image) != VK_SUCCESS)
            return false;
        VkMemoryRequirements mr{};
        d_.vkGetImageMemoryRequirements(d_.dev, im.image, &mr);
        const int type = d_.memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ma.allocationSize = mr.size;
        ma.memoryTypeIndex = static_cast<uint32_t>(type < 0 ? d_.memory_type(mr.memoryTypeBits, 0) : type);
        if (d_.vkAllocateMemory(d_.dev, &ma, nullptr, &im.mem) != VK_SUCCESS ||
            d_.vkBindImageMemory(d_.dev, im.image, im.mem, 0) != VK_SUCCESS) {
            free_image(im);
            return false;
        }
        VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vc.image = im.image;
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = format;
        vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (d_.vkCreateImageView(d_.dev, &vc, nullptr, &im.view) != VK_SUCCESS) {
            free_image(im);
            return false;
        }
        im.w = w, im.h = h;
        return true;
    }

    void free_image(Image& im)
    {
        if (im.view)
            d_.vkDestroyImageView(d_.dev, im.view, nullptr);
        if (im.image)
            d_.vkDestroyImage(d_.dev, im.image, nullptr);
        if (im.mem)
            d_.vkFreeMemory(d_.dev, im.mem, nullptr);
        im = {};
    }

    bool make_buffer(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage)
    {
        VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bc.size = size;
        bc.usage = usage;
        if (d_.vkCreateBuffer(d_.dev, &bc, nullptr, &b.buf) != VK_SUCCESS)
            return false;
        VkMemoryRequirements mr{};
        d_.vkGetBufferMemoryRequirements(d_.dev, b.buf, &mr);
        // coherent, and cached where the copy goes back to the CPU
        const VkMemoryPropertyFlags base = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        int type = (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)
                       ? d_.memory_type(mr.memoryTypeBits, base | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                       : -1;
        if (type < 0)
            type = d_.memory_type(mr.memoryTypeBits, base);
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ma.allocationSize = mr.size;
        ma.memoryTypeIndex = static_cast<uint32_t>(type);
        if (type < 0 || d_.vkAllocateMemory(d_.dev, &ma, nullptr, &b.mem) != VK_SUCCESS ||
            d_.vkBindBufferMemory(d_.dev, b.buf, b.mem, 0) != VK_SUCCESS ||
            d_.vkMapMemory(d_.dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map) != VK_SUCCESS) {
            free_buffer(b);
            return false;
        }
        b.size = size;
        return true;
    }

    void free_buffer(Buffer& b)
    {
        if (b.map)
            d_.vkUnmapMemory(d_.dev, b.mem);
        if (b.buf)
            d_.vkDestroyBuffer(d_.dev, b.buf, nullptr);
        if (b.mem)
            d_.vkFreeMemory(d_.dev, b.mem, nullptr);
        b = {};
    }

    void free_upload(Upload& u)
    {
        for (Image& im : u.plane)
            free_image(im);
    }

    // `size` bytes of the staging buffer for this frame, at *at. One buffer for
    // all pictures: what the frame before put there has been read (begin()
    // waited for its fence). One that is too small is replaced by one for all
    // the frame has asked for so far, and goes once the frame is done.
    bool staging_take(VkDeviceSize size, VkDeviceSize* at)
    {
        constexpr VkDeviceSize kAlign = 256;
        const VkDeviceSize need = (size + kAlign - 1) / kAlign * kAlign;
        frame_bytes_ += need;
        if (staging_used_ + need > staging_.size) {
            Buffer b;
            if (!make_buffer(b, frame_bytes_, VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
                return false;
            if (staging_.buf)
                outgrown_.push_back(staging_);
            staging_ = b;
            staging_used_ = 0;
        }
        *at = staging_used_;
        staging_used_ += need;
        return true;
    }

    // a new frame, the one before is done. A buffer more than twice what the
    // last frames needed goes (the picture got smaller, or the decoder's are
    // on the GPU now)
    void staging_rewind()
    {
        for (Buffer& b : outgrown_)
            free_buffer(b);
        outgrown_.clear();
        recent_bytes_ = std::max(recent_bytes_, frame_bytes_);
        if (++recent_frames_ >= kIdleDraws) {
            if (staging_.size > 2 * recent_bytes_)
                free_buffer(staging_);
            recent_bytes_ = 0;
            recent_frames_ = 0;
        }
        staging_used_ = 0;
        frame_bytes_ = 0;
    }

    // images unused for a while go (after the frame using them last is done:
    // the caller waited in begin())
    void evict()
    {
        for (auto it = uploads_.begin(); it != uploads_.end();) {
            if (draws_ - it->second.used > kIdleDraws) {
                free_upload(it->second);
                it = uploads_.erase(it);
            } else {
                ++it;
            }
        }
    }

    const vk::Device& d_;
    VkFormat format_;
    VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    bool pending_ = false;    // begun, not submitted
    bool submitted_ = false;  // the fence to wait for
    std::atomic<bool> stuck_{false};  // read by the presenter from any thread
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_[3] = {};
    VkSampler sampler_ = VK_NULL_HANDLE;
    std::map<std::tuple<uint64_t, uint32_t, uint32_t, bool>, Upload> uploads_;
    std::vector<DecodedPicture> held_;
    Image offscreen_;
    Buffer staging_;                // where pictures in memory are loaded from
    std::vector<Buffer> outgrown_;  // replaced during this frame, which still reads them
    VkDeviceSize staging_used_ = 0;
    VkDeviceSize frame_bytes_ = 0;   // asked for by this frame
    VkDeviceSize recent_bytes_ = 0;  // the most a frame asked for lately
    uint64_t recent_frames_ = 0;
    Buffer read_;
    uint32_t read_w_ = 0, read_h_ = 0;
    uint64_t draws_ = 0;
    uint64_t skipped_ = 0;
    uint64_t created_ = 0;
};

}  // namespace

std::unique_ptr<VulkanDraw> VulkanDraw::make(const vk::Device& dev, VkFormat format, std::string* err)
{
    auto d = std::make_unique<Draw>(dev, format);
    if (!d->init(err))
        return nullptr;
    return d;
}

}  // namespace urdpc
