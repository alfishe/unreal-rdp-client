// SPDX-License-Identifier: GPL-3.0-or-later
// The system clipboard as a LocalClipboard (clip_sync.h): NSPasteboard on
// macOS, the Win32 clipboard on Windows (system_clipboard_win.cpp), SDL's
// clipboard elsewhere (Wayland, X11; system_clipboard_sdl.cpp).
#pragma once

#include <memory>
#include <string>

#include "app/clip_sync.h"

namespace urdpc {

// nullptr where there is none (SDL's: before SDL's video is up). `name`
// (macOS): a private pasteboard of that name (tests); empty: the general
// one, what the user copies to. SDL and Windows have only the one. On
// Windows URDPC_SDL_CLIPBOARD=1 takes SDL's instead (text and images only;
// for A/B tests). UI thread: Windows' delivers what others paste through a
// window of that thread.
std::unique_ptr<LocalClipboard> make_system_clipboard(const std::string& name = {});

// SDL's (system_clipboard_sdl.cpp), wherever it is built
std::unique_ptr<LocalClipboard> make_sdl_clipboard();

}  // namespace urdpc
