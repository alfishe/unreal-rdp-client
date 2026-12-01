// SPDX-License-Identifier: GPL-3.0-or-later
// The renderer's textures for in-memory pictures (I420, and R'G'B' of the
// CPU's AVC444 combine); the hardware decoder's go to the platform's part.
#include <algorithm>

#include "app/picture_texture.h"

namespace urdpc {
namespace {

// the serial of the picture a texture holds
constexpr const char* kSerial = "urdpc.picture.serial";

}  // namespace

SDL_Texture* picture_texture(SDL_Renderer* r, const DecodedPicture& p)
{
    const bool rgb = p.kind == DecodedPicture::Kind::Rgb;
    if (p.kind != DecodedPicture::Kind::I420 && !rgb)
        return native_picture_texture(r, p);
    const SDL_PropertiesID props = SDL_CreateProperties();
    // B G R A bytes: ARGB8888 on little endian machines
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                          rgb ? SDL_PIXELFORMAT_BGRA32 : SDL_PIXELFORMAT_IYUV);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, p.width);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, p.height);
    if (!rgb)
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
                              p.bt601 ? (p.full_range ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED)
                                      : (p.full_range ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED));
    SDL_Texture* t = SDL_CreateTextureWithProperties(r, props);
    SDL_DestroyProperties(props);
    return t;
}

bool picture_update(SDL_Texture* t, const DecodedPicture& p)
{
    const SDL_PropertiesID props = SDL_GetTextureProperties(t);
    if (const RgbPicture* rp = p.rgb()) {
        if (static_cast<uint64_t>(SDL_GetNumberProperty(props, kSerial, 0)) == rp->serial)
            return true;
        if (!SDL_UpdateTexture(t, nullptr, rp->data, rp->stride))
            return false;
        SDL_SetNumberProperty(props, kSerial, static_cast<Sint64>(rp->serial));
        return true;
    }
    const PlanarPicture* pp = p.planar();
    if (!pp)
        return true;
    if (static_cast<uint64_t>(SDL_GetNumberProperty(props, kSerial, 0)) == pp->serial)
        return true;  // presented again: it holds this one already
    if (!SDL_UpdateYUVTexture(t, nullptr, pp->plane[0], pp->stride[0], pp->plane[1], pp->stride[1], pp->plane[2],
                              pp->stride[2]))
        return false;
    SDL_SetNumberProperty(props, kSerial, static_cast<Sint64>(pp->serial));
    return true;
}

int picture_luma(const DecodedPicture& p, uint32_t x, uint32_t y)
{
    if (const RgbPicture* rp = p.rgb()) {
        if (x >= p.width || y >= p.height)
            return -1;
        const uint8_t* px = rp->data + static_cast<size_t>(y) * static_cast<size_t>(rp->stride) + 4 * x;
        return (2126 * px[2] + 7152 * px[1] + 722 * px[0] + 5000) / 10000;  // BT.709 luma of R'G'B'
    }
    if (p.kind != DecodedPicture::Kind::I420)
        return native_picture_luma(p, x, y);
    const PlanarPicture* pp = p.planar();
    if (!pp || x >= p.width || y >= p.height)
        return -1;
    int v = pp->plane[0][static_cast<size_t>(y) * static_cast<size_t>(pp->stride[0]) + x];
    if (!p.full_range)
        v = std::clamp((v - 16) * 255 / 219, 0, 255);
    return v;
}

}  // namespace urdpc
