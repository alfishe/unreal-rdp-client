// SPDX-License-Identifier: GPL-3.0-or-later
// Linux: the hardware decoders' pictures on the GPU (Kind::Vulkan) are the
// Vulkan presenter's alone (SDL's renderer has its own context);
// measurements read them back.
#include "app/picture_texture.h"
#include "app/vulkan_pictures.h"

namespace urdpc {

SDL_Texture* native_picture_texture(SDL_Renderer*, const DecodedPicture&)
{
    SDL_SetError("a picture on the Vulkan presenter's device");
    return nullptr;
}

int native_picture_luma(const DecodedPicture& p, uint32_t x, uint32_t y)
{
    const DecodedPicture m = vk::in_memory(p);
    if (m.kind == DecodedPicture::Kind::None || m.kind == DecodedPicture::Kind::Vulkan)
        return -1;
    return picture_luma(m, x, y);
}

}  // namespace urdpc
