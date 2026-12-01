// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/sdl_hints.h"

#include <SDL3/SDL_hints.h>

namespace urdpc {

std::vector<std::pair<const char*, const char*>> sdl_hints()
{
    return {
        // macOS: SDL hides the menu bar for good when full screen is entered
        // with SDL_SetWindowFullscreen() (-f, Ctrl+Alt+Enter), as games
        // want. A desktop is used like any other app: the menu bar and the
        // window buttons come up when the pointer goes to the top.
        {SDL_HINT_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY, "1"},
    };
}

}  // namespace urdpc
