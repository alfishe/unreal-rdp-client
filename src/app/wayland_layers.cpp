// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/wayland_layers.h"

#include <poll.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <utility>

// libwayland-client's functions are SDL's pointers (SDL_waylanddyn.h): the
// declarations first, then the generated protocol code calls through them
#include <wayland-client-core.h>

extern "C" {
extern struct wl_proxy* (*WAYLAND_wl_proxy_marshal_flags)(struct wl_proxy*, uint32_t, const struct wl_interface*,
                                                          uint32_t, uint32_t, ...);
extern int (*WAYLAND_wl_proxy_add_listener)(struct wl_proxy*, void (**)(void), void*);
extern void (*WAYLAND_wl_proxy_destroy)(struct wl_proxy*);
extern uint32_t (*WAYLAND_wl_proxy_get_version)(struct wl_proxy*);
extern void (*WAYLAND_wl_proxy_set_user_data)(struct wl_proxy*, void*);
extern void* (*WAYLAND_wl_proxy_get_user_data)(struct wl_proxy*);
extern void* (*WAYLAND_wl_proxy_create_wrapper)(void*);
extern void (*WAYLAND_wl_proxy_wrapper_destroy)(void*);
extern void (*WAYLAND_wl_proxy_set_queue)(struct wl_proxy*, struct wl_event_queue*);
extern struct wl_event_queue* (*WAYLAND_wl_display_create_queue)(struct wl_display*);
extern void (*WAYLAND_wl_event_queue_destroy)(struct wl_event_queue*);
extern int (*WAYLAND_wl_display_dispatch_queue)(struct wl_display*, struct wl_event_queue*);
extern int (*WAYLAND_wl_display_dispatch_queue_pending)(struct wl_display*, struct wl_event_queue*);
extern int (*WAYLAND_wl_display_prepare_read_queue)(struct wl_display*, struct wl_event_queue*);
extern int (*WAYLAND_wl_display_read_events)(struct wl_display*);
extern void (*WAYLAND_wl_display_cancel_read)(struct wl_display*);
extern int (*WAYLAND_wl_display_flush)(struct wl_display*);
extern int (*WAYLAND_wl_display_get_fd)(struct wl_display*);
}

#define wl_proxy_marshal_flags (*WAYLAND_wl_proxy_marshal_flags)
#define wl_proxy_add_listener (*WAYLAND_wl_proxy_add_listener)
#define wl_proxy_destroy (*WAYLAND_wl_proxy_destroy)
#define wl_proxy_get_version (*WAYLAND_wl_proxy_get_version)
#define wl_proxy_set_user_data (*WAYLAND_wl_proxy_set_user_data)
#define wl_proxy_get_user_data (*WAYLAND_wl_proxy_get_user_data)

#include <wayland-client-protocol.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"

#include "app/vulkan_draw.h"

namespace urdpc {

namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d)
{
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b) << 8 | static_cast<uint32_t>(c) << 16 |
           static_cast<uint32_t>(d) << 24;
}

constexpr size_t kBuffers = 4;  // per layer, at most

std::string hex(uint64_t v)
{
    char t[24];
    std::snprintf(t, sizeof t, "%llx", static_cast<unsigned long long>(v));
    return t;
}

class Layers;

struct Buffer
{
    Layers* owner = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // of `draw` when copied, else of `image`
    // copied: drawn into this (the device's own tiling), then copied into `image`
    VkImage draw = VK_NULL_HANDLE;
    VkDeviceMemory draw_mem = VK_NULL_HANDLE;
    wl_buffer* buffer = nullptr;
    uint32_t w = 0, h = 0;
    uint64_t modifier = 0;
    std::atomic<bool> busy{false};  // the compositor's until released (set back on the pumping thread)
};

struct Slot
{
    wl_surface* surface = nullptr;
    wl_subsurface* sub = nullptr;
    wp_viewport* viewport = nullptr;
    std::vector<std::unique_ptr<Buffer>> buffers;
    Buffer* last = nullptr;
    int32_t x = 0, y = 0, dst_w = 0, dst_h = 0;
    bool placed = false;
};

struct Feedback
{
    Layers* owner = nullptr;
    struct wp_presentation_feedback* fb = nullptr;  // (the type: a function has its name)
    uint64_t number = 0;
};

class Layers final : public WaylandLayers
{
public:
    Layers(const vk::Device& d, VulkanDraw* draw, VkFormat format) : d_(d), draw_(draw), format_(format) {}

    ~Layers() override
    {
        draw_->finish();
        for (Feedback* f : feedbacks_) {
            wp_presentation_feedback_destroy(f->fb);
            delete f;
        }
        for (Slot& s : slots_)
            free_slot(s);
        if (presentation_)
            wp_presentation_destroy(presentation_);
        if (dmabuf_)
            zwp_linux_dmabuf_v1_destroy(dmabuf_);
        if (viewporter_)
            wp_viewporter_destroy(viewporter_);
        if (subcompositor_)
            wl_subcompositor_destroy(subcompositor_);
        if (compositor_)
            wl_compositor_destroy(compositor_);
        if (registry_)
            wl_registry_destroy(registry_);
        if (wrapper_)
            WAYLAND_wl_proxy_wrapper_destroy(wrapper_);
        if (queue_) {
            WAYLAND_wl_display_flush(dpy_);
            WAYLAND_wl_event_queue_destroy(queue_);
        }
        if (readback_.buf)
            d_.vkDestroyBuffer(d_.dev, readback_.buf, nullptr);
        if (readback_.mem)
            d_.vkFreeMemory(d_.dev, readback_.mem, nullptr);
    }

    bool init(SDL_Window* window, std::string* err)
    {
        if (!d_.dma_buf) {
            *err = d_.name + " shares no DMA-BUFs";
            return false;
        }
        const SDL_PropertiesID props = SDL_GetWindowProperties(window);
        dpy_ = static_cast<wl_display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
        parent_ = static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
        if (!dpy_ || !parent_ || !WAYLAND_wl_proxy_marshal_flags) {
            *err = "not a Wayland window";
            return false;
        }
        drm_format_ = format_ == VK_FORMAT_B8G8R8A8_UNORM ? fourcc('X', 'R', '2', '4') : fourcc('X', 'B', '2', '4');
        queue_ = WAYLAND_wl_display_create_queue(dpy_);
        wrapper_ = static_cast<wl_display*>(WAYLAND_wl_proxy_create_wrapper(dpy_));
        if (!queue_ || !wrapper_) {
            *err = "no Wayland event queue";
            return false;
        }
        WAYLAND_wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper_), queue_);
        registry_ = wl_display_get_registry(wrapper_);
        static const wl_registry_listener rl = {
            [](void* self, wl_registry* r, uint32_t name, const char* iface, uint32_t version) {
                static_cast<Layers*>(self)->global(r, name, iface, version);
            },
            [](void*, wl_registry*, uint32_t) {},
        };
        wl_registry_add_listener(registry_, &rl, this);
        // the globals, then the dmabuf's formats (their events follow the bind)
        if (!roundtrip() || !roundtrip()) {
            *err = "Wayland roundtrip failed";
            return false;
        }
        if (!compositor_ || !subcompositor_ || !viewporter_ || !dmabuf_) {
            *err = std::string("the compositor lacks ") +
                   (!compositor_ ? "wl_compositor 4" : !subcompositor_ ? "wl_subcompositor" :
                    !viewporter_ ? "wp_viewporter" : "zwp_linux_dmabuf_v1 3");
            return false;
        }
        if (!pick_modifiers(err))
            return false;
        return true;
    }

    bool update(const std::vector<Layer>& layers, const Viewport& vp, uint32_t win_w, uint32_t win_h, float density,
                uint64_t number, bool* parent_commit, bool* timed) override
    {
        *parent_commit = false;
        *timed = false;
        pump();
        // the layers drawn: one slot each, in order (later ones above)
        std::vector<const Layer*> shown;
        for (const Layer& l : layers) {
            const DecodedPicture& p = l.picture;
            const bool drawable = p.kind == DecodedPicture::Kind::Vulkan || p.kind == DecodedPicture::Kind::I420 ||
                                  p.kind == DecodedPicture::Kind::Rgb;
            if (!p || !drawable || !l.src_width || !l.src_height || !l.width || !l.height) {
                skipped_++;
                continue;
            }
            shown.push_back(&l);
        }
        while (slots_.size() > shown.size()) {
            free_slot(slots_.back());
            slots_.pop_back();
            *parent_commit = true;
        }
        while (slots_.size() < shown.size()) {
            Slot s;
            if (!make_slot(s))
                return false;
            slots_.push_back(std::move(s));
            *parent_commit = true;
        }
        // each layer's buffer: a free one of its size, drawn in one submission
        std::vector<Buffer*> drawn(shown.size(), nullptr);
        // where each goes, in the window's logical units (whole ones). The far
        // edges are rounded, not the size: surfaces side by side in the desktop
        // stay so (a size rounded on its own left a line between them)
        const float d = density > 0 ? density : 1.0f;
        std::vector<PixelRect> places;
        for (const Layer* l : shown) {
            auto unit = [d](float px) { return static_cast<int32_t>(std::lround(std::clamp(px / d, -1e6f, 1e6f))); };
            PixelRect r;
            r.x = unit(vp.to_drawable_x(static_cast<float>(l->x)));
            r.y = unit(vp.to_drawable_y(static_cast<float>(l->y)));
            r.w = static_cast<uint32_t>(
                std::max(1, unit(vp.to_drawable_x(static_cast<float>(l->x) + static_cast<float>(l->width))) - r.x));
            r.h = static_cast<uint32_t>(
                std::max(1, unit(vp.to_drawable_y(static_cast<float>(l->y) + static_cast<float>(l->height))) - r.y));
            places.push_back(r);
        }
        // all the buffers before anything is recorded: one of another size is
        // freed, which waits for the drawing (and ends what is being recorded)
        for (size_t i = 0; i < shown.size(); i++) {
            const Layer& l = *shown[i];
            // the compositor scales linearly: a picture enlarged another way is
            // drawn at the size it is shown at
            const float sx = static_cast<float>(l.width) * vp.scale_x() / static_cast<float>(l.src_width);
            const float sy = static_cast<float>(l.height) * vp.scale_y() / static_cast<float>(l.src_height);
            uint32_t bw = l.src_width, bh = l.src_height;
            if (filter_steepness(l.filter, sx) > 1 || filter_steepness(l.filter, sy) > 1) {
                const auto pw = static_cast<uint32_t>(std::lround(static_cast<float>(places[i].w) * d));
                const auto ph = static_cast<uint32_t>(std::lround(static_cast<float>(places[i].h) * d));
                if (pw <= 2 * win_w && ph <= 2 * win_h)  // a target no window shows: as it is
                    bw = pw, bh = ph;
            }
            drawn[i] = free_buffer(slots_[i], bw, bh);
            if (!drawn[i])
                busy_skips_++;  // all with the compositor: this layer keeps its last
        }
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        for (size_t i = 0; i < shown.size(); i++) {
            const Layer& l = *shown[i];
            Buffer* b = drawn[i];
            if (!b)
                continue;
            const uint32_t bw = b->w, bh = b->h;
            if (!cmd && !(cmd = draw_->begin()))
                return false;
            Layer one = l;
            one.x = one.y = 0;
            one.width = bw, one.height = bh;
            const Viewport same = Viewport::fit(bw, bh, bw, bh, false);
            VkImageLayout at = VK_IMAGE_LAYOUT_GENERAL;
            VkAccessFlags wrote = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            if (b->draw) {
                draw_->record(cmd, b->draw, b->view, b->w, b->h, {one}, same, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                copy_in(cmd, *b);
                at = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                wrote = VK_ACCESS_TRANSFER_WRITE_BIT;
            } else {
                draw_->record(cmd, b->image, b->view, b->w, b->h, {one}, same, VK_IMAGE_LAYOUT_GENERAL);
            }
            // to the compositor (another queue family's)
            VkImageMemoryBarrier rb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            rb.srcAccessMask = wrote;
            rb.oldLayout = at;
            rb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            rb.srcQueueFamilyIndex = d_.family;
            rb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
            rb.image = b->image;
            rb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            d_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                    nullptr, 0, nullptr, 1, &rb);
        }
        if (cmd) {
            if (!draw_->submit(VK_NULL_HANDLE, VK_NULL_HANDLE))
                return false;
            draw_->finish();  // done before the compositor reads
        }
        // the largest layer's commit tells the screen time
        size_t primary = 0;
        for (size_t i = 1; i < shown.size(); i++)
            if (uint64_t{shown[i]->width} * shown[i]->height >
                uint64_t{shown[primary]->width} * shown[primary]->height)
                primary = i;
        for (size_t i = 0; i < shown.size(); i++) {
            const Layer& l = *shown[i];
            Slot& s = slots_[i];
            const int32_t x = places[i].x, y = places[i].y;
            const int32_t dw = static_cast<int32_t>(places[i].w), dh = static_cast<int32_t>(places[i].h);
            if (!s.placed || x != s.x || y != s.y) {
                wl_subsurface_set_position(s.sub, x, y);  // the parent's state
                *parent_commit = true;
            }
            const bool resized = !s.placed || dw != s.dst_w || dh != s.dst_h;
            if (resized)
                wp_viewport_set_destination(s.viewport, dw, dh);
            s.x = x, s.y = y, s.dst_w = dw, s.dst_h = dh, s.placed = true;
            Buffer* b = drawn[i];
            if (!b && !resized)
                continue;
            if (b) {
                wl_surface_attach(s.surface, b->buffer, 0, 0);
                wl_surface_damage_buffer(s.surface, 0, 0, static_cast<int32_t>(b->w), static_cast<int32_t>(b->h));
                b->busy = true;
                s.last = b;
                buffers_attached_++;
            }
            if (i == primary && number && presentation_ && b) {
                feedback(s.surface, number);
                *timed = true;
            }
            wl_surface_commit(s.surface);
        }
        WAYLAND_wl_display_flush(dpy_);
        return true;
    }

    std::vector<Presented> take_presented(int64_t* refresh_ns) override
    {
        pump();
        std::lock_guard lk(mx_);
        *refresh_ns = refresh_ns_;
        return std::exchange(presented_, {});
    }

    uint64_t skipped() const override { return skipped_; }

    std::vector<Shown> shown() const override
    {
        std::vector<Shown> out;
        for (const Slot& s : slots_) {
            Shown sh;
            if (s.last) {
                sh.w = s.last->w, sh.h = s.last->h;
                sh.modifier = s.last->modifier;
            }
            sh.x = s.x, sh.y = s.y, sh.dst_w = s.dst_w, sh.dst_h = s.dst_h;
            out.push_back(sh);
        }
        return out;
    }

    std::vector<uint8_t> read_layer(size_t index) override
    {
        if (index >= slots_.size() || !slots_[index].last)
            return {};
        const Buffer& b = *slots_[index].last;
        const VkDeviceSize size = VkDeviceSize{b.w} * b.h * 4;
        if (readback_.size < size) {
            if (readback_.buf)
                d_.vkDestroyBuffer(d_.dev, readback_.buf, nullptr);
            if (readback_.mem)
                d_.vkFreeMemory(d_.dev, readback_.mem, nullptr);
            readback_ = {};
            VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bc.size = size;
            bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (d_.vkCreateBuffer(d_.dev, &bc, nullptr, &readback_.buf) != VK_SUCCESS)
                return {};
            VkMemoryRequirements mr{};
            d_.vkGetBufferMemoryRequirements(d_.dev, readback_.buf, &mr);
            const int type = d_.memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ma.allocationSize = mr.size;
            ma.memoryTypeIndex = static_cast<uint32_t>(type);
            if (type < 0 || d_.vkAllocateMemory(d_.dev, &ma, nullptr, &readback_.mem) != VK_SUCCESS ||
                d_.vkBindBufferMemory(d_.dev, readback_.buf, readback_.mem, 0) != VK_SUCCESS)
                return {};
            readback_.size = size;
        }
        VkCommandBuffer cmd = draw_->begin();
        if (!cmd)
            return {};
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        ib.dstQueueFamilyIndex = d_.family;
        ib.image = b.image;
        ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                0, nullptr, 1, &ib);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {b.w, b.h, 1};
        d_.vkCmdCopyImageToBuffer(cmd, b.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_.buf, 1, &c);
        std::swap(ib.oldLayout, ib.newLayout);
        std::swap(ib.srcQueueFamilyIndex, ib.dstQueueFamilyIndex);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        ib.dstAccessMask = 0;
        d_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                nullptr, 0, nullptr, 1, &ib);
        if (!draw_->submit(VK_NULL_HANDLE, VK_NULL_HANDLE))
            return {};
        draw_->finish();
        void* map = nullptr;
        if (d_.vkMapMemory(d_.dev, readback_.mem, 0, size, 0, &map) != VK_SUCCESS)
            return {};
        std::vector<uint8_t> out(static_cast<const uint8_t*>(map), static_cast<const uint8_t*>(map) + size);
        d_.vkUnmapMemory(d_.dev, readback_.mem);
        return out;
    }

    std::string stats_text() const override
    {
        size_t buffers = 0;
        for (const Slot& s : slots_)
            buffers += s.buffers.size();
        return std::string(copy_ ? "copied " : "") + "layers " + std::to_string(slots_.size()) + " buffers " + std::to_string(buffers) + " busy_skips " +
               std::to_string(busy_skips_);
    }

    // the compositor's events
    void global(wl_registry* r, uint32_t name, const char* iface, uint32_t version)
    {
        if (!std::strcmp(iface, wl_compositor_interface.name) && version >= 4)
            compositor_ = static_cast<wl_compositor*>(wl_registry_bind(r, name, &wl_compositor_interface, 4));
        else if (!std::strcmp(iface, wl_subcompositor_interface.name))
            subcompositor_ = static_cast<wl_subcompositor*>(wl_registry_bind(r, name, &wl_subcompositor_interface, 1));
        else if (!std::strcmp(iface, wp_viewporter_interface.name))
            viewporter_ = static_cast<wp_viewporter*>(wl_registry_bind(r, name, &wp_viewporter_interface, 1));
        else if (!std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && version >= 3) {
            // 3: the formats and modifiers as events (4 on: a feedback object)
            dmabuf_ = static_cast<zwp_linux_dmabuf_v1*>(wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 3));
            static const zwp_linux_dmabuf_v1_listener dl = {
                [](void*, zwp_linux_dmabuf_v1*, uint32_t) {},
                [](void* self, zwp_linux_dmabuf_v1*, uint32_t format, uint32_t hi, uint32_t lo) {
                    auto* l = static_cast<Layers*>(self);
                    if (format == l->drm_format_)
                        l->offered_.push_back(uint64_t{hi} << 32 | lo);
                },
            };
            zwp_linux_dmabuf_v1_add_listener(dmabuf_, &dl, this);
        } else if (!std::strcmp(iface, wp_presentation_interface.name)) {
            presentation_ = static_cast<wp_presentation*>(wl_registry_bind(r, name, &wp_presentation_interface, 1));
            static const wp_presentation_listener pl = {
                [](void* self, wp_presentation*, uint32_t clk) { static_cast<Layers*>(self)->clock_id_ = clk; },
            };
            wp_presentation_add_listener(presentation_, &pl, this);
        }
    }

    void presented(Feedback* f, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec, uint32_t refresh)
    {
        int64_t ns = (int64_t{sec_hi} << 32 | sec_lo) * 1'000'000'000 + nsec;
        if (clock_id_ != CLOCK_MONOTONIC) {
            // to the steady clock (CLOCK_MONOTONIC), through now on both
            timespec a{}, b{};
            clock_gettime(static_cast<clockid_t>(clock_id_), &a);
            clock_gettime(CLOCK_MONOTONIC, &b);
            ns += (int64_t{b.tv_sec} - a.tv_sec) * 1'000'000'000 + (b.tv_nsec - a.tv_nsec);
        }
        std::lock_guard lk(mx_);
        presented_.push_back({f->number, std::max<int64_t>(ns, 1)});
        if (refresh)
            refresh_ns_ = refresh;
    }

    void discarded(Feedback* f)
    {
        std::lock_guard lk(mx_);
        presented_.push_back({f->number, 0});
    }

    void done(Feedback* f)
    {
        wp_presentation_feedback_destroy(f->fb);
        {
            std::lock_guard lk(mx_);
            feedbacks_.erase(std::remove(feedbacks_.begin(), feedbacks_.end(), f), feedbacks_.end());
        }
        delete f;
    }

private:
    struct HostBuffer
    {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
    };

    // the drawn picture into the shared image (its old contents dropped)
    void copy_in(VkCommandBuffer cmd, const Buffer& b)
    {
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = b.image;
        ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                0, nullptr, 1, &ib);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.extent = {b.w, b.h, 1};
        d_.vkCmdCopyImage(cmd, b.draw, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    }

    // a sync on our queue, its events dispatched until it is done
    bool roundtrip()
    {
        bool done = false;
        wl_callback* cb = wl_display_sync(wrapper_);
        static const wl_callback_listener cl = {
            [](void* flag, wl_callback*, uint32_t) { *static_cast<bool*>(flag) = true; },
        };
        wl_callback_add_listener(cb, &cl, &done);
        int r = 0;
        while (!done && r >= 0)
            r = WAYLAND_wl_display_dispatch_queue(dpy_, queue_);
        wl_callback_destroy(cb);
        return done;
    }

    // what came on our queue, without blocking (SDL reads the socket too)
    void pump()
    {
        std::lock_guard lk(pump_mx_);
        while (WAYLAND_wl_display_prepare_read_queue(dpy_, queue_) != 0)
            WAYLAND_wl_display_dispatch_queue_pending(dpy_, queue_);
        WAYLAND_wl_display_flush(dpy_);
        pollfd p{WAYLAND_wl_display_get_fd(dpy_), POLLIN, 0};
        if (poll(&p, 1, 0) > 0)
            WAYLAND_wl_display_read_events(dpy_);
        else
            WAYLAND_wl_display_cancel_read(dpy_);
        WAYLAND_wl_display_dispatch_queue_pending(dpy_, queue_);
    }

    // the modifiers both take for the buffers: offered by the compositor,
    // drawable and exportable by the device, one memory plane
    bool pick_modifiers(std::string* err)
    {
        VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 fp{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        fp.pNext = &list;
        d_.vkGetPhysicalDeviceFormatProperties2(d_.phys, format_, &fp);
        std::vector<VkDrmFormatModifierPropertiesEXT> mods(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = mods.data();
        d_.vkGetPhysicalDeviceFormatProperties2(d_.phys, format_, &fp);
        std::string theirs, ours;
        for (const uint64_t m : offered_)
            theirs += (theirs.empty() ? "" : " ") + hex(m);
        for (const auto& m : mods)
            if (m.drmFormatModifierPlaneCount == 1)
                ours += (ours.empty() ? "" : " ") + hex(m.drmFormatModifier);
        // drawn into, else (another GPU's compositor: its tilings not the
        // device's, linear one it can only copy into) copied into
        for (const bool copy : {false, true}) {
            copy_ = copy;
            take_modifiers(mods);
            if (!modifiers_.empty())
                return true;
        }
        *err = "no DMA-BUF modifier both the compositor (" + theirs + ") and " + d_.name + " (" + ours + ") take";
        return false;
    }

    VkImageUsageFlags shared_usage() const
    {
        return VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               (copy_ ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    }

    void take_modifiers(const std::vector<VkDrmFormatModifierPropertiesEXT>& mods)
    {
        const VkFormatFeatureFlags need =
            copy_ ? VK_FORMAT_FEATURE_TRANSFER_DST_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        for (const auto& m : mods) {
            if (m.drmFormatModifierPlaneCount != 1 || (m.drmFormatModifierTilingFeatures & need) != need ||
                std::find(offered_.begin(), offered_.end(), m.drmFormatModifier) == offered_.end())
                continue;
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
            mi.drmFormatModifier = m.drmFormatModifier;
            mi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkPhysicalDeviceExternalImageFormatInfo ei{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            ei.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            ei.pNext = &mi;
            VkPhysicalDeviceImageFormatInfo2 ii{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            ii.pNext = &ei;
            ii.format = format_;
            ii.type = VK_IMAGE_TYPE_2D;
            ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            ii.usage = shared_usage();
            VkExternalImageFormatProperties ep{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 ip{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            ip.pNext = &ep;
            if (d_.vkGetPhysicalDeviceImageFormatProperties2(d_.phys, &ii, &ip) == VK_SUCCESS &&
                (ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
                modifiers_.push_back(m.drmFormatModifier);
        }
    }

    bool make_slot(Slot& s)
    {
        s.surface = wl_compositor_create_surface(compositor_);
        if (!s.surface)
            return false;
        // above the window's surface and the layers before; input goes to the window
        s.sub = wl_subcompositor_get_subsurface(subcompositor_, s.surface, parent_);
        s.viewport = wp_viewporter_get_viewport(viewporter_, s.surface);
        if (!s.sub || !s.viewport)
            return false;
        wl_subsurface_set_desync(s.sub);
        wl_region* none = wl_compositor_create_region(compositor_);
        wl_surface_set_input_region(s.surface, none);
        wl_region_destroy(none);
        return true;
    }

    void free_slot(Slot& s)
    {
        draw_->finish();
        for (auto& b : s.buffers)
            free_buffer_objects(*b);
        s.buffers.clear();
        if (s.viewport)
            wp_viewport_destroy(s.viewport);
        if (s.sub)
            wl_subsurface_destroy(s.sub);
        if (s.surface)
            wl_surface_destroy(s.surface);
        s = {};
    }

    void free_buffer_objects(Buffer& b)
    {
        if (b.buffer)
            wl_buffer_destroy(b.buffer);
        if (b.view)
            d_.vkDestroyImageView(d_.dev, b.view, nullptr);
        if (b.draw)
            d_.vkDestroyImage(d_.dev, b.draw, nullptr);
        if (b.draw_mem)
            d_.vkFreeMemory(d_.dev, b.draw_mem, nullptr);
        if (b.image)
            d_.vkDestroyImage(d_.dev, b.image, nullptr);
        if (b.mem)
            d_.vkFreeMemory(d_.dev, b.mem, nullptr);
    }

    // a buffer of w x h the compositor is not reading: free, or a new one
    Buffer* free_buffer(Slot& s, uint32_t w, uint32_t h)
    {
        // another size: the old ones go once released
        for (auto it = s.buffers.begin(); it != s.buffers.end();) {
            if (((*it)->w != w || (*it)->h != h) && !(*it)->busy) {
                if (s.last == it->get())
                    s.last = nullptr;
                draw_->finish();
                free_buffer_objects(**it);
                it = s.buffers.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& b : s.buffers)
            if (!b->busy && b->w == w && b->h == h)
                return b.get();
        if (s.buffers.size() >= kBuffers)
            return nullptr;
        auto b = std::make_unique<Buffer>();
        b->owner = this;
        b->w = w, b->h = h;
        if (!make_buffer(*b)) {
            free_buffer_objects(*b);
            return nullptr;
        }
        s.buffers.push_back(std::move(b));
        return s.buffers.back().get();
    }

    // a Vulkan image with a shared modifier, exported, wrapped as a wl_buffer
    bool make_buffer(Buffer& b)
    {
        VkImageDrmFormatModifierListCreateInfoEXT ml{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        ml.drmFormatModifierCount = static_cast<uint32_t>(modifiers_.size());
        ml.pDrmFormatModifiers = modifiers_.data();
        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        ext.pNext = &ml;
        VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ic.pNext = &ext;
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = format_;
        ic.extent = {b.w, b.h, 1};
        ic.mipLevels = 1;
        ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ic.usage = shared_usage();
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (copy_) {
            VkImageCreateInfo dc = ic;
            dc.pNext = nullptr;
            dc.tiling = VK_IMAGE_TILING_OPTIMAL;
            dc.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            if (d_.vkCreateImage(d_.dev, &dc, nullptr, &b.draw) != VK_SUCCESS) {
                b.draw = VK_NULL_HANDLE;
                return false;
            }
            VkMemoryRequirements dr{};
            d_.vkGetImageMemoryRequirements(d_.dev, b.draw, &dr);
            VkMemoryAllocateInfo da{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            da.allocationSize = dr.size;
            const int dt = d_.memory_type(dr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            da.memoryTypeIndex = static_cast<uint32_t>(dt);
            if (dt < 0 || d_.vkAllocateMemory(d_.dev, &da, nullptr, &b.draw_mem) != VK_SUCCESS) {
                b.draw_mem = VK_NULL_HANDLE;
                return false;
            }
            if (d_.vkBindImageMemory(d_.dev, b.draw, b.draw_mem, 0) != VK_SUCCESS)
                return false;
        }
        if (d_.vkCreateImage(d_.dev, &ic, nullptr, &b.image) != VK_SUCCESS) {
            b.image = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements mr{};
        d_.vkGetImageMemoryRequirements(d_.dev, b.image, &mr);
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = b.image;
        VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        exp.pNext = &ded;
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ma.pNext = &exp;
        ma.allocationSize = mr.size;
        // copied for another GPU: in system memory, which that one can map
        // (Intel's driver fails on a discrete GPU's video memory, ENOMEM)
        int type = -1;
        for (uint32_t i = 0; copy_ && type < 0 && i < d_.mem.memoryTypeCount; i++)
            if ((mr.memoryTypeBits & 1u << i) && !(d_.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                type = static_cast<int>(i);
        if (type < 0)
            type = d_.memory_type(mr.memoryTypeBits, copy_ ? 0 : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0)
            type = d_.memory_type(mr.memoryTypeBits, 0);
        if (copy_ && (d_.mem.memoryTypes[type < 0 ? 0 : type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            std::fprintf(stderr, "urdpc: layers: %s exports only video memory for another GPU\n", d_.name.c_str());
            return false;
        }
        ma.memoryTypeIndex = static_cast<uint32_t>(type);
        if (type < 0 || d_.vkAllocateMemory(d_.dev, &ma, nullptr, &b.mem) != VK_SUCCESS) {
            b.mem = VK_NULL_HANDLE;
            return false;
        }
        VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vc.image = b.draw ? b.draw : b.image;
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = format_;
        vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (d_.vkBindImageMemory(d_.dev, b.image, b.mem, 0) != VK_SUCCESS ||
            d_.vkCreateImageView(d_.dev, &vc, nullptr, &b.view) != VK_SUCCESS) {
            b.view = VK_NULL_HANDLE;
            return false;
        }
        VkImageDrmFormatModifierPropertiesEXT mp{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        if (d_.vkGetImageDrmFormatModifierPropertiesEXT(d_.dev, b.image, &mp) != VK_SUCCESS)
            return false;
        b.modifier = mp.drmFormatModifier;
        const VkImageSubresource sr{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout pl{};
        d_.vkGetImageSubresourceLayout(d_.dev, b.image, &sr, &pl);
        VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gi.memory = b.mem;
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int fd = -1;
        if (d_.vkGetMemoryFdKHR(d_.dev, &gi, &fd) != VK_SUCCESS)
            return false;
        zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(dmabuf_);
        zwp_linux_buffer_params_v1_add(params, fd, 0, static_cast<uint32_t>(pl.offset),
                                       static_cast<uint32_t>(pl.rowPitch), static_cast<uint32_t>(b.modifier >> 32),
                                       static_cast<uint32_t>(b.modifier & 0xffffffff));
        b.buffer = zwp_linux_buffer_params_v1_create_immed(params, static_cast<int32_t>(b.w),
                                                           static_cast<int32_t>(b.h), drm_format_, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        WAYLAND_wl_display_flush(dpy_);
        ::close(fd);  // sent (libwayland's own copy)
        if (!b.buffer)
            return false;
        static const wl_buffer_listener bl = {
            [](void* buf, wl_buffer*) { static_cast<Buffer*>(buf)->busy = false; },
        };
        wl_buffer_add_listener(b.buffer, &bl, &b);
        return true;
    }

    void feedback(wl_surface* surface, uint64_t number)
    {
        auto* f = new Feedback;
        f->owner = this;
        f->number = number;
        f->fb = wp_presentation_feedback(presentation_, surface);
        static const wp_presentation_feedback_listener fl = {
            [](void*, struct wp_presentation_feedback*, wl_output*) {},
            [](void* p, struct wp_presentation_feedback*, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec, uint32_t refresh,
               uint32_t, uint32_t, uint32_t) {
                auto* fb = static_cast<Feedback*>(p);
                fb->owner->presented(fb, sec_hi, sec_lo, nsec, refresh);
                fb->owner->done(fb);
            },
            [](void* p, struct wp_presentation_feedback*) {
                auto* fb = static_cast<Feedback*>(p);
                fb->owner->discarded(fb);
                fb->owner->done(fb);
            },
        };
        wp_presentation_feedback_add_listener(f->fb, &fl, f);
        std::lock_guard lk(mx_);
        feedbacks_.push_back(f);
    }

    const vk::Device& d_;
    VulkanDraw* draw_;
    VkFormat format_;
    uint32_t drm_format_ = 0;
    wl_display* dpy_ = nullptr;
    wl_surface* parent_ = nullptr;
    wl_event_queue* queue_ = nullptr;
    wl_display* wrapper_ = nullptr;  // the display's proxy on our queue
    wl_registry* registry_ = nullptr;
    wl_compositor* compositor_ = nullptr;
    wl_subcompositor* subcompositor_ = nullptr;
    wp_viewporter* viewporter_ = nullptr;
    zwp_linux_dmabuf_v1* dmabuf_ = nullptr;
    wp_presentation* presentation_ = nullptr;
    uint32_t clock_id_ = CLOCK_MONOTONIC;
    std::vector<uint64_t> offered_;    // the compositor's modifiers for drm_format_
    std::vector<uint64_t> modifiers_;  // and the device's
    bool copy_ = false;                // the device draws into none of them: copied in
    std::vector<Slot> slots_;
    std::vector<Feedback*> feedbacks_;
    std::mutex pump_mx_;  // one thread dispatches at a time
    mutable std::mutex mx_;
    std::vector<Presented> presented_;
    int64_t refresh_ns_ = 0;
    uint64_t skipped_ = 0, busy_skips_ = 0, buffers_attached_ = 0;
    HostBuffer readback_;
};

}  // namespace

std::unique_ptr<WaylandLayers> WaylandLayers::make(const vk::Device& dev, SDL_Window* window, VulkanDraw* draw,
                                                   VkFormat format, std::string* err)
{
    auto l = std::make_unique<Layers>(dev, draw, format);
    if (!l->init(window, err))
        return nullptr;
    return l;
}

bool wayland_activate(SDL_Window* window, const std::string& token)
{
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    auto* dpy = static_cast<wl_display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    auto* surface = static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    if (!dpy || !surface || token.empty() || !WAYLAND_wl_proxy_marshal_flags)
        return false;
    // a queue of its own: SDL's events stay SDL's
    wl_event_queue* queue = WAYLAND_wl_display_create_queue(dpy);
    auto* wrapper = static_cast<wl_display*>(WAYLAND_wl_proxy_create_wrapper(dpy));
    if (!queue || !wrapper) {
        if (wrapper)
            WAYLAND_wl_proxy_wrapper_destroy(wrapper);
        if (queue)
            WAYLAND_wl_event_queue_destroy(queue);
        return false;
    }
    WAYLAND_wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
    struct Found {
        xdg_activation_v1* activation = nullptr;
    } found;
    wl_registry* registry = wl_display_get_registry(wrapper);
    static const wl_registry_listener rl = {
        [](void* data, wl_registry* r, uint32_t name, const char* iface, uint32_t) {
            if (std::strcmp(iface, xdg_activation_v1_interface.name) == 0)
                static_cast<Found*>(data)->activation =
                    static_cast<xdg_activation_v1*>(wl_registry_bind(r, name, &xdg_activation_v1_interface, 1));
        },
        [](void*, wl_registry*, uint32_t) {},
    };
    wl_registry_add_listener(registry, &rl, &found);
    bool done = false;
    wl_callback* cb = wl_display_sync(wrapper);
    static const wl_callback_listener cl = {
        [](void* flag, wl_callback*, uint32_t) { *static_cast<bool*>(flag) = true; },
    };
    wl_callback_add_listener(cb, &cl, &done);
    int r = 0;
    while (!done && r >= 0)
        r = WAYLAND_wl_display_dispatch_queue(dpy, queue);
    wl_callback_destroy(cb);
    const bool ok = found.activation != nullptr;
    if (ok) {
        xdg_activation_v1_activate(found.activation, token.c_str(), surface);
        xdg_activation_v1_destroy(found.activation);
    }
    wl_registry_destroy(registry);
    WAYLAND_wl_display_flush(dpy);
    WAYLAND_wl_proxy_wrapper_destroy(wrapper);
    WAYLAND_wl_event_queue_destroy(queue);
    return ok;
}

}  // namespace urdpc
