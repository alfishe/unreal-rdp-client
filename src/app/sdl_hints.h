// SPDX-License-Identifier: GPL-3.0-or-later
// SDL hints the app sets before SDL_Init.
#pragma once

#include <utility>
#include <vector>

namespace urdpc {

// name, value
std::vector<std::pair<const char*, const char*>> sdl_hints();

}  // namespace urdpc
