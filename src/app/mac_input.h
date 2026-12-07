// SPDX-License-Identifier: GPL-3.0-or-later
// macOS keyboard and wheel input as SDL's Cocoa backend reports it, apart
// from AppKit so that it is tested everywhere (frontend_apple.mm feeds it
// NSEvent fields).
#pragma once

#include <cstdint>
#include <functional>

#include "app/frontend.h"

namespace urdpc {

// NSEvent.modifierFlags: NSEventModifierFlag* and the device dependent
// NX_DEVICE*KEYMASK bits (IOLLEvent.h)
enum : unsigned {
    kMacCapsLock = 1u << 16,
    kMacShift = 1u << 17,
    kMacControl = 1u << 18,
    kMacOption = 1u << 19,
    kMacCommand = 1u << 20,
    kMacDevLCtl = 0x00000001,
    kMacDevLShift = 0x00000002,
    kMacDevRShift = 0x00000004,
    kMacDevLCmd = 0x00000008,
    kMacDevRCmd = 0x00000010,
    kMacDevLAlt = 0x00000020,
    kMacDevRAlt = 0x00000040,
    kMacDevRCtl = 0x00002000,
};

// A virtual key code to its USB HID usage (SDL scancode), 0 if none. `iso`:
// an ISO keyboard, whose keys left of 1 and left of Z come swapped.
int mac_scancode(unsigned keycode, bool iso);

// A scroll event in notches: y up, x right. A wheel (not `precise`): one
// notch an event, as a Windows client sends a click of the wheel. macOS
// sends an event a click but scales its delta with the wheel's speed (1, then
// 3, 8...), and the remote system accelerates again: slow, then a jump.
// `accelerated` (A/B): the scaled delta in whole notches, as SDL's
// Cocoa_HandleMouseWheel. A trackpad or Magic Mouse (`precise`): a tenth of
// its pixels, fractions kept.
struct WheelNotches
{
    float x = 0;
    float y = 0;
};
WheelNotches mac_wheel(bool precise, double delta_x, double delta_y, double scrolling_x, double scrolling_y,
                       bool accelerated = false);

// The keys held and the lock states; key events out as SDL sends them: each
// change once, a press of a held key as a repeat, no release of a key not
// held, and the modifiers of every event after its own change.
class MacKeys
{
public:
    using Emit = std::function<void(const UiEvent&)>;
    explicit MacKeys(Emit emit) : emit_(std::move(emit)) {}

    void set_caps(bool on) { caps_ = on; }
    void key(int scancode, bool down);
    // flagsChanged: the modifiers (left and right) and caps lock
    void flags_changed(unsigned flags);
    // focus lost: every held key released
    void release_all();
    uint32_t mods() const;
    uint32_t lock_mods() const;
    bool held(int scancode) const;

private:
    static constexpr int kKeys = 512;
    Emit emit_;
    bool down_[kKeys] = {};
    bool caps_ = false;
    bool num_ = false;
};

}  // namespace urdpc
