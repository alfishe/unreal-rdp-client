// SPDX-License-Identifier: GPL-3.0-or-later
// The system clipboard on Windows: the Win32 clipboard. UI thread, but for
// read() and file_paths() (ClipSync's reader thread; they open the
// clipboard with no window, as any reader may).
//
// The server's clipboard is put there with delayed rendering: the formats
// are announced with no data, owned by a message-only window of the UI
// thread. When something pastes, Windows sends that window WM_RENDERFORMAT
// (the UI thread's message loop, SDL's, dispatches it); it asks ClipSync,
// which waits for the server (bounded), and hands the data to Windows.
// Files go as CF_HDROP (what Explorer and the file dialogs paste): the
// first paste downloads them all, the list then names the downloaded
// copies; "Preferred DropEffect" says copy, not move.
//
// Changes: GetClipboardSequenceNumber (rendering a format on demand does
// not count as one: no echo of our own offer).
#include "app/system_clipboard.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>  // DROPFILES

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "proto/clip_formats.h"

namespace urdpc {
namespace {

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w, size_t n)
{
    if (n == 0)
        return {};
    const int m = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(m), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), s.data(), m, nullptr, nullptr);
    return s;
}

struct Formats
{
    UINT html = RegisterClipboardFormatW(L"HTML Format");
    UINT rtf = RegisterClipboardFormatW(L"Rich Text Format");
    UINT png = RegisterClipboardFormatW(L"PNG");
    UINT drop_effect = RegisterClipboardFormatW(L"Preferred DropEffect");
};

const Formats& formats()
{
    static const Formats f;
    return f;
}

// Opens the clipboard; another application may hold it a moment
bool open_clipboard(HWND owner)
{
    for (int i = 0; i < 50; i++) {
        if (OpenClipboard(owner))
            return true;
        Sleep(10);
    }
    return false;
}

struct Closer
{
    ~Closer() { CloseClipboard(); }
};

// a format's data (clipboard open), at most kMaxClipBytes
std::optional<Bytes> get_data(UINT format)
{
    HANDLE h = GetClipboardData(format);
    if (!h)
        return std::nullopt;
    const SIZE_T n = GlobalSize(h);
    if (n == 0 || n > kMaxClipBytes)
        return std::nullopt;
    const void* p = GlobalLock(h);
    if (!p)
        return std::nullopt;
    Bytes b(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    GlobalUnlock(h);
    return b;
}

HGLOBAL global_of(const void* data, size_t n)
{
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n ? n : 1);
    if (!g)
        return nullptr;
    void* p = GlobalLock(g);
    if (n)
        std::memcpy(p, data, n);
    GlobalUnlock(g);
    return g;
}

// what the formats of one offer share
struct Offer
{
    ClipProvider* provider = nullptr;
    std::map<ClipKind, std::optional<ClipData>> fetched;  // one fetch per kind, whichever format asks
    std::optional<std::vector<std::string>> files;
    std::chrono::steady_clock::time_point files_failed{};
    bool files_failed_once = false;
};

class WinClipboard : public LocalClipboard
{
public:
    WinClipboard()
    {
        static const ATOM cls = [] {
            WNDCLASSW wc{};
            wc.lpfnWndProc = &WinClipboard::proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"urdpc-clipboard";
            return RegisterClassW(&wc);
        }();
        if (cls)
            hwnd_ = CreateWindowExW(0, L"urdpc-clipboard", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
        if (hwnd_)
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    ~WinClipboard() override
    {
        if (!hwnd_)
            return;
        // what is still ours goes with us (nothing left to render it)
        if (GetClipboardOwner() == hwnd_ && open_clipboard(hwnd_)) {
            EmptyClipboard();
            CloseClipboard();
        }
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        DestroyWindow(hwnd_);
    }
    bool ok() const { return hwnd_ != nullptr; }

    uint64_t change_count() override { return GetClipboardSequenceNumber(); }

    std::vector<ClipKind> kinds() override
    {
        const Formats& f = formats();
        std::vector<ClipKind> k;
        const bool files = IsClipboardFormatAvailable(CF_HDROP);
        if (files)
            k.push_back(ClipKind::Files);
        if (!files && (IsClipboardFormatAvailable(f.png) || IsClipboardFormatAvailable(CF_DIBV5) ||
                       IsClipboardFormatAvailable(CF_DIB)))
            k.push_back(ClipKind::Image);
        if (IsClipboardFormatAvailable(f.html))
            k.push_back(ClipKind::Html);
        if (IsClipboardFormatAvailable(f.rtf))
            k.push_back(ClipKind::Rtf);
        if (IsClipboardFormatAvailable(CF_UNICODETEXT))
            k.push_back(ClipKind::Text);
        return k;
    }

    std::optional<ClipData> read(ClipKind kind) override
    {
        if (kind == ClipKind::Files || !open_clipboard(nullptr))
            return std::nullopt;
        Closer closer;
        const Formats& f = formats();
        ClipData d;
        d.kind = kind;
        switch (kind) {
        case ClipKind::Text: {
            const auto b = get_data(CF_UNICODETEXT);
            if (!b)
                return std::nullopt;
            d.text = clip_unicode_text_to_utf8(b->data(), b->size());
            return d;
        }
        case ClipKind::Html: {
            const auto b = get_data(f.html);
            const auto h = b ? clip_cf_html_to_html(b->data(), b->size()) : std::nullopt;
            if (!h)
                return std::nullopt;
            d.text = *h;
            return d;
        }
        case ClipKind::Rtf: {
            auto b = get_data(f.rtf);
            if (!b)
                return std::nullopt;
            // the global block may be longer than the text: up to its end
            const auto end = std::find(b->begin(), b->end(), uint8_t{0});
            b->erase(end, b->end());
            if (b->empty())
                return std::nullopt;
            d.bytes = std::move(*b);
            return d;
        }
        case ClipKind::Image: {
            std::optional<ClipImage> img;
            if (const auto png = get_data(f.png))
                img = clip_image_file_decode(png->data(), png->size());
            // V5 first: it keeps alpha (Windows makes either from the other)
            for (const UINT dib : {static_cast<UINT>(CF_DIBV5), static_cast<UINT>(CF_DIB)}) {
                if (img)
                    break;
                if (const auto b = get_data(dib))
                    img = clip_dib_decode(b->data(), b->size());
            }
            if (!img)
                return std::nullopt;
            d.bytes = clip_png_encode(*img);
            if (d.bytes.empty() || d.bytes.size() > kMaxClipBytes)
                return std::nullopt;
            return d;
        }
        case ClipKind::Files:
            break;
        }
        return std::nullopt;
    }

    std::vector<std::string> file_paths() override
    {
        std::vector<std::string> out;
        if (!open_clipboard(nullptr))
            return out;
        Closer closer;
        HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        if (!drop)
            return out;
        const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n && out.size() < kMaxClipFiles; i++) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len == 0)
                continue;
            std::wstring w(len + 1, L'\0');
            const UINT got = DragQueryFileW(drop, i, w.data(), len + 1);
            std::string p = narrow(w.data(), got);
            for (char& c : p)
                if (c == '\\')
                    c = '/';  // ours: '/' between components (clip_sync.h)
            if (!p.empty())
                out.push_back(std::move(p));
        }
        return out;
    }

    uint64_t offer(const std::vector<ClipKind>& kinds, size_t /*file_items*/, ClipProvider* provider) override
    {
        if (!hwnd_ || !open_clipboard(hwnd_))
            return change_count();
        // the old offer goes: what is rendered from now on is this one's
        // (once another application has emptied the clipboard Windows asks
        // us for nothing any more)
        EmptyClipboard();
        offer_ = std::make_unique<Offer>();
        offer_->provider = provider;
        const Formats& f = formats();
        for (const ClipKind k : kinds) {
            switch (k) {
            case ClipKind::Text:
                SetClipboardData(CF_UNICODETEXT, nullptr);
                break;
            case ClipKind::Html:
                SetClipboardData(f.html, nullptr);
                break;
            case ClipKind::Rtf:
                SetClipboardData(f.rtf, nullptr);
                break;
            case ClipKind::Image:
                SetClipboardData(f.png, nullptr);
                SetClipboardData(CF_DIBV5, nullptr);
                SetClipboardData(CF_DIB, nullptr);
                break;
            case ClipKind::Files: {
                SetClipboardData(CF_HDROP, nullptr);
                const DWORD copy = DROPEFFECT_COPY_VALUE;
                if (HGLOBAL g = global_of(&copy, sizeof copy); g && !SetClipboardData(f.drop_effect, g))
                    GlobalFree(g);
                break;
            }
            }
        }
        CloseClipboard();
        return change_count();
    }

    uint64_t clear() override
    {
        offer_.reset();
        if (hwnd_ && open_clipboard(hwnd_)) {
            EmptyClipboard();
            CloseClipboard();
        }
        return change_count();
    }

private:
    static constexpr DWORD DROPEFFECT_COPY_VALUE = 1;  // DROPEFFECT_COPY (oleidl.h)

    static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
    {
        auto* self = reinterpret_cast<WinClipboard*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        switch (m) {
        case WM_RENDERFORMAT:
            if (self)
                self->render(static_cast<UINT>(wp));
            return 0;
        case WM_RENDERALLFORMATS:
            // we are going away: nothing is rendered (it would wait for the
            // server for every format); the formats go with the window
            return 0;
        default:
            return DefWindowProcW(w, m, wp, lp);
        }
    }

    const std::optional<ClipData>& fetched(ClipKind k)
    {
        auto it = offer_->fetched.find(k);
        if (it == offer_->fetched.end())
            it = offer_->fetched.emplace(k, offer_->provider->fetch(k)).first;
        return it->second;
    }

    // WM_RENDERFORMAT: the clipboard is open for whoever asked; data to
    // SetClipboardData, or nothing (the reader gets none)
    void render(UINT format)
    {
        if (!offer_)
            return;
        const Formats& f = formats();
        Bytes data;
        if (format == CF_HDROP) {
            data = drop_files();
        } else if (format == CF_UNICODETEXT) {
            if (const auto& d = fetched(ClipKind::Text))
                data = clip_utf8_to_unicode_text(d->text);
        } else if (format == f.html) {
            if (const auto& d = fetched(ClipKind::Html)) {
                const std::string cf = clip_html_to_cf_html(d->text);
                data.assign(cf.begin(), cf.end());
                data.push_back(0);
            }
        } else if (format == f.rtf) {
            if (const auto& d = fetched(ClipKind::Rtf); d && !d->bytes.empty()) {
                data = d->bytes;
                data.push_back(0);
            }
        } else if (format == f.png || format == CF_DIB || format == CF_DIBV5) {
            const auto& d = fetched(ClipKind::Image);
            if (d && format == f.png) {
                data = d->bytes;
            } else if (d) {
                if (const auto img = clip_image_file_decode(d->bytes.data(), d->bytes.size()))
                    data = format == CF_DIB ? clip_dib_encode(*img) : clip_dibv5_encode(*img);
            }
        }
        if (data.empty())
            return;
        HGLOBAL g = global_of(data.data(), data.size());
        if (g && !SetClipboardData(format, g))
            GlobalFree(g);
    }

    // DROPFILES and the downloaded entries' paths (UTF-16, '\'), then an
    // empty one
    Bytes drop_files()
    {
        Offer& o = *offer_;
        if (!o.files) {
            // a failure is not tried again at once (a paste may ask again)
            if (o.files_failed_once && std::chrono::steady_clock::now() - o.files_failed < std::chrono::seconds(5))
                return {};
            o.files = o.provider->fetch_files();
            if (!o.files || o.files->empty()) {
                o.files.reset();
                o.files_failed_once = true;
                o.files_failed = std::chrono::steady_clock::now();
                return {};
            }
        }
        std::wstring list;
        for (const auto& p : *o.files) {
            std::wstring w = widen(p);
            for (wchar_t& c : w)
                if (c == L'/')
                    c = L'\\';
            list += w;
            list.push_back(L'\0');
        }
        list.push_back(L'\0');
        DROPFILES df{};
        df.pFiles = sizeof df;
        df.fWide = TRUE;
        Bytes b(sizeof df + list.size() * sizeof(wchar_t));
        std::memcpy(b.data(), &df, sizeof df);
        std::memcpy(b.data() + sizeof df, list.data(), list.size() * sizeof(wchar_t));
        return b;
    }

    HWND hwnd_ = nullptr;
    std::unique_ptr<Offer> offer_;
};

}  // namespace

std::unique_ptr<LocalClipboard> make_system_clipboard(const std::string&)
{
    if (const char* e = std::getenv("URDPC_SDL_CLIPBOARD"); e && *e == '1')  // A/B
        return make_sdl_clipboard();
    auto c = std::make_unique<WinClipboard>();
    if (!c->ok())
        return nullptr;
    return c;
}

}  // namespace urdpc
