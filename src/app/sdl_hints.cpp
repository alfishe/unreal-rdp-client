// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/sdl_hints.h"

#include <SDL3/SDL_hints.h>

#include <string_view>

namespace urdpc {

std::vector<std::pair<const char*, const char*>> sdl_hints()
{
    return {
        // macOS: SDL hides the menu bar for good when full screen is entered
        // with SDL_SetWindowFullscreen() (-f, Ctrl+Alt+Enter), as games
        // want. A desktop is used like any other app: the menu bar and the
        // window buttons come up when the pointer goes to the top.
        {SDL_HINT_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY, "1"},
        // SIGINT and SIGTERM end the session cleanly (quit_signals.h), not
        // as an SDL quit event the native frontend does not read
        {SDL_HINT_NO_SIGNAL_HANDLERS, "1"},
        // Linux: the window's Wayland app_id and X11 class, which the desktop
        // finds urdpc.desktop and its icon by
        {SDL_HINT_APP_ID, "urdpc"},
        // Windows: the window class's icons from urdpc.exe's icon (resource 1)
        {SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1"},
        {SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1"},
    };
}

bool windowless_video_driver(const char* name)
{
    const std::string_view n = name ? name : "";
    return n == "dummy" || n == "offscreen";
}

}  // namespace urdpc
