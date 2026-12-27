// SPDX-License-Identifier: GPL-3.0-or-later
// Metal renderer: the texture aliases the IOSurface planes of the
// CVPixelBuffer, the GPU converts NV12 to RGB while drawing.
#include <CoreVideo/CoreVideo.h>

#include <algorithm>

#include "app/picture_texture.h"

namespace urdpc {
namespace {

// The stream's matrix (VUI); [MS-RDPEGFX] AVC420 uses BT.709 when the
// stream says nothing. The range is the picture's.
SDL_Colorspace colorspace_of(bool bt601, bool full)
{
    if (bt601)
        return full ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED;
    return full ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED;
}

}  // namespace

SDL_Texture* native_picture_texture(SDL_Renderer* r, const DecodedPicture& p)
{
    const bool bgra = p.kind == DecodedPicture::Kind::BGRA;  // a canvas, AVC444 combined
    if (p.kind != DecodedPicture::Kind::CVPixelBuffer && !bgra) {
        SDL_SetError("unknown picture kind");
        return nullptr;
    }
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                          bgra ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_NV12);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
    // the buffer's size, which may be larger than the picture (the software
    // decoder's: whole macroblocks); the picture is the source rectangle
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, static_cast<Sint64>(CVPixelBufferGetWidth(pb)));
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, static_cast<Sint64>(CVPixelBufferGetHeight(pb)));
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
                          bgra ? SDL_COLORSPACE_SRGB : colorspace_of(p.bt601, p.full_range));
    SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_METAL_PIXELBUFFER_POINTER, pb);
    SDL_Texture* t = SDL_CreateTextureWithProperties(r, props);
    SDL_DestroyProperties(props);
    return t;
}

int native_picture_luma(const DecodedPicture& p, uint32_t x, uint32_t y)
{
    if (p.kind != DecodedPicture::Kind::CVPixelBuffer || !p.handle || x >= p.width || y >= p.height)
        return -1;
    auto pb = static_cast<CVPixelBufferRef>(p.handle.get());
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return -1;
    int v = -1;
    if (CVPixelBufferIsPlanar(pb) && CVPixelBufferGetPlaneCount(pb) >= 1 && x < CVPixelBufferGetWidthOfPlane(pb, 0) &&
        y < CVPixelBufferGetHeightOfPlane(pb, 0)) {
        const auto* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        if (base) {
            v = base[y * CVPixelBufferGetBytesPerRowOfPlane(pb, 0) + x];
            if (!p.full_range)
                v = std::clamp((v - 16) * 255 / 219, 0, 255);
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return v;
}

}  // namespace urdpc
