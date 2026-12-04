// SPDX-License-Identifier: GPL-3.0-or-later
// VK_EXT_present_timing (revision 3) where the Vulkan headers in use (SDL's)
// predate it: its types as the Khronos registry defines them.
#pragma once

#include <vulkan/vulkan_core.h>

#ifndef VK_EXT_present_timing
#define VK_EXT_present_timing 1
#define VK_EXT_PRESENT_TIMING_EXTENSION_NAME "VK_EXT_present_timing"

constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT =
    static_cast<VkStructureType>(1000208000);
constexpr VkStructureType VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT = static_cast<VkStructureType>(1000208001);
constexpr VkStructureType VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT =
    static_cast<VkStructureType>(1000208002);
constexpr VkStructureType VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT = static_cast<VkStructureType>(1000208003);
constexpr VkStructureType VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT = static_cast<VkStructureType>(1000208004);
constexpr VkStructureType VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT =
    static_cast<VkStructureType>(1000208005);
constexpr VkStructureType VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT =
    static_cast<VkStructureType>(1000208006);
constexpr VkStructureType VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT = static_cast<VkStructureType>(1000208007);
constexpr VkStructureType VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT =
    static_cast<VkStructureType>(1000208008);
constexpr VkStructureType VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT =
    static_cast<VkStructureType>(1000208009);
constexpr VkTimeDomainKHR VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT = static_cast<VkTimeDomainKHR>(1000208000);
constexpr VkResult VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT = static_cast<VkResult>(-1000208000);
constexpr VkSwapchainCreateFlagBitsKHR VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT =
    static_cast<VkSwapchainCreateFlagBitsKHR>(0x00000200);

typedef VkFlags VkPresentStageFlagsEXT;
constexpr VkPresentStageFlagsEXT VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT = 0x1;
constexpr VkPresentStageFlagsEXT VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT = 0x2;
constexpr VkPresentStageFlagsEXT VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT = 0x4;
constexpr VkPresentStageFlagsEXT VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT = 0x8;
typedef VkFlags VkPastPresentationTimingFlagsEXT;
typedef VkFlags VkPresentTimingInfoFlagsEXT;

typedef struct VkPhysicalDevicePresentTimingFeaturesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 presentTiming;
    VkBool32 presentAtAbsoluteTime;
    VkBool32 presentAtRelativeTime;
} VkPhysicalDevicePresentTimingFeaturesEXT;

typedef struct VkPresentTimingSurfaceCapabilitiesEXT {
    VkStructureType sType;
    void* pNext;
    VkBool32 presentTimingSupported;
    VkBool32 presentAtAbsoluteTimeSupported;
    VkBool32 presentAtRelativeTimeSupported;
    VkPresentStageFlagsEXT presentStageQueries;
} VkPresentTimingSurfaceCapabilitiesEXT;

typedef struct VkSwapchainCalibratedTimestampInfoEXT {
    VkStructureType sType;
    const void* pNext;
    VkSwapchainKHR swapchain;
    VkPresentStageFlagsEXT presentStage;
    uint64_t timeDomainId;
} VkSwapchainCalibratedTimestampInfoEXT;

typedef struct VkSwapchainTimingPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    uint64_t refreshDuration;
    uint64_t refreshInterval;
} VkSwapchainTimingPropertiesEXT;

typedef struct VkSwapchainTimeDomainPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    uint32_t timeDomainCount;
    VkTimeDomainKHR* pTimeDomains;
    uint64_t* pTimeDomainIds;
} VkSwapchainTimeDomainPropertiesEXT;

typedef struct VkPastPresentationTimingInfoEXT {
    VkStructureType sType;
    const void* pNext;
    VkPastPresentationTimingFlagsEXT flags;
    VkSwapchainKHR swapchain;
} VkPastPresentationTimingInfoEXT;

typedef struct VkPresentStageTimeEXT {
    VkPresentStageFlagsEXT stage;
    uint64_t time;
} VkPresentStageTimeEXT;

typedef struct VkPastPresentationTimingEXT {
    VkStructureType sType;
    void* pNext;
    uint64_t presentId;
    uint64_t targetTime;
    uint32_t presentStageCount;
    VkPresentStageTimeEXT* pPresentStages;
    VkTimeDomainKHR timeDomain;
    uint64_t timeDomainId;
    VkBool32 reportComplete;
} VkPastPresentationTimingEXT;

typedef struct VkPastPresentationTimingPropertiesEXT {
    VkStructureType sType;
    void* pNext;
    uint64_t timingPropertiesCounter;
    uint64_t timeDomainsCounter;
    uint32_t presentationTimingCount;
    VkPastPresentationTimingEXT* pPresentationTimings;
} VkPastPresentationTimingPropertiesEXT;

typedef struct VkPresentTimingInfoEXT {
    VkStructureType sType;
    const void* pNext;
    VkPresentTimingInfoFlagsEXT flags;
    uint64_t targetTime;
    uint64_t timeDomainId;
    VkPresentStageFlagsEXT presentStageQueries;
    VkPresentStageFlagsEXT targetTimeDomainPresentStage;
} VkPresentTimingInfoEXT;

typedef struct VkPresentTimingsInfoEXT {
    VkStructureType sType;
    const void* pNext;
    uint32_t swapchainCount;
    const VkPresentTimingInfoEXT* pTimingInfos;
} VkPresentTimingsInfoEXT;

typedef VkResult(VKAPI_PTR* PFN_vkSetSwapchainPresentTimingQueueSizeEXT)(VkDevice, VkSwapchainKHR, uint32_t);
typedef VkResult(VKAPI_PTR* PFN_vkGetSwapchainTimingPropertiesEXT)(VkDevice, VkSwapchainKHR,
                                                                    VkSwapchainTimingPropertiesEXT*, uint64_t*);
typedef VkResult(VKAPI_PTR* PFN_vkGetSwapchainTimeDomainPropertiesEXT)(VkDevice, VkSwapchainKHR,
                                                                        VkSwapchainTimeDomainPropertiesEXT*,
                                                                        uint64_t*);
typedef VkResult(VKAPI_PTR* PFN_vkGetPastPresentationTimingEXT)(VkDevice, const VkPastPresentationTimingInfoEXT*,
                                                                 VkPastPresentationTimingPropertiesEXT*);
#endif
