// SPDX-License-Identifier: GPL-3.0-or-later
// SDL hints the app sets before SDL_Init, and what its video driver means.
#pragma once

#include <utility>
#include <vector>

namespace urdpc {

// name, value
std::vector<std::pair<const char*, const char*>> sdl_hints();

// SDL's video driver (SDL_GetCurrentVideoDriver(), null without one) shows
// no windows: "dummy", "offscreen" (SDL_VIDEODRIVER, for tests). Nobody
// looks at such a run: nothing may be asked in a window either.
bool windowless_video_driver(const char* name);

}  // namespace urdpc
