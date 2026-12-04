// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/vulkan_api.h"

#include <dlfcn.h>

#include <cstdlib>
#include <cstring>

namespace urdpc::vk {

namespace {

struct Process
{
    std::mutex mx;
    bool tried_instance = false;
    std::string instance_err;
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    bool caps2 = false;  // VK_KHR_get_surface_capabilities2 enabled
    bool tried_device = false;
    std::string device_err;
    Device* dev = nullptr;  // kept for the process's life (drivers dislike teardown at exit)
};

Process& proc()
{
    static Process p;
    return p;
}

bool has_ext(const std::vector<VkExtensionProperties>& exts, const char* name)
{
    for (const auto& e : exts)
        if (std::strcmp(e.extensionName, name) == 0)
            return true;
    return false;
}

template <typename F>
bool load(F& f, PFN_vkVoidFunction p)
{
    f = reinterpret_cast<F>(p);
    return f != nullptr;
}

}  // namespace

int Device::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const
{
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want)
            return static_cast<int>(i);
    return -1;
}

VkInstance instance(const std::vector<const char*>& surface_exts, std::string* err)
{
    Process& p = proc();
    std::lock_guard lk(p.mx);
    if (p.tried_instance) {
        if (!p.inst)
            *err = p.instance_err;
        return p.inst;
    }
    p.tried_instance = true;
    auto fail = [&](const std::string& e) {
        p.instance_err = e;
        *err = e;
        return VK_NULL_HANDLE;
    };
    p.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!p.lib)
        return fail("no Vulkan loader (libvulkan.so.1)");
    p.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(p.lib, "vkGetInstanceProcAddr"));
    if (!p.gipa)
        return fail("no vkGetInstanceProcAddr");
    auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(p.gipa(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t v = 0;
    if (!version || version(&v) != VK_SUCCESS || v < VK_API_VERSION_1_3)
        return fail("the Vulkan loader is older than 1.3");
    auto create = reinterpret_cast<PFN_vkCreateInstance>(p.gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "urdpc";
    app.apiVersion = VK_API_VERSION_1_3;
    // a window's: also the surface capabilities' extension structures
    // (present timing's), where the loader has them
    std::vector<const char*> exts = surface_exts;
    if (!exts.empty()) {
        auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            p.gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
        uint32_t n = 0;
        if (enumerate && enumerate(nullptr, &n, nullptr) == VK_SUCCESS) {
            std::vector<VkExtensionProperties> have(n);
            enumerate(nullptr, &n, have.data());
            if (has_ext(have, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
                exts.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
                p.caps2 = true;
            }
        }
    }
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    const VkResult r = create ? create(&ci, nullptr, &p.inst) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) {
        p.inst = VK_NULL_HANDLE;
        return fail(std::string("vkCreateInstance: ") + result_name(r));
    }
    return p.inst;
}

PFN_vkGetInstanceProcAddr instance_proc_addr()
{
    return proc().gipa;
}

const Device* device(VkSurfaceKHR surface, std::string* err)
{
    Process& p = proc();
    std::lock_guard lk(p.mx);
    if (p.tried_device) {
        if (!p.dev)
            *err = p.device_err;
        return p.dev;
    }
    auto fail = [&](const std::string& e) -> const Device* {
        p.device_err = e;
        *err = e;
        return nullptr;
    };
    if (!p.inst)
        return fail(p.instance_err.empty() ? "no Vulkan instance" : p.instance_err);
    p.tried_device = true;
    auto* d = new Device;
    d->instance = p.inst;
    d->vkGetInstanceProcAddr = p.gipa;
    bool ok = true;
#define URDPC_VK_LOAD_INSTANCE(n) ok = load(d->n, p.gipa(p.inst, #n)) && ok;
    URDPC_VK_INSTANCE_FNS(URDPC_VK_LOAD_INSTANCE)
#undef URDPC_VK_LOAD_INSTANCE
    bool surfaces = true;
#define URDPC_VK_LOAD_SURFACE(n) surfaces = load(d->n, p.gipa(p.inst, #n)) && surfaces;
    URDPC_VK_SURFACE_FNS(URDPC_VK_LOAD_SURFACE)
#undef URDPC_VK_LOAD_SURFACE
    if (surface && !surfaces) {
        delete d;
        return fail("Vulkan surface functions missing");
    }
    if (!ok) {
        delete d;
        return fail("Vulkan instance functions missing");
    }
    uint32_t n = 0;
    d->vkEnumeratePhysicalDevices(p.inst, &n, nullptr);
    std::vector<VkPhysicalDevice> phys(n);
    d->vkEnumeratePhysicalDevices(p.inst, &n, phys.data());
    const char* want = std::getenv("URDPC_VK_DEVICE");
    // discrete first, then integrated, then the rest (a software one last)
    auto rank = [](VkPhysicalDeviceType t) {
        switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 0;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 1;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return 4;
        default: return 3;
        }
    };
    std::string seen;
    int best_rank = 99;
    bool drm = false;
    for (VkPhysicalDevice pd : phys) {
        VkPhysicalDeviceProperties pp{};
        d->vkGetPhysicalDeviceProperties(pd, &pp);
        seen += std::string(seen.empty() ? "" : ", ") + pp.deviceName;
        if (pp.apiVersion < VK_API_VERSION_1_3)
            continue;
        if (want && *want && !std::strstr(pp.deviceName, want))
            continue;
        uint32_t qn = 0;
        d->vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        d->vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf.data());
        int family = -1;
        for (uint32_t i = 0; i < qn && family < 0; i++) {
            if (!(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                continue;
            VkBool32 presents = VK_TRUE;
            if (surface)
                d->vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &presents);
            if (presents)
                family = static_cast<int>(i);
        }
        if (family < 0)
            continue;
        const uint32_t queues = qf[static_cast<uint32_t>(family)].queueCount;
        uint32_t en = 0;
        d->vkEnumerateDeviceExtensionProperties(pd, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> exts(en);
        d->vkEnumerateDeviceExtensionProperties(pd, nullptr, &en, exts.data());
        if (surface && !has_ext(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
            continue;
        if (rank(pp.deviceType) >= best_rank)
            continue;
        best_rank = rank(pp.deviceType);
        d->phys = pd;
        d->family = static_cast<uint32_t>(family);
        d->separate_work = queues >= 2 && !std::getenv("URDPC_AB_ONE_VK_QUEUE");
        d->name = pp.deviceName;
        d->software = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        d->swapchain = has_ext(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        d->present_wait = d->swapchain && has_ext(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
                          has_ext(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        d->present_timing = d->present_wait && p.caps2 && has_ext(exts, VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
        d->calibrated = has_ext(exts, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        d->external_fd = has_ext(exts, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        d->dma_buf = d->external_fd && has_ext(exts, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
                     has_ext(exts, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) &&
                     has_ext(exts, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        drm = has_ext(exts, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    }
    if (!d->phys) {
        delete d;
        return fail("no Vulkan 1.3 GPU that " + std::string(surface ? "presents to the window" : "draws") +
                    (seen.empty() ? " (none at all)" : " (" + seen + ")"));
    }
    if (std::getenv("URDPC_AB_NO_PRESENT_WAIT"))  // A/B, tests: the timer clock
        d->present_wait = d->present_timing = false;
    if (std::getenv("URDPC_AB_NO_PRESENT_TIMING"))  // A/B: present_wait's wake-up as the screen time
        d->present_timing = false;
    d->vkGetPhysicalDeviceMemoryProperties(d->phys, &d->mem);
    {
        VkPhysicalDeviceDrmPropertiesEXT dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        id.pNext = drm ? &dp : nullptr;
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &id;
        d->vkGetPhysicalDeviceProperties2(d->phys, &p2);
        std::memcpy(d->uuid, id.deviceUUID, VK_UUID_SIZE);
        d->has_render_node = drm && dp.hasRender;
        d->render_major = dp.renderMajor;
        d->render_minor = dp.renderMinor;
    }
    if (std::getenv("URDPC_AB_NO_VK_INTEROP"))  // A/B: decoders' pictures through memory
        d->external_fd = d->dma_buf = false;

    const float prio[2] = {1, 1};
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = d->family;
    q.queueCount = d->separate_work ? 2 : 1;
    q.pQueuePriorities = prio;
    std::vector<const char*> exts;
    if (d->swapchain)
        exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (d->external_fd)
        exts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    if (d->dma_buf) {
        exts.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        exts.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        exts.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    }
    if (drm)
        exts.push_back(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    VkPhysicalDevicePresentIdFeaturesKHR pid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    VkPhysicalDevicePresentWaitFeaturesKHR pwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentTimingFeaturesEXT ptime{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    v13.dynamicRendering = VK_TRUE;
    v13.synchronization2 = VK_TRUE;
    if (d->present_wait) {
        exts.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        exts.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        pid.presentId = VK_TRUE;
        pwait.presentWait = VK_TRUE;
        v13.pNext = &pid;
        pid.pNext = &pwait;
    }
    d->calibrated = d->calibrated && d->present_timing;
    if (d->calibrated)
        exts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (d->present_timing) {
        exts.push_back(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
        ptime.presentTiming = VK_TRUE;
        pwait.pNext = &ptime;
    }
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dc.pNext = &v13;
    dc.queueCreateInfoCount = 1;
    dc.pQueueCreateInfos = &q;
    dc.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    dc.ppEnabledExtensionNames = exts.data();
    VkResult r = d->vkCreateDevice(d->phys, &dc, nullptr, &d->dev);
    if (r != VK_SUCCESS && d->present_timing) {
        // listed but refused: without present timing
        d->present_timing = false;
        exts.pop_back();
        if (d->calibrated) {
            d->calibrated = false;
            exts.pop_back();
        }
        pwait.pNext = nullptr;
        dc.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        r = d->vkCreateDevice(d->phys, &dc, nullptr, &d->dev);
    }
    if (r != VK_SUCCESS && d->present_wait) {
        // listed but refused (the features off): without
        d->present_wait = false;
        exts.resize(exts.size() - 2);  // the two present ones, last
        v13.pNext = nullptr;
        dc.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        r = d->vkCreateDevice(d->phys, &dc, nullptr, &d->dev);
    }
    if (r != VK_SUCCESS) {
        const std::string name = d->name;
        delete d;
        return fail("vkCreateDevice (" + name + "): " + result_name(r));
    }
    auto gdpa = d->vkGetDeviceProcAddr;
#define URDPC_VK_LOAD_DEVICE(n) ok = load(d->n, gdpa(d->dev, #n)) && ok;
    URDPC_VK_DEVICE_FNS(URDPC_VK_LOAD_DEVICE)
    if (d->swapchain) {
        URDPC_VK_SWAPCHAIN_FNS(URDPC_VK_LOAD_DEVICE)
    }
#undef URDPC_VK_LOAD_DEVICE
    if (d->present_wait)
        d->present_wait = load(d->vkWaitForPresentKHR, gdpa(d->dev, "vkWaitForPresentKHR"));
    if (d->present_timing)
        d->present_timing =
            d->present_wait &&
            load(d->vkGetPhysicalDeviceSurfaceCapabilities2KHR,
                 p.gipa(p.inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR")) &&
            load(d->vkSetSwapchainPresentTimingQueueSizeEXT, gdpa(d->dev, "vkSetSwapchainPresentTimingQueueSizeEXT")) &&
            load(d->vkGetSwapchainTimingPropertiesEXT, gdpa(d->dev, "vkGetSwapchainTimingPropertiesEXT")) &&
            load(d->vkGetSwapchainTimeDomainPropertiesEXT, gdpa(d->dev, "vkGetSwapchainTimeDomainPropertiesEXT")) &&
            load(d->vkGetPastPresentationTimingEXT, gdpa(d->dev, "vkGetPastPresentationTimingEXT"));
    d->calibrated = d->present_timing && d->calibrated &&
                    load(d->vkGetCalibratedTimestampsKHR, gdpa(d->dev, "vkGetCalibratedTimestampsKHR"));
    if (d->external_fd) {
        bool ext_ok = true;
#define URDPC_VK_LOAD_EXT(n) ext_ok = load(d->n, gdpa(d->dev, #n)) && ext_ok;
        URDPC_VK_EXTERNAL_FNS(URDPC_VK_LOAD_EXT)
#undef URDPC_VK_LOAD_EXT
        if (!ext_ok)
            d->external_fd = d->dma_buf = false;
    }
    if (d->dma_buf)
        d->dma_buf = load(d->vkGetImageDrmFormatModifierPropertiesEXT,
                          gdpa(d->dev, "vkGetImageDrmFormatModifierPropertiesEXT"));
    if (!ok) {
        d->vkDestroyDevice(d->dev, nullptr);
        delete d;
        return fail("Vulkan device functions missing");
    }
    d->vkGetDeviceQueue(d->dev, d->family, 0, &d->queue);
    d->work_queue = d->queue;
    if (d->separate_work)
        d->vkGetDeviceQueue(d->dev, d->family, 1, &d->work_queue);
    p.dev = d;
    return d;
}

const Device* device_if_made()
{
    Process& p = proc();
    std::lock_guard lk(p.mx);
    return p.dev;
}

const char* result_name(VkResult r)
{
    switch (r) {
#define URDPC_VK_R(n) \
    case n: return #n;
        URDPC_VK_R(VK_SUCCESS)
        URDPC_VK_R(VK_NOT_READY)
        URDPC_VK_R(VK_TIMEOUT)
        URDPC_VK_R(VK_SUBOPTIMAL_KHR)
        URDPC_VK_R(VK_ERROR_OUT_OF_HOST_MEMORY)
        URDPC_VK_R(VK_ERROR_OUT_OF_DEVICE_MEMORY)
        URDPC_VK_R(VK_ERROR_INITIALIZATION_FAILED)
        URDPC_VK_R(VK_ERROR_DEVICE_LOST)
        URDPC_VK_R(VK_ERROR_EXTENSION_NOT_PRESENT)
        URDPC_VK_R(VK_ERROR_FEATURE_NOT_PRESENT)
        URDPC_VK_R(VK_ERROR_INCOMPATIBLE_DRIVER)
        URDPC_VK_R(VK_ERROR_SURFACE_LOST_KHR)
        URDPC_VK_R(VK_ERROR_OUT_OF_DATE_KHR)
        URDPC_VK_R(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)
        URDPC_VK_R(VK_ERROR_FORMAT_NOT_SUPPORTED)
#undef URDPC_VK_R
    default: return "VK_ERROR (other)";
    }
}

}  // namespace urdpc::vk
