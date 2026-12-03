// SPDX-License-Identifier: GPL-3.0-or-later
// Dialogs of the client are HTML pages shown in a web view: WebKitGTK on
// Linux, if installed (Windows and macOS draw them natively,
// app/native_dialog.h; WebView2 stays as an alternative on Windows). The
// page answers once by calling urdpc_answer(STRING); the dialog closes. Closing the window (or window.close()) is no answer.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/flat_json.h"

namespace urdpc {

struct WebDialog
{
    std::string title;
    std::string html;  // the whole page
    int width = 380;   // points
    int height = 320;
};

// Shows the page, blocks until it answers or the window is closed
// (nullopt), also nullopt where no web view is available. Main thread, after
// SDL_Init.
std::optional<std::string> run_web_dialog(const WebDialog& d);
bool web_dialogs_available();

// A window with a page that lives until it is closed, with messages both
// ways: the page calls urdpc_post(STRING), the host's answers arrive in the
// page's urdpc_receive(STRING).
class WebApp
{
public:
    virtual ~WebApp() = default;
    virtual void on_message(const std::string& text, std::vector<std::string>* out) = 0;
    // a few times a second
    virtual void on_tick(std::vector<std::string>* out) = 0;
};

// Runs the window until it is closed; false where no web view is available.
// The window is resizable, at least min_width x min_height. Main thread.
bool run_web_window(const WebDialog& d, WebApp& app, int min_width, int min_height);
// Brings the windows of another process of ours to the front; false where
// the platform cannot
bool activate_process(int64_t pid);

// The login page with its initial values (server, error, user, remember).
std::string login_page(const FlatJson& init);
// The connection manager (src/app/manager.h)
std::string manager_page();

}  // namespace urdpc
