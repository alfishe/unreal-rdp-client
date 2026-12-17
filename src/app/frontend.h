// SPDX-License-Identifier: GPL-3.0-or-later
// The platform side of the application: the window, its events, the pointer
// and the UI thread's run loop. The client's logic (main.cpp's App: the
// session, pacing, input mapping, statistics) is the same everywhere and
// talks to the platform through this interface only.
//
// Frontends: SDL3 (every platform) and AppKit (macOS, frontend_apple.mm).
// Which ones are built is a CMake choice (URDPC_FRONTEND); with both, the
// native one runs unless URDPC_FRONTEND=sdl is set in the environment.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/native_mode.h"
#include "app/resize_policy.h"
#include "app/window_place.h"

namespace urdpc {

class Presenter;
struct PointerEvent;

// modifier and lock state of a key event (UiEvent::mods, Frontend::lock_mods())
enum : uint32_t {
    kModCtrl = 1u << 0,
    kModAlt = 1u << 1,
    kModShift = 1u << 2,
    kModGui = 1u << 3,
    kModCaps = 1u << 4,
    kModNum = 1u << 5,
    kModScroll = 1u << 6,
};

// mouse buttons (UiEvent::button, bits of UiEvent::buttons as 1 << (button - 1))
enum : int { kButtonLeft = 1, kButtonMiddle = 2, kButtonRight = 3, kButtonX1 = 4, kButtonX2 = 5 };

struct UiEvent
{
    enum class Kind {
        Quit,            // the window closed, or the application asked to quit
        PixelSize,       // the window's size in pixels changed
        Fullscreen,      // the window went in or out of full screen
        Exposed,         // the window needs drawing again
        Minimized,
        Restored,
        FocusLost,
        FocusGained,
        DisplayChanged,  // another display, or its mode changed: the refresh rate again
        Moved,           // the window moved (its size: PixelSize)
        Key,
        Motion,
        Button,
        Wheel,
    };
    Kind kind = Kind::Exposed;
    // Key: a USB HID usage (as SDL's scancodes, keymap.h), pressed or released
    int scancode = 0;
    bool down = false;
    bool repeat = false;
    uint32_t mods = 0;
    // Motion, Button, Wheel: the pointer in window points, top left origin
    float x = 0;
    float y = 0;
    uint32_t buttons = 0;  // Motion: the buttons held
    int button = 0;        // Button
    // Wheel: notches (fractions from trackpads), y up, x right
    float wheel_x = 0;
    float wheel_y = 0;
};

class Frontend
{
public:
    // What the run loop drives: the client's logic, on the UI thread.
    class Driver
    {
    public:
        virtual ~Driver() = default;
        virtual void on_event(const UiEvent& e) = 0;
        // Everything but the events (pictures, timers, the session's news),
        // after a batch of events, a wake() or the time it last asked for.
        // Returns when to come again (now_ms() clock, SDL_GetTicks()).
        virtual uint64_t on_turn() = 0;
        virtual bool running() const = 0;
    };

    virtual ~Frontend() = default;
    virtual std::string name() const = 0;

    // The window, `width` x `height` points, resizable, at the display's
    // pixel density; its content at `at` (app/window_place.h) if given and
    // the system lets windows be placed, else where the system puts it.
    virtual bool open(const std::string& title, int width, int height, bool fullscreen,
                      const std::optional<PlaceRect>& at, std::string* err) = 0;
    virtual void close() = 0;
    // The presenter for the window: the platform's own (`native`, `mode`),
    // else SDL's renderer where the frontend has one. Null with `err`.
    virtual std::unique_ptr<Presenter> make_presenter(bool native, NativeMode mode, bool vsync, std::string* err) = 0;

    virtual Size pixel_size() const = 0;
    virtual float pixel_density() const = 0;  // pixels per point
    virtual float display_scale() const = 0;  // the display's content scale (2 on Retina)
    virtual double refresh_hz() const = 0;    // of the window's display, 0 if unknown (not cached)

    // The displays (app/window_place.h), the pointer on them, whether
    // windows can be placed (not on Wayland), and the window's place now
    // (nullopt while full screen or minimized). Before open() too.
    virtual std::vector<DisplayArea> displays() const = 0;
    virtual std::pair<double, double> pointer_position() const = 0;
    virtual bool can_place() const = 0;
    virtual std::optional<SavedPlace> place() const = 0;
    // To the front at another process's ask (Linux: the manager's, with its
    // activation token, empty if none); others raise it themselves. Says how
    // (for the log).
    virtual const char* raise(const std::string& token)
    {
        (void)token;
        return "not here";
    }

    virtual void set_title(const std::string& title) = 0;
    virtual void set_size(int width, int height) = 0;  // points
    virtual void set_fullscreen(bool on) = 0;
    virtual bool fullscreen() const = 0;
    virtual bool focused() const = 0;

    virtual void warp_pointer(float x, float y) = 0;  // window points
    virtual void hide_pointer() = 0;
    virtual void default_pointer() = 0;
    // The server's shape (premultiplied BGRA), `points` window points per
    // shape pixel; the full resolution kept for dense displays.
    virtual void shape_pointer(const PointerEvent& p, float points) = 0;

    virtual uint32_t lock_mods() const = 0;  // kModCaps | kModNum | kModScroll now

    // Any thread: on_turn() soon.
    virtual void wake() = 0;
    // Runs the UI thread until the driver stops running.
    virtual void run(Driver& d) = 0;
};

// `native_presenter`: the window is made for the platform's own presenter
std::unique_ptr<Frontend> make_sdl_frontend(bool native_presenter);
// The platform's own frontend (it presents with the platform's presenter
// only), null where none is built.
std::unique_ptr<Frontend> make_native_frontend();
bool native_frontend_built();
bool sdl_frontend_built();

}  // namespace urdpc
