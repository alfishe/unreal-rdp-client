// SPDX-License-Identifier: GPL-3.0-or-later
// The system clipboard as a LocalClipboard (clip_sync.h): NSPasteboard on
// macOS, SDL's clipboard elsewhere (Wayland, X11; system_clipboard_sdl.cpp).
#pragma once

#include <memory>
#include <string>

#include "app/clip_sync.h"

namespace urdpc {

// nullptr where there is none (SDL's: before SDL's video is up). `name`
// (macOS): a private pasteboard of that name (tests); empty: the general
// one, what the user copies to. SDL has only the one.
std::unique_ptr<LocalClipboard> make_system_clipboard(const std::string& name = {});

}  // namespace urdpc
