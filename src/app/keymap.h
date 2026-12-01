// SPDX-License-Identifier: GPL-3.0-or-later
// Physical keys to RDP keyboard events. Keys are identified by SDL scancodes,
// which are USB HID usages (page 7) below 256 plus SDL's own numbers for
// media and application keys; RDP wants PC/AT set 1 make codes with the E0
// prefix as the extended flag. The mapping is by position, so the server's
// keyboard layout decides the character, as on a local keyboard.
#pragma once

#include <vector>

#include "proto/fastpath.h"

namespace urdpc {

struct RdpKey
{
    uint8_t code = 0;
    bool extended = false;  // E0 prefix
};

// The set 1 code of an SDL scancode; code 0 if the key has none.
RdpKey rdp_key_from_sdl(int scancode);

// Events for a key press or release: one scancode event, or the E1 sequence
// for Pause. Empty for keys without a code.
std::vector<InputEvent> key_events(int scancode, bool down);

}  // namespace urdpc
