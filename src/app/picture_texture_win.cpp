// SPDX-License-Identifier: GPL-3.0-or-later
// Windows: the hardware decoder's pictures on the GPU (Kind::D3D11) are the
// D3D11 presenter's alone (SDL's renderer has its own device); measurements
// read them back.
#include "app/d3d11_device.h"
#include "app/picture_texture.h"

namespace urdpc {

SDL_Texture* native_picture_texture(SDL_Renderer*, const DecodedPicture&)
{
    SDL_SetError("a picture on the D3D11 presenter's device");
    return nullptr;
}

int native_picture_luma(const DecodedPicture& p, uint32_t x, uint32_t y)
{
    const DecodedPicture m = d3d11::in_memory(p);
    if (m.kind == DecodedPicture::Kind::None || m.kind == DecodedPicture::Kind::D3D11)
        return -1;
    return picture_luma(m, x, y);
}

}  // namespace urdpc
