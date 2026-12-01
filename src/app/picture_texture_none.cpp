// SPDX-License-Identifier: GPL-3.0-or-later
// Platforms without a hardware decoder of ours yet: no pictures of theirs.
#include "app/picture_texture.h"

namespace urdpc {

SDL_Texture* native_picture_texture(SDL_Renderer*, const DecodedPicture&)
{
    SDL_SetError("unknown picture kind");
    return nullptr;
}

int native_picture_luma(const DecodedPicture&, uint32_t, uint32_t)
{
    return -1;
}

}  // namespace urdpc
