// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/mac_input.h"

#include <SDL3/SDL_scancode.h>

#include <cmath>

namespace urdpc {
namespace {

// SDL's scancodes_darwin.h
const SDL_Scancode kDarwinScancodes[128] = {
    SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_F, 
    SDL_SCANCODE_H, SDL_SCANCODE_G, SDL_SCANCODE_Z, SDL_SCANCODE_X, 
    SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_NONUSBACKSLASH, SDL_SCANCODE_B, 
    SDL_SCANCODE_Q, SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_R, 
    SDL_SCANCODE_Y, SDL_SCANCODE_T, SDL_SCANCODE_1, SDL_SCANCODE_2, 
    SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_6, SDL_SCANCODE_5, 
    SDL_SCANCODE_EQUALS, SDL_SCANCODE_9, SDL_SCANCODE_7, SDL_SCANCODE_MINUS, 
    SDL_SCANCODE_8, SDL_SCANCODE_0, SDL_SCANCODE_RIGHTBRACKET, SDL_SCANCODE_O, 
    SDL_SCANCODE_U, SDL_SCANCODE_LEFTBRACKET, SDL_SCANCODE_I, SDL_SCANCODE_P, 
    SDL_SCANCODE_RETURN, SDL_SCANCODE_L, SDL_SCANCODE_J, SDL_SCANCODE_APOSTROPHE, 
    SDL_SCANCODE_K, SDL_SCANCODE_SEMICOLON, SDL_SCANCODE_BACKSLASH, SDL_SCANCODE_COMMA, 
    SDL_SCANCODE_SLASH, SDL_SCANCODE_N, SDL_SCANCODE_M, SDL_SCANCODE_PERIOD, 
    SDL_SCANCODE_TAB, SDL_SCANCODE_SPACE, SDL_SCANCODE_GRAVE, SDL_SCANCODE_BACKSPACE, 
    SDL_SCANCODE_KP_ENTER, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_RGUI, SDL_SCANCODE_LGUI, 
    SDL_SCANCODE_LSHIFT, SDL_SCANCODE_CAPSLOCK, SDL_SCANCODE_LALT, SDL_SCANCODE_LCTRL, 
    SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RALT, SDL_SCANCODE_RCTRL, SDL_SCANCODE_RGUI, 
    SDL_SCANCODE_F17, SDL_SCANCODE_KP_PERIOD, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_MULTIPLY, 
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_PLUS, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_NUMLOCKCLEAR, 
    SDL_SCANCODE_VOLUMEUP, SDL_SCANCODE_VOLUMEDOWN, SDL_SCANCODE_MUTE, SDL_SCANCODE_KP_DIVIDE, 
    SDL_SCANCODE_KP_ENTER, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_MINUS, SDL_SCANCODE_F18, 
    SDL_SCANCODE_F19, SDL_SCANCODE_KP_EQUALS, SDL_SCANCODE_KP_0, SDL_SCANCODE_KP_1, 
    SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5, 
    SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_8, 
    SDL_SCANCODE_KP_9, SDL_SCANCODE_INTERNATIONAL3, SDL_SCANCODE_INTERNATIONAL1, SDL_SCANCODE_INTERNATIONAL6, 
    SDL_SCANCODE_F5, SDL_SCANCODE_F6, SDL_SCANCODE_F7, SDL_SCANCODE_F3, 
    SDL_SCANCODE_F8, SDL_SCANCODE_F9, SDL_SCANCODE_LANG2, SDL_SCANCODE_F11, 
    SDL_SCANCODE_LANG1, SDL_SCANCODE_PRINTSCREEN, SDL_SCANCODE_F16, SDL_SCANCODE_SCROLLLOCK, 
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_F10, SDL_SCANCODE_APPLICATION, SDL_SCANCODE_F12, 
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_PAUSE, SDL_SCANCODE_INSERT, SDL_SCANCODE_HOME, 
    SDL_SCANCODE_PAGEUP, SDL_SCANCODE_DELETE, SDL_SCANCODE_F4, SDL_SCANCODE_END, 
    SDL_SCANCODE_F2, SDL_SCANCODE_PAGEDOWN, SDL_SCANCODE_F1, SDL_SCANCODE_LEFT, 
    SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN, SDL_SCANCODE_UP, SDL_SCANCODE_POWER
};

// SDL's IsModifierKeyPressed: `target` side down, the device bits trusted
// only when they agree with the device independent flag
bool side_down(unsigned flags, unsigned target, unsigned other, unsigned either)
{
    const bool t = (flags & target) != 0, o = (flags & other) != 0, e = (flags & either) != 0;
    if (e != (t || o))
        return e;
    return t;
}

}  // namespace

int mac_scancode(unsigned keycode, bool iso)
{
    if (iso && (keycode == 10 || keycode == 50))
        keycode = 60 - keycode;
    return keycode < 128 ? kDarwinScancodes[keycode] : 0;
}

WheelNotches mac_wheel(bool precise, double delta_x, double delta_y, double scrolling_x, double scrolling_y,
                       bool accelerated)
{
    WheelNotches w;
    if (precise) {
        w.x = static_cast<float>(-scrolling_x * 0.1);
        w.y = static_cast<float>(scrolling_y * 0.1);
        return w;
    }
    // a wheel: one notch an event (its sign), or (A/B) the scaled delta in
    // whole notches, a part of one counting as one
    const auto one = [](double v) { return v > 0 ? 1.0 : v < 0 ? -1.0 : 0.0; };
    const auto away = [](double v) { return v > 0 ? std::ceil(v) : v < 0 ? std::floor(v) : 0.0; };
    w.x = static_cast<float>(accelerated ? away(-delta_x) : one(-delta_x));
    w.y = static_cast<float>(accelerated ? away(delta_y) : one(delta_y));
    return w;
}

void MacKeys::key(int k, bool down)
{
    if (k <= 0 || k >= kKeys || (!down && !down_[k]))
        return;
    const bool repeat = down && down_[k];
    down_[k] = down;
    if (down && !repeat) {
        if (k == SDL_SCANCODE_CAPSLOCK)
            caps_ = !caps_;
        else if (k == SDL_SCANCODE_NUMLOCKCLEAR)
            num_ = !num_;
    }
    UiEvent u;
    u.kind = UiEvent::Kind::Key;
    u.scancode = k;
    u.down = down;
    u.repeat = repeat;
    u.mods = mods();
    emit_(u);
}

void MacKeys::flags_changed(unsigned f)
{
    const struct
    {
        int key;
        unsigned target, other, either;
    } mods[] = {
        {SDL_SCANCODE_LSHIFT, kMacDevLShift, kMacDevRShift, kMacShift},
        {SDL_SCANCODE_LCTRL, kMacDevLCtl, kMacDevRCtl, kMacControl},
        {SDL_SCANCODE_LALT, kMacDevLAlt, kMacDevRAlt, kMacOption},
        {SDL_SCANCODE_LGUI, kMacDevLCmd, kMacDevRCmd, kMacCommand},
        {SDL_SCANCODE_RSHIFT, kMacDevRShift, kMacDevLShift, kMacShift},
        {SDL_SCANCODE_RCTRL, kMacDevRCtl, kMacDevLCtl, kMacControl},
        {SDL_SCANCODE_RALT, kMacDevRAlt, kMacDevLAlt, kMacOption},
        {SDL_SCANCODE_RGUI, kMacDevRCmd, kMacDevLCmd, kMacCommand},
    };
    for (const auto& m : mods) {
        const bool down = side_down(f, m.target, m.other, m.either);
        if (down != down_[m.key])
            key(m.key, down);
    }
    // caps lock reports its state only: a press and release when it differs
    if (((f & kMacCapsLock) != 0) != caps_) {
        // held (a key event for it came first): released, so that the press
        // is not a repeat and toggles
        if (down_[SDL_SCANCODE_CAPSLOCK])
            key(SDL_SCANCODE_CAPSLOCK, false);
        key(SDL_SCANCODE_CAPSLOCK, true);
        key(SDL_SCANCODE_CAPSLOCK, false);
    }
}

void MacKeys::release_all()
{
    for (int k = 0; k < kKeys; k++)
        if (down_[k])
            key(k, false);
}

uint32_t MacKeys::mods() const
{
    return ((down_[SDL_SCANCODE_LCTRL] || down_[SDL_SCANCODE_RCTRL]) ? kModCtrl : 0u) |
           ((down_[SDL_SCANCODE_LALT] || down_[SDL_SCANCODE_RALT]) ? kModAlt : 0u) |
           ((down_[SDL_SCANCODE_LSHIFT] || down_[SDL_SCANCODE_RSHIFT]) ? kModShift : 0u) |
           ((down_[SDL_SCANCODE_LGUI] || down_[SDL_SCANCODE_RGUI]) ? kModGui : 0u) | lock_mods();
}

uint32_t MacKeys::lock_mods() const
{
    return (caps_ ? kModCaps : 0u) | (num_ ? kModNum : 0u);
}

bool MacKeys::held(int k) const
{
    return k > 0 && k < kKeys && down_[k];
}

}  // namespace urdpc
