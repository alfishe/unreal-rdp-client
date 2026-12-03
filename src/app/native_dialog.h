// SPDX-License-Identifier: GPL-3.0-or-later
// The client's windows without a web view (Windows, macOS), drawn as its
// pages look (light and dark, any scale; app/drawn_ui.h). They speak the
// pages' languages: the login dialog answers as ui/login.html does, the
// manager window sends and takes the messages of ui/manager.html
// (app/manager.h), so the logic behind them is the same.
#pragma once

#include <functional>
#include <optional>
#include <string>

#include "app/drawn_ui.h"
#include "app/flat_json.h"
#include "app/web_dialog.h"

namespace urdpc {

// Windows can be shown (Windows: not a service's window station; macOS: a
// window server session) and the A/B switch URDPC_NO_NATIVE_DIALOGS is not
// set (then the terminal asks)
bool native_dialogs_available();

// The login dialog with the login page's initial values (server, error,
// user, remember); its answer {action: "connect" | "cancel", user,
// password, remember}, nullopt when the window was closed. Main thread.
std::optional<FlatJson> run_native_login(const FlatJson& init);

// The connection manager's window until it is closed; app gets the page's
// messages. false if it could not be shown. Main thread.
bool run_native_manager(const std::string& title, WebApp& app);

// Windows: the windows' class
inline constexpr wchar_t kNativeManagerClass[] = L"urdpc.manager";

// ---- tests, from another thread than the window's (an HWND, an NSWindow*)

// Called with each window once it is up, on its thread
void set_native_dialog_hook(std::function<void(void* window)> hook);
// (the windows call it)
void native_dialog_shown(void* window);

// A window's state as JSON (mode "login" or "manager"): what it shows
// (theme, view, items, status, the open menu or form, its values) and the
// rectangles of what can be clicked, by name, in the content's pixels.
std::string native_manager_describe(void* window);
// A window as it is drawn, into a PNG file; false if not
bool native_manager_snapshot(void* window, const std::string& png);
// A click at a point in the content's pixels, through the window's own
// event queue (not the system's input)
void native_test_click(void* window, int x, int y, bool right);
// The pointer moved to a point in the content's pixels, the same way
void native_test_move(void* window, int x, int y);
// GTK: wheel clicks (down > 0) over a text field, as the field gets them
void native_test_wheel(void* window, const std::string& edit_key, int clicks);
// GTK: a text field shows a selection
bool native_test_selected(void* window, const std::string& edit_key);
// A key to what has the keys (a text field or the window), the same way
void native_test_key(void* window, Key k);
// A text field's text, by key
void native_test_set_text(void* window, const std::string& key, const std::string& text);
// The text field that has the keys, by key; "" if none of them
std::string native_test_focus(void* window);
// As the window's close button
void native_test_close(void* window);
// The system's theme changed (URDPC_AB_THEME set before)
void native_test_theme_changed(void* window);

}  // namespace urdpc
