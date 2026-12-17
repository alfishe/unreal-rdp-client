// SPDX-License-Identifier: GPL-3.0-or-later
// Built without Wayland's headers or wayland-scanner (as SDL then is): no
// layers mode, the swap chain draws.
#include "app/wayland_layers.h"

namespace urdpc {

std::unique_ptr<WaylandLayers> WaylandLayers::make(const vk::Device&, SDL_Window*, VulkanDraw*, VkFormat,
                                                   std::string* err)
{
    *err = "built without Wayland";
    return nullptr;
}

bool wayland_activate(SDL_Window*, const std::string&)
{
    return false;
}

}  // namespace urdpc
