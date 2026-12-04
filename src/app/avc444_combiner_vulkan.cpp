// SPDX-License-Identifier: GPL-3.0-or-later
// The AVC444 combiner on Linux: what the Direct3D 11 pixel shader does
// (avc444_combiner_d3d11.cpp) in a Vulkan fragment shader
// (shaders/avc444.frag) on the presenter's device (vulkan_pictures.h). It
// reads the hardware decoders' NV12 pictures (Kind::Vulkan) and draws into a
// B8G8R8A8 picture from a pool, which the Vulkan presenter draws: the views
// never leave the GPU. The pass is waited for (a fraction of a millisecond)
// before its picture is handed over, as the decoders' copies are.
//
// Views in memory (the software decoder's, or the hardware ones' while SDL's
// renderer presents) go to the CPU combiner, which this one holds as well;
// so do the views when the pass cannot be made (no device yet: the
// presenter's is made by the presenter).
// URDPC_NO_VULKAN_COMBINER: the CPU one alone (A/B).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#include "app/avc444_combiner.h"
#include "app/vulkan_pictures.h"
#include "app/vulkan_shaders.h"
#include "present/yuv_convert.h"

namespace urdpc {

namespace {

// shaders/avc444.frag's push constants
struct Params
{
    float m[3][4];
    float off[4];
    uint32_t v2, layout_width, filter, mask_cols, mask_rows, aw, ah, pad;
};
static_assert(sizeof(Params) == 96);

constexpr size_t kSizes = 8;  // output pools kept (a desktop's bands come in turns)

class VulkanCombiner final : public Avc444Combiner
{
public:
    explicit VulkanCombiner(std::unique_ptr<Avc444Combiner> cpu) : cpu_(std::move(cpu)) {}

    ~VulkanCombiner() override
    {
        if (!d_)
            return;
        pools_.clear();
        shot_.reset();
        if (mask_.map)
            d_->vkUnmapMemory(d_->dev, mask_.mem);
        if (mask_.buf)
            d_->vkDestroyBuffer(d_->dev, mask_.buf, nullptr);
        if (mask_.mem)
            d_->vkFreeMemory(d_->dev, mask_.mem, nullptr);
        if (pipe_)
            d_->vkDestroyPipeline(d_->dev, pipe_, nullptr);
        if (layout_)
            d_->vkDestroyPipelineLayout(d_->dev, layout_, nullptr);
        if (pool_)
            d_->vkDestroyDescriptorPool(d_->dev, pool_, nullptr);
        if (set_layout_)
            d_->vkDestroyDescriptorSetLayout(d_->dev, set_layout_, nullptr);
        if (sampler_)
            d_->vkDestroySampler(d_->dev, sampler_, nullptr);
    }

    std::string name() const override
    {
        return "Vulkan" + (d_ ? ", " + d_->name : std::string()) + " (views in memory: " + cpu_->name() + ")";
    }

    DecodedPicture combine(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                           uint32_t layout_width, const ChromaMask& mask, bool reverse_filter,
                           std::string* err) override
    {
        const auto nv12 = [](const DecodedPicture& p) {
            return p.kind == DecodedPicture::Kind::Vulkan &&
                   static_cast<const vk::Picture*>(p.handle.get())->format == vk::Picture::Format::Nv12;
        };
        if (!nv12(main) || !nv12(aux) || broken_)
            return cpu_->combine(main, aux, v, layout_width, mask, reverse_filter, err);
        const uint32_t w = main.width, h = main.height;
        if (w == 0 || h == 0 || (w & 1) || (h & 1)) {
            *err = "view size " + std::to_string(w) + "x" + std::to_string(h);
            return {};
        }
        if (!d_ && !init(err)) {
            std::fprintf(stderr, "urdpc: AVC444 on the GPU: %s; on the CPU\n", err->c_str());
            broken_ = true;
            return cpu_->combine(main, aux, v, layout_width, mask, reverse_filter, err);
        }
        const auto* pm = static_cast<const vk::Picture*>(main.handle.get());
        const auto* pa = static_cast<const vk::Picture*>(aux.handle.get());
        std::shared_ptr<vk::Picture> out = pool(w, h).take(w, h);
        if (!out || !upload_mask(mask)) {
            *err = "no Vulkan picture for an AVC444 picture";
            return {};
        }
        Params p{};
        const YuvConvert c = YuvConvert::make(main.bt601, main.full_range);
        std::memcpy(p.m, c.m, sizeof p.m);
        std::memcpy(p.off, c.offset, sizeof p.off);
        p.v2 = v == Avc444Version::V2;
        p.layout_width = layout_width;
        p.filter = reverse_filter;
        p.mask_cols = mask.cols;
        p.mask_rows = mask.rows;
        p.aw = aux.width;
        p.ah = aux.height;
        // the set: the views' planes and the mask (the pass is waited for:
        // one set, rewritten each time)
        d_->vkResetDescriptorPool(d_->dev, pool_, 0);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout_;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (d_->vkAllocateDescriptorSets(d_->dev, &ai, &set) != VK_SUCCESS) {
            *err = "no AVC444 descriptor set";
            return {};
        }
        const VkImageView views[4] = {pm->view[0], pm->view[1], pa->view[0], pa->view[1]};
        VkDescriptorImageInfo ii[4];
        VkWriteDescriptorSet wr[5]{};
        for (int i = 0; i < 4; i++) {
            ii[i] = {sampler_, views[i], VK_IMAGE_LAYOUT_GENERAL};
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = set;
            wr[i].dstBinding = static_cast<uint32_t>(i);
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[i].pImageInfo = &ii[i];
        }
        const VkDescriptorBufferInfo bi{mask_.buf, 0, VK_WHOLE_SIZE};
        wr[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[4].dstSet = set;
        wr[4].dstBinding = 4;
        wr[4].descriptorCount = 1;
        wr[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr[4].pBufferInfo = &bi;
        d_->vkUpdateDescriptorSets(d_->dev, 5, wr, 0, nullptr);
        const bool ok = shot_->run([&](VkCommandBuffer cmd) {
            // the views' writers (copies) done; the output's last readers too
            for (const vk::Picture* in : {pm, pa})
                for (int i = 0; i < 2; i++)
                    vk::image_barrier(*d_, cmd, in->image[i], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            vk::image_barrier(*d_, cmd, out->image[0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                              VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = out->view[0];
            ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {w, h}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &ca;
            d_->vkCmdBeginRendering(cmd, &ri);
            d_->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_);
            const VkViewport vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
            const VkRect2D sc{{0, 0}, {w, h}};
            d_->vkCmdSetViewport(cmd, 0, 1, &vp);
            d_->vkCmdSetScissor(cmd, 0, 1, &sc);
            d_->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
            d_->vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
            d_->vkCmdDraw(cmd, 3, 1, 0, 0);
            d_->vkCmdEndRendering(cmd);
        });
        if (!ok) {
            *err = "the AVC444 pass failed";
            return {};
        }
        // not the main view's surface (the presenter's uploads are keyed by it)
        return vk::decoded(std::move(out), w, h, main.surface ^ (uint64_t{1} << 62), true, false);
    }

private:
    struct Buffer
    {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* map = nullptr;
        VkDeviceSize size = 0;
    };

    bool init(std::string* err)
    {
        const vk::Device* d = vk::device_if_made();
        if (!d) {
            *err = "no Vulkan device";
            return false;
        }
        d_ = d;
        shot_ = std::make_unique<vk::OneShot>(*d_);
        VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkDescriptorSetLayoutBinding b[5]{};
        for (uint32_t i = 0; i < 5; i++) {
            b[i].binding = i;
            b[i].descriptorType =
                i < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo lc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lc.bindingCount = 5;
        lc.pBindings = b;
        const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4},
                                               {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
        VkDescriptorPoolCreateInfo pc{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pc.maxSets = 1;
        pc.poolSizeCount = 2;
        pc.pPoolSizes = sizes;
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Params)};
        VkPipelineLayoutCreateInfo plc{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plc.setLayoutCount = 1;
        plc.pSetLayouts = &set_layout_;
        plc.pushConstantRangeCount = 1;
        plc.pPushConstantRanges = &range;
        if (d_->vkCreateSampler(d_->dev, &sc, nullptr, &sampler_) != VK_SUCCESS ||
            d_->vkCreateDescriptorSetLayout(d_->dev, &lc, nullptr, &set_layout_) != VK_SUCCESS ||
            d_->vkCreateDescriptorPool(d_->dev, &pc, nullptr, &pool_) != VK_SUCCESS ||
            d_->vkCreatePipelineLayout(d_->dev, &plc, nullptr, &layout_) != VK_SUCCESS) {
            *err = "AVC444 pipeline objects not made";
            return false;
        }
        return make_pipeline(err);
    }

    bool make_pipeline(std::string* err)
    {
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo mc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mc.codeSize = sizeof kSpv_avc444_vert;
        mc.pCode = kSpv_avc444_vert;
        VkResult r = d_->vkCreateShaderModule(d_->dev, &mc, nullptr, &vs);
        mc.codeSize = sizeof kSpv_avc444_frag;
        mc.pCode = kSpv_avc444_frag;
        if (r == VK_SUCCESS)
            r = d_->vkCreateShaderModule(d_->dev, &mc, nullptr, &fs);
        if (r == VK_SUCCESS) {
            VkPipelineShaderStageCreateInfo st[2]{};
            st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            st[0].module = vs;
            st[0].pName = "main";
            st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            st[1].module = fs;
            st[1].pName = "main";
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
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
            const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
            VkPipelineRenderingCreateInfo rc{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            rc.colorAttachmentCount = 1;
            rc.pColorAttachmentFormats = &format;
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
            r = d_->vkCreateGraphicsPipelines(d_->dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe_);
        }
        if (vs)
            d_->vkDestroyShaderModule(d_->dev, vs, nullptr);
        if (fs)
            d_->vkDestroyShaderModule(d_->dev, fs, nullptr);
        if (r != VK_SUCCESS) {
            *err = std::string("AVC444 pipeline: ") + vk::result_name(r);
            return false;
        }
        return true;
    }

    vk::PicturePool& pool(uint32_t w, uint32_t h)
    {
        const uint64_t key = uint64_t{w} << 32 | h;
        auto it = pools_.find(key);
        if (it == pools_.end()) {
            if (pools_.size() >= kSizes)
                pools_.clear();  // sizes of an older desktop
            it = pools_.emplace(key, std::make_shared<vk::PicturePool>(*d_, vk::Picture::Format::Bgra, false)).first;
        }
        return *it->second;
    }

    // the mask, a word per block, in a buffer the shader reads
    bool upload_mask(const ChromaMask& mask)
    {
        const VkDeviceSize need = std::max<VkDeviceSize>(4, VkDeviceSize{4} * mask.cols * mask.rows);
        if (mask_.size < need) {
            if (mask_.map)
                d_->vkUnmapMemory(d_->dev, mask_.mem);
            if (mask_.buf)
                d_->vkDestroyBuffer(d_->dev, mask_.buf, nullptr);
            if (mask_.mem)
                d_->vkFreeMemory(d_->dev, mask_.mem, nullptr);
            mask_ = {};
            VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bc.size = need;
            bc.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            if (d_->vkCreateBuffer(d_->dev, &bc, nullptr, &mask_.buf) != VK_SUCCESS) {
                mask_.buf = VK_NULL_HANDLE;
                return false;
            }
            VkMemoryRequirements mr{};
            d_->vkGetBufferMemoryRequirements(d_->dev, mask_.buf, &mr);
            const int type = d_->memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ma.allocationSize = mr.size;
            ma.memoryTypeIndex = static_cast<uint32_t>(type);
            if (type < 0 || d_->vkAllocateMemory(d_->dev, &ma, nullptr, &mask_.mem) != VK_SUCCESS ||
                d_->vkBindBufferMemory(d_->dev, mask_.buf, mask_.mem, 0) != VK_SUCCESS ||
                d_->vkMapMemory(d_->dev, mask_.mem, 0, VK_WHOLE_SIZE, 0, &mask_.map) != VK_SUCCESS) {
                mask_.map = nullptr;
                return false;
            }
            mask_.size = need;
        }
        auto* words = static_cast<uint32_t*>(mask_.map);
        for (size_t i = 0; i < mask.fresh.size(); i++)
            words[i] = mask.fresh[i];
        return true;
    }

    std::unique_ptr<Avc444Combiner> cpu_;
    const vk::Device* d_ = nullptr;
    bool broken_ = false;  // the pass cannot be made: the CPU one
    std::unique_ptr<vk::OneShot> shot_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    Buffer mask_;
    std::map<uint64_t, std::shared_ptr<vk::PicturePool>> pools_;
};

}  // namespace

std::unique_ptr<Avc444Combiner> make_avc444_combiner(std::string*)
{
    auto cpu = make_cpu_avc444_combiner();
    if (std::getenv("URDPC_NO_VULKAN_COMBINER"))  // A/B: the CPU one
        return cpu;
    // pictures on the GPU come only from the presenter's device: until one
    // comes, and where none does, this is the CPU one
    return std::make_unique<VulkanCombiner>(std::move(cpu));
}

// both: views on the GPU and in memory (avc444_combiner_on_gpu: false, the
// software decoder's pictures are taken as they are)
bool avc444_combiner_available()
{
    return true;
}

bool avc444_combiner_on_gpu()
{
    return false;
}

}  // namespace urdpc
