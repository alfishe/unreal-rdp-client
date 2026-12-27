// SPDX-License-Identifier: GPL-3.0-or-later
// The drawn windows without a web view (app/native_dialog.h), driven from
// a second thread by clicks and keys posted to them on what they
// describe: the login dialog answers as the login page does (non-ASCII
// text as UTF-8, Connect, Cancel, Enter, Escape, closed); the manager window
// shows the manager's state and sends its commands (add, change with the
// advanced settings kept, refused forms, connect, disconnect, an ended
// connection's error, duplicate, delete after a question, the views).
// Windows: urdpc.exe without arguments shows this manager, with no
// WebView2 browser process. Exits 77 where no window can be shown (a
// service session).
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <tlhelp32.h>
#else
#include <unistd.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>

#include "app/credentials.h"
#include "app/json.h"
#include "app/manager.h"
#include "app/session_phase.h"
#include "app/native_dialog.h"
#include "app/profiles.h"
#include "app/utf8_env.h"
#include "check.h"

using namespace urdpc;

namespace {

using Win = void*;  // an HWND, an NSWindow*

std::mutex mx;
std::condition_variable cv;
std::deque<Win> shown;

// the next dialog that came up
Win next_dialog()
{
    std::unique_lock lk(mx);
    if (!cv.wait_for(lk, std::chrono::seconds(10), [] { return !shown.empty(); }))
        return nullptr;
    const Win h = shown.front();
    shown.pop_front();
    return h;
}

void set_env(const char* name, const char* value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (*value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

int pid()
{
#if defined(_WIN32)
    return static_cast<int>(GetCurrentProcessId());
#else
    return static_cast<int>(getpid());
#endif
}

std::string utf8_path(const std::filesystem::path& p)
{
#if defined(_WIN32)
    return narrow(p.wstring());
#else
    return p.string();
#endif
}

bool wait_until(const std::function<bool()>& f)
{
    for (int i = 0; i < 500; i++) {
        if (f())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// What another program's window coming to the front leaves: the dialog's
// thread has no focus (elsewhere: nothing). On a machine running other tests
// it happens at any moment (the login's focus was not found, 2026-12).
void lose_focus([[maybe_unused]] Win d)
{
#if defined(_WIN32)
    const DWORD t = GetWindowThreadProcessId(static_cast<HWND>(d), nullptr);
    CHECK(AttachThreadInput(GetCurrentThreadId(), t, TRUE));
    SetFocus(nullptr);
    CHECK(GetFocus() == nullptr);
    AttachThreadInput(GetCurrentThreadId(), t, FALSE);
#endif
}

const char* const kUtf8 = "p\xc3\xa9\xe4\xb8\xad\xd0\xb6";

// ---- manager

class FakeLauncher : public SessionLauncher
{
public:
    std::mutex m;
    std::vector<std::vector<std::string>> starts;
    std::vector<int64_t> stops;
    std::vector<Ended> ending;
    int64_t next = 100;

    std::optional<int64_t> start(const std::vector<std::string>& args, const std::string&, std::string*) override
    {
        std::lock_guard lk(m);
        starts.push_back(args);
        return next++;
    }
    void stop(int64_t h) override
    {
        std::lock_guard lk(m);
        stops.push_back(h);
    }
    std::vector<Ended> reap() override
    {
        std::lock_guard lk(m);
        return std::exchange(ending, {});
    }
    void end(int64_t h, int code)
    {
        std::lock_guard lk(m);
        ending.push_back({h, code});
    }
};

class Window : public WebApp
{
public:
    explicit Window(Manager& m) : m_(m) {}
    void on_message(const std::string& text, std::vector<std::string>* out) override { m_.on_message(text, out); }
    void on_tick(std::vector<std::string>* out) override { m_.tick(out); }

private:
    Manager& m_;
};

// the manager's state as it shows it
Json state_of(Win d)
{
    auto j = parse_json(native_manager_describe(d));
    return j ? *j : Json::object();
}

// the settings sheet's or the login's values
const Json* edit_of(const Json& st)
{
    const Json* e = st.get("edit");
    return e ? e : st.get("login");
}

std::string edit_text(Win d, const char* key)
{
    const Json st = state_of(d);
    const Json* e = edit_of(st) ? edit_of(st)->get("edits") : nullptr;
    const Json* x = e ? e->get(key) : nullptr;
    return x ? x->str("text") : "<none>";
}

bool edit_enabled(Win d, const char* key)
{
    const Json st = state_of(d);
    const Json* e = edit_of(st) ? edit_of(st)->get("edits") : nullptr;
    const Json* x = e ? e->get(key) : nullptr;
    return x && x->flag("enabled", false);
}

void set_edit(Win d, const std::string& key, const std::string& v)
{
    const Json st = state_of(d);
    const Json* e = edit_of(st) ? edit_of(st)->get("edits") : nullptr;
    CHECK(e && e->get(key) != nullptr);
    native_test_set_text(d, key, v);
}

// where a thing can be clicked, its centre; false if it is not there
struct Point
{
    int x = 0, y = 0;
};

bool point_of(Win d, const std::string& name, Point& p, bool* is_enabled = nullptr)
{
    const Json st = state_of(d);
    if (const Json* ts = st.get("targets"))
        for (const auto& t : ts->items)
            if (t.str("name") == name) {
                const auto& r = t.get("rect")->items;
                p = {static_cast<int>((r[0].i + r[2].i) / 2), static_cast<int>((r[1].i + r[3].i) / 2)};
                if (is_enabled)
                    *is_enabled = t.flag("enabled", false);
                return true;
            }
    return false;
}

bool target_enabled(Win d, const std::string& name)
{
    Point p{};
    bool on = false;
    return point_of(d, name, p) && point_of(d, name, p, &on) && on;
}

// a click on our window (posted to it, not the system's input)
void press(Win d, const std::string& name, bool right = false)
{
    Point p{};
    CHECK(point_of(d, name, p));
    native_test_click(d, p.x, p.y, right);
}

// the pointer over a target (or a point), through the window's queue
void hover(Win d, const std::string& name)
{
    Point p{};
    CHECK(point_of(d, name, p));
    native_test_move(d, p.x, p.y);
}

// URDPC_TEST_SHOTS=dir: the window as drawn, dir/name.png, to look at
void shot(Win d, const char* name)
{
    const char* dir = std::getenv("URDPC_TEST_SHOTS");
    if (dir && *dir)
        CHECK(native_manager_snapshot(d, std::string(dir) + "/" + name + ".png"));
}

// a key to what has the keys
void key(Win d, Key k)
{
    native_test_key(d, k);
}

std::string str_of(Win d, const char* k)
{
    return state_of(d).str(k);
}

std::string item_field(Win d, size_t i, const char* k)
{
    const Json st = state_of(d);
    const Json* items = st.get("items");
    return items && i < items->items.size() ? items->items[i].str(k) : "<none>";
}

size_t item_count(Win d)
{
    const Json st = state_of(d);
    const Json* items = st.get("items");
    return items ? items->items.size() : 0;
}

std::string edit_field(Win d, const char* k)
{
    const Json st = state_of(d);
    return edit_of(st) ? edit_of(st)->str(k) : "<none>";
}

std::string select_of(Win d, const std::string& k)
{
    const Json st = state_of(d);
    const Json* s = edit_of(st) ? edit_of(st)->get("selects") : nullptr;
    return s ? s->str(k, "<none>") : "<none>";
}

bool check_of(Win d, const char* k)
{
    const Json st = state_of(d);
    const Json* s = edit_of(st) ? edit_of(st)->get("checks") : nullptr;
    return s && s->flag(k, false);
}

// an advanced setting and a value it takes, not its default maybe
std::pair<std::string, std::string> some_advanced()
{
    for (const auto& s : advanced_settings()) {
        switch (s.kind) {
        case AdvancedSetting::Kind::Choice:
            if (!s.choices.empty())
                return {s.key, s.choices.back().first};
            break;
        case AdvancedSetting::Kind::Number:
            return {s.key, std::to_string(s.min)};
        case AdvancedSetting::Kind::Switch:
            return {s.key, s.on_flag ? "on" : "off"};
        default:
            break;
        }
    }
    return {};
}

// The drawn manager, driven by posted clicks and keys on what it says it
// shows: the dark theme; the items; the context menu; the settings sheet
// (selects, the Advanced tab, a refused form, Tab, Escape); connect,
// disconnect, an ended connection's error; duplicate; delete after the
// question; the views.
void test_manager()
{
    const std::string dir = utf8_path(std::filesystem::temp_directory_path() / ("urdpc-native-" + std::to_string(pid())));
    std::filesystem::remove_all(std::filesystem::path(dir));
    std::filesystem::create_directories(std::filesystem::path(dir));
    const Manager::Paths paths{dir + "/profiles.json", dir + "/logins", dir + "/logs", ""};
    FakeLauncher fl;
    Manager m(paths, fl);
    // one there already, with an advanced setting
    const auto [adv_key, adv_value] = some_advanced();
    CHECK(!adv_key.empty());
    std::vector<std::string> out;
    m.on_message(R"({"cmd":"save","profile":{"id":"","host":"pre.example","user":"u0","advanced":{")" + adv_key +
                     R"(":")" + adv_value + R"("}}})",
                 &out);
    CHECK(!out.empty() && out[0].find("\"saved\"") != std::string::npos);

    std::atomic<int> step{0};  // the step reached, for a failure's report
    auto at = [&](int n) {
        step = n;
        std::printf("manager: step %d\n", n);
    };
    auto drive = [&](Win d) {
        // the items, the theme asked for, the totals
        at(1);
        CHECK(wait_until([&] { return item_count(d) == 1; }));
        CHECK(str_of(d, "theme") == "dark");
        CHECK(item_field(d, 0, "title") == "pre.example" && item_field(d, 0, "sub") == "u0 @ pre.example");
        CHECK(str_of(d, "count") == "1 connection");
        CHECK(target_enabled(d, "tool:add"));
        shot(d, "icons-dark");
        // the tooltips: the pages' title attributes, none over the empty area
        hover(d, "tool:add");
        CHECK(wait_until([&] { return str_of(d, "tooltip") == "New connection"; }));
        hover(d, "tool:list");
        CHECK(wait_until([&] { return str_of(d, "tooltip") == "List"; }));
        hover(d, "item:" + item_field(d, 0, "id"));
        CHECK(wait_until([&] { return str_of(d, "tooltip") == "u0 @ pre.example"; }));
        native_test_move(d, 300, 300);
        CHECK(wait_until([&] { return str_of(d, "tooltip").empty(); }));
        // the focus as the page's: a machine's menu takes it (WebKit on macOS
        // focuses no button on a click: the status keeps the machine there),
        // Escape gives it back, a press on the empty area blurs it
        const std::string status1 = "pre.example \xe2\x80\x94 u0 @ pre.example";
        press(d, "item:" + item_field(d, 0, "id"), true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
#ifdef __APPLE__
        CHECK(str_of(d, "status") == status1);
#else
        CHECK(str_of(d, "status").empty());
#endif
        key(d, Key::Escape);
        CHECK(wait_until([&] { return str_of(d, "menu").empty() && str_of(d, "status") == status1; }));
        native_test_click(d, 300, 300, false);
        CHECK(wait_until([&] { return str_of(d, "status").empty(); }));
        // Tab as the page's: the tools, every machine (one stop on macOS,
        // where WebKit's Tab skips buttons), WebKitGTK out of the page once
        {
            auto tab_to = [&](const std::string& want) {
                key(d, Key::Tab);
                return wait_until([&] {
                    const std::string f = str_of(d, "focus");
                    return (f == "items" ? "item:" + str_of(d, "focus_item") : f) == want;
                });
            };
            const std::string item0 = "item:" + item_field(d, 0, "id");
            CHECK(tab_to("tool:add") && tab_to("tool:icons") && tab_to("tool:list") && tab_to(item0));
#if defined(__APPLE__) || defined(_WIN32)
            CHECK(tab_to("tool:add"));
#else
            CHECK(tab_to("") && str_of(d, "status").empty() && tab_to("tool:add"));
#endif
            native_test_click(d, 300, 300, false);
            CHECK(wait_until([&] { return str_of(d, "focus").empty(); }));
#ifndef __APPLE__
            // a clicked button takes the focus (WebKitGTK, Blink): Tab goes on from it
            press(d, "tool:icons", false);
            CHECK(wait_until([&] { return str_of(d, "focus") == "tool:icons"; }));
            CHECK(tab_to("tool:list"));
            native_test_click(d, 300, 300, false);
            CHECK(wait_until([&] { return str_of(d, "focus").empty(); }));
#endif
        }
        press(d, "item:" + item_field(d, 0, "id"), true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
        key(d, Key::Escape);
        CHECK(wait_until([&] { return str_of(d, "menu").empty() && str_of(d, "status") == status1; }));
        native_test_click(d, 300, 300, true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "background"; }));
        CHECK(str_of(d, "status").empty());
        native_test_click(d, 310, 200, false);
        CHECK(wait_until([&] { return str_of(d, "menu").empty(); }));
        CHECK(str_of(d, "status").empty());
        const std::string first = item_field(d, 0, "id");

        // change it from its menu: user, size, certificate; the advanced setting kept
        at(2);
        press(d, "item:" + first, true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
        CHECK(!target_enabled(d, "menu:disconnect") && target_enabled(d, "menu:edit"));
        shot(d, "menu-dark");
        press(d, "menu:edit");
        CHECK(wait_until([&] { return str_of(d, "sheet") == "edit"; }));
        CHECK(edit_field(d, "title") == "Settings of pre.example");
        CHECK(edit_text(d, "host") == "pre.example" && edit_text(d, "port").empty() &&
              edit_text(d, "user") == "u0");
        CHECK(!edit_enabled(d, "width") && str_of(d, "focus") == "edit:host");
#if !defined(__APPLE__) && !defined(_WIN32)
        // the page's focus(): the caret in it, nothing selected (by Tab: all)
        CHECK(wait_until([&] { return native_test_focus(d) == "host"; }) && !native_test_selected(d, "host"));
#endif
        CHECK(state_of(d).get("edit")->flag("forget_row", true) == false);
        set_edit(d, "user", "alice");
        shot(d, "edit-dark");
        press(d, "select:size");
        CHECK(wait_until([&] { return str_of(d, "dropdown") == "size"; }));
        shot(d, "dropdown-dark");
        press(d, "drop:1");
        CHECK(wait_until([&] { return select_of(d, "size") == "custom" && edit_enabled(d, "width"); }));
        set_edit(d, "width", "800");
        set_edit(d, "height", "600");
        press(d, "select:cert");
        CHECK(wait_until([&] { return str_of(d, "dropdown") == "cert"; }));
        press(d, "drop:2");
        CHECK(wait_until([&] { return select_of(d, "cert") == "trust"; }));
        press(d, "tab:advanced");
        CHECK(wait_until([&] { return edit_field(d, "tab") == "advanced"; }));
        CHECK(state_of(d).get("edit")->num("advanced_count").value_or(0) == 1);
#if !defined(__APPLE__) && !defined(_WIN32)
        // the wheel over a field scrolls the sheet, as the page's
        CHECK(state_of(d).get("edit")->num("scroll").value_or(-1) == 0);
        native_test_wheel(d, "a:refresh", 2);
        CHECK(wait_until([&] { return state_of(d).get("edit")->num("scroll").value_or(0) > 0; }));
        native_test_wheel(d, "a:refresh", -2);
        CHECK(wait_until([&] { return state_of(d).get("edit")->num("scroll").value_or(-1) == 0; }));
#endif
        shot(d, "advanced-dark");
        press(d, "btn:save");
        CHECK(wait_until([&] { return str_of(d, "sheet").empty(); }));
        CHECK(wait_until([&] { return item_field(d, 0, "sub") == "alice @ pre.example"; }));

        // a new one: refused without a computer, then a bad port, the sheet stays
        // with why; Tab and Escape from a text field; then saved
        at(3);
        press(d, "tool:add");
        CHECK(wait_until([&] { return str_of(d, "sheet") == "edit"; }));
        CHECK(edit_field(d, "title") == "New connection");
        CHECK(edit_text(d, "host").empty() && edit_text(d, "port").empty());
        CHECK(check_of(d, "audio") && check_of(d, "resize") && check_of(d, "clipboard") && !check_of(d, "fullscreen"));
        press(d, "btn:save");
        CHECK(wait_until([&] { return edit_field(d, "error") == "Enter the computer to connect to."; }));
        set_edit(d, "host", "srv1");
        set_edit(d, "port", "70000");
        press(d, "btn:save");
        CHECK(wait_until([&] { return edit_field(d, "error") == "The port is a number from 1 to 65535."; }));
        shot(d, "error-dark");
        CHECK(str_of(d, "sheet") == "edit");
        set_edit(d, "port", "3390");
        // the window's own check (the manager's text differs)
        press(d, "select:size");
        CHECK(wait_until([&] { return str_of(d, "dropdown") == "size"; }));
        press(d, "drop:1");
        CHECK(wait_until([&] { return select_of(d, "size") == "custom"; }));
        set_edit(d, "width", "50");
        press(d, "btn:save");
        CHECK(wait_until([&] { return edit_field(d, "error") == "The window size is 100 to 16384 each way."; }));
        press(d, "select:size");
        CHECK(wait_until([&] { return str_of(d, "dropdown") == "size"; }));
        press(d, "drop:0");
        CHECK(wait_until([&] { return select_of(d, "size") == "default" && !edit_enabled(d, "width"); }));
        set_edit(d, "password", kUtf8);
        press(d, "check:fullscreen");
        CHECK(wait_until([&] { return check_of(d, "fullscreen"); }));
        press(d, "check:fullscreen");
        CHECK(wait_until([&] { return !check_of(d, "fullscreen"); }));
        press(d, "btn:save");
        CHECK(wait_until([&] { return str_of(d, "sheet").empty(); }));
        CHECK(wait_until([&] { return item_count(d) == 2; }));
        CHECK(item_field(d, 1, "title") == "srv1" && item_field(d, 1, "sub") == "srv1:3390");
        press(d, "tool:add");
        CHECK(wait_until([&] { return str_of(d, "focus") == "edit:host"; }));
        set_edit(d, "port", "3391");
        key(d, Key::Tab);
        CHECK(wait_until([&] { return str_of(d, "focus") == "edit:port"; }));
#if !defined(__APPLE__) && !defined(_WIN32)
        // by Tab all of it selected; left for the next, none shown (GtkEntry
        // would keep showing it)
        CHECK(native_test_selected(d, "port"));
        // on through the empty ones to the size's select, off the fields
        for (const char* f : {"edit:name", "edit:user", "edit:domain", "edit:password", "select:size"}) {
            key(d, Key::Tab);
            CHECK(wait_until([&] { return str_of(d, "focus") == f; }));
        }
        CHECK(!native_test_selected(d, "port"));
#endif
        key(d, Key::Escape);
        CHECK(wait_until([&] { return str_of(d, "sheet").empty(); }));
        CHECK(item_count(d) == 2);

        // connect by a click, disconnect from the menu; it ends; one that fails
        at(4);
        const std::string second = item_field(d, 1, "id");
        press(d, "item:" + second);
        // connecting until the session says the desktop shows (app/session_phase.h)
        CHECK(wait_until([&] { return item_field(d, 1, "state") == "Connecting\xe2\x80\xa6"; }));
        CHECK(str_of(d, "count") == "2 connections");
        const std::string phase_file = phase_file_for_log(dir + "/logs/" + second + ".log");
        std::filesystem::create_directories(dir + "/logs");
        std::ofstream(phase_file) << "certificate\n";
        CHECK(wait_until([&] { return item_field(d, 1, "state") == "Waiting: the server's certificate changed"; }));
        std::ofstream(phase_file) << "connected\n";
        CHECK(wait_until([&] { return item_field(d, 1, "state") == "Connected"; }));
        CHECK(str_of(d, "count") == "2 connections, 1 connected");
        shot(d, "connected-dark");
        press(d, "item:" + second, true);
        CHECK(wait_until([&] { return target_enabled(d, "menu:disconnect"); }));
        press(d, "menu:disconnect");
        CHECK(wait_until([&] {
            std::lock_guard lk(fl.m);
            return fl.stops.size() == 1;
        }));
        fl.end(100, 0);
        CHECK(wait_until([&] { return item_field(d, 1, "state").empty(); }));
        press(d, "item:" + second);
        CHECK(wait_until([&] { return item_field(d, 1, "state") == "Connecting\xe2\x80\xa6"; }));
        fl.end(101, 1);
        CHECK(wait_until([&] { return item_field(d, 1, "state").find("error (1)") != std::string::npos; }));

        // duplicate; delete after the question (Cancel, then Delete)
        at(5);
        press(d, "item:" + second, true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
        press(d, "menu:duplicate");
        CHECK(wait_until([&] { return item_count(d) == 3; }));
        const std::string third = item_field(d, 2, "id");
        press(d, "item:" + third, true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
        press(d, "menu:delete");
        CHECK(wait_until([&] { return str_of(d, "sheet") == "delete"; }));
        CHECK(str_of(d, "delete_text").find("is removed from the list") != std::string::npos);
        shot(d, "delete-dark");
        press(d, "btn:del-cancel");
        CHECK(wait_until([&] { return str_of(d, "sheet").empty(); }));
        CHECK(item_count(d) == 3);
        key(d, Key::Delete);  // the focused one: the last right-clicked
        CHECK(wait_until([&] { return str_of(d, "sheet") == "delete"; }));
        press(d, "btn:del-ok");
        CHECK(wait_until([&] { return item_count(d) == 2; }));

        // the views: the tool, the background's menu
        at(6);
        press(d, "tool:list");
        CHECK(wait_until([&] { return str_of(d, "view") == "list"; }));
        shot(d, "list-dark");
        press(d, "main", true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "background"; }));
        press(d, "menu:icons");
        CHECK(wait_until([&] { return str_of(d, "view") == "icons"; }));

        // the system's theme changes: light, at once
        at(7);
        set_env("URDPC_AB_THEME", "light");
        native_test_theme_changed(d);
        CHECK(wait_until([&] { return str_of(d, "theme") == "light"; }));
        shot(d, "icons-light");
        press(d, "item:" + first, true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
        shot(d, "menu-light");
        key(d, Key::Escape);
        CHECK(wait_until([&] { return str_of(d, "menu").empty(); }));
        press(d, "tool:list");
        CHECK(wait_until([&] { return str_of(d, "view") == "list"; }));
        shot(d, "list-light");
        press(d, "item:" + first, true);
        CHECK(wait_until([&] { return str_of(d, "menu") == "item"; }));
        press(d, "menu:edit");
        CHECK(wait_until([&] { return str_of(d, "sheet") == "edit"; }));
        shot(d, "edit-light");
        press(d, "tab:advanced");
        CHECK(wait_until([&] { return edit_field(d, "tab") == "advanced"; }));
        shot(d, "advanced-light");
        key(d, Key::Escape);
        CHECK(wait_until([&] { return str_of(d, "sheet").empty(); }));
        at(8);
    };
    std::thread t([&] {
        const Win d = next_dialog();
        if (!d)
            return;
        drive(d);
        native_test_close(d);  // done or failed
    });
    set_env("URDPC_AB_THEME", "dark");
    Window w(m);
    const bool ran = run_native_manager("Remote desktops", w);
    set_env("URDPC_AB_THEME", "");
    t.join();
    CHECK(ran);
    std::printf("manager: up to step %d\n", step.load());
    CHECK(step == 8);

    const auto list = load_profiles(paths.profiles, nullptr);
    CHECK(list && list->profiles.size() == 2);
    if (list && list->profiles.size() == 2) {
        const Profile& a = list->profiles[0];
        CHECK(a.user == "alice" && a.width == 800 && a.height == 600 && a.trust_any_cert == true);
        CHECK(a.advanced.count(adv_key) && a.advanced.at(adv_key) == adv_value);  // kept
        const Profile& b = list->profiles[1];
        CHECK(b.host == "srv1" && b.port == 3390 && b.audio && b.remote_resize && !b.fullscreen && !b.trust_any_cert);
    }
    const auto login = CredentialStore(paths.logins).find("srv1", 3390);
    CHECK(login && login->password == kUtf8);
    std::lock_guard lk(fl.m);
    CHECK(fl.starts.size() == 2);
    bool host_given = false;
    for (const auto& s : fl.starts.empty() ? std::vector<std::string>{} : fl.starts[0])
        host_given |= s.find("srv1") != std::string::npos;
    CHECK(host_given);
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(dir), ec);
}

// The drawn login dialog: the page's initial values, the focus, the
// answer as the page's (non-ASCII as UTF-8; Connect, Cancel, Enter,
// Escape); closed: no answer
void test_login()
{
    FlatJson init;
    init.strings = {{"server", "srv.example:3390"}, {"error", "The server refused it."}, {"user", "bob"}};
    init.flags["remember"] = false;
    std::string server, error, theme;
    std::string user;
    bool remember_shown = true, focus_password = false, focus_back = false, clicked_user = false;
    std::thread t([&] {
        const Win d = next_dialog();
        if (!d)
            return;
        CHECK(wait_until([&] { return str_of(d, "mode") == "login"; }));
        const Json st = state_of(d);
        theme = st.str("theme");
        server = edit_of(st) ? edit_of(st)->str("server") : "";
        error = edit_of(st) ? edit_of(st)->str("error") : "";
        user = edit_text(d, "user");
        remember_shown = check_of(d, "remember");
        focus_password = str_of(d, "focus") == "edit:password" && native_test_focus(d) == "password";
        lose_focus(d);
        focus_back = native_test_focus(d) == "password";
        shot(d, "login-dark");
        // a click into the user name: the keys and the dialog's focus go there
        press(d, "edit:user");
        clicked_user = wait_until([&] { return native_test_focus(d) == "user" && str_of(d, "focus") == "edit:user"; });
        set_edit(d, "password", kUtf8);
        press(d, "check:remember");
        CHECK(wait_until([&] { return check_of(d, "remember"); }));
        press(d, "btn:connect");
    });
    set_env("URDPC_AB_THEME", "dark");
    auto a = run_native_login(init);
    set_env("URDPC_AB_THEME", "");
    t.join();
    CHECK(theme == "dark");
    CHECK(server == "srv.example:3390" && error == "The server refused it." && user == "bob");
    CHECK(!remember_shown);
    CHECK(focus_password);
    CHECK(focus_back);
    CHECK(clicked_user);
    CHECK(a && a->strings["action"] == "connect" && a->strings["user"] == "bob" && a->strings["password"] == kUtf8 &&
          a->flags["remember"]);

    // nothing given: remember ticked, the user name first; Cancel answers "cancel"
    bool remember_default = false, focus_user = false, tab_round = true;
    t = std::thread([&] {
        const Win d = next_dialog();
        if (!d)
            return;
        CHECK(wait_until([&] { return str_of(d, "mode") == "login"; }));
        remember_default = check_of(d, "remember");
        focus_user = str_of(d, "focus") == "edit:user" && native_test_focus(d) == "user";
        set_env("URDPC_AB_THEME", "light");
        native_test_theme_changed(d);
        shot(d, "login-light");
        // Tab round: WebKitGTK leaves the page once after the last button
        for (const char* want : {"edit:password", "check:remember", "btn:login-cancel", "btn:connect",
#if !defined(__APPLE__) && !defined(_WIN32)
                                 "",
#endif
                                 "edit:user"}) {
            key(d, Key::Tab);
            tab_round = tab_round && wait_until([&] { return str_of(d, "focus") == want; });
        }
        set_edit(d, "user", kUtf8);
        press(d, "btn:login-cancel");
    });
    a = run_native_login({});
    set_env("URDPC_AB_THEME", "");
    t.join();
    CHECK(remember_default && focus_user && tab_round);
    CHECK(a && a->strings["action"] == "cancel" && a->strings["user"] == kUtf8);

    // Enter in the password: connect; Escape: cancel
    for (const Key k : {Key::Enter, Key::Escape}) {
        init.strings = {{"user", "u"}};
        t = std::thread([&] {
            const Win d = next_dialog();
            if (!d)
                return;
            CHECK(wait_until([&] { return native_test_focus(d) == "password"; }));
            set_edit(d, "password", "pw");
            key(d, k);
        });
        a = run_native_login(init);
        t.join();
        CHECK(a && a->strings["action"] == (k == Key::Enter ? "connect" : "cancel") && a->strings["password"] == "pw");
    }

    // closed: no answer
    t = std::thread([&] {
        if (const Win d = next_dialog())
            native_test_close(d);
    });
    a = run_native_login({});
    t.join();
    CHECK(!a);
}

#if defined(_WIN32)
// urdpc.exe without arguments: the drawn manager window; WebView2 not
// started (its browser processes would live as long as the window)
void test_urdpc_manager()
{
    const std::wstring dir = std::filesystem::temp_directory_path().wstring() + L"urdpc-native-exe-" +
                             std::to_wstring(GetCurrentProcessId());
    std::filesystem::create_directories(std::filesystem::path(dir));
    _wputenv_s(L"URDPC_CONFIG_DIR", dir.c_str());  // not the user's connections
    std::wstring cmd = L"\"" + widen(URDPC_EXE) + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    CHECK(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi));
    _wputenv_s(L"URDPC_CONFIG_DIR", L"");
    if (!pi.hProcess)
        return;
    struct Find
    {
        DWORD pid;
        HWND found = nullptr;
    } f{pi.dwProcessId};
    auto find = [&] {
        EnumWindows(
            [](HWND w, LPARAM lp) -> BOOL {
                auto* f = reinterpret_cast<Find*>(lp);
                DWORD owner = 0;
                GetWindowThreadProcessId(w, &owner);
                wchar_t cls[64] = {}, title[64] = {};
                GetClassNameW(w, cls, 64);
                GetWindowTextW(w, title, 64);
                if (owner == f->pid && std::wstring(cls) == kNativeManagerClass &&
                    std::wstring(title) == L"Remote desktops")
                    f->found = w;
                return f->found == nullptr;
            },
            reinterpret_cast<LPARAM>(&f));
        return f.found != nullptr;
    };
    CHECK(wait_until(find));
    std::this_thread::sleep_for(std::chrono::seconds(2));  // a web view would be starting by now
    int webview = 0;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{sizeof e};
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        webview += e.th32ParentProcessID == pi.dwProcessId && _wcsicmp(e.szExeFile, L"msedgewebview2.exe") == 0;
    CloseHandle(snap);
    std::printf("urdpc.exe: manager window %s, %d WebView2 process(es)\n", f.found ? "up" : "missing", webview);
    CHECK(webview == 0);
    if (f.found)
        PostMessageW(f.found, WM_CLOSE, 0, 0);
    if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0)
        TerminateProcess(pi.hProcess, 1);  // ours, started above
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CHECK(code == 0);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(dir), ec);
}
#endif

}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // all of it, if it is stopped
    use_utf8_file_names();
    if (!native_dialogs_available()) {
        std::printf("no windows can be shown here: skipped\n");
        return 77;
    }
    set_native_dialog_hook([](void* h) {
        std::lock_guard lk(mx);
        shown.push_back(h);
        cv.notify_all();
    });
    test_login();
    test_manager();
#if defined(_WIN32)
    test_urdpc_manager();
#endif
    return test::result();
}
