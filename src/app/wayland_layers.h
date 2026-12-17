// SPDX-License-Identifier: GPL-3.0-or-later
// Decoded pictures as Wayland subsurfaces of the window: the layers mode of
// the Linux presenter, what DirectComposition
// visuals are on Windows (dcomp_layers.h) and Core Animation layers on macOS.
// Each layer is a subsurface (desynchronized: its commits show at once) with
// buffers of its picture's size, placed and scaled by the compositor
// (wp_viewporter) as it composes; no full-window pass of our own.
//
// The buffers are Vulkan images shared as DMA-BUFs (zwp_linux_dmabuf_v1, a
// modifier both sides take), the pictures drawn into them at their size by
// vulkan_draw.h (the decoders' NV12 converted there: the compositor's NV12
// conversion has no defined matrix or range without a colour representation
// protocol). The draw is waited for before a buffer is attached; a buffer is
// drawn again only once the compositor released it. Where the device draws
// into none of the compositor's modifiers (the compositor on another GPU),
// the picture is drawn into an image of its own and copied into a linear
// buffer in system memory.
//
// The window's own surface (the presenter's swap chain) shows black under
// the layers. A subsurface's position is the parent's state: update() says
// when the parent must commit (a layer added, moved or resized).
//
// Screen times: wp_presentation feedback of the largest layer's commit.
// The functions of libwayland-client are SDL's (it loaded them for its
// Wayland video driver); X11 windows have no layers mode.
//
// Called on the presenting thread, take_presented() from any.
#pragma once

#include <SDL3/SDL_video.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "app/vulkan_api.h"
#include "present/picture.h"
#include "present/viewport.h"

namespace urdpc {

class VulkanDraw;

class WaylandLayers
{
public:
    // over `window` (a Wayland one), on `dev`; `draw` (made for `format`)
    // draws the pictures into the layers' buffers and outlives this. Null and
    // *err where the window, the compositor or the device cannot.
    static std::unique_ptr<WaylandLayers> make(const vk::Device& dev, SDL_Window* window, VulkanDraw* draw,
                                               VkFormat format, std::string* err);
    virtual ~WaylandLayers() = default;

    // the layers placed by `vp` in the window of `w` x `h` pixels (`density`
    // pixels per logical unit): each one's buffer drawn and committed.
    // *timed: `number` comes back from take_presented() with the screen
    // time (the largest layer drew a new buffer and the compositor tells
    // presentation times). *parent_commit: the window's surface must commit
    // for the layers' places to apply.
    virtual bool update(const std::vector<Layer>& layers, const Viewport& vp, uint32_t w, uint32_t h, float density,
                        uint64_t number, bool* parent_commit, bool* timed) = 0;

    struct Presented
    {
        uint64_t number = 0;
        int64_t ns = 0;  // steady clock; 0: discarded (never shown)
    };
    // the updates' screen times that came since the last call; *refresh_ns:
    // the output's refresh period as the compositor last reported it (0:
    // not known)
    virtual std::vector<Presented> take_presented(int64_t* refresh_ns) = 0;

    // pictures left out (a kind not drawn), in all
    virtual uint64_t skipped() const = 0;
    // what each layer shows (tests): its buffer's size, its place and size
    // on the window in logical units, the buffer's DRM modifier
    struct Shown
    {
        uint32_t w = 0, h = 0;
        int32_t x = 0, y = 0;
        int32_t dst_w = 0, dst_h = 0;
        uint64_t modifier = 0;
    };
    virtual std::vector<Shown> shown() const = 0;
    // a layer's last buffer read back as B G R A (tests); empty on failure
    virtual std::vector<uint8_t> read_layer(size_t index) = 0;
    // "layers n buffers n" for the statistics
    virtual std::string stats_text() const = 0;
};

// A Wayland window brought to the front with another client's activation
// token (xdg-activation, the manager's). False where the window or the
// compositor cannot.
bool wayland_activate(SDL_Window* window, const std::string& token);

}  // namespace urdpc
