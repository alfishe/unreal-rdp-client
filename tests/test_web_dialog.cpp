// SPDX-License-Identifier: GPL-3.0-or-later
// Web dialogs in WebKitGTK (app/web_dialog_gtk.cpp, under xvfb-run) or
// WebView2 (app/web_dialog_win.cpp): a
// page's answer through urdpc_answer(), the login page filled in and sent
// (as a user would, by its form), Cancel, and window.close() as no answer;
// the manager's window (run_web_window): messages both ways, the tick, the
// manager page's first request, closed by the page. WebView2: nothing of
// it in the process before the first dialog, its browser processes gone
// after the last one.
// Exits 77 (skipped) where the web view (WebKitGTK, WebView2's runtime) is
// not installed.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <tlhelp32.h>

#include <chrono>
#include <thread>
#endif

#include "app/flat_json.h"
#include "app/web_dialog.h"
#include "check.h"

using namespace urdpc;

namespace {

// the login page with a script that acts as the user once it has loaded
std::string login_with(const std::string& script)
{
    FlatJson init;
    init.strings["server"] = "host.example:3389";
    init.strings["user"] = "alice";
    std::string page = login_page(init);
    const auto end = page.rfind("</body>");
    page.insert(end == std::string::npos ? page.size() : end,
                "<script>window.addEventListener('load', () => setTimeout(() => {" + script + "}, 50));</script>");
    return page;
}

#if defined(_WIN32)
// WebView2's browser processes of ours (the children; their own children
// follow them)
int webview_children()
{
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return -1;
    PROCESSENTRY32W e{sizeof e};
    int n = 0;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        n += e.th32ParentProcessID == GetCurrentProcessId() && _wcsicmp(e.szExeFile, L"msedgewebview2.exe") == 0;
    CloseHandle(snap);
    return n;
}

bool webview_loaded()
{
    return GetModuleHandleW(L"WebView2Loader.dll") || GetModuleHandleW(L"EmbeddedBrowserWebView.dll");
}

// the browser processes end once the dialog is let go
void check_let_go(const char* after)
{
    int n = -1;
    for (int i = 0; i < 150 && (n = webview_children()) != 0; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::printf("after %s: %d browser process(es) left\n", after, n);
    CHECK(n == 0);
}

int children_seen = 0;  // the most seen while a window was up
#endif

// echoes each message back; one tick message, then counts no more
class Echo : public WebApp
{
public:
    std::vector<std::string> got;
    int ticks = 0;
    void on_message(const std::string& text, std::vector<std::string>* out) override
    {
        got.push_back(text);
        if (text == "ping")
            out->push_back("pong \"quoted\" </script>");
    }
    void on_tick(std::vector<std::string>* out) override
    {
#if defined(_WIN32)
        children_seen = std::max(children_seen, webview_children());
#endif
        if (ticks++ == 0)
            out->push_back("tick");
    }
};

// one message on the first tick, whether the page has loaded or not
class Early : public WebApp
{
public:
    std::vector<std::string> got;
    int ticks = 0;
    void on_message(const std::string& text, std::vector<std::string>*) override { got.push_back(text); }
    void on_tick(std::vector<std::string>* out) override
    {
        if (ticks++ == 0)
            out->push_back("early");
    }
};

}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // what ran, also when it hangs
    if (!web_dialogs_available()) {
        std::printf("no web view (or no display): skipped\n");
        return 77;
    }
#if defined(_WIN32)
    // a profile of its own: the user's may be in use on their desktop
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    _wputenv_s(L"URDPC_WEBVIEW2_DIR", (std::wstring(tmp) + L"urdpc-webview2-test").c_str());
    // asked whether there is one: nothing loaded, nothing started
    CHECK(!webview_loaded() && webview_children() == 0);
#endif
    // a plain page answering at once
    auto a = run_web_dialog({"test", "<html><body><script>urdpc_answer('hello ' + 42)</script></body></html>"});
    CHECK(a && *a == "hello 42");
    std::printf("answered at once\n");
#if defined(_WIN32)
    check_let_go("a dialog");
#endif

    // the login page: the initial values shown, the form sent
    auto b = run_web_dialog({"urdpc", login_with("document.getElementById('password').value = 's3cret';"
                                                 "document.getElementById('remember').checked = true;"
                                                 "document.getElementById('f').requestSubmit();"),
                             420, 280});
    CHECK(b.has_value());
    if (b) {
        std::printf("login answer: %s\n", b->c_str());
        auto j = parse_flat_json(*b);
        CHECK(j && j->strings["action"] == "connect" && j->strings["user"] == "alice" &&
              j->strings["password"] == "s3cret" && j->flags["remember"]);
    }
    auto c = run_web_dialog({"urdpc", login_with("document.getElementById('cancel').click();"), 420, 280});
    const auto cj = c ? parse_flat_json(*c) : std::nullopt;
    CHECK(cj && cj->strings.at("action") == "cancel");

    // closed by the page: no answer
    auto d = run_web_dialog({"test", "<html><body><script>window.close()</script></body></html>"});
    CHECK(!d);
    std::printf("closed by the page\n");

    // the manager's window: the page posts, gets the echo and the tick, closes
    {
        Echo app;
        const bool ran = run_web_window(
            {"test",
             "<html><body><script>"
             "let n = 0;"
             "window.urdpc_receive = m => { urdpc_post('got ' + m); if (++n == 2) window.close(); };"
             "urdpc_post('ping');"
             "</script></body></html>"},
            app, 200, 150);
        CHECK(ran);
        CHECK(app.got.size() == 3);
        if (app.got.size() == 3) {
            CHECK(app.got[0] == "ping");
            // the two in either order: the tick may come first
            const bool x = app.got[1] == "got pong \"quoted\" </script>" && app.got[2] == "got tick";
            const bool y = app.got[2] == "got pong \"quoted\" </script>" && app.got[1] == "got tick";
            CHECK(x || y);
        }
        CHECK(app.ticks > 0);
    }
#if defined(_WIN32)
    CHECK(children_seen > 0);  // the probe sees them while a window is up
    check_let_go("a window");
#endif
    // a message sent before the page has loaded waits for it: the page is busy for 700 ms (the
    // first tick comes at 250 ms) and takes messages from its load event on; it was run into
    // the loading page and lost (the page then never closed: the test hung now and then)
    {
        Early app;
        const bool ran = run_web_window(
            {"test",
             "<html><body><script>"
             "const t0 = Date.now(); while (Date.now() - t0 < 700) {}"
             "window.addEventListener('load', () => {"
             "  window.urdpc_receive = m => { urdpc_post('got ' + m); window.close(); };"
             "});"
             "setTimeout(() => window.close(), 4000);"  // not to hang without it
             "</script></body></html>"},
            app, 200, 150);
        CHECK(ran);
        CHECK(app.got.size() == 1 && app.got[0] == "got early");
    }
    // ... and not before: a page that takes messages from the start says whether it had loaded
    {
        Early app;
        const bool ran = run_web_window(
            {"test",
             "<html><body><script>"
             "let loaded = false;"
             "window.urdpc_receive = m => { urdpc_post((loaded ? 'after ' : 'before ') + m); window.close(); };"
             "const t0 = Date.now(); while (Date.now() - t0 < 700) {}"
             "window.addEventListener('load', () => { loaded = true; });"
             "setTimeout(() => window.close(), 4000);"
             "</script></body></html>"},
            app, 200, 150);
        CHECK(ran);
        for (const auto& m : app.got)
            std::printf("early page posted: %s\n", m.c_str());
        CHECK(app.got.size() == 1 && app.got[0] == "after early");
    }
    // the manager page loads and asks for its state
    {
        Echo app;
        std::string page = manager_page();
        const auto end = page.rfind("</body>");
        page.insert(end == std::string::npos ? page.size() : end,
                    "<script>window.addEventListener('load', () => setTimeout(() => window.close(), 300));</script>");
        CHECK(run_web_window({"Remote desktops", page, 620, 560}, app, 360, 300));
        CHECK(!app.got.empty());
        for (const auto& m : app.got)
            std::printf("manager page posted: %s\n", m.c_str());
    }
#if defined(_WIN32)
    check_let_go("the last window");
#endif
    return test::result();
}
