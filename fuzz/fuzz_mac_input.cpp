// SPDX-License-Identifier: GPL-3.0-or-later
// The macOS frontend's keyboard and wheel (app/mac_input.h): any sequence of
// key events, modifier flags, focus losses and scroll deltas. Checks: no
// release of a key not held, a repeat only of a held key, the modifiers of
// every event match the keys held after it, nothing held after a focus
// loss, no modifier held once the flags say none, scancodes in range, whole
// notches from a wheel and finite values from finite deltas.
#include <cmath>
#include <cstdint>
#include <cstring>

#include "app/mac_input.h"

using namespace urdpc;

#define MUST(c)               \
    do {                      \
        if (!(c))             \
            __builtin_trap(); \
    } while (0)

namespace {

struct Reader
{
    const uint8_t* p;
    size_t n;
    bool more() const { return n > 0; }
    uint8_t u8()
    {
        if (!n)
            return 0;
        n--;
        return *p++;
    }
    uint32_t u32()
    {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++)
            v = v << 8 | u8();
        return v;
    }
    double f64()
    {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++)
            v = v << 8 | u8();
        double d;
        std::memcpy(&d, &v, sizeof d);
        return d;
    }
};

// SDL's modifier scancodes (USB HID): LCTRL LSHIFT LALT LGUI RCTRL RSHIFT RALT RGUI
constexpr int kLCtrl = 224, kLShift = 225, kLAlt = 226, kLGui = 227, kRCtrl = 228, kRShift = 229, kRAlt = 230,
              kRGui = 231;

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    bool held[512] = {};
    MacKeys* self = nullptr;
    MacKeys keys([&](const UiEvent& u) {
        MUST(u.kind == UiEvent::Kind::Key);
        MUST(u.scancode > 0 && u.scancode < 512);
        if (!u.down)
            MUST(held[u.scancode] && !u.repeat);
        else
            MUST(u.repeat == held[u.scancode]);
        held[u.scancode] = u.down;
        const auto any = [&](int a, int b) { return held[a] || held[b]; };
        MUST(((u.mods & kModCtrl) != 0) == any(kLCtrl, kRCtrl));
        MUST(((u.mods & kModShift) != 0) == any(kLShift, kRShift));
        MUST(((u.mods & kModAlt) != 0) == any(kLAlt, kRAlt));
        MUST(((u.mods & kModGui) != 0) == any(kLGui, kRGui));
        MUST(u.mods == self->mods());
    });
    self = &keys;
    Reader r{data, size};
    while (r.more()) {
        switch (r.u8() % 6) {
        case 0: {
            const int k = mac_scancode(r.u8(), r.u8() & 1);
            MUST(k >= 0 && k < 512);
            keys.key(k, r.u8() & 1);
            break;
        }
        case 1:
            keys.key(static_cast<int>(r.u32() % 1024) - 256, r.u8() & 1);  // out of range too
            break;
        case 2: {
            const unsigned f = r.u32();
            keys.flags_changed(f);
            // the device independent flags decide: none of them, no modifier held
            if (!(f & (kMacShift | kMacControl | kMacOption | kMacCommand)))
                for (int k = kLCtrl; k <= kRGui; k++)
                    MUST(!held[k]);
            MUST(((f & kMacCapsLock) != 0) == ((keys.lock_mods() & kModCaps) != 0));
            break;
        }
        case 3:
            keys.release_all();
            for (int k = 0; k < 512; k++)
                MUST(!held[k] && !keys.held(k));
            MUST((keys.mods() & ~(kModCaps | kModNum)) == 0);
            break;
        case 4:
            keys.set_caps(r.u8() & 1);
            break;
        case 5: {
            const bool precise = r.u8() & 1;
            const double dx = r.f64(), dy = r.f64(), sx = r.f64(), sy = r.f64();
            const WheelNotches w = mac_wheel(precise, dx, dy, sx, sy);
            if (!precise && std::isfinite(dx) && std::isfinite(dy) && std::fabs(dx) < 1e6 && std::fabs(dy) < 1e6) {
                MUST(w.x == std::trunc(w.x) && w.y == std::trunc(w.y));
                MUST((dx == 0) == (w.x == 0) && (dy == 0) == (w.y == 0));
            }
            if (precise && std::isfinite(sx) && std::isfinite(sy) && std::fabs(sx) < 1e30 && std::fabs(sy) < 1e30)
                MUST(std::isfinite(w.x) && std::isfinite(w.y));
            break;
        }
        }
        for (int k = 0; k < 512; k++)
            MUST(held[k] == keys.held(k));
    }
    return 0;
}
