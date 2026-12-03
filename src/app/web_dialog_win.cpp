// SPDX-License-Identifier: GPL-3.0-or-later
// Web dialogs on Windows: a window of our own with a WebView2 web view, run
// modally on the calling (main) thread.
//
// The WebView2 Runtime (Edge's, installed with Windows 11 and Edge on
// Windows 10) is found and started without Microsoft's loader library:
// its client DLL (EmbeddedBrowserWebView.dll, where the runtime's
// EdgeUpdate registration says) creates the environment, as the loader
// does. A WebView2Loader.dll next to urdpc.exe is taken first. No runtime,
// or no desktop to show a window on (a service's, as over ssh): no web
// dialogs (the terminal asks, as before).
//
// The page calls urdpc_answer(string) as on macOS and Linux; it arrives as
// a web message. The manager's window (run_web_window) the same way with
// urdpc_post(string); answers go back by running urdpc_receive(string) in
// the page.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first
#include <objbase.h>
#include <shlobj.h>
#include <wrl.h>

#include "WebView2.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "app/flat_json.h"
#include "app/web_dialog.h"

namespace urdpc {
namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w)
{
    if (!w)
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

// --- finding the runtime and creating its environment ---

using LoaderCreate = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                              ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
// the runtime client's own entry point, as the loader calls it: check for a
// running instance, the runtime's kind (0: installed), the data folder
using ClientCreate = HRESULT(STDMETHODCALLTYPE*)(bool, int, PCWSTR, IUnknown*,
                                                 ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

struct Runtime
{
    LoaderCreate loader = nullptr;
    ClientCreate client = nullptr;
    std::string where;  // for the log
    bool ok() const { return loader || client; }
};

#if defined(_M_ARM64)
constexpr const wchar_t* kArch = L"arm64";
#elif defined(_M_X64)
constexpr const wchar_t* kArch = L"x64";
#else
constexpr const wchar_t* kArch = L"x86";
#endif

// the runtime's folder (...\EdgeWebView\Application\<version>), from its
// EdgeUpdate registration: machine wide, else the user's
std::wstring runtime_folder()
{
    static constexpr const wchar_t* kKey =
        L"SOFTWARE\\Microsoft\\EdgeUpdate\\ClientState\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        wchar_t buf[MAX_PATH * 2];
        DWORD size = sizeof buf;
        if (RegGetValueW(root, kKey, L"EBWebView", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, buf, &size) ==
                ERROR_SUCCESS &&
            buf[0])
            return buf;
    }
    return {};
}

// the loader next to urdpc.exe (not from the PATH: one of ours or none)
std::wstring loader_path()
{
    wchar_t exe[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2)
        return {};
    std::wstring dir(exe, n);
    dir.resize(dir.find_last_of(L"\\/") + 1);
    return dir + L"WebView2Loader.dll";
}

std::wstring client_path()
{
    const std::wstring folder = runtime_folder();
    return folder.empty() ? std::wstring() : folder + L"\\EBWebView\\" + kArch + L"\\EmbeddedBrowserWebView.dll";
}

bool file_exists(const std::wstring& path)
{
    const DWORD a = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// Whether there is a runtime, without loading it: a process that shows no
// dialog never has WebView2 in it
bool runtime_installed()
{
    if (std::getenv("URDPC_NO_WEB_DIALOGS"))  // A/B: the native dialogs ask
        return false;
    return file_exists(loader_path()) || file_exists(client_path());
}

// Loaded at the first dialog
const Runtime& runtime()
{
    static const Runtime r = [] {
        Runtime x;
        if (!runtime_installed())
            return x;
        const std::wstring loader = loader_path();
        if (file_exists(loader))
            if (HMODULE m = LoadLibraryExW(loader.c_str(), nullptr,
                                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                x.loader = reinterpret_cast<LoaderCreate>(
                    reinterpret_cast<void*>(GetProcAddress(m, "CreateCoreWebView2EnvironmentWithOptions")));
                if (x.loader) {
                    x.where = "WebView2Loader.dll";
                    return x;
                }
            }
        const std::wstring dll = client_path();
        if (dll.empty())
            return x;
        // kept loaded for good: the environment lives in it
        if (HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
            x.client = reinterpret_cast<ClientCreate>(
                reinterpret_cast<void*>(GetProcAddress(m, "CreateWebViewEnvironmentWithOptionsInternal")));
            x.where = narrow(dll.c_str());
        }
        return x;
    }();
    return r;
}

// the web views' profile: %LOCALAPPDATA%\urdpc\webview2 (by default it
// would be next to urdpc.exe, often not writable). Tests: URDPC_WEBVIEW2_DIR,
// one of their own (a profile in use by browser processes on another
// desktop, the user's manager, refuses: ERROR_BUSY).
std::wstring data_folder()
{
    if (const wchar_t* t = _wgetenv(L"URDPC_WEBVIEW2_DIR"); t && *t)
        return t;
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base)))
        dir = std::wstring(base) + L"\\urdpc\\webview2";
    CoTaskMemFree(base);
    return dir;
}

bool com_ready()
{
    // single threaded apartment: WebView2's callbacks come through this
    // thread's messages. Once, kept for the process.
    static const bool ok = [] {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        return SUCCEEDED(hr);  // S_FALSE: already, the same way
    }();
    return ok;
}

// --- the window ---

constexpr UINT_PTR kTickTimer = 1;

struct Host
{
    // set up
    std::string html;
    bool app_window = false;  // run_web_window: urdpc_post, ticks
    WebApp* app = nullptr;
    int min_w = 0, min_h = 0;  // pixels
    // state
    HWND hwnd = nullptr;
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    bool done = false;
    bool failed = false;  // no web view came up
    bool answered = false;
    std::string answer;
    bool loaded = false;
    std::vector<std::string> waiting;  // to the page once it has loaded
};

// Before NavigationCompleted messages wait here. The runtime tried (158)
// holds ExecuteScript until the page has loaded by itself, so the tests
// cannot tell the difference; the queue keeps the order defined, whatever a
// runtime does with a script sent to a page that is still loading.
void deliver(Host* h, const std::vector<std::string>& out)
{
    if (!h->loaded || !h->web) {
        h->waiting.insert(h->waiting.end(), out.begin(), out.end());
        return;
    }
    for (const auto& m : out) {
        // a JSON string literal of the message (json_quote: safe in a script)
        const std::wstring js = widen("window.urdpc_receive && urdpc_receive(" + json_quote(m) + ")");
        h->web->ExecuteScript(js.c_str(), nullptr);
    }
}

void fit(Host* h)
{
    if (!h->controller)
        return;
    RECT r{};
    GetClientRect(h->hwnd, &r);
    h->controller->put_Bounds(r);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    auto* h = reinterpret_cast<Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        break;
    }
    case WM_SIZE:
        if (h)
            fit(h);
        return 0;
    case WM_GETMINMAXINFO:
        if (h && h->app_window) {
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            mm->ptMinTrackSize.x = h->min_w;
            mm->ptMinTrackSize.y = h->min_h;
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (h && h->controller && LOWORD(wp) != WA_INACTIVE)
            h->controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_TIMER:
        if (h && wp == kTickTimer && !h->done && h->app) {
            std::vector<std::string> out;
            h->app->on_tick(&out);
            deliver(h, out);
        }
        return 0;
    case WM_CLOSE:
        if (h)
            h->done = true;  // destroyed below, not here
        return 0;
    default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

const wchar_t* window_class()
{
    static const wchar_t* name = [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = window_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"urdpc-web";
        RegisterClassExW(&wc);
        return L"urdpc-web";
    }();
    return name;
}

// the page's messages: urdpc_answer / urdpc_post both post the string
void on_web_message(Host* h, const std::string& text)
{
    if (h->done)
        return;
    if (!h->app_window) {
        h->answer = text;
        h->answered = true;
        h->done = true;
        return;
    }
    std::vector<std::string> out;
    h->app->on_message(text, &out);
    deliver(h, out);
}

// the web view in the window, set up and the page loaded into it
HRESULT on_controller(Host* h, HRESULT result, ICoreWebView2Controller* c)
{
    if (FAILED(result) || !c) {
        std::fprintf(stderr, "urdpc: WebView2: no web view (0x%08lx)\n", static_cast<unsigned long>(result));
        h->failed = h->done = true;
        return S_OK;
    }
    h->controller = c;
    c->get_CoreWebView2(&h->web);
    ComPtr<ICoreWebView2Settings> s;
    if (SUCCEEDED(h->web->get_Settings(&s))) {
        s->put_AreDevToolsEnabled(FALSE);
        s->put_AreDefaultContextMenusEnabled(FALSE);
        s->put_IsStatusBarEnabled(FALSE);
        s->put_IsZoomControlEnabled(FALSE);
    }
    EventRegistrationToken t{};
    h->web->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                       [h](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                           LPWSTR m = nullptr;
                                           if (SUCCEEDED(a->TryGetWebMessageAsString(&m))) {
                                               const std::string text = narrow(m);
                                               CoTaskMemFree(m);
                                               on_web_message(h, text);
                                           } else {
                                               h->done = true;  // not a string: the bridge's window.close()
                                           }
                                           return S_OK;
                                       })
                                       .Get(),
                                   &t);
    // window.close() in the page: the bridge's message, else this (which
    // WebView2 now and then drops for a close while the page still loads)
    h->web->add_WindowCloseRequested(Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
                                         [h](ICoreWebView2*, IUnknown*) -> HRESULT {
                                             h->done = true;
                                             return S_OK;
                                         })
                                         .Get(),
                                     &t);
    h->web->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                        [h](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                                            if (h->loaded)
                                                return S_OK;
                                            h->loaded = true;
                                            std::vector<std::string> out;
                                            out.swap(h->waiting);
                                            deliver(h, out);
                                            return S_OK;
                                        })
                                        .Get(),
                                    &t);
    fit(h);
    c->put_IsVisible(TRUE);
    c->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    // the page's functions before its own scripts run; the page loaded once
    // they are in
    // the answers are strings, window.close() an object
    const wchar_t* bridge =
        h->app_window ? L"window.urdpc_post = s => window.chrome.webview.postMessage(String(s));"
                        L"window.close = () => window.chrome.webview.postMessage({close: true});"
                      : L"window.urdpc_answer = s => window.chrome.webview.postMessage(String(s));"
                        L"window.close = () => window.chrome.webview.postMessage({close: true});";
    h->web->AddScriptToExecuteOnDocumentCreated(
        bridge, Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                    [h](HRESULT, LPCWSTR) -> HRESULT {
                        if (h->web && !h->done)
                            h->web->NavigateToString(widen(h->html).c_str());
                        return S_OK;
                    })
                    .Get());
    return S_OK;
}

// An environment per window, let go with it: the browser processes end
// after the last dialog instead of living as long as the connection
void start(Host* h)
{
    auto with_env = [h](ICoreWebView2Environment* env) {
        const HRESULT hr = env->CreateCoreWebView2Controller(
            h->hwnd, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                         [h](HRESULT r, ICoreWebView2Controller* c) -> HRESULT { return on_controller(h, r, c); })
                         .Get());
        if (FAILED(hr))
            on_controller(h, hr, nullptr);
    };
    auto done = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [h, with_env](HRESULT r, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(r) || !env) {
                std::fprintf(stderr, "urdpc: WebView2: the runtime did not start (0x%08lx)\n",
                             static_cast<unsigned long>(r));
                h->failed = h->done = true;
                return S_OK;
            }
            h->env = env;
            with_env(env);
            return S_OK;
        });
    const Runtime& rt = runtime();
    const std::wstring dir = data_folder();
    const HRESULT hr = rt.loader ? rt.loader(nullptr, dir.empty() ? nullptr : dir.c_str(), nullptr, done.Get())
                                 : rt.client(true, 0, dir.empty() ? nullptr : dir.c_str(), nullptr, done.Get());
    if (FAILED(hr)) {
        std::fprintf(stderr, "urdpc: WebView2: cannot start the runtime (0x%08lx)\n", static_cast<unsigned long>(hr));
        h->failed = h->done = true;
    }
}

// runs the window until done; false if no web view came up
bool run(Host* h, const WebDialog& d, bool resizable)
{
    if (!web_dialogs_available() || !runtime().ok() || !com_ready())
        return false;
    const UINT dpi = GetDpiForSystem();
    const int w = MulDiv(d.width, static_cast<int>(dpi), 96), hh = MulDiv(d.height, static_cast<int>(dpi), 96);
    h->min_w = MulDiv(h->min_w, static_cast<int>(dpi), 96);
    h->min_h = MulDiv(h->min_h, static_cast<int>(dpi), 96);
    const DWORD style = resizable ? WS_OVERLAPPEDWINDOW : (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU);
    RECT r{0, 0, w, hh};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    const int x = work.left + (work.right - work.left - ww) / 2, y = work.top + (work.bottom - work.top - wh) / 2;
    const std::wstring title = widen(d.title.empty() ? "urdpc" : d.title);
    h->hwnd = CreateWindowExW(0, window_class(), title.c_str(), style, x, y, ww, wh, nullptr, nullptr,
                              GetModuleHandleW(nullptr), h);
    if (!h->hwnd)
        return false;
    ShowWindow(h->hwnd, SW_SHOW);
    SetForegroundWindow(h->hwnd);
    if (h->app_window)
        SetTimer(h->hwnd, kTickTimer, 250, nullptr);
    start(h);
    MSG m;
    bool quit = false;
    while (!h->done) {
        const BOOL got = GetMessageW(&m, nullptr, 0, 0);
        if (got <= 0) {
            quit = got == 0;  // WM_QUIT: ends the loop, left for the caller's
            break;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (h->app_window)
        KillTimer(h->hwnd, kTickTimer);
    if (h->controller)
        h->controller->Close();
    h->web.Reset();
    h->controller.Reset();
    h->env.Reset();
    DestroyWindow(h->hwnd);
    h->hwnd = nullptr;
    // let the window go before the caller goes on (SDL's window comes next)
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) {
            quit = true;
            break;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (quit)
        PostQuitMessage(static_cast<int>(m.wParam));
    return !h->failed;
}

}  // namespace

// Windows can be shown: not a service's window station (an ssh session's),
// where WebView2 makes no web view and nobody would see one
bool interactive_station()
{
    USEROBJECTFLAGS f{};
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &f, sizeof f, nullptr) &&
           (f.dwFlags & WSF_VISIBLE);
}

bool web_dialogs_available()
{
    static const bool ok = interactive_station() && runtime_installed();
    return ok;
}

std::optional<std::string> run_web_dialog(const WebDialog& d)
{
    Host h;
    h.html = d.html;
    if (!run(&h, d, false) || !h.answered)
        return std::nullopt;
    return h.answer;
}

bool run_web_window(const WebDialog& d, WebApp& app, int min_width, int min_height)
{
    Host h;
    h.html = d.html;
    h.app_window = true;
    h.app = &app;
    h.min_w = min_width;
    h.min_h = min_height;
    return run(&h, d, true);
}

// the top-level windows of another process of ours to the front (the
// manager is in front, so Windows lets it hand the foreground on)
bool activate_process(int64_t pid)
{
    struct Find
    {
        DWORD pid;
        HWND found;
    } f{static_cast<DWORD>(pid), nullptr};
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            auto* f = reinterpret_cast<Find*>(lp);
            DWORD owner = 0;
            GetWindowThreadProcessId(w, &owner);
            if (owner != f->pid || !IsWindowVisible(w) || GetWindow(w, GW_OWNER))
                return TRUE;
            f->found = w;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&f));
    if (!f.found)
        return false;
    if (IsIconic(f.found))
        ShowWindow(f.found, SW_RESTORE);
    return SetForegroundWindow(f.found) != 0;
}

}  // namespace urdpc
