// SPDX-License-Identifier: GPL-3.0-or-later
// Web dialogs in WebKitGTK (app/web_dialog_gtk.cpp), under xvfb-run: a
// page's answer through urdpc_answer(), the login page filled in and sent
// (as a user would, by its form), Cancel, and window.close() as no answer;
// the manager's window (run_web_window): messages both ways, the tick, the
// manager page's first request, closed by the page.
// Exits 77 (skipped) where WebKitGTK is not installed.
#include <cstdio>
#include <string>
#include <vector>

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
    if (!web_dialogs_available()) {
        std::printf("no WebKitGTK (or no display): skipped\n");
        return 77;
    }
    // a plain page answering at once
    auto a = run_web_dialog({"test", "<html><body><script>urdpc_answer('hello ' + 42)</script></body></html>"});
    CHECK(a && *a == "hello 42");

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
    return test::result();
}
