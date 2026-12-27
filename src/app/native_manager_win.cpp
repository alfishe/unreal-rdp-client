// SPDX-License-Identifier: GPL-3.0-or-later
// The drawn windows on Windows (app/drawn_ui.h): Direct2D and DirectWrite
// draw them, the text fields are Win32 edit controls in drawn frames. Only
// what Windows 10 1607 / Server 2016 has, newer things looked up
// (per-monitor DPI v2, a dark title bar).
#include "app/native_dialog.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <commctrl.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "app/drawn_ui.h"
#include "app/utf8_env.h"

namespace urdpc {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kDescribe = WM_APP + 7;  // tests: LPARAM a std::string*
constexpr UINT kEditKey = WM_APP + 8;   // an edit's Tab, Enter, Escape: WPARAM the key, LPARAM shift
constexpr UINT kSnapshot = WM_APP + 9;  // tests: LPARAM a std::pair<std::wstring, bool>*
constexpr UINT kRun = WM_APP + 10;      // tests: LPARAM a std::function<void()>*, run on the window's thread
constexpr UINT_PTR kTickTimer = 1;
constexpr int kEditIdBase = 1200;

D2D1_COLOR_F d2d(Color c)
{
    return {c.r, c.g, c.b, c.a};
}

D2D1_RECT_F d2d(const Rect& r)
{
    return {r.l, r.t, r.r, r.b};
}

COLORREF gdi(Color c)
{
    return RGB(static_cast<BYTE>(std::lround(c.r * 255)), static_cast<BYTE>(std::lround(c.g * 255)),
               static_cast<BYTE>(std::lround(c.b * 255)));
}

// the apps' theme of the user; URDPC_AB_THEME=light|dark for tests
bool system_dark()
{
    if (const char* e = std::getenv("URDPC_AB_THEME"); e && *e)
        return std::string(e) == "dark";
    DWORD v = 1, size = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS)
        return false;
    return v == 0;
}

// ---- DPI, title bar

FARPROC user32_proc(const char* name)
{
    return GetProcAddress(GetModuleHandleW(L"user32.dll"), name);
}

UINT dpi_of(HWND h)
{
    using Fn = UINT(WINAPI*)(HWND);
    static const auto f = reinterpret_cast<Fn>(reinterpret_cast<void*>(user32_proc("GetDpiForWindow")));
    if (f && h)
        return f(h);
    const HDC dc = GetDC(nullptr);
    const UINT d = static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSX));
    ReleaseDC(nullptr, dc);
    return d;
}

// sharp at any scale: per-monitor v2 (1703), else per-monitor (8.1)
void per_monitor_dpi()
{
    using Ctx = BOOL(WINAPI*)(HANDLE);
    if (const auto f = reinterpret_cast<Ctx>(reinterpret_cast<void*>(user32_proc("SetProcessDpiAwarenessContext"))))
        if (f(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4))))  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
            return;
    using Aware = HRESULT(WINAPI*)(int);
    if (const HMODULE sh = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (const auto f = reinterpret_cast<Aware>(reinterpret_cast<void*>(GetProcAddress(sh, "SetProcessDpiAwareness"))))
            f(2);  // PROCESS_PER_MONITOR_DPI_AWARE
}

void dark_title_bar(HWND h, bool dark)
{
    const BOOL v = dark;
    // DWMWA_USE_IMMERSIVE_DARK_MODE: 20 (20H1 on), 19 before; older: light
    if (FAILED(DwmSetWindowAttribute(h, 20, &v, sizeof v)))
        DwmSetWindowAttribute(h, 19, &v, sizeof v);
}

Key key_of(WPARAM vk)
{
    switch (vk) {
    case VK_TAB: return Key::Tab;
    case VK_RETURN: return Key::Enter;
    case VK_ESCAPE: return Key::Escape;
    case VK_SPACE: return Key::Space;
    case VK_UP: return Key::Up;
    case VK_DOWN: return Key::Down;
    case VK_LEFT: return Key::Left;
    case VK_RIGHT: return Key::Right;
    case VK_HOME: return Key::Home;
    case VK_END: return Key::End;
    case VK_DELETE: return Key::Delete;
    case VK_BACK: return Key::Back;
    default: return Key::Other;
    }
}

class DrawnWindow : public DrawnHost
{
public:
    DrawnWindow(WebApp& app, std::string title) : ui_(*this, app, std::move(title)) {}
    explicit DrawnWindow(const FlatJson& init) : ui_(*this, init) {}
    bool run();
    std::optional<FlatJson> login_answer() const { return ui_.login_answer; }
    // tests
    void test_set_text(const std::string& key, const std::string& text) { set_edit_text(key, text); }
    std::string test_focus() const
    {
        // none at all: another program's window came to the front. Given back
        // as Windows does when this one is activated again (WM_SETFOCUS); a
        // focus elsewhere in the window stays where it is
        if (!GetFocus())
            SetFocus(hwnd_);
        for (const auto& [k, e] : edits_)
            if (GetFocus() == e)
                return k;
        return {};
    }
    void test_theme() { apply_theme(); }

    // ---- DrawnHost
    void clear(Color c) override { rt_->Clear(d2d(c)); }
    void fill(const Rect& r, Color c, float radius) override;
    void stroke(const Rect& r, Color c, float radius, float width) override;
    void gradient(const Rect& r, float radius, Color from, Color to, float x0, float y0, float x1, float y1) override;
    void line(float x0, float y0, float x1, float y1, Color c, float width, bool round) override;
    void polygon(const std::vector<std::pair<float, float>>& pts, Color c) override;
    void push_clip(const Rect& r) override { rt_->PushAxisAlignedClip(d2d(r), D2D1_ANTIALIAS_MODE_ALIASED); }
    void pop_clip() override { rt_->PopAxisAlignedClip(); }
    void text(const std::string& s, const Font& f, const Rect& r, Color c, Align a, bool wrap) override;
    float text_width(const std::string& s, const Font& f) override;
    float text_height(const std::string& s, const Font& f, float w, float max_h) override;
    float width() override;
    float height() override;
    void invalidate() override { InvalidateRect(hwnd_, nullptr, FALSE); }
    void capture(bool on) override;
    void focus_window() override;
    void close() override { DestroyWindow(hwnd_); }
    void make_edit(const std::string& key, bool password, const std::string& cue) override;
    void destroy_edits() override;
    std::string edit_text(const std::string& key) override;
    void set_edit_text(const std::string& key, const std::string& text) override;
    void enable_edit(const std::string& key, bool on) override;
    void limit_edit(const std::string& key, int chars) override;
    void place_edit(const std::string& key, const Rect& r) override;
    void hide_edit(const std::string& key) override;
    bool edit_visible(const std::string& key) override;
    void focus_edit(const std::string& key, bool select_all) override;
    bool edit_focused(const std::string& key) override;
    int64_t edit_id(const std::string& key) override;
    void edit_colors(const Theme& th, Color base) override;
    void tooltip(const std::string& text) override;
    // tests: moves are posted, with no real pointer over the window to track
    void test_pointer() { test_pointer_ = true; }

private:
    bool make_factories();
    void make_target();
    IDWriteTextFormat* format(const Font& f);
    ComPtr<IDWriteTextLayout> layout(const std::string& s, const Font& f, float w, float h, Align a, bool wrap);
    HWND edit(const std::string& key) const;
    void apply_theme();
    void apply_dpi();
    void paint();
    bool snapshot(const std::wstring& path);
    void frame_size(int cw, int ch, int& w, int& h);
    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK edit_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    DrawnUi ui_;
    HWND hwnd_ = nullptr;
    bool done_ = false;
    float scale_ = 1;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dw_;
    ComPtr<ID2D1HwndRenderTarget> hwnd_rt_;
    ComPtr<ID2D1RenderTarget> rt_;  // the window's, or a snapshot's
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> round_;
    std::map<int64_t, ComPtr<IDWriteTextFormat>> formats_;
    std::map<IDWriteTextFormat*, ComPtr<IDWriteInlineObject>> ellipsis_;
    std::map<std::string, HWND> edits_;
    HFONT edit_font_ = nullptr;
    HBRUSH edit_brush_ = nullptr, edit_brush_off_ = nullptr;  // enabled, disabled
    COLORREF edit_text_ = 0, edit_muted_ = 0, edit_bg_ = 0, edit_bg_off_ = 0;
    HWND tip_ = nullptr;     // the tooltip control, one tool: the whole window
    bool tracking_ = false;  // TrackMouseEvent asked
    bool test_pointer_ = false;
    int edit_px_h_ = 16;     // an edit's height in pixels
};

// ---- set up

bool DrawnWindow::make_factories()
{
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf())))
        return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dw_.GetAddressOf()))))
        return false;
    D2D1_STROKE_STYLE_PROPERTIES sp{};
    sp.startCap = sp.endCap = D2D1_CAP_STYLE_ROUND;
    sp.lineJoin = D2D1_LINE_JOIN_ROUND;
    return SUCCEEDED(d2d_->CreateStrokeStyle(sp, nullptr, 0, round_.GetAddressOf()));
}

void DrawnWindow::make_target()
{
    rt_.Reset();
    hwnd_rt_.Reset();
    brush_.Reset();
    RECT c{};
    GetClientRect(hwnd_, &c);
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), 96.f * scale_,
                                                    96.f * scale_);
    const auto hprops = D2D1::HwndRenderTargetProperties(
        hwnd_, D2D1::SizeU(static_cast<UINT32>(c.right), static_cast<UINT32>(c.bottom)), D2D1_PRESENT_OPTIONS_NONE);
    if (FAILED(d2d_->CreateHwndRenderTarget(props, hprops, hwnd_rt_.GetAddressOf())))
        return;
    rt_ = hwnd_rt_;
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt_->CreateSolidColorBrush(D2D1_COLOR_F{0, 0, 0, 1}, brush_.GetAddressOf());
}

IDWriteTextFormat* DrawnWindow::format(const Font& font)
{
    const float line = font.line_height();
    const int64_t key = (static_cast<int64_t>(font.size * 10) * 1000 + font.weight) * 1000 + static_cast<int64_t>(line * 10);
    auto& f = formats_[key];
    if (!f) {
        dw_->CreateTextFormat(L"Segoe UI", nullptr, static_cast<DWRITE_FONT_WEIGHT>(font.weight),
                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, font.size, L"en-us",
                              f.GetAddressOf());
        if (f) {
            f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line, line * .8f);
            dw_->CreateEllipsisTrimmingSign(f.Get(), ellipsis_[f.Get()].GetAddressOf());
        }
    }
    return f.Get();
}

void DrawnWindow::apply_theme()
{
    const bool dark = system_dark();
    if (hwnd_)
        dark_title_bar(hwnd_, dark);
    ui_.set_theme(dark);  // edit_colors
}

// The pages' title attributes: a standard tooltip over the whole client area,
// its text changed as the pointer moves (empty: none shown)
void DrawnWindow::tooltip(const std::string& text)
{
    if (!tip_) {
        tip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                               CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
        if (!tip_)
            return;
        TTTOOLINFOW ti{};
        ti.cbSize = sizeof ti;
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = hwnd_;
        ti.uId = reinterpret_cast<UINT_PTR>(hwnd_);
        ti.lpszText = const_cast<wchar_t*>(L"");
        SendMessageW(tip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        SendMessageW(tip_, TTM_SETMAXTIPWIDTH, 0, 600);
    }
    std::wstring w = widen(text);
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.hwnd = hwnd_;
    ti.uId = reinterpret_cast<UINT_PTR>(hwnd_);
    ti.lpszText = w.data();
    SendMessageW(tip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    SendMessageW(tip_, TTM_ACTIVATE, text.empty() ? FALSE : TRUE, 0);
    if (text.empty())
        SendMessageW(tip_, TTM_POP, 0, 0);
}

void DrawnWindow::edit_colors(const Theme& th, Color base)
{
    edit_text_ = gdi(th.text);
    edit_muted_ = gdi(th.muted);
    edit_bg_ = gdi(over(th.field, base));
    edit_bg_off_ = gdi(over(faded(th.field, .45f), base));
    for (HBRUSH* b : {&edit_brush_, &edit_brush_off_})
        if (*b)
            DeleteObject(*b);
    edit_brush_ = CreateSolidBrush(edit_bg_);
    edit_brush_off_ = CreateSolidBrush(edit_bg_off_);
    for (auto& [k, e] : edits_)
        InvalidateRect(e, nullptr, TRUE);
}

void DrawnWindow::apply_dpi()
{
    scale_ = static_cast<float>(dpi_of(hwnd_)) / 96.f;
    ui_.set_scale(scale_);
    if (edit_font_)
        DeleteObject(edit_font_);
    edit_font_ = CreateFontW(-static_cast<int>(std::lround(13 * scale_)), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH, L"Segoe UI");
    const HDC dc = GetDC(hwnd_);
    const HGDIOBJ old = SelectObject(dc, edit_font_);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(hwnd_, dc);
    edit_px_h_ = tm.tmHeight + 2;
    for (auto& [k, e] : edits_)
        SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), TRUE);
    make_target();
}

// ---- drawing

void DrawnWindow::fill(const Rect& r, Color c, float radius)
{
    brush_->SetColor(d2d(c));
    if (radius > 0)
        rt_->FillRoundedRectangle(D2D1::RoundedRect(d2d(r), radius, radius), brush_.Get());
    else
        rt_->FillRectangle(d2d(r), brush_.Get());
}

void DrawnWindow::stroke(const Rect& r, Color c, float radius, float width)
{
    brush_->SetColor(d2d(c));
    const Rect i = r.inset(width / 2);
    if (radius > 0)
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(d2d(i), radius, radius), brush_.Get(), width, round_.Get());
    else
        rt_->DrawRectangle(d2d(i), brush_.Get(), width);
}

void DrawnWindow::gradient(const Rect& r, float radius, Color from, Color to, float x0, float y0, float x1, float y1)
{
    const D2D1_GRADIENT_STOP stops[] = {{0, d2d(from)}, {1, d2d(to)}};
    ComPtr<ID2D1GradientStopCollection> sc;
    ComPtr<ID2D1LinearGradientBrush> g;
    rt_->CreateGradientStopCollection(stops, 2, sc.GetAddressOf());
    if (sc)
        rt_->CreateLinearGradientBrush({{x0, y0}, {x1, y1}}, sc.Get(), g.GetAddressOf());
    if (g)
        rt_->FillRoundedRectangle(D2D1::RoundedRect(d2d(r), radius, radius), g.Get());
}

void DrawnWindow::line(float x0, float y0, float x1, float y1, Color c, float width, bool round)
{
    brush_->SetColor(d2d(c));
    rt_->DrawLine({x0, y0}, {x1, y1}, brush_.Get(), width, round ? round_.Get() : nullptr);
}

void DrawnWindow::polygon(const std::vector<std::pair<float, float>>& pts, Color c)
{
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (pts.size() < 3 || FAILED(d2d_->CreatePathGeometry(path.GetAddressOf())) || FAILED(path->Open(sink.GetAddressOf())))
        return;
    sink->BeginFigure({pts[0].first, pts[0].second}, D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < pts.size(); i++)
        sink->AddLine({pts[i].first, pts[i].second});
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close()))
        return;
    brush_->SetColor(d2d(c));
    rt_->FillGeometry(path.Get(), brush_.Get());
}

ComPtr<IDWriteTextLayout> DrawnWindow::layout(const std::string& s, const Font& font, float w, float h, Align a,
                                              bool wrap)
{
    IDWriteTextFormat* f = format(font);
    const std::wstring ws = widen(s);
    ComPtr<IDWriteTextLayout> l;
    if (!f || FAILED(dw_->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()), f, std::max(w, 1.f),
                                           std::max(h, 1.f), l.GetAddressOf())))
        return nullptr;
    l->SetTextAlignment(a == Align::Center     ? DWRITE_TEXT_ALIGNMENT_CENTER
                        : a == Align::Trailing ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                               : DWRITE_TEXT_ALIGNMENT_LEADING);
    l->SetWordWrapping(wrap ? static_cast<DWRITE_WORD_WRAPPING>(2) /* EMERGENCY_BREAK */ : DWRITE_WORD_WRAPPING_NO_WRAP);
    const DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    l->SetTrimming(&trim, ellipsis_[f].Get());
    return l;
}

void DrawnWindow::text(const std::string& s, const Font& f, const Rect& r, Color c, Align a, bool wrap)
{
    auto l = layout(s, f, r.w(), r.h(), a, wrap);
    if (!l)
        return;
    l->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    brush_->SetColor(d2d(c));
    rt_->DrawTextLayout({r.l, r.t}, l.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float DrawnWindow::text_width(const std::string& s, const Font& f)
{
    auto l = layout(s, f, 1e5f, 100, Align::Leading, false);
    DWRITE_TEXT_METRICS m{};
    if (!l || FAILED(l->GetMetrics(&m)))
        return 0;
    return std::ceil(m.widthIncludingTrailingWhitespace);
}

float DrawnWindow::text_height(const std::string& s, const Font& f, float w, float max_h)
{
    auto l = layout(s, f, w, max_h, Align::Leading, true);
    DWRITE_TEXT_METRICS m{};
    if (!l || FAILED(l->GetMetrics(&m)))
        return 0;
    return std::min(std::ceil(m.height), max_h);
}

// ---- the window

float DrawnWindow::width()
{
    RECT c{};
    GetClientRect(hwnd_, &c);
    return static_cast<float>(c.right) / scale_;
}

float DrawnWindow::height()
{
    RECT c{};
    GetClientRect(hwnd_, &c);
    return static_cast<float>(c.bottom) / scale_;
}

void DrawnWindow::capture(bool on)
{
    if (on)
        SetCapture(hwnd_);
    else if (GetCapture() == hwnd_)
        ReleaseCapture();
}

void DrawnWindow::focus_window()
{
    if (GetFocus() != hwnd_)
        SetFocus(hwnd_);
}

// ---- text fields

HWND DrawnWindow::edit(const std::string& key) const
{
    const auto it = edits_.find(key);
    return it == edits_.end() ? nullptr : it->second;
}

void DrawnWindow::make_edit(const std::string& key, bool password, const std::string& cue)
{
    const int id = kEditIdBase + static_cast<int>(edits_.size());
    const HWND e = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | (password ? ES_PASSWORD : 0), 0, 0, 10,
                                   10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   GetModuleHandleW(nullptr), nullptr);
    if (!e)
        return;
    SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), FALSE);
    SendMessageW(e, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    SendMessageW(e, EM_LIMITTEXT, 1024, 0);
    if (!cue.empty())
        SendMessageW(e, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(widen(cue).c_str()));
    SetWindowSubclass(e, &DrawnWindow::edit_proc, 1, reinterpret_cast<DWORD_PTR>(this));
    edits_[key] = e;
}

void DrawnWindow::destroy_edits()
{
    for (auto& [k, e] : edits_) {
        SetWindowTextW(e, L"");  // a password, maybe
        DestroyWindow(e);
    }
    edits_.clear();
}

std::string DrawnWindow::edit_text(const std::string& key)
{
    const HWND e = edit(key);
    if (!e)
        return {};
    std::wstring w(static_cast<size_t>(GetWindowTextLengthW(e)) + 1, L'\0');
    w.resize(static_cast<size_t>(GetWindowTextW(e, w.data(), static_cast<int>(w.size()))));
    std::string s = narrow(w);
    SecureZeroMemory(w.data(), w.size() * sizeof(wchar_t));
    return s;
}

void DrawnWindow::set_edit_text(const std::string& key, const std::string& text)
{
    if (const HWND e = edit(key))
        SetWindowTextW(e, widen(text).c_str());
}

void DrawnWindow::enable_edit(const std::string& key, bool on)
{
    if (const HWND e = edit(key))
        EnableWindow(e, on);
}

void DrawnWindow::limit_edit(const std::string& key, int chars)
{
    if (const HWND e = edit(key))
        SendMessageW(e, EM_LIMITTEXT, static_cast<WPARAM>(chars), 0);
}

void DrawnWindow::place_edit(const std::string& key, const Rect& r)
{
    const HWND e = edit(key);
    if (!e)
        return;
    const int x = static_cast<int>(std::lround(r.l * scale_));
    const int w = static_cast<int>(std::lround(r.w() * scale_));
    const int y = static_cast<int>(std::lround((r.t + r.h() / 2) * scale_)) - edit_px_h_ / 2;
    RECT cur{};
    GetWindowRect(e, &cur);
    MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&cur), 2);
    if (cur.left != x || cur.top != y || cur.right - cur.left != w || cur.bottom - cur.top != edit_px_h_)
        SetWindowPos(e, nullptr, x, y, w, edit_px_h_, SWP_NOZORDER | SWP_NOACTIVATE);
    if (!IsWindowVisible(e))
        ShowWindow(e, SW_SHOWNA);
}

void DrawnWindow::hide_edit(const std::string& key)
{
    if (const HWND e = edit(key); e && IsWindowVisible(e))
        ShowWindow(e, SW_HIDE);
}

bool DrawnWindow::edit_visible(const std::string& key)
{
    const HWND e = edit(key);
    return e && IsWindowVisible(e);
}

void DrawnWindow::focus_edit(const std::string& key, bool /*select_all: always, as before*/)
{
    if (const HWND e = edit(key)) {
        SetFocus(e);
        SendMessageW(e, EM_SETSEL, 0, -1);
    }
}

bool DrawnWindow::edit_focused(const std::string& key)
{
    const HWND e = edit(key);
    return e && GetFocus() == e;
}

int64_t DrawnWindow::edit_id(const std::string& key)
{
    const HWND e = edit(key);
    return e ? GetDlgCtrlID(e) : 0;
}

// ---- tests

// The window as it is drawn, into a PNG file (the edits' text drawn, not
// theirs)
bool DrawnWindow::snapshot(const std::wstring& path)
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    {
        RECT c{};
        GetClientRect(hwnd_, &c);
        const auto w = static_cast<UINT>(c.right), h = static_cast<UINT>(c.bottom);
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> target;
        ComPtr<ID2D1SolidColorBrush> brush;
        const auto props =
            D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                         D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                         96.f * scale_, 96.f * scale_);
        if (w && h &&
            SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(wic.GetAddressOf()))) &&
            SUCCEEDED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                                        bmp.GetAddressOf())) &&
            SUCCEEDED(d2d_->CreateWicBitmapRenderTarget(bmp.Get(), props, target.GetAddressOf())) &&
            SUCCEEDED(target->CreateSolidColorBrush(D2D1_COLOR_F{0, 0, 0, 1}, brush.GetAddressOf()))) {
            target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            std::swap(rt_, target);
            std::swap(brush_, brush);
            rt_->BeginDraw();
            ui_.snapshot();
            ok = SUCCEEDED(rt_->EndDraw());
            std::swap(rt_, target);
            std::swap(brush_, brush);
        }
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> frame;
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
        ok = ok && SUCCEEDED(wic->CreateStream(stream.GetAddressOf())) &&
             SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
             SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
             SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
             SUCCEEDED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
             SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
             SUCCEEDED(frame->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(frame->Commit()) &&
             SUCCEEDED(enc->Commit());
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return ok;
}

// ---- the window

void DrawnWindow::paint()
{
    if (!rt_)
        make_target();
    if (!rt_)
        return;
    rt_->BeginDraw();
    ui_.paint();
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
        make_target();
        invalidate();
    }
}

// the window's size for a client area of cw x ch pixels
void DrawnWindow::frame_size(int cw, int ch, int& w, int& h)
{
    RECT r{0, 0, cw, ch};
    using Fn = BOOL(WINAPI*)(RECT*, DWORD, BOOL, DWORD, UINT);
    static const auto f = reinterpret_cast<Fn>(reinterpret_cast<void*>(user32_proc("AdjustWindowRectExForDpi")));
    const DWORD style = static_cast<DWORD>(GetWindowLongW(hwnd_, GWL_STYLE));
    if (f)
        f(&r, style, FALSE, 0, dpi_of(hwnd_));
    else
        AdjustWindowRectEx(&r, style, FALSE, 0);
    w = r.right - r.left;
    h = r.bottom - r.top;
}

LRESULT CALLBACK DrawnWindow::edit_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data)
{
    auto* self = reinterpret_cast<DrawnWindow*>(data);
    switch (msg) {
    case WM_GETDLGCODE: return DefSubclassProc(h, msg, wp, lp) | DLGC_WANTALLKEYS;
    case WM_KEYDOWN:
        if (wp == VK_TAB || wp == VK_RETURN || wp == VK_ESCAPE) {
            PostMessageW(self->hwnd_, kEditKey, wp, GetKeyState(VK_SHIFT) < 0);
            return 0;
        }
        break;
    case WM_CHAR:
        if (wp == L'\t' || wp == L'\r' || wp == 27)
            return 0;  // no beep
        break;
    case WM_SETFOCUS:
        for (const auto& [k, e] : self->edits_)
            if (e == h)
                self->ui_.edit_focused(k);
        break;
    case WM_KILLFOCUS: self->invalidate(); break;
    case WM_NCDESTROY: RemoveWindowSubclass(h, &DrawnWindow::edit_proc, 1); break;
    default: break;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

LRESULT CALLBACK DrawnWindow::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    DrawnWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<DrawnWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        self->hwnd_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        // per-monitor v1: the frame scales too (v2 does it itself)
        using Fn = BOOL(WINAPI*)(HWND);
        if (const auto f = reinterpret_cast<Fn>(reinterpret_cast<void*>(user32_proc("EnableNonClientDpiScaling"))))
            f(h);
    } else {
        self = reinterpret_cast<DrawnWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    return self ? self->handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT DrawnWindow::handle(UINT msg, WPARAM wp, LPARAM lp)
{
    const auto mx = [&] { return static_cast<float>(static_cast<short>(LOWORD(lp))) / scale_; };
    const auto my = [&] { return static_cast<float>(static_cast<short>(HIWORD(lp))) / scale_; };
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd_, &ps);
        paint();
        EndPaint(hwnd_, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (hwnd_rt_)
            hwnd_rt_->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
        ui_.resized();
        return 0;
    case WM_GETMINMAXINFO: {
        int w = 0, h = 0;
        frame_size(static_cast<int>(360 * scale_), static_cast<int>(300 * scale_), w, h);
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {w, h};
        return 0;
    }
    case WM_DPICHANGED: {
        apply_dpi();
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        invalidate();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && std::wstring(reinterpret_cast<const wchar_t*>(lp)) == L"ImmersiveColorSet")
            apply_theme();
        break;
    case WM_TIMER:
        if (wp == kTickTimer)
            ui_.tick();
        return 0;
    case WM_MOUSEMOVE:
        // (a leave would come at once for a posted move: the real pointer
        // is elsewhere)
        if (!tracking_ && !test_pointer_) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd_, 0};
            tracking_ = TrackMouseEvent(&t) != 0;
        }
        ui_.mouse_move(mx(), my());
        return 0;
    case WM_MOUSELEAVE:
        tracking_ = false;
        ui_.mouse_leave();
        return 0;
    case WM_LBUTTONDOWN: ui_.mouse_down(mx(), my()); return 0;
    case WM_LBUTTONUP: ui_.mouse_up(mx(), my()); return 0;
    case WM_RBUTTONUP: ui_.right_click(mx(), my()); return 0;
    case WM_CONTEXTMENU:
        if (lp == -1)
            ui_.context_key();
        return 0;
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd_)
            ui_.lost_capture();
        return 0;
    case WM_MOUSEWHEEL: {
        POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
        ScreenToClient(hwnd_, &pt);
        ui_.wheel(static_cast<float>(pt.x) / scale_, static_cast<float>(pt.y) / scale_,
                  -static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA * 48);
        return 0;
    }
    case WM_KEYDOWN: ui_.key(key_of(wp), GetKeyState(VK_SHIFT) < 0); return 0;
    case kEditKey: ui_.key(key_of(wp), lp != 0); return 0;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
        const bool on = IsWindowEnabled(reinterpret_cast<HWND>(lp)) != 0;
        const HDC dc = reinterpret_cast<HDC>(wp);
        SetTextColor(dc, on ? edit_text_ : edit_muted_);
        SetBkColor(dc, on ? edit_bg_ : edit_bg_off_);
        return reinterpret_cast<LRESULT>(on ? edit_brush_ : edit_brush_off_);
    }
    case WM_SETFOCUS: ui_.window_focused(); return 0;
    case kDescribe: *reinterpret_cast<std::string*>(lp) = ui_.describe(); return 1;
    case kRun: (*reinterpret_cast<std::function<void()>*>(lp))(); return 1;
    case kSnapshot: {
        auto* sn = reinterpret_cast<std::pair<std::wstring, bool>*>(lp);
        sn->second = snapshot(sn->first);
        return 1;
    }
    case WM_CLOSE: DestroyWindow(hwnd_); return 0;
    case WM_DESTROY:
        KillTimer(hwnd_, kTickTimer);
        ui_.closing();
        done_ = true;
        return 0;
    default: break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

bool DrawnWindow::run()
{
    if (!make_factories())
        return false;
    per_monitor_dpi();
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = &DrawnWindow::proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW (ANSI here: no UNICODE)
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = kNativeManagerClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    const bool login = ui_.login();
    // the login: a dialog of fixed size; the manager: resizable
    const DWORD style = login ? WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN
                              : WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    if (!CreateWindowExW(0, kNativeManagerClass, widen(ui_.title()).c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, 200,
                         200, nullptr, nullptr, inst, this))
        return false;
    apply_dpi();
    apply_theme();
    // 620 x 560 (the login 420 x 280), centred in the work area of its monitor
    int w = 0, h = 0;
    frame_size(static_cast<int>((login ? 420 : 620) * scale_), static_cast<int>((login ? 280 : 560) * scale_), w, h);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    const RECT& wa = mi.rcWork;
    w = std::min(w, static_cast<int>(wa.right - wa.left));
    h = std::min(h, static_cast<int>(wa.bottom - wa.top));
    SetWindowPos(hwnd_, nullptr, wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    if (!login) {
        ui_.start();
        SetTimer(hwnd_, kTickTimer, 250, nullptr);
    }
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    UpdateWindow(hwnd_);
    if (login) {
        SetForegroundWindow(hwnd_);  // asked for by the user's connection
        ui_.start();                 // the fields, the focus
    }
    native_dialog_shown(hwnd_);
    MSG m;
    while (!done_ && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    for (HGDIOBJ o : {static_cast<HGDIOBJ>(edit_font_), static_cast<HGDIOBJ>(edit_brush_),
                      static_cast<HGDIOBJ>(edit_brush_off_)})
        if (o)
            DeleteObject(o);
    return true;
}

}  // namespace

std::optional<FlatJson> run_native_login(const FlatJson& init)
{
    if (!native_dialogs_available())
        return std::nullopt;
    DrawnWindow w(init);
    if (!w.run())
        return std::nullopt;
    return w.login_answer();
}

bool run_native_manager(const std::string& title, WebApp& app)
{
    if (!native_dialogs_available())
        return false;
    DrawnWindow w(app, title);
    return w.run();
}

bool native_manager_snapshot(void* hwnd, const std::string& png)
{
    std::pair<std::wstring, bool> sn{widen(png), false};
    SendMessageW(static_cast<HWND>(hwnd), kSnapshot, 0, reinterpret_cast<LPARAM>(&sn));
    return sn.second;
}

namespace {

DrawnWindow* window_of(void* hwnd)
{
    return reinterpret_cast<DrawnWindow*>(GetWindowLongPtrW(static_cast<HWND>(hwnd), GWLP_USERDATA));
}

// f on the window's thread
void run_on(void* hwnd, std::function<void()> f)
{
    SendMessageW(static_cast<HWND>(hwnd), kRun, 0, reinterpret_cast<LPARAM>(&f));
}

}  // namespace

void native_test_move(void* hwnd, int x, int y)
{
    run_on(hwnd, [hwnd] {
        if (DrawnWindow* w = window_of(hwnd))
            w->test_pointer();
    });
    PostMessageW(static_cast<HWND>(hwnd), WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
}

void native_test_click(void* hwnd, int x, int y, bool right)
{
    const HWND h = static_cast<HWND>(hwnd);
    const LPARAM lp = MAKELPARAM(x, y);
    PostMessageW(h, right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN, right ? MK_RBUTTON : MK_LBUTTON, lp);
    PostMessageW(h, right ? WM_RBUTTONUP : WM_LBUTTONUP, 0, lp);
}

void native_test_key(void* hwnd, Key k)
{
    WPARAM vk = 0;
    switch (k) {
    case Key::Tab: vk = VK_TAB; break;
    case Key::Enter: vk = VK_RETURN; break;
    case Key::Escape: vk = VK_ESCAPE; break;
    case Key::Space: vk = VK_SPACE; break;
    case Key::Up: vk = VK_UP; break;
    case Key::Down: vk = VK_DOWN; break;
    case Key::Left: vk = VK_LEFT; break;
    case Key::Right: vk = VK_RIGHT; break;
    case Key::Home: vk = VK_HOME; break;
    case Key::End: vk = VK_END; break;
    case Key::Delete: vk = VK_DELETE; break;
    case Key::Back: vk = VK_BACK; break;
    default: return;
    }
    // to the focused window of the window's thread, as typed
    const HWND h = static_cast<HWND>(hwnd);
    GUITHREADINFO g{sizeof g};
    GetGUIThreadInfo(GetWindowThreadProcessId(h, nullptr), &g);
    PostMessageW(g.hwndFocus ? g.hwndFocus : h, WM_KEYDOWN, vk, 0);
}

void native_test_set_text(void* hwnd, const std::string& key, const std::string& text)
{
    run_on(hwnd, [&] { window_of(hwnd)->test_set_text(key, text); });
}

std::string native_test_focus(void* hwnd)
{
    std::string k;
    run_on(hwnd, [&] { k = window_of(hwnd)->test_focus(); });
    return k;
}

void native_test_close(void* hwnd)
{
    PostMessageW(static_cast<HWND>(hwnd), WM_CLOSE, 0, 0);
}

void native_test_theme_changed(void* hwnd)
{
    run_on(hwnd, [&] { window_of(hwnd)->test_theme(); });
}

std::string native_manager_describe(void* hwnd)
{
    std::string s;
    SendMessageW(static_cast<HWND>(hwnd), kDescribe, 0, reinterpret_cast<LPARAM>(&s));
    return s;
}

}  // namespace urdpc
