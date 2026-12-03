// SPDX-License-Identifier: GPL-3.0-or-later
// The drawn windows on Linux (app/drawn_ui.h): cairo and Pango in a GTK 3
// drawing area, the text fields frameless GtkEntries over it (a GtkOverlay
// whose layer lets the rest of the clicks through). As the web pages were
// shown in WebKitGTK: the window's own background (the GTK theme's) under
// the page, the system's font for system-ui.
//
// GTK is loaded when first needed (dlopen of GTK 3, which brings GDK,
// cairo, Pango and GLib), not linked: urdpc builds without its headers and
// runs without it (the terminal asks). GTK 3, not 4: SDL's windows on
// GNOME's Wayland get their decorations from libdecor's GTK 3 plugin, and
// GTK 3 and 4 cannot share a process.
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "app/native_dialog.h"

namespace urdpc {
namespace {

// ---- the few GLib, GDK, GTK 3, cairo and Pango entry points used, as declared there

using gboolean = int;
using gpointer = void*;
using GCallback = void (*)();

struct GdkRGBA
{
    double red, green, blue, alpha;
};

struct GtkAllocation
{
    int x, y, width, height;
};

// GdkEvent's members read or made here (gdk/gdkevents.h, GTK 3)
enum : int {
    kGdkMotionNotify = 3,
    kGdkButtonPress = 4,
    kGdkButtonRelease = 7,
    kGdkKeyPress = 8,
    kGdkLeaveNotify = 11,
    kGdkScroll = 31,
};

struct PangoRect  // PangoRectangle
{
    int x, y, width, height;
};

struct GdkEventAny
{
    int type;
    void* window;
    int8_t send_event;
};

struct GdkEventButton
{
    int type;
    void* window;
    int8_t send_event;
    uint32_t time;
    double x, y;
    double* axes;
    unsigned state;
    unsigned button;
    void* device;
    double x_root, y_root;
};

struct GdkEventMotion
{
    int type;
    void* window;
    int8_t send_event;
    uint32_t time;
    double x, y;
    double* axes;
    unsigned state;
    int16_t is_hint;
    void* device;
    double x_root, y_root;
};

struct GdkEventKey
{
    int type;
    void* window;
    int8_t send_event;
    uint32_t time;
    unsigned state;
    unsigned keyval;
    int length;
    char* string;
    uint16_t hardware_keycode;
    uint8_t group;
    unsigned is_modifier : 1;
};

struct GdkEventScroll
{
    int type;
    void* window;
    int8_t send_event;
    uint32_t time;
    double x, y;
    unsigned state;
    int direction;  // 0 up, 1 down, 2 left, 3 right, 4 smooth
    void* device;
    double x_root, y_root;
    double delta_x, delta_y;
    unsigned is_stop : 1;
};

constexpr unsigned kShiftMask = 1u << 0;
constexpr unsigned kControlMask = 1u << 2;
constexpr int kPointerMotionMask = 1 << 2;
constexpr int kButtonPressMask = 1 << 8;
constexpr int kButtonReleaseMask = 1 << 9;
constexpr int kKeyPressMask = 1 << 10;
constexpr int kLeaveNotifyMask = 1 << 13;
constexpr int kFocusChangeMask = 1 << 14;
constexpr int kScrollMask = 1 << 21;
constexpr int kSmoothScrollMask = 1 << 23;
constexpr int kPangoScale = 1024;
constexpr int kStyleProviderPriorityApplication = 600;

struct Gtk
{
    // GLib, GObject
    unsigned (*g_timeout_add)(unsigned, gboolean (*)(gpointer), gpointer);
    unsigned (*g_idle_add)(gboolean (*)(gpointer), gpointer);
    gboolean (*g_source_remove)(unsigned);
    gboolean (*g_main_context_iteration)(void*, gboolean);
    unsigned long (*g_signal_connect_data)(gpointer, const char*, GCallback, gpointer, void*, int);
    void (*g_signal_handlers_disconnect_matched)(gpointer, int, unsigned, unsigned, void*, void*, gpointer);
    void (*g_object_get)(gpointer, const char*, ...);
    void (*g_object_set)(gpointer, const char*, ...);
    gpointer (*g_object_ref)(gpointer);
    void (*g_object_unref)(gpointer);
    void (*g_free)(gpointer);
    // GDK
    void* (*gdk_event_new)(int);
    gboolean (*gtk_widget_event)(void*, void*);
    void (*gdk_event_free)(void*);
    void (*gdk_event_set_device)(void*, void*);
    void* (*gdk_display_get_default)();
    void* (*gdk_display_get_default_seat)(void*);
    void* (*gdk_seat_get_pointer)(void*);
    void* (*gdk_seat_get_keyboard)(void*);
    // GTK
    gboolean (*gtk_init_check)(int*, char***);
    void (*gtk_main_do_event)(void*);
    void* (*gtk_window_new)(int);
    void (*gtk_window_set_title)(void*, const char*);
    void (*gtk_window_set_default_size)(void*, int, int);
    void (*gtk_window_set_resizable)(void*, gboolean);
    void (*gtk_window_set_position)(void*, int);
    void (*gtk_window_present)(void*);
    void* (*gtk_window_get_focus)(void*);
    void (*gtk_window_set_focus)(void*, void*);
    void* (*gtk_overlay_new)();
    void (*gtk_overlay_add_overlay)(void*, void*);
    void (*gtk_overlay_set_overlay_pass_through)(void*, void*, gboolean);
    void* (*gtk_fixed_new)();
    void (*gtk_fixed_put)(void*, void*, int, int);
    void (*gtk_fixed_move)(void*, void*, int, int);
    void* (*gtk_drawing_area_new)();
    void (*gtk_container_add)(void*, void*);
    void (*gtk_container_remove)(void*, void*);
    void (*gtk_widget_add_events)(void*, int);
    void (*gtk_widget_set_can_focus)(void*, gboolean);
    void (*gtk_widget_grab_focus)(void*);
    gboolean (*gtk_widget_has_focus)(void*);
    void (*gtk_widget_queue_draw)(void*);
    void (*gtk_widget_set_tooltip_text)(void*, const char*);
    int (*gtk_widget_get_allocated_width)(void*);
    int (*gtk_widget_get_allocated_height)(void*);
    int (*gtk_widget_get_scale_factor)(void*);
    void (*gtk_widget_set_size_request)(void*, int, int);
    void (*gtk_widget_get_preferred_height)(void*, int*, int*);
    void (*gtk_widget_show_all)(void*);
    void (*gtk_widget_show)(void*);
    void (*gtk_widget_hide)(void*);
    gboolean (*gtk_widget_get_visible)(void*);
    void (*gtk_widget_set_sensitive)(void*, gboolean);
    gboolean (*gtk_widget_get_sensitive)(void*);
    void (*gtk_widget_destroy)(void*);
    void* (*gtk_widget_get_window)(void*);
    void* (*gtk_widget_get_style_context)(void*);
    void* (*gtk_widget_create_pango_layout)(void*, const char*);
    void (*gtk_widget_set_name)(void*, const char*);
    void (*gtk_widget_set_no_show_all)(void*, gboolean);
    void* (*gtk_entry_new)();
    void (*gtk_entry_set_visibility)(void*, gboolean);
    void (*gtk_entry_set_has_frame)(void*, gboolean);
    void (*gtk_entry_set_placeholder_text)(void*, const char*);
    const char* (*gtk_entry_get_text)(void*);
    void (*gtk_entry_set_text)(void*, const char*);
    void (*gtk_entry_set_max_length)(void*, int);
    void (*gtk_entry_set_width_chars)(void*, int);
    void (*gtk_editable_set_position)(void*, int);
    int (*gtk_editable_get_position)(void*);
    gboolean (*gtk_widget_translate_coordinates)(void*, void*, int, int, int*, int*);
    void (*gtk_editable_select_region)(void*, int, int);
    gboolean (*gtk_editable_get_selection_bounds)(void*, int*, int*);
    void* (*gtk_css_provider_new)();
    gboolean (*gtk_css_provider_load_from_data)(void*, const char*, long, void**);
    void (*gtk_style_context_add_provider)(void*, void*, unsigned);
    void (*gtk_style_context_remove_provider)(void*, void*);
    gboolean (*gtk_style_context_lookup_color)(void*, const char*, GdkRGBA*);
    void* (*gtk_settings_get_default)();
    // cairo
    void (*cairo_set_source_rgba)(void*, double, double, double, double);
    void (*cairo_rectangle)(void*, double, double, double, double);
    void (*cairo_fill)(void*);
    void (*cairo_stroke)(void*);
    void (*cairo_paint)(void*);
    void (*cairo_set_line_width)(void*, double);
    void (*cairo_set_line_cap)(void*, int);
    void (*cairo_new_path)(void*);
    void (*cairo_new_sub_path)(void*);
    void (*cairo_move_to)(void*, double, double);
    void (*cairo_line_to)(void*, double, double);
    void (*cairo_arc)(void*, double, double, double, double, double);
    void (*cairo_close_path)(void*);
    void (*cairo_save)(void*);
    void (*cairo_restore)(void*);
    void (*cairo_clip)(void*);
    void* (*cairo_pattern_create_linear)(double, double, double, double);
    void (*cairo_pattern_add_color_stop_rgba)(void*, double, double, double, double, double);
    void (*cairo_set_source)(void*, void*);
    void (*cairo_pattern_destroy)(void*);
    void* (*cairo_image_surface_create)(int, int, int);
    void (*cairo_surface_set_device_scale)(void*, double, double);
    void* (*cairo_create)(void*);
    void (*cairo_destroy)(void*);
    void (*cairo_surface_destroy)(void*);
    int (*cairo_surface_write_to_png)(void*, const char*);
    unsigned char* (*cairo_image_surface_get_data)(void*);
    int (*cairo_image_surface_get_stride)(void*);
    void (*cairo_surface_flush)(void*);
    void (*cairo_surface_mark_dirty)(void*);
    void (*cairo_mask_surface)(void*, void*, double, double);
    // Pango
    void* (*pango_font_description_from_string)(const char*);
    void* (*pango_font_description_new)();
    void (*pango_font_description_free)(void*);
    void (*pango_font_description_set_family)(void*, const char*);
    const char* (*pango_font_description_get_family)(void*);
    void (*pango_font_description_set_absolute_size)(void*, double);
    void (*pango_font_description_set_weight)(void*, int);
    void (*pango_layout_set_text)(void*, const char*, int);
    void (*pango_layout_set_font_description)(void*, void*);
    void (*pango_layout_set_width)(void*, int);
    void (*pango_layout_set_height)(void*, int);
    void (*pango_layout_set_ellipsize)(void*, int);
    void (*pango_layout_set_wrap)(void*, int);
    void (*pango_layout_set_alignment)(void*, int);
    void (*pango_layout_set_single_paragraph_mode)(void*, gboolean);
    void (*pango_layout_set_line_spacing)(void*, float);  // Pango 1.44
    void (*pango_layout_get_pixel_size)(void*, int*, int*);
    int (*pango_layout_get_line_count)(void*);
    void (*pango_cairo_update_layout)(void*, void*);
    void (*pango_cairo_show_layout)(void*, void*);
    void (*pango_cairo_show_layout_line)(void*, void*);
    int (*pango_layout_get_baseline)(void*);
    void* (*pango_layout_get_iter)(void*);
    void (*pango_layout_iter_free)(void*);
    gboolean (*pango_layout_iter_next_line)(void*);
    void* (*pango_layout_iter_get_line_readonly)(void*);
    void (*pango_layout_iter_get_line_extents)(void*, PangoRect*, PangoRect*);
    void* (*pango_layout_get_context)(void*);
    void* (*pango_context_get_metrics)(void*, void*, void*);
    int (*pango_font_metrics_get_ascent)(void*);
    int (*pango_font_metrics_get_descent)(void*);
    void (*pango_font_metrics_unref)(void*);
};

template <class T>
bool sym(void* lib, const char* name, T* out)
{
    *out = reinterpret_cast<T>(dlsym(lib, name));
    return *out != nullptr;
}

// loaded and GTK started once; null where there is no GTK 3 or no display
const Gtk* gtk()
{
    static const Gtk* loaded = []() -> const Gtk* {
        if (std::getenv("URDPC_NO_NATIVE_DIALOGS"))
            return nullptr;
        if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY"))
            return nullptr;
        void* lib = dlopen("libgtk-3.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (!lib)
            return nullptr;
        static Gtk g;
        bool ok = true;
#define URDPC_SYM(n) ok = sym(lib, #n, &g.n) && ok
        URDPC_SYM(g_timeout_add);
        URDPC_SYM(g_idle_add);
        URDPC_SYM(g_source_remove);
        URDPC_SYM(g_main_context_iteration);
        URDPC_SYM(g_signal_connect_data);
        URDPC_SYM(g_signal_handlers_disconnect_matched);
        URDPC_SYM(g_object_get);
        URDPC_SYM(g_object_set);
        URDPC_SYM(g_object_ref);
        URDPC_SYM(g_object_unref);
        URDPC_SYM(g_free);
        URDPC_SYM(gdk_event_new);
        URDPC_SYM(gtk_widget_event);
        URDPC_SYM(gdk_event_free);
        URDPC_SYM(gdk_event_set_device);
        URDPC_SYM(gdk_display_get_default);
        URDPC_SYM(gdk_display_get_default_seat);
        URDPC_SYM(gdk_seat_get_pointer);
        URDPC_SYM(gdk_seat_get_keyboard);
        URDPC_SYM(gtk_init_check);
        URDPC_SYM(gtk_main_do_event);
        URDPC_SYM(gtk_window_new);
        URDPC_SYM(gtk_window_set_title);
        URDPC_SYM(gtk_window_set_default_size);
        URDPC_SYM(gtk_window_set_resizable);
        URDPC_SYM(gtk_window_set_position);
        URDPC_SYM(gtk_window_present);
        URDPC_SYM(gtk_window_get_focus);
        URDPC_SYM(gtk_window_set_focus);
        URDPC_SYM(gtk_overlay_new);
        URDPC_SYM(gtk_overlay_add_overlay);
        URDPC_SYM(gtk_overlay_set_overlay_pass_through);
        URDPC_SYM(gtk_fixed_new);
        URDPC_SYM(gtk_fixed_put);
        URDPC_SYM(gtk_fixed_move);
        URDPC_SYM(gtk_drawing_area_new);
        URDPC_SYM(gtk_container_add);
        URDPC_SYM(gtk_container_remove);
        URDPC_SYM(gtk_widget_add_events);
        URDPC_SYM(gtk_widget_set_can_focus);
        URDPC_SYM(gtk_widget_grab_focus);
        URDPC_SYM(gtk_widget_has_focus);
        URDPC_SYM(gtk_widget_queue_draw);
        URDPC_SYM(gtk_widget_set_tooltip_text);
        URDPC_SYM(gtk_widget_get_allocated_width);
        URDPC_SYM(gtk_widget_get_allocated_height);
        URDPC_SYM(gtk_widget_get_scale_factor);
        URDPC_SYM(gtk_widget_set_size_request);
        URDPC_SYM(gtk_widget_get_preferred_height);
        URDPC_SYM(gtk_widget_show_all);
        URDPC_SYM(gtk_widget_show);
        URDPC_SYM(gtk_widget_hide);
        URDPC_SYM(gtk_widget_get_visible);
        URDPC_SYM(gtk_widget_set_sensitive);
        URDPC_SYM(gtk_widget_get_sensitive);
        URDPC_SYM(gtk_widget_destroy);
        URDPC_SYM(gtk_widget_get_window);
        URDPC_SYM(gtk_widget_get_style_context);
        URDPC_SYM(gtk_widget_create_pango_layout);
        URDPC_SYM(gtk_widget_set_name);
        URDPC_SYM(gtk_widget_set_no_show_all);
        URDPC_SYM(gtk_entry_new);
        URDPC_SYM(gtk_entry_set_visibility);
        URDPC_SYM(gtk_entry_set_has_frame);
        URDPC_SYM(gtk_entry_set_placeholder_text);
        URDPC_SYM(gtk_entry_get_text);
        URDPC_SYM(gtk_entry_set_text);
        URDPC_SYM(gtk_entry_set_max_length);
        URDPC_SYM(gtk_entry_set_width_chars);
        URDPC_SYM(gtk_editable_select_region);
        URDPC_SYM(gtk_editable_get_selection_bounds);
        URDPC_SYM(gtk_editable_set_position);
        URDPC_SYM(gtk_editable_get_position);
        URDPC_SYM(gtk_widget_translate_coordinates);
        URDPC_SYM(gtk_css_provider_new);
        URDPC_SYM(gtk_css_provider_load_from_data);
        URDPC_SYM(gtk_style_context_add_provider);
        URDPC_SYM(gtk_style_context_remove_provider);
        URDPC_SYM(gtk_style_context_lookup_color);
        URDPC_SYM(gtk_settings_get_default);
        URDPC_SYM(cairo_set_source_rgba);
        URDPC_SYM(cairo_rectangle);
        URDPC_SYM(cairo_fill);
        URDPC_SYM(cairo_stroke);
        URDPC_SYM(cairo_paint);
        URDPC_SYM(cairo_set_line_width);
        URDPC_SYM(cairo_set_line_cap);
        URDPC_SYM(cairo_new_path);
        URDPC_SYM(cairo_new_sub_path);
        URDPC_SYM(cairo_move_to);
        URDPC_SYM(cairo_line_to);
        URDPC_SYM(cairo_arc);
        URDPC_SYM(cairo_close_path);
        URDPC_SYM(cairo_save);
        URDPC_SYM(cairo_restore);
        URDPC_SYM(cairo_clip);
        URDPC_SYM(cairo_pattern_create_linear);
        URDPC_SYM(cairo_pattern_add_color_stop_rgba);
        URDPC_SYM(cairo_set_source);
        URDPC_SYM(cairo_pattern_destroy);
        URDPC_SYM(cairo_image_surface_create);
        URDPC_SYM(cairo_surface_set_device_scale);
        URDPC_SYM(cairo_create);
        URDPC_SYM(cairo_destroy);
        URDPC_SYM(cairo_surface_destroy);
        URDPC_SYM(cairo_surface_write_to_png);
        URDPC_SYM(cairo_image_surface_get_data);
        URDPC_SYM(cairo_image_surface_get_stride);
        URDPC_SYM(cairo_surface_flush);
        URDPC_SYM(cairo_surface_mark_dirty);
        URDPC_SYM(cairo_mask_surface);
        URDPC_SYM(pango_font_description_from_string);
        URDPC_SYM(pango_font_description_new);
        URDPC_SYM(pango_font_description_free);
        URDPC_SYM(pango_font_description_set_family);
        URDPC_SYM(pango_font_description_get_family);
        URDPC_SYM(pango_font_description_set_absolute_size);
        URDPC_SYM(pango_font_description_set_weight);
        URDPC_SYM(pango_layout_set_text);
        URDPC_SYM(pango_layout_set_font_description);
        URDPC_SYM(pango_layout_set_width);
        URDPC_SYM(pango_layout_set_height);
        URDPC_SYM(pango_layout_set_ellipsize);
        URDPC_SYM(pango_layout_set_wrap);
        URDPC_SYM(pango_layout_set_alignment);
        URDPC_SYM(pango_layout_set_single_paragraph_mode);
        URDPC_SYM(pango_layout_set_line_spacing);
        URDPC_SYM(pango_layout_get_pixel_size);
        URDPC_SYM(pango_layout_get_line_count);
        URDPC_SYM(pango_cairo_update_layout);
        URDPC_SYM(pango_cairo_show_layout);
        URDPC_SYM(pango_cairo_show_layout_line);
        URDPC_SYM(pango_layout_get_baseline);
        URDPC_SYM(pango_layout_get_iter);
        URDPC_SYM(pango_layout_iter_free);
        URDPC_SYM(pango_layout_iter_next_line);
        URDPC_SYM(pango_layout_iter_get_line_readonly);
        URDPC_SYM(pango_layout_iter_get_line_extents);
        URDPC_SYM(pango_layout_get_context);
        URDPC_SYM(pango_context_get_metrics);
        URDPC_SYM(pango_font_metrics_get_ascent);
        URDPC_SYM(pango_font_metrics_get_descent);
        URDPC_SYM(pango_font_metrics_unref);
#undef URDPC_SYM
        if (!ok) {
            std::fprintf(stderr, "urdpc: GTK 3 lacks what the windows need (too old?)\n");
            return nullptr;
        }
        if (!g.gtk_init_check(nullptr, nullptr))
            return nullptr;
        return &g;
    }();
    return loaded;
}

template <class F>
GCallback cb(F f)
{
    return reinterpret_cast<GCallback>(f);
}

void connect(void* obj, const char* signal, GCallback f, void* data)
{
    gtk()->g_signal_connect_data(obj, signal, f, data, nullptr, 0);
}

// the system's theme; URDPC_AB_THEME=light|dark for tests
std::optional<bool> forced_dark()
{
    if (const char* e = std::getenv("URDPC_AB_THEME"); e && *e)
        return std::string(e) == "dark";
    return std::nullopt;
}

// dark as WebKitGTK takes it for prefers-color-scheme: GTK's dark variant
// asked for, or a dark theme ("Adwaita-dark", "Yaru-dark", "Adwaita:dark")
bool system_dark()
{
    const Gtk* g = gtk();
    void* s = g->gtk_settings_get_default();
    if (!s)
        return false;
    gboolean prefer = 0;
    char* name = nullptr;
    g->g_object_get(s, "gtk-application-prefer-dark-theme", &prefer, "gtk-theme-name", &name, nullptr);
    std::string n = name ? name : "";
    g->g_free(name);
    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return prefer || n.find("dark") != std::string::npos;
}

// the family of the system's interface font (WebKitGTK's system-ui)
std::string system_family()
{
    const Gtk* g = gtk();
    std::string family = "Sans";
    void* s = g->gtk_settings_get_default();
    char* name = nullptr;
    if (s)
        g->g_object_get(s, "gtk-font-name", &name, nullptr);
    if (name) {
        void* d = g->pango_font_description_from_string(name);
        if (const char* f = g->pango_font_description_get_family(d); f && *f)
            family = f;
        g->pango_font_description_free(d);
        g->g_free(name);
    }
    return family;
}

std::string css_color(Color c)
{
    char b[64];
    std::snprintf(b, sizeof b, "rgba(%d,%d,%d,%.3f)", static_cast<int>(std::lround(c.r * 255)),
                  static_cast<int>(std::lround(c.g * 255)), static_cast<int>(std::lround(c.b * 255)), c.a);
    return b;
}

class GtkHost;

std::map<void*, GtkHost*>& windows()  // the main thread's
{
    static std::map<void*, GtkHost*> m;
    return m;
}

std::thread::id& main_thread()
{
    static std::thread::id id;
    return id;
}

Key key_of(unsigned keyval)
{
    switch (keyval) {
    case 0xff09:
    case 0xfe20: return Key::Tab;  // Tab, ISO_Left_Tab (Shift+Tab)
    case 0xff0d:
    case 0xff8d: return Key::Enter;
    case 0xff1b: return Key::Escape;
    case 0x20: return Key::Space;
    case 0xff52: return Key::Up;
    case 0xff54: return Key::Down;
    case 0xff51: return Key::Left;
    case 0xff53: return Key::Right;
    case 0xff50: return Key::Home;
    case 0xff57: return Key::End;
    case 0xffff: return Key::Delete;
    case 0xff08: return Key::Back;
    default: return Key::Other;
    }
}

unsigned keyval_of(Key k)
{
    switch (k) {
    case Key::Tab: return 0xff09;
    case Key::Enter: return 0xff0d;
    case Key::Escape: return 0xff1b;
    case Key::Space: return 0x20;
    case Key::Up: return 0xff52;
    case Key::Down: return 0xff54;
    case Key::Left: return 0xff51;
    case Key::Right: return 0xff53;
    case Key::Home: return 0xff50;
    case Key::End: return 0xff57;
    case Key::Delete: return 0xffff;
    case Key::Back: return 0xff08;
    default: return 0;
    }
}

class GtkHost : public DrawnHost
{
public:
    GtkHost(WebApp& app, std::string title) : ui_(*this, app, std::move(title)) {}
    explicit GtkHost(const FlatJson& init) : ui_(*this, init) {}
    ~GtkHost() override
    {
        for (auto& [k, f] : fonts_)
            gtk()->pango_font_description_free(f);
        if (measure_)
            gtk()->g_object_unref(measure_);
    }
    bool run();
    std::optional<FlatJson> login_answer() const { return ui_.login_answer; }
    DrawnUi& ui() { return ui_; }
    void* window() const { return win_; }
    void* area() const { return area_; }
    void* edit_widget(const std::string& key) const { return edit(key); }

    // ---- DrawnHost
    void clear(Color c) override
    {
        set(c);
        g()->cairo_paint(cr_);
    }
    void fill(const Rect& r, Color c, float radius) override
    {
        if (!cr_)
            return;
        set(c);
        path(r, radius);
        g()->cairo_fill(cr_);
    }
    // the radii of three box blurs that together spread as a Gaussian of
    // sigma (W. Jarosz, "Fast image convolutions")
    static std::array<int, 3> gauss_boxes(double sigma)
    {
        const double ideal = std::sqrt(12 * sigma * sigma / 3 + 1);
        int wl = static_cast<int>(std::floor(ideal));
        if (wl % 2 == 0)
            wl--;
        const int wu = wl + 2;
        const double mi = (12 * sigma * sigma - 3.0 * wl * wl - 12.0 * wl - 9) / (-4.0 * wl - 4);
        const int m = static_cast<int>(std::lround(mi));
        std::array<int, 3> r{};
        for (int i = 0; i < 3; i++)
            r[static_cast<size_t>(i)] = ((i < m ? wl : wu) - 1) / 2;
        return r;
    }
    // a box blur of radius r along lines: n lines of len values, `step`
    // apart within a line, `line` apart between lines; zero outside
    static void box_blur(const std::vector<float>& in, std::vector<float>& out, int n, int len, int r, int step,
                         int line)
    {
        const float k = 1.f / static_cast<float>(2 * r + 1);
        for (int j = 0; j < n; j++) {
            const size_t base = static_cast<size_t>(j) * static_cast<size_t>(line);
            auto at = [&](int i) { return i < 0 || i >= len ? 0.f : in[base + static_cast<size_t>(i) * step]; };
            float acc = 0;
            for (int i = -r; i <= r; i++)
                acc += at(i);
            for (int i = 0; i < len; i++) {
                out[base + static_cast<size_t>(i) * step] = acc * k;
                acc += at(i + r + 1) - at(i - r);
            }
        }
    }
    // the box as an A8 mask in device pixels, blurred by a separable
    // Gaussian, painted through in c (as WebKit blurs a box-shadow)
    bool shadow(const Rect& r, float radius, float sigma, Color c) override
    {
        if (!cr_ || sigma <= 0)
            return true;
        const double s = std::max(1, g()->gtk_widget_get_scale_factor(area_));
        const double sd = sigma * s;
        const int m = static_cast<int>(std::ceil(3 * sd)) + 2;
        const double x0 = std::floor(r.l * s) - m, y0 = std::floor(r.t * s) - m;
        const int w = static_cast<int>(std::ceil(r.r * s) - x0) + m, h = static_cast<int>(std::ceil(r.b * s) - y0) + m;
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
            return true;
        void* surf = g()->cairo_image_surface_create(2 /* A8 */, w, h);
        void* mc = g()->cairo_create(surf);
        void* keep = cr_;
        cr_ = mc;
        g()->cairo_set_source_rgba(mc, 0, 0, 0, 1);
        path({static_cast<float>(r.l * s - x0), static_cast<float>(r.t * s - y0), static_cast<float>(r.r * s - x0),
              static_cast<float>(r.b * s - y0)},
             static_cast<float>(radius * s));
        g()->cairo_fill(mc);
        cr_ = keep;
        g()->cairo_destroy(mc);
        g()->cairo_surface_flush(surf);
        unsigned char* px = g()->cairo_image_surface_get_data(surf);
        const int stride = g()->cairo_image_surface_get_stride(surf);
        // three box blurs of widths that give the Gaussian's spread
        // (running sums: the work does not grow with sigma)
        std::vector<float> a(static_cast<size_t>(w) * h), b(a.size());
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                a[static_cast<size_t>(y) * w + x] = px[y * stride + x] / 255.f;
        for (const int br : gauss_boxes(sd)) {
            box_blur(a, b, h, w, br, 1, w);  // h rows of w
            box_blur(b, a, w, h, br, w, 1);  // w columns of h
        }
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                px[y * stride + x] =
                    static_cast<unsigned char>(std::lround(std::clamp(a[static_cast<size_t>(y) * w + x], 0.f, 1.f) * 255));
        g()->cairo_surface_mark_dirty(surf);
        g()->cairo_surface_set_device_scale(surf, s, s);
        set(c);
        g()->cairo_mask_surface(cr_, surf, x0 / s, y0 / s);
        g()->cairo_surface_destroy(surf);
        return true;
    }
    void stroke(const Rect& r, Color c, float radius, float w) override
    {
        if (!cr_)
            return;
        set(c);
        g()->cairo_set_line_width(cr_, w);
        path(r.inset(w / 2), std::max(0.f, radius - w / 2));
        g()->cairo_stroke(cr_);
    }
    void gradient(const Rect& r, float radius, Color from, Color to, float x0, float y0, float x1, float y1) override
    {
        if (!cr_)
            return;
        void* p = g()->cairo_pattern_create_linear(x0, y0, x1, y1);
        g()->cairo_pattern_add_color_stop_rgba(p, 0, from.r, from.g, from.b, from.a);
        g()->cairo_pattern_add_color_stop_rgba(p, 1, to.r, to.g, to.b, to.a);
        g()->cairo_set_source(cr_, p);
        path(r, radius);
        g()->cairo_fill(cr_);
        g()->cairo_pattern_destroy(p);
    }
    void line(float x0, float y0, float x1, float y1, Color c, float w, bool round) override
    {
        if (!cr_)
            return;
        set(c);
        g()->cairo_set_line_width(cr_, w);
        g()->cairo_set_line_cap(cr_, round ? 1 : 0);
        g()->cairo_new_path(cr_);
        g()->cairo_move_to(cr_, x0, y0);
        g()->cairo_line_to(cr_, x1, y1);
        g()->cairo_stroke(cr_);
        g()->cairo_set_line_cap(cr_, 0);
    }
    void polygon(const std::vector<std::pair<float, float>>& pts, Color c) override
    {
        if (!cr_ || pts.size() < 3)
            return;
        set(c);
        g()->cairo_new_path(cr_);
        g()->cairo_move_to(cr_, pts[0].first, pts[0].second);
        for (size_t i = 1; i < pts.size(); i++)
            g()->cairo_line_to(cr_, pts[i].first, pts[i].second);
        g()->cairo_close_path(cr_);
        g()->cairo_fill(cr_);
    }
    void push_clip(const Rect& r) override
    {
        if (!cr_)
            return;
        g()->cairo_save(cr_);
        g()->cairo_new_path(cr_);
        g()->cairo_rectangle(cr_, r.l, r.t, std::max(0.f, r.w()), std::max(0.f, r.h()));
        g()->cairo_clip(cr_);
    }
    void pop_clip() override
    {
        if (cr_)
            g()->cairo_restore(cr_);
    }
    void text(const std::string& s, const Font& f, const Rect& r, Color c, Align a, bool wrap) override
    {
        if (!cr_ || r.w() <= 0)
            return;
        void* l = layout(s, f, a, wrap, r.w(), wrap ? r.h() : 0);
        g()->pango_cairo_update_layout(cr_, l);
        int w = 0, h = 0;
        g()->pango_layout_get_pixel_size(l, &w, &h);
        set(c);
        if (wrap) {
            g()->cairo_save(cr_);
            g()->cairo_new_path(cr_);
            g()->cairo_rectangle(cr_, r.l, r.t, r.w(), r.h());
            g()->cairo_clip(cr_);
            // line by line, the page's line height apart (WebKit's whole
            // pixels), each baseline where the first one's is in its line box
            const float base = r.t + lead(f) + static_cast<float>(g()->pango_layout_get_baseline(l)) / kPangoScale;
            void* it = g()->pango_layout_get_iter(l);
            int i = 0;
            do {
                PangoRect logical{};  // where the alignment put it
                g()->pango_layout_iter_get_line_extents(it, nullptr, &logical);
                g()->cairo_move_to(cr_, r.l + static_cast<float>(logical.x) / kPangoScale,
                                   base + static_cast<float>(i++) * f.line_height());
                g()->pango_cairo_show_layout_line(cr_, g()->pango_layout_iter_get_line_readonly(it));
            } while (g()->pango_layout_iter_next_line(it));
            g()->pango_layout_iter_free(it);
            g()->cairo_restore(cr_);
            return;
        }
        // one line: its box centred, as a line box of the page's
        // centred as WebKit splits a line's leading: the odd pixel below (a half rounds down)
        g()->cairo_move_to(cr_, r.l, std::ceil(r.t + (r.h() - static_cast<float>(h)) / 2 - 0.5f));
        g()->pango_cairo_show_layout(cr_, l);
    }
    float text_width(const std::string& s, const Font& f) override
    {
        void* l = layout(s, f, Align::Leading, false, 0, 0);
        int w = 0, h = 0;
        g()->pango_layout_get_pixel_size(l, &w, &h);
        return static_cast<float>(w);
    }
    float text_height(const std::string& s, const Font& f, float w, float max_h) override
    {
        void* l = layout(s, f, Align::Leading, true, w, 0);
        const int lines = std::max(1, g()->pango_layout_get_line_count(l));
        return std::min(static_cast<float>(lines) * f.line_height(), max_h);
    }
    float width() override { return area_ ? static_cast<float>(g()->gtk_widget_get_allocated_width(area_)) : 0; }
    float height() override { return area_ ? static_cast<float>(g()->gtk_widget_get_allocated_height(area_)) : 0; }
    void invalidate() override
    {
        if (area_)
            g()->gtk_widget_queue_draw(area_);
    }
    void capture(bool) override {}  // GTK sends the drag to the widget a button went down in
    void focus_window() override
    {
        if (area_ && !g()->gtk_widget_has_focus(area_)) {
            unselect_focused_edit();
            g()->gtk_widget_grab_focus(area_);
        }
    }
    // the keys moved on in the window: the field's selection goes, as a
    // page's (GtkEntry keeps showing it); the window left: kept, as there
    void unselect_focused_edit()
    {
        void* f = win_ ? g()->gtk_window_get_focus(win_) : nullptr;
        for (const auto& [k, e] : edits_)
            if (e == f) {
                const int pos = g()->gtk_editable_get_position(e);
                g()->gtk_editable_select_region(e, pos, pos);
            }
    }
    void close() override { done_ = true; }
    void make_edit(const std::string& key, bool password, const std::string& cue) override
    {
        void* e = g()->gtk_entry_new();
        g()->gtk_entry_set_has_frame(e, 0);
        g()->gtk_entry_set_visibility(e, password ? 0 : 1);
        g()->gtk_entry_set_placeholder_text(e, cue.c_str());
        g()->gtk_entry_set_width_chars(e, 1);  // any width: the frame's
        g()->gtk_widget_set_name(e, "urdpc-field");
        g()->gtk_widget_set_no_show_all(e, 1);
        g()->gtk_style_context_add_provider(g()->gtk_widget_get_style_context(e), css_,
                                           kStyleProviderPriorityApplication + 1);
        connect(e, "key-press-event", cb(&GtkHost::on_edit_key), this);
        connect(e, "focus-in-event", cb(&GtkHost::on_edit_focus), this);
        connect(e, "changed", cb(&GtkHost::on_edit_changed), this);
        connect(e, "scroll-event", cb(&GtkHost::on_edit_scroll), this);
        g()->gtk_fixed_put(fixed_, e, 0, 0);
        edits_[key] = e;
        ids_[key] = 1200 + static_cast<int64_t>(ids_.size());
    }
    void destroy_edits() override
    {
        for (auto& [k, e] : edits_) {
            g()->gtk_entry_set_text(e, "");  // a password, maybe
            g()->gtk_widget_destroy(e);
        }
        edits_.clear();
        ids_.clear();
        focus_window();
    }
    std::string edit_text(const std::string& key) override
    {
        void* e = edit(key);
        const char* t = e ? g()->gtk_entry_get_text(e) : nullptr;
        return t ? t : "";
    }
    void set_edit_text(const std::string& key, const std::string& text) override
    {
        if (void* e = edit(key))
            g()->gtk_entry_set_text(e, text.c_str());
    }
    void enable_edit(const std::string& key, bool on) override
    {
        if (void* e = edit(key))
            g()->gtk_widget_set_sensitive(e, on);
    }
    void limit_edit(const std::string& key, int chars) override
    {
        if (void* e = edit(key))
            g()->gtk_entry_set_max_length(e, chars);
    }
    void place_edit(const std::string& key, const Rect& r) override
    {
        void* e = edit(key);
        if (!e)
            return;
        int min = 0, nat = 0;
        g()->gtk_widget_get_preferred_height(e, &min, &nat);
        const int h = std::max(nat, 1);
        const int x = static_cast<int>(std::lround(r.l)), y = static_cast<int>(std::lround(r.t + (r.h() - static_cast<float>(h)) / 2));
        const int w = std::max(1, static_cast<int>(std::lround(r.w())));
        g()->gtk_widget_set_size_request(e, w, h);
        g()->gtk_fixed_move(fixed_, e, x, y);
        if (!g()->gtk_widget_get_visible(e))
            g()->gtk_widget_show(e);
    }
    void hide_edit(const std::string& key) override
    {
        void* e = edit(key);
        if (!e || !g()->gtk_widget_get_visible(e))
            return;
        if (edit_focused(key))
            focus_window();
        g()->gtk_widget_hide(e);
    }
    bool edit_visible(const std::string& key) override
    {
        void* e = edit(key);
        return e && g()->gtk_widget_get_visible(e);
    }
    // WebKitGTK: by Tab all of it selected; by the page's focus() (and
    // back to the window) the caret at the start, nothing selected
    void focus_edit(const std::string& key, bool select_all) override
    {
        if (void* e = edit(key)) {
            unselect_focused_edit();
            g()->gtk_widget_grab_focus(e);  // selects all of it
            if (select_all)
                g()->gtk_editable_select_region(e, 0, -1);
            else
                g()->gtk_editable_set_position(e, 0);
        }
    }
    bool edit_focused(const std::string& key) override { return !key.empty() && focused_key() == key; }
    int64_t edit_id(const std::string& key) override
    {
        const auto it = ids_.find(key);
        return it == ids_.end() ? 0 : it->second;
    }
    void tooltip(const std::string& t) override
    {
        g()->gtk_widget_set_tooltip_text(area_, t.empty() ? nullptr : t.c_str());
    }
    // one timeout at a time, the earliest asked for (each paint asks again)
    void redraw_in(int ms) override
    {
        const auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        if (wake_src_ && wake_due_ <= due)
            return;
        if (wake_src_)
            g()->g_source_remove(wake_src_);
        wake_due_ = due;
        wake_src_ = g()->g_timeout_add(static_cast<unsigned>(std::max(ms, 1)), &GtkHost::on_wake, this);
    }
    static gboolean on_wake(gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        h->wake_src_ = 0;
        h->invalidate();
        return 0;
    }
    void edit_colors(const Theme& th, Color) override
    {
        // the fields' own look: none (the frames are drawn), the page's text colours
        // placeholders: WebKit's ::placeholder, darkGray in either theme (GtkEntry
        // takes its named colour)
        const std::string css = "@define-color placeholder_text_color rgb(169, 169, 169);"
                                " #urdpc-field { background: none; border: none; box-shadow: none; outline: none;"
                                " padding: 0; margin: 0; min-height: 0; color: " +
                                css_color(th.text) + "; caret-color: " + css_color(th.text) + "; font-family: \"" +
                                family_ + "\"; font-size: 13px; font-weight: 400; }"
                                " #urdpc-field:disabled { color: " +
                                css_color(faded(th.text, .45f)) +
                                "; }"
                                // WebKitGTK's selection: Adwaita's accent at .3
                                " #urdpc-field selection { background-color: " +
                                std::string(th.dark ? "rgba(21, 83, 158, .3)" : "rgba(53, 132, 228, .3)") +
                                "; color: " + css_color(th.text) + "; }";
        g()->gtk_css_provider_load_from_data(css_, css.c_str(), -1, nullptr);
    }

    // ---- from GTK
    std::string focused_key() const
    {
        void* f = win_ ? g()->gtk_window_get_focus(win_) : nullptr;
        for (const auto& [k, e] : edits_)
            if (e == f)
                return k;
        return {};
    }
    void apply_theme()
    {
        const auto forced = forced_dark();
        if (forced)
            g()->g_object_set(g()->gtk_settings_get_default(), "gtk-application-prefer-dark-theme", *forced ? 1 : 0,
                              nullptr);
        const bool dark = forced ? *forced : system_dark();
        // the pages showed the window's background through them
        GdkRGBA bg{};
        std::optional<Color> window;
        if (g()->gtk_style_context_lookup_color(g()->gtk_widget_get_style_context(win_), "theme_bg_color", &bg))
            window = Color{static_cast<float>(bg.red), static_cast<float>(bg.green), static_cast<float>(bg.blue), 1};
        ui_.set_theme(dark, window);
    }
    bool snapshot(const std::string& path);
    void closed()
    {
        done_ = true;
        if (ui_.login())
            ui_.login_answer.reset();  // closed: no answer
    }

private:
    static const Gtk* g() { return gtk(); }
    void* edit(const std::string& key) const
    {
        const auto it = edits_.find(key);
        return it == edits_.end() ? nullptr : it->second;
    }
    void set(Color c) { g()->cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a); }
    void path(const Rect& r, float radius)
    {
        const double w = std::max(0.f, r.w()), h = std::max(0.f, r.h());
        const double k = std::max(0.0, std::min({static_cast<double>(radius), w / 2, h / 2}));
        g()->cairo_new_path(cr_);
        if (k <= 0) {
            g()->cairo_rectangle(cr_, r.l, r.t, w, h);
            return;
        }
        const double l = r.l, t = r.t, rr = r.l + w, b = r.t + h, pi = 3.14159265358979323846;
        g()->cairo_new_sub_path(cr_);
        g()->cairo_arc(cr_, rr - k, t + k, k, -pi / 2, 0);
        g()->cairo_arc(cr_, rr - k, b - k, k, 0, pi / 2);
        g()->cairo_arc(cr_, l + k, b - k, k, pi / 2, pi);
        g()->cairo_arc(cr_, l + k, t + k, k, pi, 3 * pi / 2);
        g()->cairo_close_path(cr_);
    }
    void* font(const Font& f)
    {
        const auto key = std::make_pair(f.size, f.weight);
        auto it = fonts_.find(key);
        if (it == fonts_.end()) {
            void* d = g()->pango_font_description_new();
            g()->pango_font_description_set_family(d, family_.c_str());
            g()->pango_font_description_set_absolute_size(d, f.size * kPangoScale);  // CSS px
            g()->pango_font_description_set_weight(d, f.weight);
            it = fonts_.emplace(key, d).first;
        }
        return it->second;
    }
    // the area's Pango layout, made once (glyph positions rounded, as WebKitGTK draws them)
    void* measure()
    {
        if (!measure_) {
            measure_ = g()->gtk_widget_create_pango_layout(area_, nullptr);
        }
        return measure_;
    }
    // the font's own height (ascent + descent), as a CSS content area
    float natural(const Font& f)
    {
        void* m = g()->pango_context_get_metrics(g()->pango_layout_get_context(measure()), font(f), nullptr);
        const float h = static_cast<float>(g()->pango_font_metrics_get_ascent(m) + g()->pango_font_metrics_get_descent(m)) /
                        kPangoScale;
        g()->pango_font_metrics_unref(m);
        return h;
    }
    // wrapped lines: the line height's extra half above each, as CSS
    float lead(const Font& f) { return std::round((f.line_height() - natural(f)) / 2); }
    // one layout reused: the text in it, one line (ellipsized to w) or wrapped
    // in w (and h: the last line that fits ellipsized)
    void* layout(const std::string& s, const Font& f, Align a, bool wrap, float w, float h)
    {
        void* l = measure();
        g()->pango_layout_set_font_description(l, font(f));
        g()->pango_layout_set_text(l, s.c_str(), -1);
        g()->pango_layout_set_single_paragraph_mode(l, wrap ? 0 : 1);
        g()->pango_layout_set_width(l, w > 0 ? static_cast<int>(w * kPangoScale) : -1);
        // wrapped: as many lines as fit in h (the last one ellipsized), all without h
        // (Pango's -1 would be one line)
        g()->pango_layout_set_height(l, wrap && h > 0 ? -std::max(1, static_cast<int>(h / f.line_height()))
                                                      : -1);
        g()->pango_layout_set_wrap(l, 0);  // words
        g()->pango_layout_set_ellipsize(l, w > 0 && (!wrap || h > 0) ? 3 : 0);  // the end
        g()->pango_layout_set_alignment(l, a == Align::Center ? 1 : a == Align::Trailing ? 2 : 0);
        return l;
    }

    static gboolean on_draw(void*, void* cr, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        h->cr_ = cr;
        h->ui_.paint();
        h->cr_ = nullptr;
        return 1;
    }
    static gboolean on_button(void*, GdkEventButton* e, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        const float x = static_cast<float>(e->x), y = static_cast<float>(e->y);
        if (e->type == kGdkButtonPress) {
            h->focus_window();
            if (e->button == 3 || (e->button == 1 && (e->state & kControlMask)))
                h->ui_.right_click(x, y);
            else if (e->button == 1)
                h->ui_.mouse_down(x, y);
        } else if (e->type == kGdkButtonRelease && e->button == 1 && !(e->state & kControlMask)) {
            h->ui_.mouse_up(x, y);
        }
        return 1;
    }
    static gboolean on_motion(void*, GdkEventMotion* e, gpointer self)
    {
        static_cast<GtkHost*>(self)->ui_.mouse_move(static_cast<float>(e->x), static_cast<float>(e->y));
        return 1;
    }
    static gboolean on_leave(void*, void*, gpointer self)
    {
        static_cast<GtkHost*>(self)->ui_.mouse_leave();
        return 0;
    }
    // WebKitGTK's step: a wheel click scrolls the view's height to the 2/3
    // (Scrollbar::pixelsPerLineStep), whole pixels
    void wheel_at(float x, float y, const GdkEventScroll* e)
    {
        const double step = std::floor(std::pow(height(), 2. / 3.));
        double dy = 0;
        if (e->direction == 4)
            dy = e->delta_y * step;
        else if (e->direction == 0)
            dy = -step;
        else if (e->direction == 1)
            dy = step;
        ui_.wheel(x, y, static_cast<float>(dy));
    }
    static gboolean on_scroll(void*, GdkEventScroll* e, gpointer self)
    {
        static_cast<GtkHost*>(self)->wheel_at(static_cast<float>(e->x), static_cast<float>(e->y), e);
        return 1;
    }
    // over a field the wheel scrolls the page, as in a browser
    static gboolean on_edit_scroll(void* w, GdkEventScroll* e, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        int x = 0, y = 0;
        h->g()->gtk_widget_translate_coordinates(w, h->area_, static_cast<int>(e->x), static_cast<int>(e->y), &x, &y);
        h->wheel_at(static_cast<float>(x), static_cast<float>(y), e);
        return 1;
    }
    static gboolean on_key(void*, GdkEventKey* e, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        if (e->keyval == 0xff67 || (e->keyval == 0xffc7 && (e->state & kShiftMask))) {  // Menu, Shift+F10
            h->ui_.context_key();
            return 1;
        }
        const Key k = key_of(e->keyval);
        if (k == Key::Other)
            return 0;
        h->ui_.key(k, (e->state & kShiftMask) != 0 || e->keyval == 0xfe20);
        return 1;
    }
    static gboolean on_area_focus(void*, void*, gpointer self)
    {
        static_cast<GtkHost*>(self)->ui_.window_focused();
        return 0;
    }
    // Tab, Enter and Escape in a text field: the window's
    static gboolean on_edit_key(void*, GdkEventKey* e, gpointer self)
    {
        const Key k = key_of(e->keyval);
        if (k != Key::Tab && k != Key::Enter && k != Key::Escape)
            return 0;
        static_cast<GtkHost*>(self)->ui_.key(k, (e->state & kShiftMask) != 0 || e->keyval == 0xfe20);
        return 1;
    }
    static gboolean on_edit_focus(void* w, void*, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        for (const auto& [k, e] : h->edits_)
            if (e == w) {
                h->ui_.edit_focused(k);
                break;
            }
        return 0;
    }
    static void on_edit_changed(void*, gpointer self) { static_cast<GtkHost*>(self)->invalidate(); }
    static void on_size(void*, GtkAllocation*, gpointer self) { static_cast<GtkHost*>(self)->ui_.resized(); }
    static gboolean on_delete(void*, void*, gpointer self)
    {
        static_cast<GtkHost*>(self)->closed();
        return 1;  // the window goes when run() ends
    }
    static void on_theme(void*, void*, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        if (!forced_dark())
            h->apply_theme();
    }
    static void on_scale(void*, void*, gpointer self)
    {
        auto* h = static_cast<GtkHost*>(self);
        h->ui_.set_scale(static_cast<float>(g()->gtk_widget_get_scale_factor(h->area_)));
    }
    static gboolean on_tick(gpointer self)
    {
        static_cast<GtkHost*>(self)->ui_.tick();
        return 1;
    }

    DrawnUi ui_;
    void* win_ = nullptr;
    void* overlay_ = nullptr;
    void* area_ = nullptr;
    void* fixed_ = nullptr;
    void* css_ = nullptr;
    void* measure_ = nullptr;  // a Pango layout of the area's context
    unsigned wake_src_ = 0;  // redraw_in's timeout
    std::chrono::steady_clock::time_point wake_due_{};
    void* cr_ = nullptr;       // while painting
    bool done_ = false;
    std::string family_ = "Sans";
    std::map<std::pair<float, int>, void*> fonts_;
    std::map<std::string, void*> edits_;
    std::map<std::string, int64_t> ids_;
};

bool GtkHost::snapshot(const std::string& path)
{
    const int scale = std::max(1, g()->gtk_widget_get_scale_factor(area_));
    const int w = static_cast<int>(width()) * scale, h = static_cast<int>(height()) * scale;
    if (w <= 0 || h <= 0)
        return false;
    void* surface = g()->cairo_image_surface_create(0 /* ARGB32 */, w, h);
    g()->cairo_surface_set_device_scale(surface, scale, scale);
    void* cr = g()->cairo_create(surface);
    cr_ = cr;
    ui_.snapshot();
    cr_ = nullptr;
    g()->cairo_destroy(cr);
    const bool ok = g()->cairo_surface_write_to_png(surface, path.c_str()) == 0;
    g()->cairo_surface_destroy(surface);
    return ok;
}

bool GtkHost::run()
{
    const Gtk* gk = gtk();
    if (!gk)
        return false;
    main_thread() = std::this_thread::get_id();
    const bool login = ui_.login();
    family_ = system_family();
    win_ = gk->gtk_window_new(0 /* toplevel */);
    gk->gtk_window_set_title(win_, ui_.title().c_str());
    gk->gtk_window_set_default_size(win_, login ? 420 : 620, login ? 280 : 560);
    gk->gtk_window_set_resizable(win_, login ? 0 : 1);
    gk->gtk_window_set_position(win_, 1 /* centre */);
    if (!login)
        gk->gtk_widget_set_size_request(win_, 360, 300);
    overlay_ = gk->gtk_overlay_new();
    area_ = gk->gtk_drawing_area_new();
    gk->gtk_widget_set_can_focus(area_, 1);
    gk->gtk_widget_add_events(area_, kPointerMotionMask | kButtonPressMask | kButtonReleaseMask | kKeyPressMask |
                                         kLeaveNotifyMask | kFocusChangeMask | kScrollMask | kSmoothScrollMask);
    fixed_ = gk->gtk_fixed_new();
    gk->gtk_container_add(overlay_, area_);
    gk->gtk_overlay_add_overlay(overlay_, fixed_);
    gk->gtk_overlay_set_overlay_pass_through(overlay_, fixed_, 1);
    gk->gtk_container_add(win_, overlay_);
    css_ = gk->gtk_css_provider_new();

    connect(area_, "draw", cb(&GtkHost::on_draw), this);
    connect(area_, "button-press-event", cb(&GtkHost::on_button), this);
    connect(area_, "button-release-event", cb(&GtkHost::on_button), this);
    connect(area_, "motion-notify-event", cb(&GtkHost::on_motion), this);
    connect(area_, "leave-notify-event", cb(&GtkHost::on_leave), this);
    connect(area_, "scroll-event", cb(&GtkHost::on_scroll), this);
    connect(area_, "key-press-event", cb(&GtkHost::on_key), this);
    connect(area_, "focus-in-event", cb(&GtkHost::on_area_focus), this);
    connect(area_, "size-allocate", cb(&GtkHost::on_size), this);
    connect(area_, "notify::scale-factor", cb(&GtkHost::on_scale), this);
    connect(win_, "delete-event", cb(&GtkHost::on_delete), this);
    void* settings = gk->gtk_settings_get_default();
    connect(settings, "notify::gtk-theme-name", cb(&GtkHost::on_theme), this);
    connect(settings, "notify::gtk-application-prefer-dark-theme", cb(&GtkHost::on_theme), this);

    windows()[win_] = this;
    ui_.set_scale(static_cast<float>(gk->gtk_widget_get_scale_factor(area_)));
    apply_theme();
    unsigned timer = 0;
    if (!login) {
        ui_.start();
        timer = gk->g_timeout_add(250, &GtkHost::on_tick, this);
    }
    gk->gtk_widget_show_all(win_);
    gk->gtk_window_present(win_);
    gk->gtk_widget_grab_focus(area_);
    if (login)
        ui_.start();  // the fields, the focus
    native_dialog_shown(win_);
    while (!done_)
        gk->g_main_context_iteration(nullptr, 1);
    if (timer)
        gk->g_source_remove(timer);
    if (wake_src_)
        gk->g_source_remove(wake_src_);
    wake_src_ = 0;
    ui_.closing();
    gk->g_signal_handlers_disconnect_matched(settings, 16 /* data */, 0, 0, nullptr, nullptr, this);
    windows().erase(win_);
    destroy_edits();
    gk->gtk_widget_destroy(win_);
    win_ = area_ = fixed_ = overlay_ = nullptr;
    if (measure_) {
        gk->g_object_unref(measure_);
        measure_ = nullptr;
    }
    gk->g_object_unref(css_);
    css_ = nullptr;
    // let the window go from the screen
    while (gk->g_main_context_iteration(nullptr, 0)) {
    }
    return true;
}

GtkHost* window_of(void* w)
{
    const auto it = windows().find(w);
    return it == windows().end() ? nullptr : it->second;
}

// f on the window's thread, waited for
void on_main(const std::function<void()>& f)
{
    if (std::this_thread::get_id() == main_thread()) {
        f();
        return;
    }
    struct Job
    {
        const std::function<void()>* f;
        std::mutex mx;
        std::condition_variable cv;
        bool done = false;
    } job{&f, {}, {}, false};
    gtk()->g_idle_add(
        [](gpointer p) -> gboolean {
            auto* j = static_cast<Job*>(p);
            (*j->f)();
            std::lock_guard lk(j->mx);
            j->done = true;
            j->cv.notify_all();
            return 0;
        },
        &job);
    std::unique_lock lk(job.mx);
    job.cv.wait(lk, [&] { return job.done; });
}

// an event through GTK's own dispatch, as if the system had sent it
void dispatch(void* event, void* window, bool keyboard)
{
    const Gtk* g = gtk();
    auto* any = static_cast<GdkEventAny*>(event);
    any->window = g->g_object_ref(window);
    any->send_event = 1;
    void* seat = g->gdk_display_get_default_seat(g->gdk_display_get_default());
    if (seat)
        g->gdk_event_set_device(event, keyboard ? g->gdk_seat_get_keyboard(seat) : g->gdk_seat_get_pointer(seat));
    g->gtk_main_do_event(event);
    g->gdk_event_free(event);  // and the window's reference
}

}  // namespace

bool native_dialogs_available()
{
    return gtk() != nullptr;
}

std::optional<FlatJson> run_native_login(const FlatJson& init)
{
    if (!native_dialogs_available())
        return std::nullopt;
    GtkHost w(init);
    if (!w.run())
        return std::nullopt;
    return w.login_answer();
}

bool run_native_manager(const std::string& title, WebApp& app)
{
    if (!native_dialogs_available())
        return false;
    GtkHost w(app, title);
    return w.run();
}

std::string native_manager_describe(void* window)
{
    std::string s;
    on_main([&] {
        if (GtkHost* w = window_of(window))
            s = w->ui().describe();
    });
    return s;
}

bool native_manager_snapshot(void* window, const std::string& png)
{
    bool ok = false;
    on_main([&] {
        if (GtkHost* w = window_of(window))
            ok = w->snapshot(png);
    });
    return ok;
}

void native_test_click(void* window, int x, int y, bool right)
{
    on_main([&] {
        GtkHost* w = window_of(window);
        if (!w)
            return;
        void* gw = gtk()->gtk_widget_get_window(w->area());
        const double scale = std::max(1, gtk()->gtk_widget_get_scale_factor(w->area()));
        for (const bool down : {true, false}) {
            void* e = gtk()->gdk_event_new(down ? kGdkButtonPress : kGdkButtonRelease);
            auto* b = static_cast<GdkEventButton*>(e);
            b->x = x / scale;
            b->y = y / scale;
            b->button = right ? 3 : 1;
            dispatch(e, gw, false);
        }
    });
}

void native_test_move(void* window, int x, int y)
{
    on_main([&] {
        GtkHost* w = window_of(window);
        if (!w)
            return;
        const double scale = std::max(1, gtk()->gtk_widget_get_scale_factor(w->area()));
        void* e = gtk()->gdk_event_new(kGdkMotionNotify);
        auto* m = static_cast<GdkEventMotion*>(e);
        m->x = x / scale;
        m->y = y / scale;
        dispatch(e, gtk()->gtk_widget_get_window(w->area()), false);
    });
}

void native_test_wheel(void* window, const std::string& edit_key, int clicks)
{
    on_main([&] {
        GtkHost* w = window_of(window);
        void* target = w ? w->edit_widget(edit_key) : nullptr;
        if (!target)
            return;
        for (int i = 0; i < std::abs(clicks); i++) {
            void* e = gtk()->gdk_event_new(kGdkScroll);
            auto* s = static_cast<GdkEventScroll*>(e);
            s->window = gtk()->g_object_ref(gtk()->gtk_widget_get_window(target));
            s->send_event = 1;
            s->direction = clicks > 0 ? 1 : 0;
            s->x = 5;
            s->y = 5;
            gtk()->gtk_widget_event(target, e);
            gtk()->gdk_event_free(e);
        }
    });
}

void native_test_key(void* window, Key k)
{
    const unsigned keyval = keyval_of(k);
    if (!keyval)
        return;
    on_main([&] {
        GtkHost* w = window_of(window);
        if (!w)
            return;
        void* e = gtk()->gdk_event_new(kGdkKeyPress);
        auto* key = static_cast<GdkEventKey*>(e);
        key->keyval = keyval;
        dispatch(e, gtk()->gtk_widget_get_window(w->window()), true);
    });
}

void native_test_set_text(void* window, const std::string& key, const std::string& text)
{
    on_main([&] {
        if (GtkHost* w = window_of(window)) {
            w->set_edit_text(key, text);
            w->invalidate();
        }
    });
}

bool native_test_selected(void* window, const std::string& edit_key)
{
    bool on = false;
    on_main([&] {
        GtkHost* w = window_of(window);
        void* e = w ? w->edit_widget(edit_key) : nullptr;
        int a = 0, b = 0;
        on = e && gtk()->gtk_editable_get_selection_bounds(e, &a, &b) && a != b;
    });
    return on;
}

std::string native_test_focus(void* window)
{
    std::string k;
    on_main([&] {
        if (GtkHost* w = window_of(window))
            k = w->focused_key();
    });
    return k;
}

void native_test_close(void* window)
{
    on_main([&] {
        if (GtkHost* w = window_of(window))
            w->closed();
    });
}

void native_test_theme_changed(void* window)
{
    on_main([&] {
        if (GtkHost* w = window_of(window))
            w->apply_theme();
    });
}

}  // namespace urdpc
