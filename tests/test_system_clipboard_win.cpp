// SPDX-License-Identifier: GPL-3.0-or-later
// The Windows clipboard bridge: reading what other applications put there,
// and the server's clipboard announced with delayed rendering, fetched when
// something reads it. Windows has one clipboard per window station: this
// runs only where it is not the user's (a service's station, as ctest over
// ssh), else it skips (77) unless URDPC_TEST_USER_CLIPBOARD=1.
#include "app/system_clipboard.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>  // DROPFILES

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>

#include "check.h"
#include "proto/clip_formats.h"

using namespace urdpc;
namespace fs = std::filesystem;

namespace {

struct FakeProvider : ClipProvider
{
    int fetches = 0;
    std::map<ClipKind, int> by_kind;
    int file_fetches = 0;
    std::vector<std::string> paths;
    Bytes png;
    std::optional<ClipData> fetch(ClipKind kind) override
    {
        fetches++;
        by_kind[kind]++;
        ClipData d;
        d.kind = kind;
        switch (kind) {
        case ClipKind::Text:
            d.text = "server text: \xc3\xa9\xe2\x9c\x93\nline 2";
            break;
        case ClipKind::Html:
            d.text = "<b>bold</b>";
            break;
        case ClipKind::Rtf: {
            const std::string r = "{\\rtf1 x}";
            d.bytes.assign(r.begin(), r.end());
            break;
        }
        case ClipKind::Image:
            d.bytes = png;
            break;
        case ClipKind::Files:
            return std::nullopt;
        }
        return d;
    }
    std::optional<std::vector<std::string>> fetch_files() override
    {
        file_fetches++;
        if (paths.empty())
            return std::nullopt;
        return paths;
    }
};

ClipImage test_image()
{
    ClipImage img;
    img.width = 7;
    img.height = 5;
    for (uint32_t y = 0; y < img.height; y++)
        for (uint32_t x = 0; x < img.width; x++) {
            img.rgba.push_back(static_cast<uint8_t>(x * 30));
            img.rgba.push_back(static_cast<uint8_t>(y * 40));
            img.rgba.push_back(static_cast<uint8_t>(x ^ y));
            img.rgba.push_back(255);
        }
    return img;
}

// with alpha (half transparent in places)
ClipImage translucent_image()
{
    ClipImage img = test_image();
    for (size_t i = 3; i < img.rgba.size(); i += 8)
        img.rgba[i] = 128;
    return img;
}

bool has(const std::vector<ClipKind>& v, ClipKind k) { return std::find(v.begin(), v.end(), k) != v.end(); }

UINT fmt(const wchar_t* name) { return RegisterClipboardFormatW(name); }

// Another application: a window of its own that empties the clipboard and
// puts data there
struct Other
{
    HWND w = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    ~Other() { DestroyWindow(w); }
    void put(std::vector<std::pair<UINT, Bytes>> items)
    {
        CHECK(OpenClipboard(w));
        EmptyClipboard();
        for (auto& [f, b] : items) {
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, b.size());
            std::memcpy(GlobalLock(g), b.data(), b.size());
            GlobalUnlock(g);
            CHECK(SetClipboardData(f, g) != nullptr);
        }
        CloseClipboard();
    }
};

Bytes bytes(const std::string& s, bool nul = true)
{
    Bytes b(s.begin(), s.end());
    if (nul)
        b.push_back(0);
    return b;
}

// reads a format as any application does; nullopt if there is none
std::optional<Bytes> get(UINT format)
{
    if (!OpenClipboard(nullptr))
        return std::nullopt;
    std::optional<Bytes> out;
    if (HANDLE h = GetClipboardData(format)) {
        const auto* p = static_cast<const uint8_t*>(GlobalLock(h));
        out = Bytes(p, p + GlobalSize(h));
        GlobalUnlock(h);
    }
    CloseClipboard();
    return out;
}

Bytes drop_files(const std::vector<std::wstring>& paths)
{
    std::wstring list;
    for (const auto& p : paths) {
        list += p;
        list.push_back(L'\0');
    }
    list.push_back(L'\0');
    DROPFILES df{};
    df.pFiles = sizeof df;
    df.fWide = TRUE;
    Bytes b(sizeof df + list.size() * 2);
    std::memcpy(b.data(), &df, sizeof df);
    std::memcpy(b.data() + sizeof df, list.data(), list.size() * 2);
    return b;
}

// a path as UTF-8, '/' between components
std::string slashes(const fs::path& p)
{
    const auto u8 = p.u8string();
    std::string s(reinterpret_cast<const char*>(u8.data()), u8.size());
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

void test_reading(LocalClipboard& c)
{
    Other o;
    // text (UTF-16, CRLF)
    const uint64_t before = c.change_count();
    o.put({{CF_UNICODETEXT, clip_utf8_to_unicode_text("plain \xc3\xa9\nx")}});
    CHECK(c.change_count() != before);
    CHECK(c.kinds() == std::vector<ClipKind>{ClipKind::Text});
    auto t = c.read(ClipKind::Text);
    CHECK(t && t->text == "plain \xc3\xa9\nx");
    CHECK(!c.read(ClipKind::Html));
    // HTML (CF_HTML) with its text, RTF (NUL-terminated, as Word puts it)
    o.put({{fmt(L"HTML Format"), bytes(clip_html_to_cf_html("<i>x</i>"))},
           {fmt(L"Rich Text Format"), bytes("{\\rtf1 y}")},
           {CF_UNICODETEXT, clip_utf8_to_unicode_text("x")}});
    const auto k = c.kinds();
    CHECK(has(k, ClipKind::Html) && has(k, ClipKind::Text) && has(k, ClipKind::Rtf) && !has(k, ClipKind::Image));
    auto h = c.read(ClipKind::Html);
    CHECK(h && h->text == "<i>x</i>");
    auto r = c.read(ClipKind::Rtf);
    CHECK(r && std::string(r->bytes.begin(), r->bytes.end()) == "{\\rtf1 y}");
    // a PNG: the same pixels
    const Bytes png = clip_png_encode(test_image());
    o.put({{fmt(L"PNG"), png}});
    CHECK(c.kinds() == std::vector<ClipKind>{ClipKind::Image});
    auto i = c.read(ClipKind::Image);
    CHECK(i.has_value());
    if (i) {
        const auto img = clip_image_file_decode(i->bytes.data(), i->bytes.size());
        CHECK(img && img->width == 7 && img->height == 5 && img->rgba == test_image().rgba);
    }
    // a DIB only (what most applications put): made a PNG, the same pixels
    o.put({{CF_DIB, clip_dib_encode(test_image())}});
    CHECK(has(c.kinds(), ClipKind::Image));
    i = c.read(ClipKind::Image);
    CHECK(i.has_value());
    if (i) {
        const auto img = clip_image_file_decode(i->bytes.data(), i->bytes.size());
        CHECK(img && img->width == 7 && img->height == 5 && img->rgba == test_image().rgba);
    }
    // files (with a picture, as some put): files, not an image; '/' paths
    const fs::path dir = fs::temp_directory_path() / ("urdpc-test-clip-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(dir);
    const fs::path f1 = dir / L"a b.txt";
    const fs::path f2 = dir / L"\u0436.txt";
    std::ofstream(f1) << "x";
    std::ofstream(f2) << "y";
    o.put({{CF_HDROP, drop_files({f1.wstring(), f2.wstring()})}, {CF_DIB, clip_dib_encode(test_image())}});
    const auto fk = c.kinds();
    CHECK(has(fk, ClipKind::Files) && !has(fk, ClipKind::Image));
    const auto paths = c.file_paths();
    CHECK(paths.size() == 2);
    if (paths.size() == 2) {
        CHECK(paths[0] == slashes(f1));
        CHECK(paths[1] == slashes(f2));
    }
    // empty
    o.put({});
    CHECK(c.kinds().empty());
    CHECK(c.file_paths().empty());
    CHECK(!c.read(ClipKind::Text) && !c.read(ClipKind::Image) && !c.read(ClipKind::Rtf));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

void test_offer(LocalClipboard& c)
{
    FakeProvider p;
    p.png = clip_png_encode(translucent_image());
    const uint64_t n = c.offer({ClipKind::Text, ClipKind::Html, ClipKind::Rtf, ClipKind::Image}, 0, &p);
    CHECK_EQ(n, c.change_count());
    CHECK_EQ(p.fetches, 0);  // nothing until something reads
    CHECK(IsClipboardFormatAvailable(CF_UNICODETEXT) && IsClipboardFormatAvailable(fmt(L"PNG")) &&
          IsClipboardFormatAvailable(CF_DIB) && IsClipboardFormatAvailable(fmt(L"HTML Format")));
    // our own offer is not seen as a change
    const auto k = c.kinds();
    CHECK(has(k, ClipKind::Text) && has(k, ClipKind::Html) && has(k, ClipKind::Rtf) && has(k, ClipKind::Image));
    auto t = get(CF_UNICODETEXT);
    CHECK(t && clip_unicode_text_to_utf8(t->data(), t->size()) == "server text: \xc3\xa9\xe2\x9c\x93\nline 2");
    // ... also once rendered (Windows counts that as a change: no echo)
    CHECK_EQ(c.change_count(), n);
    // the 8-bit text Windows makes of it
    auto a = get(CF_TEXT);
    CHECK(a && std::string(reinterpret_cast<const char*>(a->data())).rfind("server text: ", 0) == 0);
    auto h = get(fmt(L"HTML Format"));
    const auto html = h ? clip_cf_html_to_html(h->data(), h->size()) : std::nullopt;
    CHECK(html && *html == "<b>bold</b>");
    auto rtf = get(fmt(L"Rich Text Format"));
    CHECK(rtf && std::string(reinterpret_cast<const char*>(rtf->data())) == "{\\rtf1 x}");
    // the image as PNG and both DIBs, fetched once
    auto png = get(fmt(L"PNG"));
    CHECK(png && Bytes(png->begin(), png->begin() + std::min(png->size(), p.png.size())) == p.png);
    for (const UINT dib : {static_cast<UINT>(CF_DIB), static_cast<UINT>(CF_DIBV5)}) {
        auto d = get(dib);
        const auto img = d ? clip_dib_decode(d->data(), d->size()) : std::nullopt;
        CHECK(img && img->width == 7 && img->height == 5);
        // V5 keeps the alpha; the plain DIB has it composed onto white
        if (img && dib == CF_DIBV5)
            CHECK(img->rgba == translucent_image().rgba);
        if (img && dib == CF_DIB)
            CHECK(img->rgba[3] == 255 && img->rgba != translucent_image().rgba);
    }
    CHECK_EQ(p.by_kind[ClipKind::Image], 1);
    CHECK_EQ(p.by_kind[ClipKind::Text], 1);
    CHECK_EQ(c.change_count(), n);
    // files: CF_HDROP of the downloaded paths, '\' between components; copy, not move
    FakeProvider f;
    f.paths = {"C:/tmp/one", "C:/tmp/two dir/\xd0\xb6"};
    const uint64_t nf = c.offer({ClipKind::Files, ClipKind::Text}, 2, &f);
    CHECK(c.kinds().front() == ClipKind::Files);
    CHECK_EQ(f.file_fetches, 0);
    if (OpenClipboard(nullptr)) {
        HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        CHECK(drop != nullptr);
        if (drop) {
            CHECK_EQ(DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0), 2u);
            wchar_t buf[MAX_PATH];
            DragQueryFileW(drop, 0, buf, MAX_PATH);
            CHECK(std::wstring(buf) == L"C:\\tmp\\one");
            DragQueryFileW(drop, 1, buf, MAX_PATH);
            CHECK(std::wstring(buf) == L"C:\\tmp\\two dir\\\u0436");
        }
        CloseClipboard();
    }
    CHECK(c.file_paths().size() == 2);  // read again: rendered once
    CHECK_EQ(f.file_fetches, 1);
    auto effect = get(fmt(L"Preferred DropEffect"));
    CHECK(effect && effect->size() >= 4 && (*effect)[0] == 1);
    CHECK_EQ(c.change_count(), nf);
    // the files cannot be had: not asked again at once
    FakeProvider none;
    c.offer({ClipKind::Files}, 3, &none);
    CHECK(!get(CF_HDROP));
    CHECK(!get(CF_HDROP));
    CHECK_EQ(none.file_fetches, 1);
    // replaced: the old provider is not asked any more
    FakeProvider old;
    c.offer({ClipKind::Text}, 0, &old);
    const uint64_t cleared = c.clear();
    CHECK(!get(CF_UNICODETEXT));
    CHECK_EQ(old.fetches, 0);
    CHECK(c.kinds().empty());
    CHECK_EQ(c.change_count(), cleared);
    // taken by another application: its count, and our provider is let go
    FakeProvider taken;
    c.offer({ClipKind::Text}, 0, &taken);
    const uint64_t mine = c.change_count();
    {
        Other o;
        o.put({{CF_UNICODETEXT, clip_utf8_to_unicode_text("theirs")}});
    }
    CHECK(c.change_count() != mine);
    auto theirs = c.read(ClipKind::Text);
    CHECK(theirs && theirs->text == "theirs");
    CHECK_EQ(taken.fetches, 0);
}

bool users_clipboard()
{
    USEROBJECTFLAGS f{};
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &f, sizeof f, nullptr) &&
           (f.dwFlags & WSF_VISIBLE);
}

}  // namespace

int main()
{
    const char* force = std::getenv("URDPC_TEST_USER_CLIPBOARD");
    if (users_clipboard() && !(force && *force == '1')) {
        std::printf("the user's clipboard (an interactive session): skipped\n");
        return 77;
    }
    auto c = make_system_clipboard();
    CHECK(c != nullptr);
    if (c) {
        test_reading(*c);
        test_offer(*c);
        c->clear();
    }
    // A/B: SDL's instead (none without SDL's video)
    _putenv_s("URDPC_SDL_CLIPBOARD", "1");
    CHECK(make_system_clipboard() == nullptr);
    _putenv_s("URDPC_SDL_CLIPBOARD", "");
    return test::result();
}
