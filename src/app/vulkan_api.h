// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan for the Linux presenter: the loader (libvulkan.so.1) opened at run
// time, nothing linked, so urdpc runs where there is no Vulkan (SDL's
// renderer presents there). The headers are SDL's copy of Khronos'.
//
// One instance and one device per process, made on first use and kept:
// the presenter, its offscreen draws (snapshots, tests) and, later, the
// decoders' interop share them.
#pragma once

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "app/vulkan_present_timing.h"

#include <mutex>
#include <string>
#include <vector>

namespace urdpc::vk {

// the functions used, loaded per instance or device
#define URDPC_VK_INSTANCE_FNS(X)                    \
    X(vkDestroyInstance)                            \
    X(vkEnumeratePhysicalDevices)                   \
    X(vkGetPhysicalDeviceProperties)                \
    X(vkGetPhysicalDeviceQueueFamilyProperties)     \
    X(vkGetPhysicalDeviceMemoryProperties)          \
    X(vkGetPhysicalDeviceFormatProperties)          \
    X(vkEnumerateDeviceExtensionProperties)         \
    X(vkCreateDevice)                               \
    X(vkGetDeviceProcAddr)                          \
    X(vkGetPhysicalDeviceProperties2)               \
    X(vkGetPhysicalDeviceFormatProperties2)         \
    X(vkGetPhysicalDeviceImageFormatProperties2)

// VK_KHR_surface's: only where the instance has it (a window)
#define URDPC_VK_SURFACE_FNS(X)                     \
    X(vkDestroySurfaceKHR)                          \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)         \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)    \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR)         \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)

#define URDPC_VK_DEVICE_FNS(X)          \
    X(vkDestroyDevice)                  \
    X(vkGetDeviceQueue)                 \
    X(vkDeviceWaitIdle)                 \
    X(vkQueueSubmit)                    \
    X(vkQueueWaitIdle)                  \
    X(vkCreateCommandPool)              \
    X(vkDestroyCommandPool)             \
    X(vkAllocateCommandBuffers)         \
    X(vkFreeCommandBuffers)             \
    X(vkBeginCommandBuffer)             \
    X(vkEndCommandBuffer)               \
    X(vkResetCommandBuffer)             \
    X(vkCreateFence)                    \
    X(vkDestroyFence)                   \
    X(vkWaitForFences)                  \
    X(vkCreateEvent)                    \
    X(vkDestroyEvent)                   \
    X(vkSetEvent)                       \
    X(vkCmdWaitEvents)                  \
    X(vkResetFences)                    \
    X(vkGetFenceStatus)                 \
    X(vkCreateSemaphore)                \
    X(vkDestroySemaphore)               \
    X(vkAllocateMemory)                 \
    X(vkFreeMemory)                     \
    X(vkMapMemory)                      \
    X(vkUnmapMemory)                    \
    X(vkCreateBuffer)                   \
    X(vkDestroyBuffer)                  \
    X(vkGetBufferMemoryRequirements)    \
    X(vkBindBufferMemory)               \
    X(vkCreateImage)                    \
    X(vkDestroyImage)                   \
    X(vkGetImageMemoryRequirements)     \
    X(vkBindImageMemory)                \
    X(vkCreateImageView)                \
    X(vkDestroyImageView)               \
    X(vkCreateSampler)                  \
    X(vkDestroySampler)                 \
    X(vkCreateShaderModule)             \
    X(vkDestroyShaderModule)            \
    X(vkCreateDescriptorSetLayout)      \
    X(vkDestroyDescriptorSetLayout)     \
    X(vkCreateDescriptorPool)           \
    X(vkDestroyDescriptorPool)          \
    X(vkResetDescriptorPool)            \
    X(vkAllocateDescriptorSets)         \
    X(vkUpdateDescriptorSets)           \
    X(vkCreatePipelineLayout)           \
    X(vkDestroyPipelineLayout)          \
    X(vkCreateGraphicsPipelines)        \
    X(vkDestroyPipeline)                \
    X(vkCmdPipelineBarrier)             \
    X(vkCmdCopyBufferToImage)           \
    X(vkCmdCopyImageToBuffer)           \
    X(vkCmdBeginRendering)              \
    X(vkCmdEndRendering)                \
    X(vkCmdBindPipeline)                \
    X(vkCmdBindDescriptorSets)          \
    X(vkCmdPushConstants)               \
    X(vkCmdSetViewport)                 \
    X(vkCmdSetScissor)                  \
    X(vkCmdDraw)                        \
    X(vkCmdClearColorImage)             \
    X(vkCmdCopyImage)                   \
    X(vkCmdDispatch)                    \
    X(vkCreateComputePipelines)         \
    X(vkGetImageSubresourceLayout)

// external memory: VK_KHR_external_memory_fd (CUDA's interop), loaded where enabled
#define URDPC_VK_EXTERNAL_FNS(X) \
    X(vkGetMemoryFdKHR)          \
    X(vkGetMemoryFdPropertiesKHR)

#define URDPC_VK_SWAPCHAIN_FNS(X) \
    X(vkCreateSwapchainKHR)       \
    X(vkDestroySwapchainKHR)      \
    X(vkGetSwapchainImagesKHR)    \
    X(vkAcquireNextImageKHR)      \
    X(vkQueuePresentKHR)

#define URDPC_VK_DECLARE(n) PFN_##n n = nullptr;

struct Device
{
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t family = 0;  // graphics (and, for a window, present) queue family
    VkQueue queue = VK_NULL_HANDLE;
    std::string name;  // the GPU's
    bool software = false;      // a CPU device (llvmpipe)
    bool swapchain = false;     // VK_KHR_swapchain
    bool present_wait = false;  // VK_KHR_present_id + VK_KHR_present_wait
    // VK_EXT_present_timing (with present_wait and the instance's
    // VK_KHR_get_surface_capabilities2): the presents' stage times
    bool present_timing = false;
    // VK_KHR_calibrated_timestamps: a present stage's own clock against CLOCK_MONOTONIC
    bool calibrated = false;
    // memory shared with other APIs: opaque file descriptors (CUDA), and
    // DMA-BUFs with their layout (VA-API's surfaces; VK_EXT_external_memory_dma_buf,
    // VK_EXT_image_drm_format_modifier, VK_EXT_queue_family_foreign)
    bool external_fd = false;
    bool dma_buf = false;
    uint8_t uuid[VK_UUID_SIZE] = {};  // the GPU's (CUDA's cuDeviceGetUuid matches it)
    // the GPU's render node (VK_EXT_physical_device_drm): a VA-API device on
    // the same node shares memory with it; 0/0 where not known
    bool has_render_node = false;
    int64_t render_major = 0, render_minor = 0;
    VkPhysicalDeviceMemoryProperties mem{};

    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    URDPC_VK_INSTANCE_FNS(URDPC_VK_DECLARE)
    URDPC_VK_SURFACE_FNS(URDPC_VK_DECLARE)
    URDPC_VK_DEVICE_FNS(URDPC_VK_DECLARE)
    URDPC_VK_SWAPCHAIN_FNS(URDPC_VK_DECLARE)
    URDPC_VK_EXTERNAL_FNS(URDPC_VK_DECLARE)
    PFN_vkWaitForPresentKHR vkWaitForPresentKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR vkGetPhysicalDeviceSurfaceCapabilities2KHR = nullptr;
    PFN_vkSetSwapchainPresentTimingQueueSizeEXT vkSetSwapchainPresentTimingQueueSizeEXT = nullptr;  // present_timing
    PFN_vkGetSwapchainTimingPropertiesEXT vkGetSwapchainTimingPropertiesEXT = nullptr;
    PFN_vkGetSwapchainTimeDomainPropertiesEXT vkGetSwapchainTimeDomainPropertiesEXT = nullptr;
    PFN_vkGetPastPresentationTimingEXT vkGetPastPresentationTimingEXT = nullptr;
    PFN_vkGetCalibratedTimestampsKHR vkGetCalibratedTimestampsKHR = nullptr;  // calibrated
    PFN_vkGetImageDrmFormatModifierPropertiesEXT vkGetImageDrmFormatModifierPropertiesEXT = nullptr;  // dma_buf

    // the queue is shared by threads (the presenting one, later the
    // decoders'): submits and presents under this lock
    mutable std::mutex queue_mx;
    // the decoders' and the combiner's work (vulkan_pictures.h's OneShot):
    // a second queue of the family where it has one, so that it never waits
    // behind a present (vkQueuePresentKHR blocks for up to a refresh, more
    // where the X server is not the GPU's), else the presenter's queue.
    // URDPC_AB_ONE_VK_QUEUE=1: the one queue (A/B).
    bool separate_work = false;
    VkQueue work_queue = VK_NULL_HANDLE;
    mutable std::mutex work_queue_mx_own;
    std::mutex& work_queue_mx() const { return separate_work ? work_queue_mx_own : queue_mx; }

    // a memory type index with these properties among `bits`; -1: none
    int memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
};

// The process's instance, made on the first call (VK_NULL_HANDLE and *err
// where there is no Vulkan 1.3 loader). `surface_exts`: the instance
// extensions a window surface needs (SDL_Vulkan_GetInstanceExtensions); the
// first call decides them: the presenter's window asks first, offscreen
// users pass none.
VkInstance instance(const std::vector<const char*>& surface_exts, std::string* err);
PFN_vkGetInstanceProcAddr instance_proc_addr();

// The process's device on that instance, made on the first call: a Vulkan
// 1.3 GPU whose queue family draws and, if `surface` is given, presents to
// it (discrete GPUs first). Null and *err where there is none.
// URDPC_VK_DEVICE=<part of a GPU's name> picks the GPU (A/B; tests).
const Device* device(VkSurfaceKHR surface, std::string* err);

// The process's device if one was made, else null (never makes one: a
// decoder asks whether the presenter's device can take its pictures).
const Device* device_if_made();

// "VK_ERROR_..." for the log
const char* result_name(VkResult r);

}  // namespace urdpc::vk
