// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter on Linux: a Vulkan swap chain
// (FIFO: one image per refresh, in order) on the SDL window, X11 or Wayland,
// drawn by vulkan_draw.h on the process's Vulkan device (vulkan_api.h).
// The decoders' pictures are drawn where they are (vulkan_pictures.h);
// pictures in memory (the software decoder's I420, the CPU combiner's
// B G R A) are loaded into images once each.
//
// The refresh clock: a timer at the display's rate, its phase set by the
// presents' screen times where the device reports them (VK_KHR_present_wait:
// a thread waits for each present to reach the screen); it pauses after a
// second without want_refreshes(). Screen times: the driver's time of the
// first pixel's stage (VK_EXT_present_timing, its clock calibrated against
// CLOCK_MONOTONIC where it is its own; it also gives the clock's period),
// else present_wait's return, else the first tick after the present was
// handed over. Presents queue;
// the pacer hands each over a lead before its refresh, as on Windows, so the
// time asked for is not needed here.
//
// The layers mode (--presenter layers, Wayland windows; wayland_layers.h):
// the pictures go to subsurfaces the compositor places and scales, the swap
// chain shows black under them (presented again only when the layers'
// places change); screen times from the compositor's presentation feedback
// of the largest layer, which also sets the clock's phase.
//
// Where Vulkan is missing, or the device cannot present to the window, SDL's
// renderer presents instead. URDPC_NO_VULKAN_PRESENTER=1: SDL's renderer
// (A/B); URDPC_AB_NO_PRESENT_WAIT=1: the timer's screen times.
#include "app/presenter.h"
#include "app/refresh_clock.h"

#include <SDL3/SDL_vulkan.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include "app/vulkan_api.h"
#include "app/vulkan_draw.h"
#include "app/vulkan_pictures.h"
#include "app/wayland_layers.h"
#include "present/viewport.h"

namespace urdpc {

namespace {

bool env_on(const char* name)
{
    const char* e = std::getenv(name);
    return e && *e && std::strcmp(e, "0") != 0;
}

int64_t steady_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

constexpr int64_t kIdleNs = 1'000'000'000;  // the clock pauses after this long unwanted

class VulkanPresenter final : public Presenter
{
public:
    VulkanPresenter(SDL_Window* window, NativeMode mode) : window_(window), mode_(mode) {}

    bool init(std::string* err)
    {
        Uint32 n = 0;
        const char* const* names = SDL_Vulkan_GetInstanceExtensions(&n);
        if (!names) {
            *err = std::string("SDL_Vulkan_GetInstanceExtensions: ") + SDL_GetError();
            return false;
        }
        const std::vector<const char*> exts(names, names + n);
        instance_ = vk::instance(exts, err);
        if (!instance_)
            return false;
        if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) {
            *err = std::string("SDL_Vulkan_CreateSurface: ") + SDL_GetError();
            surface_ = VK_NULL_HANDLE;
            return false;
        }
        d_ = vk::device(surface_, err);
        if (!d_)
            return false;
        VkBool32 can = VK_FALSE;
        if (!d_->swapchain || !d_->vkGetPhysicalDeviceSurfaceSupportKHR ||
            d_->vkGetPhysicalDeviceSurfaceSupportKHR(d_->phys, d_->family, surface_, &can) != VK_SUCCESS || !can) {
            *err = d_->name + " cannot present to the window";
            return false;
        }
        if (!pick_format(err))
            return false;
        draw_ = VulkanDraw::make(*d_, format_, err);
        if (!draw_)
            return false;
        VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (d_->vkCreateSemaphore(d_->dev, &sc, nullptr, &acquired_) != VK_SUCCESS) {
            *err = "vkCreateSemaphore failed";
            return false;
        }
        // the device's is the process's; the A/B switches per presenter too (tests)
        present_wait_ = d_->present_wait && !env_on("URDPC_AB_NO_PRESENT_WAIT");
        present_timing_ = present_wait_ && d_->present_timing && !env_on("URDPC_AB_NO_PRESENT_TIMING");
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        if (!make_swapchain(static_cast<uint32_t>(std::max(pw, 1)), static_cast<uint32_t>(std::max(ph, 1)), err))
            return false;
        if (mode_ == NativeMode::Layers) {
            std::string why;
            layers_ = WaylandLayers::make(*d_, window_, draw_.get(), format_, &why);
            if (!layers_)
                std::fprintf(stderr, "urdpc: vulkan: no layers mode (%s); drawn in the swap chain\n", why.c_str());
        }
        update_period();
        clock_ = std::thread([this] { clock_thread(); });
        if (present_wait_)
            waiter_ = std::thread([this] { wait_thread(); });
        vk::set_gpu_pictures(true);  // decoders made from now on: their pictures on this device
        return true;
    }

    ~VulkanPresenter() override
    {
        vk::set_gpu_pictures(false);
        {
            std::lock_guard lk(clock_mx_);
            stop_ = true;
        }
        clock_cv_.notify_all();
        wait_cv_.notify_all();
        if (clock_.joinable())
            clock_.join();
        if (waiter_.joinable())
            waiter_.join();
        if (d_ && draw_)
            draw_->finish();
        // after a hang, a short look whether the GPU let go since (then all is
        // freed: a swap chain left behind is torn down at the process' exit by
        // NVIDIA's driver, through the X connection closed by then: abort)
        if (d_ && !vk::queue_done(*d_, failed() ? 100'000'000 : vk::OneShot::kDeadlineNs)) {
            // the GPU's still: nothing of it freed, the window's surface kept
            (void)layers_.release();
            (void)draw_.release();
            return;
        }
        if (d_) {
            layers_.reset();
            draw_.reset();
            free_swapchain_images();
            if (swap_)
                d_->vkDestroySwapchainKHR(d_->dev, swap_, nullptr);
            if (acquired_)
                d_->vkDestroySemaphore(d_->dev, acquired_, nullptr);
        }
        if (surface_)
            SDL_Vulkan_DestroySurface(instance_, surface_, nullptr);
    }

    bool failed() const override { return failed_ || (draw_ && draw_->stuck()); }

    std::string describe() const override
    {
        if (layers_)
            return "vulkan layers " + d_->name + ", wayland subsurfaces, presentation feedback screen times";
        return "vulkan " + d_->name + ", fifo, " +
               (timing_stage_ ? "present_timing screen times"
                : present_wait_ ? "present_wait screen times"
                                : "timer screen times") +
               (can_read_back_ ? "" : ", snapshots redrawn");
    }

    std::string stats_text() const override
    {
        double vblank_ms = 0;
        {
            std::lock_guard ck(clock_mx_);
            if (recent_ticks_.size() > 1)
                vblank_ms = static_cast<double>(recent_ticks_.back() - recent_ticks_.front()) / 1e6 /
                            static_cast<double>(recent_ticks_.size() - 1);
        }
        std::lock_guard lk(times_mx_);
        char t[192];
        std::snprintf(t, sizeof t, "to_screen_ms %.1f/%.1f dropped %llu vblank_ms %.2f waited %s stage_times %llu/%llu "
                      "(wake-up %.2f ms later) %s",
                      to_screen_n_ ? to_screen_sum_ms_ / static_cast<double>(to_screen_n_) : 0.0, to_screen_max_ms_,
                      static_cast<unsigned long long>(dropped_), vblank_ms, present_wait_ ? "yes" : "no",
                      static_cast<unsigned long long>(stage_times_.load()),
                      static_cast<unsigned long long>(stage_reports_.load()),
                      stage_times_ ? static_cast<double>(stage_lead_ns_.load()) / 1e6 /
                                         static_cast<double>(stage_times_.load())
                                   : 0.0,
                      layers_ ? layers_->stats_text().c_str() : draw_->stats_text().c_str());
        to_screen_sum_ms_ = to_screen_max_ms_ = 0;
        to_screen_n_ = dropped_ = 0;
        return t;
    }

    bool shows_rgb() const override { return true; }

    void set_desktop(uint32_t width, uint32_t height, bool stretch) override
    {
        desktop_w_ = width;
        desktop_h_ = height;
        stretch_ = stretch;
    }

    bool present(const std::vector<Layer>& layers, uint64_t number, int64_t at_ns,
                 const std::string& snapshot) override
    {
        if (!layers_)
            return present_chain(layers, number, snapshot);
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        if (pw <= 0 || ph <= 0)
            return false;
        // a new size: the black under the layers again (the chain made anew)
        bool parent = stale_ || static_cast<uint32_t>(pw) != win_w_ || static_cast<uint32_t>(ph) != win_h_;
        viewport_ = Viewport::fit(desktop_w_, desktop_h_, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph),
                                  stretch_);
        marks_ = {};
        marks_.drawable_ns = mark_ns();
        bool place = false, timed = false;
        const bool ok = layers_->update(layers, viewport_, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph),
                                        SDL_GetWindowPixelDensity(window_), number, &place, &timed);
        marks_.scheduled_ns = marks_.committed_ns = mark_ns();
        if (ok && number) {
            std::lock_guard lk(times_mx_);
            pending_.push_back({number, 0, steady_ns(), generation_, timed});
        }
        if (layers_->skipped() && !told_skipped_) {
            std::fprintf(stderr, "urdpc: vulkan: pictures of a kind it does not draw left out\n");
            told_skipped_ = true;
        }
        run_window_changes();
        // the layers' places are the window surface's state: it commits
        if (parent || place) {
            const PresentMarks m = marks_;
            present_chain({}, 0, {});
            marks_ = m;
        }
        if (!snapshot.empty()) {
            std::vector<uint8_t> bgra;
            snap_ok_ = draw_->draw_to_memory(ext_.width, ext_.height, layers, viewport_, &bgra);
            save_snapshot(snapshot, bgra);
        }
        run_late_window_changes();
        (void)at_ns;
        return ok;
    }

    // the swap chain's present: the pictures drawn into its image (layers
    // mode: none, black under the layers)
    bool present_chain(const std::vector<Layer>& layers, uint64_t number, const std::string& snapshot)
    {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        if (pw <= 0 || ph <= 0)
            return false;
        marks_ = {};
        std::string err;
        if (stale_ || static_cast<uint32_t>(pw) != win_w_ || static_cast<uint32_t>(ph) != win_h_) {
            if (!make_swapchain(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), &err)) {
                tell("swap chain: " + err);
                return false;
            }
        }
        VkCommandBuffer cmd = draw_->begin();  // the previous frame done: its semaphore waited
        if (!cmd)
            return false;
        uint32_t index = 0;
        VkResult r = d_->vkAcquireNextImageKHR(d_->dev, swap_, 1'000'000'000, acquired_, VK_NULL_HANDLE, &index);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_TIMEOUT || r == VK_NOT_READY) {
            stale_ = r == VK_ERROR_OUT_OF_DATE_KHR;
            draw_->finish();
            return false;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            tell(std::string("vkAcquireNextImageKHR: ") + vk::result_name(r));
            draw_->finish();
            return false;
        }
        stale_ = r == VK_SUBOPTIMAL_KHR;
        marks_.drawable_ns = mark_ns();
        viewport_ = Viewport::fit(desktop_w_, desktop_h_, ext_.width, ext_.height, stretch_);
        const Target& t = targets_[index];
        draw_->record(cmd, t.image, t.view, ext_.width, ext_.height, layers, viewport_,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        const bool snap = !snapshot.empty() && can_read_back_ &&
                          draw_->record_read_back(cmd, t.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, ext_.width,
                                                  ext_.height);
        test_hang(cmd);
        if (!draw_->submit(acquired_, t.drawn)) {
            // the acquire's semaphore is signalled, never waited: a new one
            renew_acquired();
            return false;
        }
        if (!layers_ && draw_->skipped() && !told_skipped_) {
            std::fprintf(stderr, "urdpc: vulkan: pictures of a kind it does not draw left out\n");
            told_skipped_ = true;
        }
        marks_.scheduled_ns = mark_ns();
        if (!layers_)
            run_window_changes();
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &t.drawn;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swap_;
        pi.pImageIndices = &index;
        const uint64_t id = ++present_id_;
        VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        if (present_wait_)
            pi.pNext = &pid;
        // present timing: the stage's time asked for (no target time: FIFO's next refresh)
        VkPresentTimingInfoEXT ti{VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT};
        ti.timeDomainId = time_domain_id_;
        ti.presentStageQueries = timing_stage_;
        VkPresentTimingsInfoEXT tis{VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT};
        tis.swapchainCount = 1;
        tis.pTimingInfos = &ti;
        if (present_wait_ && timing_stage_)
            pid.pNext = &tis;
        const int64_t handed = steady_ns();
        {
            std::lock_guard lk(d_->queue_mx);
            r = d_->vkQueuePresentKHR(d_->queue, &pi);
            if (r == VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT) {
                // the results not taken yet (the waiter behind): this one untimed
                timing_full_++;
                pid.pNext = nullptr;
                r = d_->vkQueuePresentKHR(d_->queue, &pi);
            }
        }
        marks_.committed_ns = mark_ns();
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
            stale_ = true;
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (r != VK_ERROR_OUT_OF_DATE_KHR)
                tell(std::string("vkQueuePresentKHR: ") + vk::result_name(r));
            return false;
        }
        if (number) {
            std::lock_guard lk(times_mx_);
            pending_.push_back({number, present_wait_ ? id : 0, handed, generation_, false});
        }
        if (present_wait_) {
            std::lock_guard lk(wait_mx_);
            to_wait_.push_back({id, generation_});
            wait_cv_.notify_all();
        }
        if (!snapshot.empty() && !layers_) {
            std::vector<uint8_t> bgra;
            if (snap) {
                draw_->finish();
                snap_ok_ = draw_->read_back(&bgra);
            } else {
                snap_ok_ = draw_->draw_to_memory(ext_.width, ext_.height, layers, viewport_, &bgra);
            }
            save_snapshot(snapshot, bgra);
        }
        if (!layers_)
            run_late_window_changes();
        return true;
    }

    void window_to_desktop(float wx, float wy, float* x, float* y) const override
    {
        const float d = SDL_GetWindowPixelDensity(window_);
        *x = viewport_.to_desktop_x(wx * d);
        *y = viewport_.to_desktop_y(wy * d);
    }

    void desktop_to_window(float x, float y, float* wx, float* wy) const override
    {
        const float d = SDL_GetWindowPixelDensity(window_);
        *wx = viewport_.to_drawable_x(x) / d;
        *wy = viewport_.to_drawable_y(y) / d;
    }

    float desktop_scale() const override { return viewport_.scale_x(); }

    bool has_refresh_clock() const override { return true; }

    std::vector<int64_t> take_ticks(int64_t* period_ns) override
    {
        update_period();
        *period_ns = period_ns_;
        std::lock_guard lk(clock_mx_);
        return std::exchange(ticks_, {});
    }

    void want_refreshes() override
    {
        wanted_ns_ = steady_ns();
        if (paused_.load())
            clock_cv_.notify_all();
    }

    std::vector<ScreenTime> take_screen_times() override
    {
        std::vector<int64_t> ticks;
        {
            std::lock_guard lk(clock_mx_);
            ticks = recent_ticks_;
        }
        std::map<uint64_t, int64_t> shown;
        {
            std::lock_guard lk(wait_mx_);
            shown = shown_;
        }
        std::vector<WaylandLayers::Presented> presented;
        if (layers_) {
            int64_t refresh = 0;
            presented = layers_->take_presented(&refresh);
            for (const auto& pr : presented)
                if (pr.ns > 0)
                    phase_ns_ = pr.ns;  // the screen's own refresh
        }
        const int64_t now = steady_ns();
        std::vector<ScreenTime> out;
        std::lock_guard lk(times_mx_);
        for (const auto& pr : presented)
            layer_shown_[pr.number] = pr.ns;
        while (layer_shown_.size() > 256)
            layer_shown_.erase(layer_shown_.begin());  // nobody waits for them
        while (!pending_.empty()) {
            const Pending& p = pending_.front();
            int64_t on_screen = -1;  // not known yet
            const auto it = p.id ? shown.find(p.id) : shown.end();
            const auto lt = p.layers ? layer_shown_.find(p.number) : layer_shown_.end();
            if (p.layers) {
                if (lt != layer_shown_.end())
                    on_screen = lt->second;  // 0: discarded
            } else if (it != shown.end() && it->second > 0) {
                on_screen = it->second;
            } else if (!p.id || (it != shown.end() && it->second < 0)) {
                // no present_wait, or it gave up on this one: the first tick after
                for (const int64_t t : ticks)
                    if (t > p.handed_ns) {
                        on_screen = t;
                        break;
                    }
            }
            if (on_screen < 0 && now - p.handed_ns > kIdleNs)
                on_screen = 0;  // never seen: dropped
            if (on_screen < 0)
                break;
            out.push_back({p.number, on_screen});
            if (on_screen == 0) {
                dropped_++;
            } else {
                const double ms = static_cast<double>(on_screen - p.handed_ns) / 1e6;
                to_screen_sum_ms_ += ms;
                to_screen_max_ms_ = std::max(to_screen_max_ms_, ms);
                to_screen_n_++;
            }
            if (p.id) {
                std::lock_guard wk(wait_mx_);
                shown_.erase(p.id);
            }
            if (lt != layer_shown_.end())
                layer_shown_.erase(lt);
            pending_.pop_front();
        }
        return out;
    }

    bool visible() const override
    {
        const SDL_WindowFlags f = SDL_GetWindowFlags(window_);
        return !(f & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED));
    }

private:
    struct Target
    {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkSemaphore drawn = VK_NULL_HANDLE;  // the present waits for it (one per image)
    };

    struct Pending
    {
        uint64_t number;
        uint64_t id;  // the present's id (present_wait), 0: none
        int64_t handed_ns;
        uint64_t generation;
        bool layers;  // its screen time from the layers' presentation feedback
    };

    struct ToWait
    {
        uint64_t id;
        uint64_t generation;  // of the swap chain it went to
    };

    void tell(const std::string& what)
    {
        if (what == told_)
            return;
        told_ = what;
        std::fprintf(stderr, "urdpc: vulkan: %s\n", what.c_str());
    }

    bool pick_format(std::string* err)
    {
        uint32_t n = 0;
        d_->vkGetPhysicalDeviceSurfaceFormatsKHR(d_->phys, surface_, &n, nullptr);
        std::vector<VkSurfaceFormatKHR> f(n);
        d_->vkGetPhysicalDeviceSurfaceFormatsKHR(d_->phys, surface_, &n, f.data());
        // the shader writes R'G'B' as it is: a UNORM format, not an sRGB one
        for (const VkFormat want : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM})
            for (const VkSurfaceFormatKHR& s : f)
                if (s.format == want && s.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                    format_ = want;
                    color_space_ = s.colorSpace;
                    return true;
                }
        *err = "the window takes no 8-bit UNORM format";
        return false;
    }

    void free_swapchain_images()
    {
        for (Target& t : targets_) {
            if (t.view)
                d_->vkDestroyImageView(d_->dev, t.view, nullptr);
            if (t.drawn)
                d_->vkDestroySemaphore(d_->dev, t.drawn, nullptr);
        }
        targets_.clear();
    }

    // the queue's work done (nothing waits on what is made again), up to the
    // deadline; false: the GPU hangs, the presenter failed
    bool idle()
    {
        draw_->finish();
        if (!failed_ && (draw_->stuck() || !vk::queue_done(*d_)))
            failed_ = true;
        return !failed_;
    }

    void renew_acquired()
    {
        if (!idle())
            return;  // the semaphore left to the GPU
        d_->vkDestroySemaphore(d_->dev, acquired_, nullptr);
        acquired_ = VK_NULL_HANDLE;
        VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        d_->vkCreateSemaphore(d_->dev, &sc, nullptr, &acquired_);
    }

    bool make_swapchain(uint32_t w, uint32_t h, std::string* err)
    {
        VkSurfaceCapabilitiesKHR caps{};
        VkResult r = d_->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d_->phys, surface_, &caps);
        if (r != VK_SUCCESS) {
            *err = std::string("surface capabilities: ") + vk::result_name(r);
            return false;
        }
        VkExtent2D ext = caps.currentExtent;
        if (ext.width == UINT32_MAX) {  // Wayland: the swap chain decides
            ext.width = std::clamp(w, caps.minImageExtent.width, caps.maxImageExtent.width);
            ext.height = std::clamp(h, caps.minImageExtent.height, caps.maxImageExtent.height);
        }
        if (!ext.width || !ext.height) {
            *err = "the window has no size";
            return false;
        }
        // the old chain's images done with: nothing draws or waits on them
        if (!idle()) {
            *err = "the GPU hangs";
            return false;
        }
        // the waiter off the old chain (it holds swap_mx_ while it waits)
        std::lock_guard sk(swap_mx_);
        free_swapchain_images();
        VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sc.surface = surface_;
        // two: one on screen, one drawn (FIFO queues no further: the pacer
        // hands presents over a lead before their refresh)
        sc.minImageCount = std::max(caps.minImageCount, 2u);
        if (caps.maxImageCount)
            sc.minImageCount = std::min(sc.minImageCount, caps.maxImageCount);
        sc.imageFormat = format_;
        sc.imageColorSpace = color_space_;
        sc.imageExtent = ext;
        sc.imageArrayLayers = 1;
        can_read_back_ = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (can_read_back_ ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
        sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sc.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                              ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                              : caps.currentTransform;
        sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        for (const VkCompositeAlphaFlagBitsKHR a :
             {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
              VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
            if (caps.supportedCompositeAlpha & a) {
                sc.compositeAlpha = a;
                break;
            }
        sc.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // every device has it
        sc.clipped = VK_TRUE;
        const VkPresentStageFlagsEXT stage = timing_stage();
        if (stage)
            sc.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
        sc.oldSwapchain = swap_;
        VkSwapchainKHR made = VK_NULL_HANDLE;
        r = d_->vkCreateSwapchainKHR(d_->dev, &sc, nullptr, &made);
        if (swap_)
            d_->vkDestroySwapchainKHR(d_->dev, swap_, nullptr);
        swap_ = made;
        generation_++;
        if (r != VK_SUCCESS) {
            swap_ = VK_NULL_HANDLE;
            *err = std::string("vkCreateSwapchainKHR: ") + vk::result_name(r);
            stale_ = true;
            return false;
        }
        start_timing(stage);
        uint32_t n = 0;
        d_->vkGetSwapchainImagesKHR(d_->dev, swap_, &n, nullptr);
        std::vector<VkImage> images(n);
        d_->vkGetSwapchainImagesKHR(d_->dev, swap_, &n, images.data());
        targets_.resize(n);
        for (uint32_t i = 0; i < n; i++) {
            targets_[i].image = images[i];
            VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vc.image = images[i];
            vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vc.format = format_;
            vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkSemaphoreCreateInfo smc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            if (d_->vkCreateImageView(d_->dev, &vc, nullptr, &targets_[i].view) != VK_SUCCESS ||
                d_->vkCreateSemaphore(d_->dev, &smc, nullptr, &targets_[i].drawn) != VK_SUCCESS) {
                *err = "swap chain image views";
                stale_ = true;
                return false;
            }
        }
        ext_ = ext;
        win_w_ = w, win_h_ = h;
        stale_ = false;
        return true;
    }

    // the present stage whose time the surface reports: the first pixel
    // visible, else out of the GPU; 0: no present timing
    VkPresentStageFlagsEXT timing_stage()
    {
        if (!present_timing_)
            return 0;
        VkPresentTimingSurfaceCapabilitiesEXT tc{VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT};
        VkSurfaceCapabilities2KHR c2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR};
        c2.pNext = &tc;
        VkPhysicalDeviceSurfaceInfo2KHR si{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
        si.surface = surface_;
        if (d_->vkGetPhysicalDeviceSurfaceCapabilities2KHR(d_->phys, &si, &c2) != VK_SUCCESS ||
            !tc.presentTimingSupported)
            return 0;
        for (const VkPresentStageFlagsEXT s :
             {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT, VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT})
            if (tc.presentStageQueries & s)
                return s;
        return 0;
    }

    // the new chain's timing: its results' queue, the steady clock's time
    // domain (CLOCK_MONOTONIC; others are not converted); under swap_mx_
    void start_timing(VkPresentStageFlagsEXT stage)
    {
        timing_stage_ = 0;
        local_domain_ = false;
        local_offset_ = 0;
        timed_.clear();
        timing_props_counter_ = UINT64_MAX;
        if (!stage || d_->vkSetSwapchainPresentTimingQueueSizeEXT(d_->dev, swap_, kTimingQueue) != VK_SUCCESS)
            return;
        VkSwapchainTimeDomainPropertiesEXT tp{VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT};
        uint64_t counter = 0;
        if (d_->vkGetSwapchainTimeDomainPropertiesEXT(d_->dev, swap_, &tp, &counter) != VK_SUCCESS)
            return;
        std::vector<VkTimeDomainKHR> domains(tp.timeDomainCount);
        std::vector<uint64_t> ids(tp.timeDomainCount);
        tp.pTimeDomains = domains.data();
        tp.pTimeDomainIds = ids.data();
        const VkResult r = d_->vkGetSwapchainTimeDomainPropertiesEXT(d_->dev, swap_, &tp, &counter);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE)
            return;
        for (uint32_t i = 0; i < tp.timeDomainCount; i++)
            if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
                time_domain_id_ = ids[i];
                local_domain_ = false;
                timing_stage_ = stage;
                return;
            }
        // the stage's own clock, calibrated against CLOCK_MONOTONIC (NVIDIA's)
        for (uint32_t i = 0; d_->calibrated && i < tp.timeDomainCount; i++)
            if (domains[i] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT) {
                time_domain_id_ = ids[i];
                local_domain_ = true;
                timing_stage_ = stage;
                return;
            }
        std::string have;
        for (uint32_t i = 0; i < tp.timeDomainCount; i++)
            have += " " + std::to_string(domains[i]) + "/" + std::to_string(ids[i]);
        tell("present timing: no time domain to convert (domain/id:" + have + ")");
    }

    // the results the chain has (under swap_mx_) into timed_; the refresh
    // period it reports to the clock
    void take_timings()
    {
        VkPastPresentationTimingInfoEXT in{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT};
        in.swapchain = swap_;
        VkPastPresentationTimingPropertiesEXT out{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT};
        if (d_->vkGetPastPresentationTimingEXT(d_->dev, &in, &out) != VK_SUCCESS)
            return;
        const uint32_t n = std::min(out.presentationTimingCount, kTimingQueue);
        std::vector<VkPresentStageTimeEXT> stages(n);
        std::vector<VkPastPresentationTimingEXT> t(n, {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT});
        for (uint32_t i = 0; i < n; i++) {
            t[i].presentStageCount = 1;
            t[i].pPresentStages = &stages[i];
        }
        out.presentationTimingCount = n;
        out.pPresentationTimings = t.data();
        const VkResult r = n ? d_->vkGetPastPresentationTimingEXT(d_->dev, &in, &out) : VK_SUCCESS;
        if (r == VK_SUCCESS || r == VK_INCOMPLETE)
            for (uint32_t i = 0; i < out.presentationTimingCount; i++) {
                const VkPastPresentationTimingEXT& p = t[i];
                if (!p.reportComplete || p.timeDomainId != time_domain_id_ || !p.presentStageCount ||
                    p.pPresentStages[0].stage != timing_stage_)
                    continue;
                stage_reports_++;
                // 0: the stage's time not known (no display: a headless compositor)
                const uint64_t at = p.pPresentStages[0].time;
                timed_[p.presentId] = at && (!local_domain_ || calibrate())
                                          ? static_cast<int64_t>(at) + local_offset_
                                          : 0;
            }
        while (timed_.size() > 64)
            timed_.erase(timed_.begin());
        if (out.timingPropertiesCounter != timing_props_counter_) {
            VkSwapchainTimingPropertiesEXT tp{VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT};
            uint64_t counter = 0;
            if (d_->vkGetSwapchainTimingPropertiesEXT(d_->dev, swap_, &tp, &counter) == VK_SUCCESS) {
                timing_props_counter_ = out.timingPropertiesCounter;
                if (tp.refreshDuration > 1'000'000 && tp.refreshDuration < 1'000'000'000)
                    period_ns_ = static_cast<int64_t>(tp.refreshDuration);  // the display's own period
            }
        }
    }

    // local_offset_: CLOCK_MONOTONIC minus the stage's clock now (under swap_mx_)
    bool calibrate()
    {
        VkSwapchainCalibratedTimestampInfoEXT sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT};
        sci.swapchain = swap_;
        sci.presentStage = timing_stage_;
        sci.timeDomainId = time_domain_id_;
        VkCalibratedTimestampInfoKHR ci[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR},
                                              {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}};
        ci[0].pNext = &sci;
        ci[0].timeDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
        ci[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
        uint64_t ts[2] = {}, deviation = 0;
        if (d_->vkGetCalibratedTimestampsKHR(d_->dev, 2, ci, ts, &deviation) != VK_SUCCESS)
            return false;
        local_offset_ = static_cast<int64_t>(ts[1]) - static_cast<int64_t>(ts[0]);  // both in ns
        return true;
    }

    // the stage time of present `id` (under swap_mx_); 0: none came
    int64_t stage_time(uint64_t id)
    {
        for (int i = 0; i < 5; i++) {
            take_timings();
            const auto it = timed_.find(id);
            if (it != timed_.end()) {
                const int64_t t = it->second;
                timed_.erase(it);
                return t;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));  // the report a little behind
        }
        return 0;
    }

    // the refresh period of the window's display (SDL's mode: the exact rate)
    void update_period()
    {
        const SDL_DisplayID d = SDL_GetDisplayForWindow(window_);
        if (d == display_ && period_ns_)
            return;
        display_ = d;
        const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(d);
        const double hz = m && m->refresh_rate > 0 ? m->refresh_rate : 60.0;
        period_ns_ = static_cast<int64_t>(1e9 / hz);
    }

    // ticks at the display's rate; a present's screen time (present_wait)
    // moves their phase to it
    void clock_thread()
    {
        int64_t due = 0;
        int64_t last = 0;  // the last tick
        for (;;) {
            {
                std::unique_lock lk(clock_mx_);
                clock_cv_.wait(lk, [this] {
                    paused_ = steady_ns() - wanted_ns_.load() > kIdleNs;
                    return stop_ || !paused_;
                });
                if (stop_)
                    return;
            }
            const int64_t period = period_ns_.load();
            int64_t now = steady_ns();
            due = next_tick_due(due, last, now, phase_ns_.exchange(0), period);
            std::this_thread::sleep_for(std::chrono::nanoseconds(due - now));
            now = steady_ns();
            last = now;
            std::lock_guard lk(clock_mx_);
            ticks_.push_back(now);
            if (ticks_.size() > 8)
                ticks_.erase(ticks_.begin());  // nobody took them: the newest
            recent_ticks_.push_back(now);
            if (recent_ticks_.size() > 16)
                recent_ticks_.erase(recent_ticks_.begin());
        }
    }

    // waits for each present to reach the screen (VK_KHR_present_wait)
    void wait_thread()
    {
        for (;;) {
            ToWait w{};
            {
                std::unique_lock lk(wait_mx_);
                wait_cv_.wait(lk, [this] { return stop_flag() || !to_wait_.empty(); });
                if (stop_flag())
                    return;
                w = to_wait_.front();
            }
            int64_t shown = -1;  // given up: the ticks' time
            const int64_t since = steady_ns();
            for (;;) {
                if (stop_flag())
                    return;
                if (steady_ns() - since > kIdleNs)
                    break;  // never shown (a hidden window): the next one
                std::lock_guard sk(swap_mx_);
                if (w.generation != generation_ || !swap_)
                    break;  // its chain is gone
                const VkResult r = d_->vkWaitForPresentKHR(d_->dev, swap_, w.id, 20'000'000);
                if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
                    shown = steady_ns();
                    // the driver's time of the stage, not our wake-up's
                    const int64_t t = timing_stage_ ? stage_time(w.id) : 0;
                    if (t > 0 && t <= shown && shown - t < 100'000'000) {
                        stage_lead_ns_ += shown - t;  // how late the wake-up was
                        shown = t;
                        stage_times_++;
                    }
                    break;
                }
                if (r != VK_TIMEOUT)
                    break;
            }
            if (shown > 0)
                phase_ns_ = shown;
            std::lock_guard lk(wait_mx_);
            if (!to_wait_.empty() && to_wait_.front().id == w.id)
                to_wait_.pop_front();
            shown_[w.id] = shown;
            while (shown_.size() > 256)
                shown_.erase(shown_.begin());  // nobody took them
        }
    }

    bool stop_flag()
    {
        std::lock_guard lk(clock_mx_);
        return stop_;
    }

    void save_snapshot(const std::string& file, const std::vector<uint8_t>& px)
    {
        const size_t row = static_cast<size_t>(ext_.width) * 4;
        SDL_Surface* s = nullptr;
        if (snap_ok_ && px.size() >= row * ext_.height) {
            s = SDL_CreateSurface(static_cast<int>(ext_.width), static_cast<int>(ext_.height),
                                  format_ == VK_FORMAT_R8G8B8A8_UNORM ? SDL_PIXELFORMAT_ABGR8888
                                                                      : SDL_PIXELFORMAT_ARGB8888);
            if (s)
                for (uint32_t r = 0; r < ext_.height; r++)
                    std::memcpy(static_cast<uint8_t*>(s->pixels) + static_cast<size_t>(r) * s->pitch, &px[r * row],
                                row);
        }
        if (s && SDL_SaveBMP(s, file.c_str()))
            std::fprintf(stderr, "urdpc: snapshot %s %ux%u\n", file.c_str(), ext_.width, ext_.height);
        else
            std::fprintf(stderr, "urdpc: snapshot failed\n");
        SDL_DestroySurface(s);
    }

    SDL_Window* window_;
    NativeMode mode_;
    std::unique_ptr<WaylandLayers> layers_;  // the layers mode
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    const vk::Device* d_ = nullptr;
    std::unique_ptr<VulkanDraw> draw_;
    std::atomic<bool> failed_{false};  // the queue's work not done in time
    // URDPC_TEST_VK_HANG=N (tests): the N-th frame's work waits for an event
    // no one sets, as on a GPU that hangs
    long test_hang_at_ = std::getenv("URDPC_TEST_VK_HANG") ? std::atol(std::getenv("URDPC_TEST_VK_HANG")) : 0;
    long frames_ = 0;
    void test_hang(VkCommandBuffer cmd)
    {
        if (!test_hang_at_ || ++frames_ != test_hang_at_)
            return;
        VkEventCreateInfo ec{};
        ec.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
        VkEvent ev = VK_NULL_HANDLE;  // never set, never freed
        if (d_->vkCreateEvent(d_->dev, &ec, nullptr, &ev) != VK_SUCCESS)
            return;
        std::fprintf(stderr, "urdpc: vulkan: frame %ld made to hang (URDPC_TEST_VK_HANG)\n", frames_);
        d_->vkCmdWaitEvents(cmd, 1, &ev, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, nullptr, 0,
                            nullptr, 0, nullptr);
    }
    VkFormat format_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR color_space_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkSwapchainKHR swap_ = VK_NULL_HANDLE;
    std::vector<Target> targets_;
    VkSemaphore acquired_ = VK_NULL_HANDLE;
    VkExtent2D ext_{};
    uint32_t win_w_ = 0, win_h_ = 0;  // the window's pixels the chain was made for
    bool stale_ = false;              // out of date or suboptimal: made again
    bool can_read_back_ = false;
    bool snap_ok_ = false;
    bool present_wait_ = false;
    bool present_timing_ = false;
    uint64_t present_id_ = 0;
    // present timing (VK_EXT_present_timing): set with the chain, under swap_mx_
    static constexpr uint32_t kTimingQueue = 16;
    std::atomic<VkPresentStageFlagsEXT> timing_stage_{0};
    uint64_t time_domain_id_ = 0;
    bool local_domain_ = false;  // the stage's own clock: local_offset_ added
    int64_t local_offset_ = 0;
    uint64_t timing_props_counter_ = UINT64_MAX;
    std::map<uint64_t, int64_t> timed_;  // present id -> steady ns, the waiter's
    std::atomic<uint64_t> stage_times_{0};
    std::atomic<uint64_t> stage_reports_{0};  // the driver's complete reports, timed or not
    std::atomic<int64_t> stage_lead_ns_{0};
    uint64_t timing_full_ = 0;
    std::string told_;
    uint32_t desktop_w_ = 0, desktop_h_ = 0;
    bool stretch_ = false;
    Viewport viewport_;
    bool told_skipped_ = false;
    SDL_DisplayID display_ = 0;
    std::atomic<int64_t> period_ns_{0};

    std::thread clock_;
    mutable std::mutex clock_mx_;
    std::condition_variable clock_cv_;
    bool stop_ = false;
    std::vector<int64_t> ticks_;
    std::vector<int64_t> recent_ticks_;
    std::atomic<int64_t> wanted_ns_{0};
    std::atomic<bool> paused_{false};
    std::atomic<int64_t> phase_ns_{0};

    // the present_wait thread's
    std::thread waiter_;
    std::mutex swap_mx_;               // swap_ and generation_ while it waits on them
    std::atomic<uint64_t> generation_{0};
    std::mutex wait_mx_;
    std::condition_variable wait_cv_;
    std::deque<ToWait> to_wait_;
    std::map<uint64_t, int64_t> shown_;  // id -> steady ns; -1: not known

    mutable std::mutex times_mx_;
    std::deque<Pending> pending_;
    std::map<uint64_t, int64_t> layer_shown_;  // number -> steady ns (0: discarded), the layers' feedback
    mutable double to_screen_sum_ms_ = 0;
    mutable double to_screen_max_ms_ = 0;
    mutable uint64_t to_screen_n_ = 0;
    mutable uint64_t dropped_ = 0;
};

bool off()
{
    const char* e = std::getenv("URDPC_NO_VULKAN_PRESENTER");
    return e && *e && std::strcmp(e, "0") != 0;
}

}  // namespace

std::unique_ptr<Presenter> make_native_presenter(SDL_Window* window, NativeMode mode, std::string* err)
{
    if (off()) {  // A/B: SDL's renderer
        *err = "off (URDPC_NO_VULKAN_PRESENTER)";
        return nullptr;
    }
    if (!(SDL_GetWindowFlags(window) & SDL_WINDOW_VULKAN)) {
        *err = "the window is not a Vulkan one";
        return nullptr;
    }
    // layers only when asked: the compositor converts nothing (the pictures
    // are drawn into the layers' buffers anyway), so drawing into the swap
    // chain costs no more
    auto p = std::make_unique<VulkanPresenter>(window, mode);
    if (!p->init(err))
        return nullptr;
    return p;
}

SDL_WindowFlags native_presenter_window_flag()
{
    // a Vulkan window where there is a loader (SDL loads it for the window;
    // without one the window would not open)
    static const bool loader = [] {
        void* l = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        return l != nullptr;  // kept open: the presenter uses it
    }();
    return loader && !off() ? SDL_WINDOW_VULKAN : 0;
}

bool native_presenter_shows_memory()
{
    return true;
}

std::unique_ptr<Presenter> make_view_presenter(NativeView, NativeMode, std::string* err)
{
    *err = "no native view frontend on Linux";
    return nullptr;
}

}  // namespace urdpc
