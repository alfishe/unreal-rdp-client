// SPDX-License-Identifier: GPL-3.0-or-later
// The SDL3 frontend (app/frontend.h): every platform; on macOS the A/B
// partner of the AppKit one. SDL must be initialized with its video
// subsystem (main() does it when this frontend is chosen).
#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "app/frontend.h"
#include "app/presenter.h"
#include "client/rdp_client.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include <dlfcn.h>

#include "app/wayland_layers.h"  // wayland_activate
#include "urdpc-48.rgba.h"  // assets/icons
#endif

namespace urdpc {
namespace {

uint64_t now_ms()
{
    return static_cast<uint64_t>(SDL_GetTicks());
}

uint32_t mods_of(SDL_Keymod m)
{
    return ((m & SDL_KMOD_CTRL) ? kModCtrl : 0u) | ((m & SDL_KMOD_ALT) ? kModAlt : 0u) |
           ((m & SDL_KMOD_SHIFT) ? kModShift : 0u) | ((m & SDL_KMOD_GUI) ? kModGui : 0u) |
           ((m & SDL_KMOD_CAPS) ? kModCaps : 0u) | ((m & SDL_KMOD_NUM) ? kModNum : 0u) |
           ((m & SDL_KMOD_SCROLL) ? kModScroll : 0u);
}

class SdlFrontend final : public Frontend
{
public:
    explicit SdlFrontend(bool native_presenter) : native_presenter_(native_presenter) {}
    ~SdlFrontend() override { close(); }

    std::string name() const override { return "sdl"; }

    bool open(const std::string& title, int width, int height, bool fullscreen, const std::optional<PlaceRect>& at,
              std::string* err) override
    {
        wake_event_ = SDL_RegisterEvents(1);
        SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (fullscreen)
            flags |= SDL_WINDOW_FULLSCREEN;
        // the native presenter draws in a view of the window's own kind
        if (native_presenter_)
            flags |= native_presenter_window_flag();
        // URDPC_AB_DISPLAY=<part of a display's name>: the window opens there
        // (side by side checks on a spare monitor), as the native frontend
        const SDL_DisplayID display = ab_display();
        const SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title.c_str());
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, static_cast<Sint64>(flags));
        if (display) {
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
        } else if (at && can_place()) {
            // the content's top left corner (SDL's window position)
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, static_cast<Sint64>(std::lround(at->x)));
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, static_cast<Sint64>(std::lround(at->y)));
        }
        window_ = SDL_CreateWindowWithProperties(props);
        SDL_DestroyProperties(props);
        if (!window_) {
            *err = std::string("SDL_CreateWindow: ") + SDL_GetError();
            return false;
        }
#if !defined(_WIN32) && !defined(__APPLE__)
        // Linux: the icon also when urdpc is not installed (no urdpc.desktop);
        // macOS takes the bundle's, Windows the executable's
        if (SDL_Surface* icon = SDL_CreateSurfaceFrom(kAppIconWidth, kAppIconHeight, SDL_PIXELFORMAT_RGBA32,
                                                      const_cast<unsigned char*>(kAppIconRgba), kAppIconWidth * 4)) {
            SDL_SetWindowIcon(window_, icon);
            SDL_DestroySurface(icon);
        }
#endif
        return true;
    }

    void close() override
    {
        if (cursor_)
            SDL_DestroyCursor(cursor_);
        cursor_ = nullptr;
        if (window_)
            SDL_DestroyWindow(window_);
        window_ = nullptr;
    }

    std::unique_ptr<Presenter> make_presenter(bool native, NativeMode mode, bool vsync, std::string* err) override
    {
        std::unique_ptr<Presenter> p;
        if (native) {
            p = make_native_presenter(window_, mode, err);
            if (!p)
                std::fprintf(stderr, "urdpc: native presenter: %s; SDL's renderer instead\n", err->c_str());
        }
        if (!p)
            p = make_sdl_presenter(window_, vsync, err);
        SDL_SyncWindow(window_);  // full screen is asynchronous on some systems
        return p;
    }

    Size pixel_size() const override
    {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        return {static_cast<uint32_t>(std::max(pw, 0)), static_cast<uint32_t>(std::max(ph, 0))};
    }

    float pixel_density() const override { return SDL_GetWindowPixelDensity(window_); }
    float display_scale() const override { return SDL_GetWindowDisplayScale(window_); }

    double refresh_hz() const override
    {
        const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window_));
        if (!m)
            return 0;
        // exact (59.94 is not 60: a little too fast fills the drawables up)
        if (m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0)
            return static_cast<double>(m->refresh_rate_numerator) / m->refresh_rate_denominator;
        return static_cast<double>(m->refresh_rate);
    }

    std::vector<DisplayArea> displays() const override
    {
        std::vector<DisplayArea> out;
        int n = 0;
        SDL_DisplayID* ids = SDL_GetDisplays(&n);
        for (int i = 0; ids && i < n; i++) {
            SDL_Rect r{};
            if (!SDL_GetDisplayUsableBounds(ids[i], &r))
                continue;
            const char* name = SDL_GetDisplayName(ids[i]);
            out.push_back({name ? name : "", {static_cast<double>(r.x), static_cast<double>(r.y),
                                              static_cast<double>(r.w), static_cast<double>(r.h)}});
        }
        SDL_free(ids);
        return out;
    }

    std::pair<double, double> pointer_position() const override
    {
        float x = 0, y = 0;
        SDL_GetGlobalMouseState(&x, &y);
        return {x, y};
    }

    // Wayland: the compositor places windows, a client cannot ask where
    bool can_place() const override
    {
        const char* v = SDL_GetCurrentVideoDriver();
        return !v || std::string_view(v) != "wayland";
    }

    std::optional<SavedPlace> place() const override
    {
        if (!window_ || (SDL_GetWindowFlags(window_) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)))
            return std::nullopt;
        int x = 0, y = 0, w = 0, h = 0;
        if (!SDL_GetWindowPosition(window_, &x, &y) || !SDL_GetWindowSize(window_, &w, &h))
            return std::nullopt;
        const char* name = SDL_GetDisplayName(SDL_GetDisplayForWindow(window_));
        return SavedPlace{name ? name : "", {static_cast<double>(x), static_cast<double>(y), static_cast<double>(w),
                                             static_cast<double>(h)}};
    }

#if !defined(_WIN32) && !defined(__APPLE__)
    const char* raise(const std::string& token) override
    {
        if (!window_)
            return "no window";
        if (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED)
            SDL_RestoreWindow(window_);
        if (wayland_activate(window_, token))
            return "xdg-activation with the manager's token";
        if (x11_activate())
            return "_NET_ACTIVE_WINDOW as a pager";
        SDL_RaiseWindow(window_);
        return "SDL's raise";
    }
#endif

    void set_title(const std::string& title) override { SDL_SetWindowTitle(window_, title.c_str()); }
    void set_size(int width, int height) override { SDL_SetWindowSize(window_, width, height); }
    void set_fullscreen(bool on) override { SDL_SetWindowFullscreen(window_, on); }
    bool fullscreen() const override { return (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN) != 0; }
    bool focused() const override { return (SDL_GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS) != 0; }

    void warp_pointer(float x, float y) override { SDL_WarpMouseInWindow(window_, x, y); }
    void hide_pointer() override { SDL_HideCursor(); }
    void default_pointer() override { set_cursor(SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT)); }

    void shape_pointer(const PointerEvent& p, float points) override
    {
        // premultiplied BGRA in memory is ARGB8888 on little-endian; SDL wants
        // straight alpha
        SDL_Surface* s = SDL_CreateSurface(p.width, p.height, SDL_PIXELFORMAT_ARGB8888);
        if (!s)
            return;
        for (uint32_t y = 0; y < p.height; y++) {
            const uint8_t* in = p.bgra.data() + size_t{y} * p.width * 4;
            uint8_t* out = static_cast<uint8_t*>(s->pixels) + size_t{y} * static_cast<size_t>(s->pitch);
            for (uint32_t x = 0; x < p.width; x++, in += 4, out += 4) {
                const uint8_t a = in[3];
                for (int c = 0; c < 3; c++)
                    out[c] = a == 0 || a == 255 ? in[c] : static_cast<uint8_t>(std::min(255, in[c] * 255 / a));
                out[3] = a;
            }
        }
        SDL_Cursor* c = nullptr;
        int hx = p.hot_x, hy = p.hot_y;
        if (std::fabs(points - 1) > 0.01f) {
            const int w = std::max(1, static_cast<int>(std::lround(p.width * points)));
            const int h = std::max(1, static_cast<int>(std::lround(p.height * points)));
            SDL_Surface* base = SDL_ScaleSurface(s, w, h, SDL_SCALEMODE_LINEAR);
            if (base) {
                SDL_AddSurfaceAlternateImage(base, s);  // the full resolution for dense displays
                hx = static_cast<int>(p.hot_x * points);
                hy = static_cast<int>(p.hot_y * points);
                c = SDL_CreateColorCursor(base, std::min(hx, w - 1), std::min(hy, h - 1));
                SDL_DestroySurface(base);
            }
        }
        if (!c)
            c = SDL_CreateColorCursor(s, hx, hy);
        SDL_DestroySurface(s);
        set_cursor(c);
    }

    uint32_t lock_mods() const override
    {
        return mods_of(SDL_GetModState()) & (kModCaps | kModNum | kModScroll);
    }

    void wake() override
    {
        SDL_Event e{};
        e.type = wake_event_;
        SDL_PushEvent(&e);
    }

    void run(Driver& d) override
    {
        uint64_t wake_at = d.on_turn();
        while (d.running()) {
            const uint64_t now = now_ms();
            const int timeout = static_cast<int>(wake_at > now ? wake_at - now : 0);
            SDL_Event e;
            if (SDL_WaitEventTimeout(&e, timeout)) {
                handle(d, e);
                while (d.running() && SDL_PollEvent(&e))
                    handle(d, e);
            }
            if (!d.running())
                break;
            wake_at = d.on_turn();
        }
    }

private:
    static SDL_DisplayID ab_display()
    {
        const char* want = std::getenv("URDPC_AB_DISPLAY");
        if (!want || !*want)
            return 0;
        std::string w(want);
        std::transform(w.begin(), w.end(), w.begin(), [](unsigned char c) { return std::tolower(c); });
        int n = 0;
        SDL_DisplayID* ids = SDL_GetDisplays(&n);
        SDL_DisplayID found = 0;
        for (int i = 0; ids && i < n && !found; i++) {
            std::string name = SDL_GetDisplayName(ids[i]) ? SDL_GetDisplayName(ids[i]) : "";
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
            if (name.find(w) != std::string::npos)
                found = ids[i];
        }
        SDL_free(ids);
        return found;
    }

    void set_cursor(SDL_Cursor* c)
    {
        if (!c)
            return;
        SDL_SetCursor(c);
        SDL_ShowCursor();
        if (cursor_)
            SDL_DestroyCursor(cursor_);
        cursor_ = c;
    }

    void handle(Driver& d, const SDL_Event& e)
    {
        if (e.type == wake_event_)
            return;
        UiEvent u;
        switch (e.type) {
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        case SDL_EVENT_DISPLAY_ADDED:
        case SDL_EVENT_DISPLAY_REMOVED: u.kind = UiEvent::Kind::DisplayChanged; break;
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: u.kind = UiEvent::Kind::Quit; break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: u.kind = UiEvent::Kind::PixelSize; break;
        case SDL_EVENT_WINDOW_MOVED: u.kind = UiEvent::Kind::Moved; break;
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: u.kind = UiEvent::Kind::Fullscreen; break;
        case SDL_EVENT_WINDOW_EXPOSED: u.kind = UiEvent::Kind::Exposed; break;
        case SDL_EVENT_WINDOW_MINIMIZED: u.kind = UiEvent::Kind::Minimized; break;
        case SDL_EVENT_WINDOW_RESTORED: u.kind = UiEvent::Kind::Restored; break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: u.kind = UiEvent::Kind::FocusLost; break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED: u.kind = UiEvent::Kind::FocusGained; break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            u.kind = UiEvent::Kind::Key;
            u.scancode = e.key.scancode;
            u.down = e.key.down;
            u.repeat = e.key.repeat;
            u.mods = mods_of(e.key.mod);
            break;
        case SDL_EVENT_MOUSE_MOTION:
            u.kind = UiEvent::Kind::Motion;
            u.x = e.motion.x;
            u.y = e.motion.y;
            u.buttons = e.motion.state;  // SDL_BUTTON_MASK(n) is 1 << (n - 1), as ours
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            u.kind = UiEvent::Kind::Button;
            u.x = e.button.x;
            u.y = e.button.y;
            u.down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            switch (e.button.button) {
            case SDL_BUTTON_LEFT: u.button = kButtonLeft; break;
            case SDL_BUTTON_MIDDLE: u.button = kButtonMiddle; break;
            case SDL_BUTTON_RIGHT: u.button = kButtonRight; break;
            case SDL_BUTTON_X1: u.button = kButtonX1; break;
            case SDL_BUTTON_X2: u.button = kButtonX2; break;
            default: return;
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            u.kind = UiEvent::Kind::Wheel;
            u.x = e.wheel.mouse_x;
            u.y = e.wheel.mouse_y;
            u.wheel_x = e.wheel.x;
            u.wheel_y = e.wheel.y;
            break;
        default: return;
        }
        d.on_event(u);
    }

    bool native_presenter_;
#if !defined(_WIN32) && !defined(__APPLE__)
    // X11: _NET_ACTIVE_WINDOW as a pager (source 2) asks, which window
    // managers honour (SDL's raise asks as the application: refused for a
    // window without the latest input)
    bool x11_activate()
    {
        const SDL_PropertiesID props = SDL_GetWindowProperties(window_);
        void* dpy = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        const auto win = static_cast<unsigned long>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
        if (!dpy || !win)
            return false;
        static void* lib = dlopen("libX11.so.6", RTLD_NOW | RTLD_NOLOAD);
        if (!lib)
            return false;
        // Xlib's XClientMessageEvent (long-aligned on LP64)
        struct ClientMessage {
            int type;
            unsigned long serial;
            int send_event;
            void* display;
            unsigned long window;
            unsigned long message_type;
            int format;
            long l[5];
        };
        union Event {
            ClientMessage c;
            long pad[24];
        };
        using InternAtom = unsigned long (*)(void*, const char*, int);
        using DefaultRoot = unsigned long (*)(void*);
        using SendEvent = int (*)(void*, unsigned long, int, long, Event*);
        using Flush = int (*)(void*);
        auto intern = reinterpret_cast<InternAtom>(dlsym(lib, "XInternAtom"));
        auto root = reinterpret_cast<DefaultRoot>(dlsym(lib, "XDefaultRootWindow"));
        auto send = reinterpret_cast<SendEvent>(dlsym(lib, "XSendEvent"));
        auto flush = reinterpret_cast<Flush>(dlsym(lib, "XFlush"));
        if (!intern || !root || !send || !flush)
            return false;
        Event e{};
        e.c.type = 33;  // ClientMessage
        e.c.window = win;
        e.c.message_type = intern(dpy, "_NET_ACTIVE_WINDOW", 0);
        e.c.format = 32;
        e.c.l[0] = 2;  // a pager
        e.c.l[1] = 0;  // CurrentTime
        constexpr long mask = (1L << 19) | (1L << 20);  // SubstructureNotify | SubstructureRedirect
        send(dpy, root(dpy), 0, mask, &e);
        SDL_RaiseWindow(window_);
        flush(dpy);
        return true;
    }
#endif

    SDL_Window* window_ = nullptr;
    SDL_Cursor* cursor_ = nullptr;
    uint32_t wake_event_ = 0;
};

}  // namespace

std::unique_ptr<Frontend> make_sdl_frontend(bool native_presenter)
{
    return std::make_unique<SdlFrontend>(native_presenter);
}

bool sdl_frontend_built()
{
    return true;
}

}  // namespace urdpc
