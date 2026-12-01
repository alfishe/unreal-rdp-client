// SPDX-License-Identifier: GPL-3.0-or-later
// The system clipboard through SDL's (app/system_clipboard_sdl.cpp).
//
// Without arguments, on SDL's "dummy" video (SDL's own clipboard, every
// platform): the server's clipboard offered and pasted here (through the
// callback SDL calls), our own offers not taken for changes, another
// application's clipboard read (text in any of its names, HTML in UTF-16,
// images turned into PNG, files from a URI list), reads from another thread
// done on the main one, the offer let go when the clipboard object goes.
//
// With --x11 (ctest runs it under xvfb-run where xvfb-run and xclip are):
// against xclip, another application on a real X11 display, both ways.
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/system_clipboard.h"
#include "check.h"
#include "proto/clip_formats.h"

using namespace urdpc;

namespace {

struct FakeServer : ClipProvider
{
    std::string text = "from the server: \xc3\xa9t\xc3\xa9";
    std::vector<std::string> files = {"/srv/a b.txt", "/srv/dir"};
    int fetches = 0, file_fetches = 0;
    std::optional<ClipData> fetch(ClipKind kind) override
    {
        fetches++;
        ClipData d;
        d.kind = kind;
        if (kind == ClipKind::Text)
            d.text = text;
        else if (kind == ClipKind::Html)
            d.text = "<b>bold</b>";
        else if (kind == ClipKind::Rtf)
            d.bytes = {'{', '\\', 'r', 't', 'f', '1', '}'};
        else if (kind == ClipKind::Image)
            d.bytes = clip_png_encode(ClipImage{1, 1, {255, 0, 0, 255}});
        else
            return std::nullopt;
        return d;
    }
    std::optional<std::vector<std::string>> fetch_files() override
    {
        file_fetches++;
        return files;
    }
};

bool has_kind(const std::vector<ClipKind>& k, ClipKind x)
{
    return std::find(k.begin(), k.end(), x) != k.end();
}

std::string sdl_get(const char* mime)
{
    size_t n = 0;
    void* d = SDL_GetClipboardData(mime, &n);
    std::string s = d ? std::string(static_cast<char*>(d), n) : std::string();
    SDL_free(d);
    return s;
}

// "another application": data under MIME types of its choosing
struct OtherApp
{
    std::vector<std::pair<std::string, std::string>> data;
    void copy()
    {
        std::vector<const char*> mimes;
        for (auto& d : data)
            mimes.push_back(d.first.c_str());
        SDL_SetClipboardData(
            [](void* u, const char* mime, size_t* size) -> const void* {
                for (auto& d : static_cast<OtherApp*>(u)->data)
                    if (mime && d.first == mime) {
                        *size = d.second.size();
                        return d.second.data();
                    }
                return nullptr;
            },
            nullptr, this, mimes.data(), mimes.size());
        // as SDL tells of another application's copy
        SDL_Event e{};
        e.type = SDL_EVENT_CLIPBOARD_UPDATE;
        e.clipboard.owner = false;
        SDL_PushEvent(&e);
    }
};

void test_offer_and_paste()
{
    auto cb = make_system_clipboard();
    CHECK(cb != nullptr);
    FakeServer srv;
    const uint64_t before = cb->change_count();
    const uint64_t left = cb->offer({ClipKind::Html, ClipKind::Text, ClipKind::Image}, 0, &srv);
    SDL_PumpEvents();
    // ours: not a change of the clipboard for ClipSync (no echo)
    CHECK(left != before);
    CHECK_EQ(cb->change_count(), left);
    CHECK_EQ(srv.fetches, 0);  // nothing until something pastes
    const auto k = cb->kinds();
    CHECK(has_kind(k, ClipKind::Text) && has_kind(k, ClipKind::Html) && has_kind(k, ClipKind::Image));
    CHECK(!has_kind(k, ClipKind::Files) && !has_kind(k, ClipKind::Rtf));
    // a paste in another application: SDL calls the callback
    CHECK(sdl_get("text/plain;charset=utf-8") == srv.text);
    CHECK(sdl_get("UTF8_STRING") == srv.text);
    CHECK(sdl_get("text/html") == "<b>bold</b>");
    const std::string png = sdl_get("image/png");
    CHECK(png.size() > 8 && std::memcmp(png.data(), "\x89PNG", 4) == 0);
    CHECK_EQ(srv.fetches, 4);
    // and through the LocalClipboard (what ClipSync reads when it holds ours)
    const auto t = cb->read(ClipKind::Text);
    CHECK(t && t->text == srv.text);

    // files: one download for both lists
    const uint64_t c2 = cb->offer({ClipKind::Files}, 2, &srv);
    CHECK_EQ(cb->change_count(), c2);
    CHECK(has_kind(cb->kinds(), ClipKind::Files));
    CHECK(sdl_get("text/uri-list") == clip_uri_list(srv.files));
    CHECK(sdl_get("x-special/gnome-copied-files") == clip_gnome_copied_files(srv.files));
    CHECK_EQ(srv.file_fetches, 1);
    CHECK(cb->file_paths() == srv.files);

    // cleared: nothing offered, nothing asked
    const uint64_t c3 = cb->clear();
    CHECK_EQ(cb->change_count(), c3);
    CHECK(cb->kinds().empty());

    // the clipboard object goes while the system holds an offer: it answers
    // nothing from then on (the provider may be gone)
    cb->offer({ClipKind::Text}, 0, &srv);
    const int fetched = srv.fetches;
    cb.reset();
    CHECK(sdl_get("text/plain;charset=utf-8").empty());
    CHECK_EQ(srv.fetches, fetched);
    SDL_ClearClipboardData();
}

void test_other_application()
{
    auto cb = make_system_clipboard();
    const uint64_t c0 = cb->change_count();
    OtherApp app;
    app.data = {{"UTF8_STRING", "plain \xe2\x82\xac"}};
    app.copy();
    SDL_PumpEvents();
    CHECK(cb->change_count() != c0);
    CHECK(cb->kinds() == std::vector<ClipKind>{ClipKind::Text});
    auto t = cb->read(ClipKind::Text);
    CHECK(t && t->text == "plain \xe2\x82\xac");

    // HTML in UTF-16 with a byte order mark (Firefox), RTF, an image not PNG
    const auto bmp = clip_dib_encode(ClipImage{2, 1, {1, 2, 3, 255, 4, 5, 6, 255}});
    std::string bmp_file = "BM";
    const uint32_t size = static_cast<uint32_t>(14 + bmp.size());
    bmp_file.append(reinterpret_cast<const char*>(&size), 4);
    bmp_file.append(4, '\0');
    const uint32_t offset = 14 + 40;
    bmp_file.append(reinterpret_cast<const char*>(&offset), 4);
    bmp_file.append(bmp.begin(), bmp.end());
    std::string html16 = "\xff\xfe";
    for (char c : std::string("<i>x</i>"))
        html16 += c, html16 += '\0';
    app.data = {{"text/html", html16}, {"text/rtf", "{\\rtf1 x}"}, {"image/bmp", bmp_file}};
    const uint64_t c1 = cb->change_count();
    app.copy();
    SDL_PumpEvents();
    CHECK(cb->change_count() != c1);
    const auto k = cb->kinds();
    CHECK(has_kind(k, ClipKind::Html) && has_kind(k, ClipKind::Rtf) && has_kind(k, ClipKind::Image));
    auto h = cb->read(ClipKind::Html);
    CHECK(h && h->text == "<i>x</i>");
    auto r = cb->read(ClipKind::Rtf);
    CHECK(r && std::string(r->bytes.begin(), r->bytes.end()) == "{\\rtf1 x}");
    auto img = cb->read(ClipKind::Image);
    CHECK(img && img->bytes.size() > 8 && std::memcmp(img->bytes.data(), "\x89PNG", 4) == 0);
    if (img) {
        const auto back = clip_image_file_decode(img->bytes.data(), img->bytes.size());
        CHECK(back && back->width == 2 && back->height == 1 && back->rgba[0] == 1 && back->rgba[4] == 4);
    }

    // files: a URI list; its icon is no image
    app.data = {{"text/uri-list", "# comment\r\nfile:///tmp/a%20b\r\nfile:///tmp/c\r\n"}, {"image/png", "x"}};
    app.copy();
    SDL_PumpEvents();
    const auto kf = cb->kinds();
    CHECK(has_kind(kf, ClipKind::Files) && !has_kind(kf, ClipKind::Image));
    CHECK(cb->file_paths() == (std::vector<std::string>{"/tmp/a b", "/tmp/c"}));
    SDL_ClearClipboardData();
}

// ClipSync reads on a thread of its own: the read is done on the main one
// while it handles events
void test_read_from_another_thread()
{
    auto cb = make_system_clipboard();
    OtherApp app;
    app.data = {{"text/plain", "threaded"}};
    app.copy();
    std::atomic<bool> done{false};
    std::optional<ClipData> got;
    std::thread t([&] {
        got = cb->read(ClipKind::Text);
        done = true;
    });
    const auto t0 = std::chrono::steady_clock::now();
    while (!done && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) {
        SDL_PumpEvents();
        SDL_Delay(1);
    }
    t.join();
    CHECK(got && got->text == "threaded");
    SDL_ClearClipboardData();
}

// --- X11, with xclip as the other application ---

// (xclip -i stays in the background serving the selection: its output goes
// to /dev/null, or the pipe would never end; `timeout` bounds the rest)
std::string run(const std::string& cmd)
{
    std::string out;
    FILE* f = popen(cmd.c_str(), "r");
    if (!f)
        return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        out.append(buf, n);
    pclose(f);
    return out;
}

// runs cmd on a thread while the main thread handles events (SDL answers
// X11's selection requests there)
std::string run_pumping(const std::string& cmd)
{
    std::atomic<bool> done{false};
    std::string out;
    std::thread t([&] {
        out = run(cmd);
        done = true;
    });
    while (!done) {
        SDL_PumpEvents();
        SDL_Delay(1);
    }
    t.join();
    return out;
}

bool wait_change(LocalClipboard& cb, uint64_t from)
{
    for (int i = 0; i < 2000 && cb.change_count() == from; i++) {
        SDL_PumpEvents();
        SDL_Delay(1);
    }
    return cb.change_count() != from;
}

void test_x11()
{
    auto cb = make_system_clipboard();
    CHECK(cb != nullptr);
    // xclip copies (it serves the selection from the background until it loses it)
    uint64_t c = cb->change_count();
    run("printf 'from xclip \\303\\251' | xclip -selection clipboard -t UTF8_STRING -i >/dev/null 2>&1");
    CHECK(wait_change(*cb, c));
    CHECK(has_kind(cb->kinds(), ClipKind::Text));
    auto t = cb->read(ClipKind::Text);
    CHECK(t && t->text == "from xclip \xc3\xa9");
    std::printf("x11: read %s\n", t ? t->text.c_str() : "nothing");

    c = cb->change_count();
    run("printf 'file:///tmp/x%%20y\\n' | xclip -selection clipboard -t text/uri-list -i >/dev/null 2>&1");
    CHECK(wait_change(*cb, c));
    CHECK(has_kind(cb->kinds(), ClipKind::Files));
    CHECK(cb->file_paths() == std::vector<std::string>{"/tmp/x y"});

    // we offer the server's; xclip pastes
    FakeServer srv;
    const uint64_t left = cb->offer({ClipKind::Text, ClipKind::Files}, 2, &srv);
    for (int i = 0; i < 50; i++) {
        SDL_PumpEvents();
        SDL_Delay(2);
    }
    CHECK_EQ(cb->change_count(), left);  // ours: no change seen
    const std::string targets = run_pumping("timeout 10 xclip -selection clipboard -o -t TARGETS");
    CHECK(targets.find("UTF8_STRING") != std::string::npos && targets.find("text/uri-list") != std::string::npos);
    const std::string pasted = run_pumping("timeout 10 xclip -selection clipboard -o -t UTF8_STRING");
    CHECK(pasted == srv.text);
    CHECK(run_pumping("timeout 10 xclip -selection clipboard -o -t x-special/gnome-copied-files") ==
          clip_gnome_copied_files(srv.files));
    CHECK_EQ(srv.file_fetches, 1);
    std::printf("x11: xclip pasted %s\n", pasted.c_str());
    cb->clear();
}

}  // namespace

int main(int argc, char** argv)
{
    const bool x11 = argc > 1 && std::strcmp(argv[1], "--x11") == 0;
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, x11 ? "x11" : "dummy");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    if (x11) {
        test_x11();
    } else {
        CHECK(make_system_clipboard() != nullptr);
        test_offer_and_paste();
        test_other_application();
        test_read_from_another_thread();
    }
    SDL_Quit();
    return test::result();
}
