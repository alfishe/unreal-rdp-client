// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/keymap.h"

#include <array>

namespace urdpc {
namespace {

constexpr int kPause = 72;  // SDL_SCANCODE_PAUSE
constexpr uint16_t kExt = 0x100;

// HID usage -> set 1 code, kExt for the E0 prefix; 0 for none.
constexpr std::array<uint16_t, 232> make_hid_table()
{
    std::array<uint16_t, 232> t{};
    // letters a..z (usages 4..29)
    const uint8_t letters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    for (int i = 0; i < 26; i++)
        t[4 + i] = letters[i];
    // digits 1..9, 0 (usages 30..39)
    for (int i = 0; i < 10; i++)
        t[30 + i] = static_cast<uint16_t>(0x02 + i);
    t[40] = 0x1C;  // return
    t[41] = 0x01;  // escape
    t[42] = 0x0E;  // backspace
    t[43] = 0x0F;  // tab
    t[44] = 0x39;  // space
    t[45] = 0x0C;  // minus
    t[46] = 0x0D;  // equals
    t[47] = 0x1A;  // [
    t[48] = 0x1B;  // ]
    t[49] = 0x2B;  // backslash
    t[50] = 0x2B;  // non-US # (same position as backslash)
    t[51] = 0x27;  // ;
    t[52] = 0x28;  // '
    t[53] = 0x29;  // `
    t[54] = 0x33;  // ,
    t[55] = 0x34;  // .
    t[56] = 0x35;  // /
    t[57] = 0x3A;  // caps lock
    for (int i = 0; i < 10; i++)
        t[58 + i] = static_cast<uint16_t>(0x3B + i);  // F1..F10
    t[68] = 0x57;         // F11
    t[69] = 0x58;         // F12
    t[70] = kExt | 0x37;  // print screen
    t[71] = 0x46;         // scroll lock
    // 72, pause: the E1 sequence, see key_events()
    t[73] = kExt | 0x52;  // insert
    t[74] = kExt | 0x47;  // home
    t[75] = kExt | 0x49;  // page up
    t[76] = kExt | 0x53;  // delete
    t[77] = kExt | 0x4F;  // end
    t[78] = kExt | 0x51;  // page down
    t[79] = kExt | 0x4D;  // right
    t[80] = kExt | 0x4B;  // left
    t[81] = kExt | 0x50;  // down
    t[82] = kExt | 0x48;  // up
    t[83] = 0x45;         // num lock
    t[84] = kExt | 0x35;  // keypad /
    t[85] = 0x37;         // keypad *
    t[86] = 0x4A;         // keypad -
    t[87] = 0x4E;         // keypad +
    t[88] = kExt | 0x1C;  // keypad enter
    const uint8_t keypad[10] = {0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52};  // 1..9, 0
    for (int i = 0; i < 10; i++)
        t[89 + i] = keypad[i];
    t[99] = 0x53;          // keypad .
    t[100] = 0x56;         // non-US backslash (ISO key left of Z)
    t[101] = kExt | 0x5D;  // application (menu)
    t[102] = kExt | 0x5E;  // power
    t[103] = 0x59;         // keypad =
    const uint8_t f13[12] = {0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x76};
    for (int i = 0; i < 12; i++)
        t[104 + i] = f13[i];  // F13..F24
    t[127] = kExt | 0x20;  // mute
    t[128] = kExt | 0x30;  // volume up
    t[129] = kExt | 0x2E;  // volume down
    t[133] = 0x7E;         // keypad , (Brazilian)
    t[135] = 0x73;         // international 1 (ro)
    t[136] = 0x70;         // international 2 (katakana/hiragana)
    t[137] = 0x7D;         // international 3 (yen)
    t[138] = 0x79;         // international 4 (henkan)
    t[139] = 0x7B;         // international 5 (muhenkan)
    t[144] = 0x72;         // lang 1 (hangul)
    t[145] = 0x71;         // lang 2 (hanja)
    t[224] = 0x1D;         // left ctrl
    t[225] = 0x2A;         // left shift
    t[226] = 0x38;         // left alt
    t[227] = kExt | 0x5B;  // left GUI (Windows, Command)
    t[228] = kExt | 0x1D;  // right ctrl
    t[229] = 0x36;         // right shift
    t[230] = kExt | 0x38;  // right alt
    t[231] = kExt | 0x5C;  // right GUI
    return t;
}

constexpr auto kHid = make_hid_table();

// SDL's own scancodes from 258 up.
uint16_t sdl_extra(int sc)
{
    switch (sc) {
    case 258: return kExt | 0x5F;  // sleep
    case 262: return kExt | 0x22;  // media play (as play/pause)
    case 263: return kExt | 0x22;  // media pause
    case 267: return kExt | 0x19;  // next track
    case 268: return kExt | 0x10;  // previous track
    case 269: return kExt | 0x24;  // stop
    case 271: return kExt | 0x22;  // play/pause
    case 272: return kExt | 0x6D;  // media select
    case 280: return kExt | 0x65;  // browser search
    case 281: return kExt | 0x32;  // browser home
    case 282: return kExt | 0x6A;  // browser back
    case 283: return kExt | 0x69;  // browser forward
    case 284: return kExt | 0x68;  // browser stop
    case 285: return kExt | 0x67;  // browser refresh
    case 286: return kExt | 0x66;  // browser favorites
    default: return 0;
    }
}

}  // namespace

RdpKey rdp_key_from_sdl(int scancode)
{
    uint16_t v = 0;
    if (scancode >= 0 && scancode < static_cast<int>(kHid.size()))
        v = kHid[static_cast<size_t>(scancode)];
    else
        v = sdl_extra(scancode);
    return {static_cast<uint8_t>(v & 0xFF), (v & kExt) != 0};
}

std::vector<InputEvent> key_events(int scancode, bool down)
{
    auto ev = [](uint8_t code, uint8_t flags) {
        InputEvent e;
        e.kind = InputEvent::Kind::Scancode;
        e.code = code;
        e.flags = flags;
        return e;
    };
    const uint8_t release = down ? 0 : kKbdRelease;
    if (scancode == kPause)  // E1 1D 45: ctrl with the E1 prefix, then num lock
        return {ev(0x1D, static_cast<uint8_t>(kKbdExtended1 | release)), ev(0x45, release)};
    const RdpKey k = rdp_key_from_sdl(scancode);
    if (k.code == 0)
        return {};
    return {ev(k.code, static_cast<uint8_t>((k.extended ? kKbdExtended : 0) | release))};
}

}  // namespace urdpc
