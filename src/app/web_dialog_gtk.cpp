// SPDX-License-Identifier: GPL-3.0-or-later
// Web dialogs on Linux: a GTK window with WebKitGTK's web view, run modally.
//
// WebKitGTK is loaded when first needed (dlopen of webkit2gtk-4.1, the GTK 3
// one), not linked: urdpc builds without its headers and runs without it
// (no web view: the terminal asks, as before). GTK 3, not 4: SDL's windows
// on GNOME's Wayland get their decorations from libdecor's GTK 3 plugin, and
// GTK 3 and 4 cannot share a process.
//
// The page calls urdpc_answer(string) as on macOS: a user script maps it to
// a script message handler "urdpc". The manager's window (run_web_window)
// the same way with urdpc_post(string); answers go back by running
// urdpc_receive(string) in the page.
#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "app/config.h"
#include "app/flat_json.h"
#include "app/launcher.h"
#include "app/web_dialog.h"

namespace urdpc {
namespace {

// the few GLib, GTK 3 and WebKitGTK 4.1 entry points used, as declared there
using gboolean = int;
using gpointer = void*;
using GCallback = void (*)();
struct GdkRGBA
{
    double red, green, blue, alpha;
};

struct Gtk
{
    gboolean (*gtk_init_check)(int*, char***);
    void* (*gtk_window_new)(int);
    void (*gtk_window_set_title)(void*, const char*);
    void (*gtk_window_set_default_size)(void*, int, int);
    void (*gtk_window_set_position)(void*, int);
    void (*gtk_window_present)(void*);
    void (*gtk_widget_set_size_request)(void*, int, int);
    unsigned (*g_timeout_add)(unsigned, gboolean (*)(gpointer), gpointer);
    gboolean (*g_source_remove)(unsigned);
    void (*gtk_container_add)(void*, void*);
    void (*gtk_widget_show_all)(void*);
    void (*gtk_widget_grab_focus)(void*);
    void (*gtk_widget_destroy)(void*);
    unsigned long (*g_signal_connect_data)(gpointer, const char*, GCallback, gpointer, void*, int);
    gboolean (*g_main_context_iteration)(void*, gboolean);
    void (*g_free)(void*);
    void (*g_object_unref)(void*);
    void* (*webkit_user_content_manager_new)();
    gboolean (*webkit_user_content_manager_register_script_message_handler)(void*, const char*);
    void* (*webkit_user_script_new)(const char*, int, int, const char* const*, const char* const*);
    void (*webkit_user_content_manager_add_script)(void*, void*);
    void (*webkit_user_script_unref)(void*);
    void* (*webkit_web_view_new_with_user_content_manager)(void*);
    void (*webkit_web_view_load_html)(void*, const char*, const char*);
    void (*webkit_web_view_set_background_color)(void*, const GdkRGBA*);
    void* (*webkit_javascript_result_get_js_value)(void*);
    char* (*jsc_value_to_string)(void*);
    // WebKitGTK < 2.40 has only the first, later ones both (the first deprecated)
    void (*webkit_web_view_run_javascript)(void*, const char*, void*, void*, gpointer);
    gboolean (*jsc_value_is_string)(void*);
};

template <class T>
bool sym(void* lib, const char* name, T* out)
{
    *out = reinterpret_cast<T>(dlsym(lib, name));
    return *out != nullptr;
}

// loaded and GTK started once; null where there is no WebKitGTK or no display
const Gtk* gtk()
{
    static const Gtk* loaded = [] () -> const Gtk* {
        if (std::getenv("URDPC_NO_WEB_DIALOGS"))  // A/B: the terminal asks
            return nullptr;
        void* lib = dlopen("libwebkit2gtk-4.1.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (!lib)
            return nullptr;
        static Gtk g;
        bool ok = true;
#define URDPC_SYM(n) ok = sym(lib, #n, &g.n) && ok
        URDPC_SYM(gtk_init_check);
        URDPC_SYM(gtk_window_new);
        URDPC_SYM(gtk_window_set_title);
        URDPC_SYM(gtk_window_set_default_size);
        URDPC_SYM(gtk_window_set_position);
        URDPC_SYM(gtk_window_present);
        URDPC_SYM(gtk_widget_set_size_request);
        URDPC_SYM(g_timeout_add);
        URDPC_SYM(g_source_remove);
        URDPC_SYM(gtk_container_add);
        URDPC_SYM(gtk_widget_show_all);
        URDPC_SYM(gtk_widget_grab_focus);
        URDPC_SYM(gtk_widget_destroy);
        URDPC_SYM(g_signal_connect_data);
        URDPC_SYM(g_main_context_iteration);
        URDPC_SYM(g_free);
        URDPC_SYM(g_object_unref);
        URDPC_SYM(webkit_user_content_manager_new);
        URDPC_SYM(webkit_user_content_manager_register_script_message_handler);
        URDPC_SYM(webkit_user_script_new);
        URDPC_SYM(webkit_user_content_manager_add_script);
        URDPC_SYM(webkit_user_script_unref);
        URDPC_SYM(webkit_web_view_new_with_user_content_manager);
        URDPC_SYM(webkit_web_view_load_html);
        URDPC_SYM(webkit_web_view_set_background_color);
        URDPC_SYM(webkit_javascript_result_get_js_value);
        URDPC_SYM(jsc_value_to_string);
        URDPC_SYM(jsc_value_is_string);
        URDPC_SYM(webkit_web_view_run_javascript);
#undef URDPC_SYM
        if (!ok) {
            std::fprintf(stderr, "urdpc: WebKitGTK lacks a function: no web dialogs\n");
            return nullptr;
        }
        if (!g.gtk_init_check(nullptr, nullptr))
            return nullptr;  // no display
        return &g;
    }();
    return loaded;
}

struct State
{
    const Gtk* g = nullptr;
    bool done = false;
    bool answered = false;
    std::string answer;
};

// "script-message-received::urdpc" (manager, WebKitJavascriptResult*, data)
void on_message(void*, void* result, gpointer data)
{
    auto* st = static_cast<State*>(data);
    if (st->done)
        return;
    void* v = st->g->webkit_javascript_result_get_js_value(result);
    if (!v || !st->g->jsc_value_is_string(v))
        return;
    char* s = st->g->jsc_value_to_string(v);
    st->answer = s ? s : "";
    st->g->g_free(s);
    st->answered = true;
    st->done = true;
}

// "delete-event" (window, event, data): closed without an answer
gboolean on_delete(void*, void*, gpointer data)
{
    static_cast<State*>(data)->done = true;
    return 1;  // the window is destroyed below, not by GTK
}

// the web view's "close" (view, data): the page called window.close()
void on_close(void*, gpointer data)
{
    static_cast<State*>(data)->done = true;
}

// the manager's window
struct AppState
{
    const Gtk* g = nullptr;
    WebApp* app = nullptr;
    void* web = nullptr;
    bool done = false;
    // until the page has loaded a script run in it may go to the empty page before it (lost):
    // the messages wait here
    bool loaded = false;
    std::vector<std::string> waiting;
};

void deliver(AppState* st, const std::vector<std::string>& out)
{
    if (!st->loaded) {
        st->waiting.insert(st->waiting.end(), out.begin(), out.end());
        return;
    }
    for (const auto& m : out) {
        // a JSON string literal of the message (json_quote: safe in a script)
        const std::string js = "window.urdpc_receive && urdpc_receive(" + json_quote(m) + ")";
        st->g->webkit_web_view_run_javascript(st->web, js.c_str(), nullptr, nullptr, nullptr);
    }
}

void on_app_message(void*, void* result, gpointer data)
{
    auto* st = static_cast<AppState*>(data);
    if (st->done)
        return;
    void* v = st->g->webkit_javascript_result_get_js_value(result);
    if (!v || !st->g->jsc_value_is_string(v))
        return;
    char* s = st->g->jsc_value_to_string(v);
    const std::string text = s ? s : "";
    st->g->g_free(s);
    std::vector<std::string> out;
    st->app->on_message(text, &out);
    deliver(st, out);
}

// the web view's "load-changed" (view, WebKitLoadEvent, data)
void on_app_load(void*, int event, gpointer data)
{
    auto* st = static_cast<AppState*>(data);
    if (event != 3 /* WEBKIT_LOAD_FINISHED */ || st->loaded)
        return;
    st->loaded = true;
    std::vector<std::string> out;
    out.swap(st->waiting);
    deliver(st, out);
}

gboolean on_app_tick(gpointer data)
{
    auto* st = static_cast<AppState*>(data);
    if (!st->done) {
        std::vector<std::string> out;
        st->app->on_tick(&out);
        deliver(st, out);
    }
    return 1;  // G_SOURCE_CONTINUE
}

gboolean on_app_delete(void*, void*, gpointer data)
{
    static_cast<AppState*>(data)->done = true;
    return 1;
}

void on_app_close(void*, gpointer data)
{
    static_cast<AppState*>(data)->done = true;
}

}  // namespace

bool web_dialogs_available() { return gtk() != nullptr; }

bool run_web_window(const WebDialog& d, WebApp& app, int min_width, int min_height)
{
    const Gtk* g = gtk();
    if (!g)
        return false;
    AppState st;
    st.g = g;
    st.app = &app;
    void* ucm = g->webkit_user_content_manager_new();
    g->g_signal_connect_data(ucm, "script-message-received::urdpc", reinterpret_cast<GCallback>(&on_app_message),
                             &st, nullptr, 0);
    g->webkit_user_content_manager_register_script_message_handler(ucm, "urdpc");
    void* bridge = g->webkit_user_script_new(
        "window.urdpc_post = s => window.webkit.messageHandlers.urdpc.postMessage(String(s));",
        1 /* WEBKIT_USER_CONTENT_INJECT_TOP_FRAME */, 0 /* WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START */, nullptr,
        nullptr);
    g->webkit_user_content_manager_add_script(ucm, bridge);
    g->webkit_user_script_unref(bridge);

    void* win = g->gtk_window_new(0 /* GTK_WINDOW_TOPLEVEL */);
    g->gtk_window_set_title(win, d.title.empty() ? "urdpc" : d.title.c_str());
    g->gtk_window_set_default_size(win, d.width, d.height);
    g->gtk_widget_set_size_request(win, min_width, min_height);
    g->gtk_window_set_position(win, 1 /* GTK_WIN_POS_CENTER */);
    g->g_signal_connect_data(win, "delete-event", reinterpret_cast<GCallback>(&on_app_delete), &st, nullptr, 0);
    void* web = g->webkit_web_view_new_with_user_content_manager(ucm);
    g->g_object_unref(ucm);
    st.web = web;
    g->g_signal_connect_data(web, "close", reinterpret_cast<GCallback>(&on_app_close), &st, nullptr, 0);
    g->g_signal_connect_data(web, "load-changed", reinterpret_cast<GCallback>(&on_app_load), &st, nullptr, 0);
    const GdkRGBA clear{0, 0, 0, 0};
    g->webkit_web_view_set_background_color(web, &clear);
    g->gtk_container_add(win, web);
    g->webkit_web_view_load_html(web, d.html.c_str(), nullptr);
    g->gtk_widget_show_all(win);
    g->gtk_window_present(win);
    g->gtk_widget_grab_focus(web);
    const unsigned timer = g->g_timeout_add(250, &on_app_tick, &st);
    while (!st.done)
        g->g_main_context_iteration(nullptr, 1);
    g->g_source_remove(timer);
    g->gtk_widget_destroy(win);
    while (g->g_main_context_iteration(nullptr, 0)) {
    }
    return true;
}

// X11 and Wayland let no process raise another's windows: the session
// raises its own (RaiseListener), on Wayland with an activation token of
// ours (the manager has the focus and the input that asked)
bool activate_process(int64_t pid)
{
    std::string token;
    using GetDefault = void* (*)();
    using GetName = const char* (*)(void*);
    using LaunchContext = void* (*)(void*);
    using NotifyId = char* (*)(void*, void*, void*);
    using Free = void (*)(void*);
    using AppInfo = void* (*)(const char*, const char*, int, void*);
    auto get_default = reinterpret_cast<GetDefault>(dlsym(RTLD_DEFAULT, "gdk_display_get_default"));
    auto get_name = reinterpret_cast<GetName>(dlsym(RTLD_DEFAULT, "gdk_display_get_name"));
    auto launch_context = reinterpret_cast<LaunchContext>(dlsym(RTLD_DEFAULT, "gdk_display_get_app_launch_context"));
    auto notify_id = reinterpret_cast<NotifyId>(dlsym(RTLD_DEFAULT, "g_app_launch_context_get_startup_notify_id"));
    auto unref = reinterpret_cast<Free>(dlsym(RTLD_DEFAULT, "g_object_unref"));
    auto free = reinterpret_cast<Free>(dlsym(RTLD_DEFAULT, "g_free"));
    auto app_info = reinterpret_cast<AppInfo>(dlsym(RTLD_DEFAULT, "g_app_info_create_from_commandline"));
    void* display = get_default ? get_default() : nullptr;
    const char* name = display && get_name ? get_name(display) : nullptr;
    // Wayland's display names are not X11's ":N" (X11's id wants an app's info)
    if (name && name[0] != ':' && launch_context && notify_id && unref && free && app_info) {
        // GIO wants an app's info (any: the token is for whatever the
        // session shows)
        void* info = app_info("urdpc", "urdpc", 0, nullptr);
        void* ctx = info ? launch_context(display) : nullptr;
        if (ctx) {
            if (char* id = notify_id(ctx, info, nullptr)) {
                token = id;
                free(id);
            }
            unref(ctx);
        }
        if (info)
            unref(info);
    }
    return request_raise(config_dir(), pid, token);
}

std::optional<std::string> run_web_dialog(const WebDialog& d)
{
    const Gtk* g = gtk();
    if (!g)
        return std::nullopt;
    State st;
    st.g = g;
    void* ucm = g->webkit_user_content_manager_new();
    g->g_signal_connect_data(ucm, "script-message-received::urdpc", reinterpret_cast<GCallback>(&on_message), &st,
                             nullptr, 0);
    g->webkit_user_content_manager_register_script_message_handler(ucm, "urdpc");
    // the page calls urdpc_answer(string) on every platform
    void* bridge = g->webkit_user_script_new(
        "window.urdpc_answer = s => window.webkit.messageHandlers.urdpc.postMessage(String(s));",
        1 /* WEBKIT_USER_CONTENT_INJECT_TOP_FRAME */, 0 /* WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START */, nullptr,
        nullptr);
    g->webkit_user_content_manager_add_script(ucm, bridge);
    g->webkit_user_script_unref(bridge);

    void* win = g->gtk_window_new(0 /* GTK_WINDOW_TOPLEVEL */);
    g->gtk_window_set_title(win, d.title.empty() ? "urdpc" : d.title.c_str());
    g->gtk_window_set_default_size(win, d.width, d.height);
    g->gtk_window_set_position(win, 1 /* GTK_WIN_POS_CENTER */);
    g->g_signal_connect_data(win, "delete-event", reinterpret_cast<GCallback>(&on_delete), &st, nullptr, 0);
    void* web = g->webkit_web_view_new_with_user_content_manager(ucm);
    g->g_object_unref(ucm);  // the view holds it
    g->g_signal_connect_data(web, "close", reinterpret_cast<GCallback>(&on_close), &st, nullptr, 0);
    // the page is transparent over the window's own background, as on macOS
    const GdkRGBA clear{0, 0, 0, 0};
    g->webkit_web_view_set_background_color(web, &clear);
    g->gtk_container_add(win, web);
    g->webkit_web_view_load_html(web, d.html.c_str(), nullptr);
    g->gtk_widget_show_all(win);
    g->gtk_window_present(win);
    g->gtk_widget_grab_focus(web);
    while (!st.done)
        g->g_main_context_iteration(nullptr, 1);
    g->gtk_widget_destroy(win);
    // let the window go before the caller goes on (SDL's window comes next)
    while (g->g_main_context_iteration(nullptr, 0)) {
    }
    if (!st.answered)
        return std::nullopt;
    return st.answer;
}

}  // namespace urdpc
