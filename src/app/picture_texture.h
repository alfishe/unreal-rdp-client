// SPDX-License-Identifier: GPL-3.0-or-later
// A renderer texture for a decoded picture: over the decoder's memory where
// the renderer can (hardware decoders), else loaded from it.
#pragma once

#include <SDL3/SDL.h>

#include "app/video_decoder.h"

namespace urdpc {

// Null with SDL_GetError() set if the renderer cannot make one. A texture
// made for a picture serves the later pictures of the same surface (the
// texture cache's key) after picture_update().
SDL_Texture* picture_texture(SDL_Renderer* r, const DecodedPicture& p);

// Brings `t` (from picture_texture() for the same surface) up to the picture:
// loads an I420 picture it does not hold yet; nothing for pictures it wraps.
// False with SDL_GetError() set on failure.
bool picture_update(SDL_Texture* t, const DecodedPicture& p);

// The luma (0..255, full range) of the picture at (x, y), or -1 if it
// cannot be read. For measurements (LatencyProbe), not for drawing.
int picture_luma(const DecodedPicture& p, uint32_t x, uint32_t y);

// The platform's part for its hardware decoder's pictures
// (picture_texture_apple.cpp, picture_texture_none.cpp).
SDL_Texture* native_picture_texture(SDL_Renderer* r, const DecodedPicture& p);
int native_picture_luma(const DecodedPicture& p, uint32_t x, uint32_t y);

}  // namespace urdpc
