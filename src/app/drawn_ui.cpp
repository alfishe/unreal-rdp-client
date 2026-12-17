// SPDX-License-Identifier: GPL-3.0-or-later
// The drawn windows' shared part (app/drawn_ui.h): the scene, the input,
// the pages' logic, the tests' description.
#include "app/drawn_ui.h"

#include "app/native_dialog.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace urdpc {

// ---- colours: the pages', light and dark

Color rgb(uint32_t hex, float a)
{
    return {static_cast<float>((hex >> 16) & 255) / 255.f, static_cast<float>((hex >> 8) & 255) / 255.f,
            static_cast<float>(hex & 255) / 255.f, a};
}

Color faded(Color c, float k)
{
    c.a *= k;
    return c;
}

Color over(Color top, Color base)
{
    auto ch = [&](float t, float b) { return t * top.a + b * (1 - top.a); };
    return {ch(top.r, base.r), ch(top.g, base.g), ch(top.b, base.b), 1};
}

Theme make_theme(bool dark)
{
    Theme t;
    t.dark = dark;
    const Color white = rgb(0xffffff), black = rgb(0);
    auto a = [](Color c, float alpha) { return Color{c.r, c.g, c.b, alpha}; };
    if (!dark) {
        t.window = rgb(0xffffff);
        t.text = rgb(0x1d1d1f);
        t.muted = rgb(0x6e6e73);
        t.line = a(black, .1f);
        t.field = a(white, .9f);
        t.field_line = a(black, .14f);
        t.accent = rgb(0x0a66d8);
        t.focus = rgb(0x0a66d8, .4f);
        t.hover = a(black, .05f);
        t.selected = rgb(0x0a66d8, .14f);
        t.error = rgb(0xc0261d);
        t.ok = rgb(0x26a34a);
        t.button = a(white, .95f);
        t.menu = rgb(0xf6f6f6, .98f);
        t.sheet = rgb(0xf4f4f6);
    } else {
        t.window = rgb(0x1e1e1e);
        t.text = rgb(0xf2f2f7);
        t.muted = rgb(0x98989d);
        t.line = a(white, .1f);
        t.field = a(white, .06f);
        t.field_line = a(white, .16f);
        t.accent = rgb(0x2f7cf6);
        t.focus = rgb(0x2f7cf6, .55f);
        t.hover = a(white, .06f);
        t.selected = rgb(0x2f7cf6, .25f);
        t.error = rgb(0xff6961);
        t.ok = rgb(0x32d74b);
        t.button = a(white, .12f);
        t.menu = rgb(0x2c2c2e, .98f);
        t.sheet = rgb(0x2a2a2c);
    }
    return t;
}

Rect Rect::clip(const Rect& o) const
{
    return {std::max(l, o.l), std::max(t, o.t), std::min(r, o.r), std::min(b, o.b)};
}

Rect rect_at(float x, float y, float w, float h)
{
    return {x, y, x + w, y + h};
}

namespace {

std::function<void(void*)>& shown_hook()
{
    static std::function<void(void*)> h;
    return h;
}

}  // namespace

void set_native_dialog_hook(std::function<void(void*)> h)
{
    shown_hook() = std::move(h);
}

void native_dialog_shown(void* window)
{
    if (shown_hook())
        shown_hook()(window);
}

void secure_zero(void* p, size_t n)
{
    volatile unsigned char* c = static_cast<volatile unsigned char*>(p);
    while (n--)
        *c++ = 0;
}

namespace {

// ---- the page's logic (ui/manager.html's Logic)

std::string title_of(const Json& p)
{
    return p.str("name").empty() ? p.str("host") : p.str("name");
}

std::string subtitle(const Json& p)
{
    const int64_t port = p.num("port").value_or(3389);
    const std::string addr = port && port != 3389 ? p.str("host") + ":" + std::to_string(port) : p.str("host");
    // a temporary entry (a session without a profile, app/manager.h) says so
    return (p.str("user").empty() ? addr : p.str("user") + " @ " + addr) +
           (p.flag("temporary", false) ? " \xc2\xb7 not saved" : "");
}

// a running connection's phase as the session wrote it (connected only once
// the desktop shows; app/session_phase.h), as ui/manager.html's phaseText
std::string phase_text(const std::string& phase)
{
    if (phase == "connected")
        return "Connected";
    if (phase == "certificate")
        return "Waiting: the server's certificate changed";
    if (phase == "login")
        return "Waiting for the login";
    return "Connecting\xe2\x80\xa6";
}

std::string state_text(const Json& p)
{
    if (p.flag("running", false))
        return phase_text(p.str("phase"));
    return p.str("error");
}

std::string trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool all_digits(const std::string& s, bool minus = false)
{
    if (s.empty())
        return false;
    size_t i = minus && s[0] == '-' ? 1 : 0;
    if (i == s.size())
        return false;
    for (; i < s.size(); i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

std::string lower(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return s;
}

}  // namespace

// ---- the window's life

DrawnUi::DrawnUi(DrawnHost& host, WebApp& app, std::string title) : host_(host), app_(&app), title_(std::move(title))
{
}

DrawnUi::DrawnUi(DrawnHost& host, const FlatJson& init) : host_(host), title_("urdpc"), login_(true), login_init_(init)
{
}

void DrawnUi::set_theme(bool dark, std::optional<Color> window)
{
    th_ = make_theme(dark);
    if (window)
        th_.window = *window;
    host_.edit_colors(th_, edit_base());
    host_.invalidate();
}

void DrawnUi::start()
{
    if (!login_) {
        Json ready = Json::object();
        ready.set("cmd", Json::string("ready"));
        send(ready);
        return;
    }
    auto str = [&](const char* k) {
        const auto it = login_init_.strings.find(k);
        return it == login_init_.strings.end() ? std::string() : it->second;
    };
    login_server_ = str("server");
    login_error_ = str("error");
    make_edit("user", false, "");
    make_edit("password", true, "");
    host_.limit_edit("user", 256);
    host_.set_edit_text("user", str("user"));
    const auto r = login_init_.flags.find("remember");
    checks_["remember"] = r == login_init_.flags.end() || r->second;
    host_.edit_colors(th_, edit_base());
    set_focus(str("user").empty() ? "edit:user" : "edit:password");
}

void DrawnUi::paint()
{
    draw_ = true;
    scene();
    draw_ = false;
}

void DrawnUi::snapshot()
{
    snapshot_ = true;
    paint();
    snapshot_ = false;
}

void DrawnUi::tick()
{
    std::vector<std::string> out;
    if (app_)
        app_->on_tick(&out);
    take(out);
}

void DrawnUi::mouse_leave()
{
    if (!fade_area_.empty()) {
        fade_hide(fade_area_);
        fade_area_.clear();
    }
    if (dragging_.empty() && !hover_.empty()) {
        hover_.clear();
        host_.invalidate();
    }
    if (!tooltip_.empty()) {
        tooltip_.clear();
        host_.tooltip("");
    }
}

void DrawnUi::lost_capture()
{
    dragging_.clear();
    pressed_.clear();
}

void DrawnUi::resized()
{
    close_menu();  // as the page on resize
    drop_key_.clear();
    host_.invalidate();
}

void DrawnUi::edit_focused(const std::string& key)
{
    focus_ = "edit:" + key;
    host_.invalidate();
}

void DrawnUi::window_focused()
{
    if (focus_.rfind("edit:", 0) == 0) {
        const std::string key = focus_.substr(5);
        if (edits_.count(key))
            host_.focus_edit(key, false);
    }
}

void DrawnUi::closing()
{
    destroy_edits();
}

// ---- the manager's messages

std::vector<Json> DrawnUi::send(const Json& msg)
{
    std::vector<std::string> out;
    if (!app_)
        return {};
    app_->on_message(to_json(msg), &out);
    std::vector<Json> rest;
    take(out, &rest);
    return rest;
}

void DrawnUi::take(const std::vector<std::string>& out, std::vector<Json>* rest)
{
    for (const auto& s : out) {
        auto j = parse_json(s);
        if (!j || j->type != Json::Type::Object)
            continue;
        const std::string type = j->str("type");
        if (type == "state") {
            show_state(*j);
        } else if (type == "saved") {
            if (editing_)
                close_edit();
        } else if (type == "form_error") {
            if (editing_)
                edit_error_ = j->str("text");
            host_.invalidate();
        }
        if (rest)
            rest->push_back(std::move(*j));
    }
}

const Json& DrawnUi::profiles() const
{
    static const Json none = Json::array();
    const Json* p = state_.get("profiles");
    return p && p->type == Json::Type::Array ? *p : none;
}

const Json* DrawnUi::profile(const std::string& id) const
{
    for (const auto& p : profiles().items)
        if (p.str("id") == id)
            return &p;
    return nullptr;
}

void DrawnUi::show_state(const Json& st)
{
    state_ = st;
    if (!deleting_.empty() && !profile(deleting_))
        close_delete();
    if (!menu_for_.empty() && !profile(menu_for_))
        close_menu();
    if (!focus_item_.empty() && !profile(focus_item_))
        focus_item_.clear();
    host_.invalidate();
}

// ---- drawing primitives

void DrawnUi::fill(const Rect& r, Color c, float radius)
{
    if (draw_)
        host_.fill(r, c, radius);
}

void DrawnUi::stroke(const Rect& r, Color c, float radius, float width)
{
    if (draw_)
        host_.stroke(r, c, radius, width);
}

void DrawnUi::line(float x0, float y0, float x1, float y1, Color c, float width, bool round)
{
    if (draw_)
        host_.line(x0, y0, x1, y1, c, width, round);
}

void DrawnUi::hline(float x0, float x1, float y, Color c)
{
    fill({x0, y, x1, y + 1}, c);
}

// CSS's box-shadow: 0 dy blur rgba(0, 0, 0, alpha): a Gaussian of sigma
// blur / 2 around the box, by rounded layers whose stacked cover follows
// it (half at the edge, nothing a few sigmas out)
void DrawnUi::shadow(const Rect& r, float radius, float blur, float dy, float alpha)
{
    if (!draw_ || blur <= 0)
        return;
    const float sigma = blur / 2;
    if (host_.shadow({r.l, r.t + dy, r.r, r.b + dy}, radius, sigma, {0, 0, 0, alpha}))
        return;
    // layers of rounded boxes (thinner ones lose their alpha steps below
    // 1/255 in 8-bit surfaces: the host's own blur is the exact way)
    constexpr int kLayers = 14;
    const float lo = -sigma, hi = 2.5f * sigma;
    auto cover = [&](float x) { return alpha * 0.5f * std::erfc(x / (sigma * 1.41421356f)); };
    float outer = 0;  // the cover out of the layers drawn
    for (int k = kLayers; k >= 1; k--) {
        const float e = lo + (hi - lo) * static_cast<float>(k) / kLayers;
        const float mid = e - (hi - lo) / kLayers / 2;
        const float c = cover(mid);
        const float a = 1 - (1 - c) / (1 - outer);
        outer = c;
        if (a <= 0)
            continue;
        fill({r.l - e, r.t - e + dy, r.r + e, r.b + e + dy}, {0, 0, 0, a}, std::max(0.f, radius + e));
    }
}

void DrawnUi::text(const std::string& s, const Font& f, const Rect& r, Color c, Align a, bool wrap)
{
    if (draw_ && !s.empty())
        host_.text(s, f, r, c, a, wrap);
}

void DrawnUi::target(const std::string& name, const Rect& r, bool enabled)
{
    Target t{name, r, enabled};
    if (clipping_)
        t.clip = body_view_;
    targets_.push_back(t);
}

void DrawnUi::focus_ring(const Rect& r, float radius, float width)
{
    stroke({r.l - width, r.t - width, r.r + width, r.b + width}, th_.focus, radius + width, width);
}

// ---- the scene

void DrawnUi::scene()
{
    W_ = host_.width();
    H_ = host_.height();
    targets_.clear();
    order_.clear();
    if (draw_)
        host_.clear(th_.window);
    if (login_)
        return login_scene();
    bar();
    float y = 35;
    const std::string notice = (state_.str("notice"));
    if (!notice.empty()) {
        const float th = text_height(notice, Font{13, 400}, W_ - 24 - 22);
        const Rect n{12, y + 8, W_ - 12, y + 8 + th + 14};
        stroke(n, th_.error, 6);
        text(notice, Font{13, 400}, n.inset(11, 7), th_.error, Align::Leading,
             true);
        y = n.b;
    }
    // the page's status bar: a 1 px rule, padding 3 / 4, an 11 px line
    const float status_h = std::round(1 + 3 + css_line(11 * 1.35f) + 4);
    machines({0, y, W_, H_ - status_h});
    status_bar({0, H_ - status_h, W_, H_});
    if (menu_ != Menu::None)
        menu();
    if (editing_)
        edit_sheet();
    if (!deleting_.empty())
        delete_sheet();
    if (!drop_key_.empty())
        dropdown();
}

void DrawnUi::relayout()
{
    const bool d = draw_;
    draw_ = false;
    scene();
    draw_ = d;
}

void DrawnUi::bar()
{
    text((title_), Font{13, 600}, {12, 2, W_ - 120, 26}, th_.text);
    const bool list = state_.str("view") == "list";
    const bool writable = state_.flag("writable", true);
    struct Tool
    {
        const char* name;
        bool pressed, enabled;
    } tools[] = {{"tool:add", false, writable}, {"tool:icons", !list, true}, {"tool:list", list, true}};
    float x = W_ - 12 - 28 * 3 - 6 * 2;
    for (const auto& t : tools) {
        const Rect r = rect_at(x, 2, 28, 24);
        x += 34;
        if (!modal())  // under a sheet: drawn, not clickable
            target(t.name, r, t.enabled);
        if (t.pressed)
            fill(r, th_.selected, 6);
        else if (hover_ == t.name && t.enabled)
            fill(r, th_.hover, 6);
        if (focused(t.name))
            focus_ring(r, 6, 2);
        const Color ink = faded(th_.text, t.enabled ? 1.f : .4f);
        const float cx = r.l + 14, cy = r.t + 12;  // a 16 x 16 icon around it
        if (std::string(t.name) == "tool:add") {
            line(cx, cy - 5, cx, cy + 5, ink, 1.6f, true);
            line(cx - 5, cy, cx + 5, cy, ink, 1.6f, true);
        } else if (std::string(t.name) == "tool:icons") {
            for (const float dx : {-6.f, 1.f})
                for (const float dy : {-6.f, 1.f})
                    fill(rect_at(cx + dx, cy + dy, 5, 5), ink, 1);
        } else {
            for (const float dy : {-5.f, -1.f, 3.f})
                fill(rect_at(cx - 6, cy + dy, 12, 2), ink, 1);
        }
    }
    hline(0, W_, 34, th_.line);
}

void DrawnUi::pc_icon(const Rect& r, bool running, bool failed, bool list)
{
    const float s = r.w() / 48.f;
    auto px = [&](float x, float y, float w, float h) { return rect_at(r.l + x * s, r.t + y * s, w * s, h * s); };
    fill(px(4, 7, 40, 28), rgb(0x2b6fd6), 3 * s);
    fill(px(7, 10, 34, 22), rgb(0x7fb6ff), 1.5f * s);
    if (draw_) {
        // M7 26l9-8 7 6 5-4 13 10v2H7z, the picture on the screen
        std::vector<std::pair<float, float>> pts;
        for (const auto& [x, y] : {std::pair<float, float>{7.f, 26.f}, {16.f, 18.f}, {23.f, 24.f}, {28.f, 20.f}, {41.f, 30.f}, {41.f, 32.f}, {7.f, 32.f}})
            pts.push_back({r.l + x * s, r.t + y * s});
        host_.polygon(pts, rgb(0xcfe4ff, .9f));
    }
    fill(px(20, 35, 8, 5), rgb(0x8a8f98));
    fill(px(14, 40, 20, 3), rgb(0xa7acb4), 1.5f * s);
    if (running) {
        const float d = list ? 9.f : 11.f, right = list ? -3.f : -2.f, bottom = list ? 0.f : 2.f;
        const Rect dot{r.r - right - d, r.b - bottom - d, r.r - right, r.b - bottom};
        fill(dot, th_.sheet, d / 2);
        fill(dot.inset(2), th_.ok, d / 2 - 2);
    } else if (failed) {
        const Rect b{r.r + 3 - 14, r.b - 14, r.r + 3, r.b};
        fill(b, th_.error, 7);
        text("!", Font{10, 700}, b, rgb(0xffffff), Align::Center);
    }
}

void DrawnUi::machines(const Rect& area)
{
    main_view_ = area;
    const bool modal = this->modal();
    if (!modal)
        target("main", area);
    const Json& ps = profiles();
    if (ps.items.empty()) {
        content_h_ = 0;
        scroll_ = 0;
        const std::string e = state_.flag("writable", true) ? "No saved connections. Add one with +."
                                                             : "No saved connections.";
        text(e, Font{13, 400}, rect_at(area.l + 10, area.t + 10 + 60, area.w() - 20, 18),
             th_.muted, Align::Center);
        return;
    }
    const bool list = state_.str("view") == "list";
    const Font fname = Font{13, 500, list ? 0.f : 16.f};
    const Font fsub = Font{11, 400};
    // positions in the content (scroll 0)
    struct Placed
    {
        const Json* p;
        Rect r;
        float name_h;
    };
    std::vector<Placed> placed;
    const float pad = 10;
    float content = pad;
    if (list) {
        float y = pad;
        for (const auto& p : ps.items) {
            // the page's item: a 1 px border, padding 5 / 8, its two lines; 1 px apart
            const float rh = 12 + css_line(13 * 1.35f) + css_line(11 * 1.35f);
            placed.push_back({&p, rect_at(pad, std::round(y), area.w() - 2 * pad, std::round(y + rh) - std::round(y)), 0});
            y += rh + 1;
        }
        content = y - 1 + pad;
        cols_ = 1;
    } else {
        const int cols = std::max(1, static_cast<int>((area.w() - 2 * pad + 6) / 118));
        cols_ = cols;
        float y = pad;
        for (size_t i = 0; i < ps.items.size(); i += static_cast<size_t>(cols)) {
            float row_h = 112;
            std::vector<Placed> row;
            for (size_t j = i; j < std::min(ps.items.size(), i + static_cast<size_t>(cols)); j++) {
                const Json& p = ps.items[j];
                const float nh = std::max(16.f, text_height((title_of(p)), fname, 102, 32));
                // the page's item: a 1 px border, padding 10 / 8, the icon, 6, the name, the sub line
                row_h = std::max(row_h, std::round(1 + 10 + 48 + 6 + nh + css_line(11 * 1.35f) + 8 + 1));
                row.push_back({&p, rect_at(pad + static_cast<float>(j - i) * 118, y, 112, 0), nh});
            }
            for (auto& r : row) {
                r.r.b = r.r.t + row_h;
                placed.push_back(r);
            }
            y += row_h + 6;
        }
        content = y - 6 + pad;
    }
    content_h_ = content;
    scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, content - area.h()));
    if (draw_)
        host_.push_clip(area);
    for (const auto& pl : placed) {
        const Json& p = *pl.p;
        const std::string id = p.str("id");
        const Rect r{pl.r.l + area.l, pl.r.t + area.t - scroll_, pl.r.r + area.l, pl.r.b + area.t - scroll_};
        const std::string name = "item:" + id;
        if (!modal) {
            Target t{name, r, true};
            t.clip = area;
            targets_.push_back(t);
        }
        if (r.b < area.t || r.t > area.b)
            continue;
        const bool running = p.flag("running", false);
        const bool failed = !running && !p.str("error").empty();
        const float radius = list ? 6.f : 8.f;
        const bool kb_focus = keyboard_ && focus_ == "items" && focus_item_ == id && menu_ == Menu::None && !modal;
        if ((menu_ == Menu::Item && menu_for_ == id) || kb_focus)
            fill(r, th_.selected, radius);
        else if (hover_ == name)
            fill(r, th_.hover, radius);
        if (kb_focus)
            stroke({r.l - 2, r.t - 2, r.r + 2, r.b + 2}, th_.focus, radius + 2, 2);
        const std::string title = (title_of(p));
        if (list) {
            // the content box (border and padding: 6 down, 9 in), the icon centred in its lines
            const float l13 = css_line(13 * 1.35f), l11 = css_line(11 * 1.35f);
            const Rect icon = rect_at(r.l + 9, std::round(r.t + 6 + (l13 + l11 - 26) / 2), 26, 26);
            pc_icon(icon, running, failed, true);
            const std::string st = (state_text(p));
            const float sw = st.empty() ? 0 : std::min(text_width(st, fsub), r.w() / 2);
            const float tx = icon.r + 10, tr = r.r - 8 - (sw > 0 ? sw + 10 : 0);
            const float top = r.t + 6;
            text(title, fname, {tx, top, tr, top + l13}, th_.text);
            text((subtitle(p)), fsub, {tx, top + l13, tr, top + l13 + l11}, th_.muted);
            if (sw > 0)
                text(st, fsub, {r.r - 8 - sw, r.t, r.r - 8, r.b}, running ? th_.ok : failed ? th_.error : th_.muted,
                     Align::Trailing);
        } else {
            const Rect icon = rect_at(r.l + (112 - 48) / 2, r.t + 11, 48, 48);
            pc_icon(icon, running, failed, false);
            const float ny = icon.b + 6;
            // the content box: 112 less the border and the padding, 102
            text(title, fname, {r.l + 5, ny, r.r - 5, ny + pl.name_h + 1}, th_.text, Align::Center, true);
            const std::string sub = (failed ? p.str("error") : subtitle(p));
            text(sub, fsub, {r.l + 5, ny + pl.name_h, r.r - 5, ny + pl.name_h + css_line(11 * 1.35f)}, failed ? th_.error : th_.muted,
                 Align::Center);
        }
    }
    if (draw_)
        host_.pop_clip();
    scrollbar("scroll:main", area, content, scroll_);
}

void DrawnUi::thumb_metrics(const Rect& view, float content, float* len, float* travel) const
{
    if (kAdwaitaControls) {
        const float track = view.h();
        *len = std::max(40.f, std::round(track * view.h() / content));
        *travel = track - *len;
    } else {
        const float track = view.h() - 4;
        *len = std::max(24.f, track * view.h() / content);
        *travel = track - *len;
    }
}

void DrawnUi::fade_show(const std::string& name)
{
    Fade& f = fades_[name];
    if (!f.present || (f.running && f.target == 1))
        return;
    f.running = false;
    f.source = f.current;
    f.target = 1;
    if (f.current != 1) {
        f.start = Clock::now();
        f.end = f.start + std::chrono::seconds(1);
        f.running = true;
        host_.invalidate();
    } else {
        fade_hide(name);
    }
}

void DrawnUi::fade_hide(const std::string& name)
{
    Fade& f = fades_[name];
    if (f.running && f.target == 0)
        return;
    f.running = false;
    if (!f.present)
        return;
    f.source = f.current;
    f.target = 0;
    if (f.current == 0)
        return;
    // WebKit's: the start 2 s on, the end 2 + 1 + 2 s on
    f.start = Clock::now() + std::chrono::seconds(2);
    f.end = f.start + std::chrono::seconds(3);
    f.running = true;
    host_.redraw_in(2000);
}

double DrawnUi::fade_now(const std::string& name)
{
    Fade& f = fades_[name];
    if (!f.running)
        return f.current;
    const auto now = Clock::now();
    if (now < f.start) {
        host_.redraw_in(static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(f.start - now).count() + 1));
        return f.current;
    }
    double p = 1;
    if (now < f.end)
        p = std::chrono::duration<double>(now - f.start).count() / std::chrono::duration<double>(f.end - f.start).count();
    const double q = p - 1;  // easeOutCubic
    f.current = f.source + (q * q * q + 1) * (f.target - f.source);
    if (f.current != f.target) {
        host_.redraw_in(16);
    } else {
        f.running = false;
        fade_hide(name);
    }
    return f.current;
}

void DrawnUi::scrollbar(const std::string& name, const Rect& view, float content, float scroll)
{
    const bool scrolls = content > view.h() + 0.5f;
    if (kAdwaitaControls) {
        Fade& f = fades_[name];
        if (scrolls && !f.present) {  // didAddVerticalScrollbar
            f.present = true;
            f.current = 1;
            f.running = false;
            fade_hide(name);
        } else if (!scrolls && f.present) {
            f = Fade{};
        }
    }
    if (!scrolls)
        return;
    float len = 0, travel = 0;
    thumb_metrics(view, content, &len, &travel);
    if (kAdwaitaControls) {
        // AdwaitaScrollbarPainter: a 21 px strip at the right; a 3 px thumb
        // 3 from the edge, 7 from the ends, or with the mouse over the strip
        // an 8 px one on a trough; each with a 1 px rim
        const std::string bar = "bar:" + name.substr(7);
        const float pos = std::round(travel * scroll / (content - view.h()));
        const Rect strip{view.r - 21, view.t, view.r, view.b};
        const bool over = hover_ == bar || hover_ == name || dragging_ == name;
        const float op = static_cast<float>(fade_now(name));
        const bool dark = th_.dark;
        const Color ink = dark ? rgb(0xffffff) : rgb(0x000000);
        const Color rim = dark ? Color{0, 0, 0, 51 / 255.f} : Color{1, 1, 1, 102 / 255.f};
        auto ringed = [&](const Rect& r, float radius, Color in) {
            // the fill, then the rim between it and it inflated by 1
            if (op <= 0)
                return;
            fill(r, faded(in, op), radius);
            stroke({r.l - .5f, r.t - .5f, r.r + .5f, r.b + .5f}, faded(rim, op), radius + .5f, 1);
        };
        if (over) {
            const Rect trough{view.r - 14, view.t + 7, view.r - 6, view.b - 7};
            ringed(trough, 4, faded(ink, 25 / 255.f));
            const Rect thumb{view.r - 14, view.t + pos + 7, view.r - 6, view.t + pos + len - 7};
            const float a = dragging_ == name ? 153.f : hover_ == name ? 102.f : 51.f;
            ringed(thumb, 4, faded(ink, a / 255.f));
            target(bar, strip);
            target(name, {strip.l, thumb.t, strip.r, thumb.b});
        } else {
            const Rect thumb{view.r - 6, view.t + pos + 7, view.r - 3, view.t + pos + len - 7};
            ringed(thumb, 1, faded(ink, 51 / 255.f));
            target(bar, strip);
            target(name, {strip.l, thumb.t, strip.r, thumb.b});
        }
        return;
    }
    const float at = view.t + 2 + travel * scroll / (content - view.h());
    const Rect thumb{view.r - 9, at, view.r - 3, at + len};
    fill(thumb, faded(th_.muted, hover_ == name || dragging_ == name ? .7f : .4f), 3);
    target(name, {thumb.l - 3, thumb.t, thumb.r + 3, thumb.b});
}

void DrawnUi::status_texts(std::string& left, bool& err, std::string& count) const
{
    std::string id;
    if (hover_.rfind("item:", 0) == 0)
        id = hover_.substr(5);
    else if (focus_ == "items" && !menu_has_focus())
        id = focus_item_;
    const Json* p = id.empty() || modal() ? nullptr : profile(id);
    left.clear();
    err = false;
    if (p) {
        const std::string addr = subtitle(*p);
        if (p->flag("running", false) && p->str("phase") == "connected")
            left = (title_of(*p) + " \xe2\x80\x94 connected to " + addr);
        else if (p->flag("running", false))
            left = (title_of(*p) + " \xe2\x80\x94 " + phase_text(p->str("phase")) + " (" + addr + ")");
        else if (!p->str("error").empty())
            left = (title_of(*p) + " \xe2\x80\x94 " + p->str("error")), err = true;
        else
            left = (title_of(*p) + " \xe2\x80\x94 " + addr);
    } else if (!state_.flag("writable", true)) {
        left = "Settings are read only";
    }
    const size_t n = profiles().items.size();
    size_t on = 0;
    for (const auto& q : profiles().items)
        on += q.flag("running", false) && q.str("phase") == "connected";
    count.clear();
    if (n)
        count = (n == 1 ? std::string("1 connection") : std::to_string(n) + " connections") +
                (on ? ", " + std::to_string(on) + " connected" : "");
}

void DrawnUi::status_bar(const Rect& area)
{
    hline(0, W_, area.t, th_.line);
    std::string left, count;
    bool err = false;
    status_texts(left, err, count);
    const Font f = Font{11, 400};
    const float cw = count.empty() ? 0 : text_width(count, f);
    text(count, f, {W_ - 12 - cw, area.t + 1, W_ - 12, area.b}, th_.muted);
    text(left, f, {12, area.t + 1, W_ - 12 - cw - (cw > 0 ? 12 : 0), area.b}, err ? th_.error : th_.muted);
}

void DrawnUi::menu()
{
    struct Item
    {
        const char* name;
        std::string label;
        bool enabled, danger, sep_before;
    };
    std::vector<Item> items;
    const bool writable = state_.flag("writable", true);
    if (menu_ == Menu::Item) {
        const Json* p = profile(menu_for_);
        const bool running = p && p->flag("running", false);
        items = {{"menu:connect", running ? "Show" : "Connect", true, false, false},
                 {"menu:disconnect", "Disconnect", running, false, false}};
        // a temporary entry: shown, ended or saved; no settings of its own
        if (p && p->flag("temporary", false))
            items.push_back({"menu:keep", "Save as connection", writable, false, true});
        else
            items.insert(items.end(), {{"menu:edit", "Settings\xe2\x80\xa6", writable, false, true},
                                       {"menu:duplicate", "Duplicate", writable, false, false},
                                       {"menu:delete", "Delete", writable, true, false}});
    } else {
        items = {{"menu:add", "New connection\xe2\x80\xa6", writable, false, false},
                 {"menu:icons", "View as icons", true, false, true},
                 {"menu:list", "View as list", true, false, false}};
    }
    // the page's menu: a 1 px border, padding 4; buttons of padding 3 / 10 and
    // a 13 px line; a rule of 1 px with 4 above and below
    const Font f = Font{13, 400};
    const float kItemH = 3 + css_line(13 * 1.35f) + 3;
    float w = 170;
    float h = 10;
    for (const auto& i : items) {
        w = std::max(w, std::ceil(text_width(i.label, f)) + 30);
        h += kItemH + (i.sep_before ? 9 : 0);
    }
    h = std::round(h);
    const float left = std::max(4.f, std::min(menu_x_, W_ - w - 4)), top = std::max(4.f, std::min(menu_y_, H_ - h - 4));
    const Rect m = rect_at(left, top, w, h);
    shadow(m, 7, 24, 6, .25f);
    fill(m, th_.menu, 7);
    stroke(m, th_.line, 7);
    target("menu", m);  // a click on the menu's padding keeps it open
    menu_items_.clear();
    float y = top + 5;
    for (const auto& i : items) {
        if (i.sep_before) {
            hline(left + 11, left + w - 11, std::round(y + 4), th_.line);
            y += 9;
        }
        // snapped to pixels, as WebKit paints the boxes
        const Rect r = rect_at(left + 5, std::round(y), w - 10, std::round(y + kItemH) - std::round(y));
        y += kItemH;
        target(i.name, r, i.enabled);
        if (i.enabled)
            menu_items_.push_back(i.name);
        // :hover and :focus, both lit at once as on the page
        const bool lit = i.enabled && (hover_ == i.name || menu_focus_ == i.name);
        if (lit)
            fill(r, th_.accent, 4);
        const Color ink = !i.enabled ? faded(th_.text, .4f)
                                 : lit      ? rgb(0xffffff)
                                 : i.danger ? th_.error
                                            : th_.text;
        text(i.label, f, r.inset(10, 0), ink);
    }
}

// ---- the sheets' controls

void DrawnUi::field_frame(const std::string& key, const Rect& r, bool enabled)
{
    fill(r, faded(th_.field, enabled ? 1.f : .45f), 5);
    const bool foc = focus_ == key;
    stroke(r, foc ? th_.accent : faded(th_.field_line, enabled ? 1.f : .45f), 5);
    if (foc)
        focus_ring(r, 5, 3);
}

void DrawnUi::edit_at(const std::string& key, const Rect& r, bool visible, bool spin)
{
    const auto it = edits_.find(key);
    if (it == edits_.end())
        return;
    const bool enabled = it->second.enabled;
    if (measure_)
        return;
    seen_edits_.insert(key);
    // a number field's spin buttons (WebKitGTK's): the text stops before them
    const bool spins = spin && kAdwaitaControls;
    // the text from the CSS border 1 + padding 7 (WebKitGTK puts it there;
    // the other hosts' fields were matched at 7)
    const float tl = r.l + (kAdwaitaControls ? 8 : 7), tr = r.r - 7 - (spins ? 17 : 0);
    if (visible) {
        field_frame("edit:" + key, r, enabled);
        target("edit:" + key, r, enabled);
        if (enabled)
            order_.push_back("edit:" + key);
        if (spins)
            spin_buttons(key, r, enabled);
    }
    // The field sits in the frame, its text centred; where it would show
    // only in part (scrolled) or under a select's list, it hides and its
    // text is drawn.
    const bool whole = r.t >= body_view_.t - 0.5f && r.b <= body_view_.b + 0.5f;
    const bool live = visible && whole && drop_key_.empty() && !snapshot_;
    if (live) {
        host_.place_edit(key, {tl, r.t, tr, r.b});
        return;
    }
    if (!snapshot_)
        host_.hide_edit(key);
    if (!visible || !draw_)
        return;
    std::string t = host_.edit_text(key);
    Color ink = faded(th_.text, enabled ? 1.f : .45f);
    if (t.empty()) {
        t = it->second.cue;
        // WebKitGTK's ::placeholder is darkGray in either theme
        ink = faded(kAdwaitaControls ? rgb(0xa9a9a9) : th_.muted, enabled ? 1.f : .45f);
    } else if (it->second.password) {
        size_t n = 0;  // characters, not bytes
        for (const char ch : t)
            n += (static_cast<unsigned char>(ch) & 0xc0) != 0x80;
        secure_zero(t.data(), t.size());
        t.clear();
        for (size_t i = 0; i < n; i++)
            t += "\xe2\x97\x8f";  // U+25CF
    }
    text(t, Font{13, 400}, {tl, r.t, tr, r.b}, ink);
    secure_zero(t.data(), t.size());
}

// WebKit's Adwaita arrow (paintArrow): a triangle on a 16 grid, scaled to
// the square in r's middle
void DrawnUi::adw_arrow(const Rect& r, bool up, Color c)
{
    const float size = std::min(r.w(), r.h());
    const float ox = r.l + (r.w() - size) / 2, oy = r.t + (r.h() - size) / 2, k = size / 16;
    auto p = [&](float x, float y) { return std::pair<float, float>{ox + x * k, oy + y * k}; };
    if (draw_)
        host_.polygon(up ? std::vector<std::pair<float, float>>{p(3, 10), p(8, 5), p(13, 10)}
                         : std::vector<std::pair<float, float>>{p(3, 6), p(13, 6), p(8, 11)},
                      c);
}

// InnerSpinButtonAdwaita: 16 wide at the field's content edge, 2 in from
// its top and bottom; a 1 px ring, radius 2, an arrow in each half
void DrawnUi::spin_buttons(const std::string& key, const Rect& f, bool enabled)
{
    const float a = enabled ? 1.f : .45f;
    const Rect s{f.r - 8 - 16, f.t + 2, f.r - 8, f.b - 2};
    fill(s, faded(th_.dark ? Color{1, 1, 1, 25 / 255.f} : Color{0, 0, 0, 25 / 255.f}, a), 2);
    const Rect in = s.inset(1);
    fill(in, faded(th_.dark ? rgb(0x2d2d2d) : rgb(0xffffff), a), 1);
    const Rect up{in.l, in.t, in.r, in.t + in.h() / 2}, down{in.l, up.b, in.r, in.b};
    const Color hov = th_.dark ? Color{1, 1, 1, 50 / 255.f} : Color{0, 0, 0, 50 / 255.f};
    const Color ink = faded(th_.dark ? rgb(0xeeeeec) : rgb(0x2e3436), a);
    const std::pair<Rect, bool> halves[] = {{up, true}, {down, false}};
    for (const auto& [half, up_] : halves) {
        const std::string name = "spin:" + key + (up_ ? ":up" : ":down");
        if (enabled && hover_ == name)
            fill(half, pressed_ == name ? (th_.dark ? Color{1, 1, 1, 70 / 255.f} : Color{0, 0, 0, 70 / 255.f}) : hov,
                 1);
        adw_arrow(half, up_, ink);
        target(name, half, enabled);
    }
}

// a spin button: the number one step on (the field's limits; empty: the least)
void DrawnUi::step(const std::string& key, int by)
{
    // the page's min and max
    const long kMin = key == "port" ? 1 : 100, kMax = key == "port" ? 65535 : 16384;
    const std::string t = trim(host_.edit_text(key));
    long v = kMin;
    if (!t.empty() && all_digits(t, false) && t.size() < 9)
        v = std::clamp(std::stol(t) + by, kMin, kMax);
    host_.set_edit_text(key, std::to_string(v));
    host_.invalidate();
}

void DrawnUi::select_at(const std::string& key, const Rect& r, bool enabled)
{
    const std::string name = "select:" + key;
    if (key == drop_key_ && !measure_)
        drop_rect_ = r;
    const bool foc = focused(name) || drop_key_ == key;
    std::string shown;
    for (const auto& [v, label] : options_[key])
        if (v == selects_[key])
            shown = label;
    const Color ink = faded(th_.text, enabled ? 1.f : .45f);
    if (kAdwaitaControls) {
        // MenuListAdwaita: an Adwaita button (its ring as WebKitGTK shows it
        // here), the text after the CSS and the theme's paddings, a 16 px
        // arrow 5 from the end; the CSS focus shadow outside, the theme's
        // ring inside
        // focused (or its list open): the ring in the CSS border colour of
        // :focus; WebKitGTK paints neither the CSS shadow nor its own ring
        // on a select
        const float a = enabled ? 1.f : .45f;
        fill(r, foc ? th_.accent : faded(th_.dark ? rgb(0x787879) : rgb(0xafafaf), a), 5);
        const bool hot = enabled && hover_ == name;
        fill(r.inset(1), faded(th_.dark ? (hot ? rgb(0x3c3c3c) : rgb(0x343434)) : (hot ? rgb(0xf8f8f8) : rgb(0xf4f4f4)), a),
             4);
        // its line (line-height: normal, the font's own height) from the top
        // of the theme's padding: border 1 + 5, and WebKit's half pixel down
        text(shown, Font{13, 400}, {r.l + 13, r.t + 7, r.r - 29, r.t + 7 + 16}, ink);
        adw_arrow(rect_at(r.r - 21, r.t + (r.h() - 16) / 2, 16, 16), false,
                  faded(th_.dark ? rgb(0xeeeeec) : rgb(0x2e3436), a));
    } else {
        fill(r, faded(th_.field, enabled ? 1.f : .45f), 5);
        stroke(r, foc ? th_.accent : faded(th_.field_line, enabled ? 1.f : .45f), 5);
        if (foc)
            focus_ring(r, 5, 3);
        text(shown, Font{13, 400}, {r.l + 7, r.t, r.r - 22, r.b}, ink);
        const float cx = r.r - 12, cy = r.t + r.h() / 2;
        line(cx - 3.5f, cy - 1.5f, cx, cy + 2, ink, 1.4f);
        line(cx, cy + 2, cx + 3.5f, cy - 1.5f, ink, 1.4f);
    }
    target(name, r, enabled);
    if (enabled)
        order_.push_back(name);
}

float DrawnUi::check_at(const std::string& name, const std::string& label, float x, float y, bool on,
                              bool enabled, float gap)
{
    const Font f = Font{13, 400};
    const float lw = text_width(label, f);
    const float line_h = css_line(13 * 1.35f);
    if (kAdwaitaControls) {
        // ToggleButtonAdwaita: 12 px, centred on the label's line; a 2 px
        // ring (radius 2) or the accent with WebKit's check path (on 14)
        const float a = enabled ? 1.f : .5f;
        const Rect box = rect_at(x, std::round(y + (line_h - 12) / 2), 12, 12);
        const bool hot = enabled && hover_ == name;
        if (on) {
            fill(box, faded(th_.accent, a), 2);
            const float k = 12.f / 14;
            auto p = [&](float px, float py) { return std::pair<float, float>{box.l + px * k, box.t + py * k}; };
            if (draw_)
                host_.polygon({p(2.43f, 6.57f), p(7.5f, 11.63f), p(14, 5), p(14, 1), p(7.5f, 7.38f), p(4.56f, 4.44f)},
                              faded(rgb(0xffffff), a));
        } else {
            const float ring = (hot ? 80 : 50) / 255.f;
            fill(box, faded(th_.dark ? Color{1, 1, 1, ring} : Color{0, 0, 0, ring}, a), 2);
            fill(box.inset(2), faded(rgb(0xffffff), a), 1);
        }
        if (focused(name)) {
            focus_ring(box, 0, 3);
            stroke({box.l - 1, box.t - 1, box.r + 1, box.b + 1}, faded(th_.accent, .8f), 2, 2);
        }
        const float lx = x + 12 + gap;
        text(label, f, {lx, y, lx + lw + 1, y + line_h}, faded(th_.text, enabled ? 1.f : .45f));
        target(name, {x, y, lx + lw, y + line_h}, enabled);
        if (enabled)
            order_.push_back(name);
        return lx + lw - x;
    }
    const Rect box = rect_at(x, y + 2.5f, 13, 13);
    if (on) {
        fill(box, faded(th_.accent, enabled ? 1.f : .45f), 3);
        line(box.l + 3, box.t + 6.8f, box.l + 5.5f, box.t + 9.3f, rgb(0xffffff), 1.6f);
        line(box.l + 5.5f, box.t + 9.3f, box.l + 10, box.t + 3.8f, rgb(0xffffff), 1.6f);
    } else {
        fill(box, faded(th_.field, enabled ? 1.f : .45f), 3);
        stroke(box, faded(th_.field_line, enabled ? 1.f : .45f), 3);
    }
    if (focused(name))
        focus_ring(box, 3, 3);
    const float lx = x + 13 + gap;
    text(label, f, {lx, y, lx + lw + 1, y + 18}, faded(th_.text, enabled ? 1.f : .45f));
    target(name, {x, y, lx + lw, y + 18}, enabled);
    if (enabled)
        order_.push_back(name);
    return lx + lw - x;
}

void DrawnUi::button(const std::string& name, const std::string& label, const Rect& r, int kind)
{
    if (kind == 1) {
        if (draw_)
            host_.gradient(r, 6, rgb(0x3b8bff), rgb(0x0a66d8), r.l, r.t, r.l, r.b);  // linear-gradient(#3b8bff, #0a66d8)
    } else if (kind == 2) {
        fill(r, rgb(0xd7372c), 6);
    } else {
        fill({r.l, r.t + .5f, r.r, r.b + .5f}, {0, 0, 0, .12f}, 6);
        fill(r, th_.button, 6);
        stroke(r, th_.field_line, 6);
    }
    if (pressed_ == name && hover_ == name)
        fill(r, {0, 0, 0, .1f}, 6);
    if (focused(name))
        focus_ring(r, 6, 3);
    text(label, Font{13, 400}, r, kind ? rgb(0xffffff) : th_.text, Align::Center);
    target(name, r);
    order_.push_back(name);
}


// ---- the settings sheet

const Json& DrawnUi::table() const
{
    static const Json none = Json::array();
    const Json* t = state_.get("advanced_settings");
    return t && t->type == Json::Type::Array ? *t : none;
}

// The body of the settings, the tab shown, from y down in the columns of
// area; the y after it. The page's grid: right-aligned labels, gap 6 x 10.
float DrawnUi::grid(const Rect& area, float y, bool advanced)
{
    const Font f = Font{13, 400};
    const Font fsmall = Font{11, 400};
    constexpr float kGap = 6, kField = 24;
    const float kLine = css_line(13 * 1.35f), kCheck = kAdwaitaControls ? kLine : 18;
    bool first = true;
    // a row of height h, margin m above it; its top
    auto row = [&](float h, float m = 0) {
        const float top = y + (first ? 0 : kGap) + m;
        first = false;
        y = top + h;
        return top;
    };
    float lw = 0;
    auto label = [&](const std::string& s, float top, float h) {
        text(s, f, {area.l, top, area.l + lw, top + h}, th_.text, Align::Trailing);
    };
    auto sep = [&] {
        const float t = row(1, 4);
        hline(area.l, area.r, t, th_.line);
        y += 4;
    };
    if (!advanced) {
        for (const char* l : {"Computer:", "Port:", "Name:", "User name:", "Domain:", "Password:", "Window:",
                                 "Certificate:"})
            lw = std::max(lw, text_width(l, f));
        const float fx = area.l + lw + 10, fr = area.r;
        auto edit_row = [&](const char* l, const char* key, float w) {
            const float t = row(kField);
            label(l, t, kField);
            edit_at(key, {fx, t, w > 0 ? fx + w : fr, t + kField}, true);
        };
        auto check_row = [&](const char* key, const char* l) {
            const float t = row(kCheck);
            check_at(std::string("check:") + key, l, fx, t, checks_[key], true);
        };
        edit_row("Computer:", "host", 0);
        {
            const float t = row(kField);
            label("Port:", t, kField);
            edit_at("port", {fx, t, fx + 80, t + kField}, true, true);
        }
        edit_row("Name:", "name", 0);
        sep();
        edit_row("User name:", "user", 0);
        edit_row("Domain:", "domain", 0);
        edit_row("Password:", "password", 0);
        if (!password_hint_.empty()) {
            const float t = row(15, -4);
            text(password_hint_, fsmall, {fx, t, fr, t + 15}, th_.muted);
        }
        if (show_forget_)
            check_row("forget", "Forget the saved password");
        sep();
        {
            const float t = row(kField);
            label("Window:", t, kField);
            float sw = 0;
            for (const auto& [v, l] : options_["size"])
                sw = std::max(sw, text_width(l, f));
            // the CSS's border and padding; the theme's own (5, the arrow's 16 + 5) on Linux
            const Rect sel = rect_at(fx, t, std::ceil(sw) + (kAdwaitaControls ? 2 + 14 + 5 + 21 : 7 + 22), kField);
            select_at("size", sel, true);
            const float wx = sel.r + 6;
            edit_at("width", rect_at(wx, t, 74, kField), true, true);
            // the page's span: never faded
            const float xw = text_width("\xc3\x97", f);
            text("\xc3\x97", f, rect_at(wx + 74 + 6, t, xw + 1, kField), th_.text);
            edit_at("height", rect_at(wx + 74 + 6 + xw + 6, t, 74, kField), true, true);
        }
        check_row("fullscreen", "Full screen");
        check_row("resize", "Resize the remote desktop with the window");
        sep();
        check_row("audio", "Play sound here");
        check_row("clipboard", "Share the clipboard");
        {
            const float t = row(kField);
            label("Certificate:", t, kField);
            select_at("cert", {fx, t, fr, t + kField}, true);
        }
        return y;
    }
    for (const auto& s : table().items)
        lw = std::max(lw, text_width((s.str("label")) + ":", f));
    lw = std::min(lw, area.w() * .55f);
    const float fx = area.l + lw + 10, fr = area.r;
    std::string group;
    bool any_group = false;
    for (const auto& s : table().items) {
        const std::string key = s.str("key"), kind = s.str("kind");
        if (s.str("group") != group || !any_group) {
            group = s.str("group");
            const float t = row(kLine, any_group ? 8.f : 0.f);
            any_group = true;
            text((group), Font{13, 600}, {area.l, t, area.r, t + kLine}, th_.text);
        }
        const std::string l = (s.str("label")) + ":";
        if (kind == "codecs") {
            // the names wrap, gap 4 x 12
            std::vector<std::pair<std::string, float>> cs;
            for (const auto& c : s.get("choices") ? s.get("choices")->items : std::vector<Json>{})
                cs.push_back({c.s, (kAdwaitaControls ? 12 : 13) + 4 + text_width((c.s), f)});
            float h = kCheck, x = 0;
            for (const auto& [c, w] : cs) {
                if (x > 0 && x + w > fr - fx)
                    x = 0, h += 4 + kCheck;
                x += w + 12;
            }
            const float t = row(h);
            label(l, t, kCheck);
            float cx = fx, cy = t;
            for (const auto& [c, w] : cs) {
                if (cx > fx && cx + w > fr)
                    cx = fx, cy += 4 + kCheck;
                check_at("codec:" + key + ":" + c, (c), cx, cy, codecs_[key].count(c) > 0, true, 4);
                cx += w + 12;
            }
        } else if (kind == "number") {
            const float t = row(kField);
            label(l, t, kField);
            edit_at("a:" + key, rect_at(fx, t, 90, kField), true);
        } else {
            const float t = row(kField);
            label(l, t, kField);
            select_at("a:" + key, {fx, t, fr, t + kField}, true);
        }
        const std::string hint = (s.str("hint"));
        if (!hint.empty()) {
            const float h = text_height(hint, fsmall, fr - fx);
            const float t = row(h, -4);
            text(hint, fsmall, {fx, t, fr, t + h + 1}, th_.muted, Align::Leading, true);
        }
    }
    {
        const std::string r = "Reset all to defaults";
        const float t = row(kLine, 6);
        const Rect lr = rect_at(fx, t, text_width(r, f), kLine);
        text(r, f, {lr.l, lr.t, lr.r + 1, lr.b}, th_.accent);
        if (focused("btn:reset"))
            focus_ring(lr, 3, 3);
        target("btn:reset", lr);
        order_.push_back("btn:reset");
    }
    return y;
}

void DrawnUi::edit_sheet()
{
    fill({0, 0, W_, H_}, {0, 0, 0, .25f});
    target("veil", {0, 0, W_, H_});
    const Font f = Font{13, 400};
    const float sw = std::min(440.f, W_ - 24), sx = std::floor((W_ - sw) / 2), top = 24;
    const float maxh = std::max(150.f, H_ - 36);
    const float err_h = edit_error_.empty() ? 0 : 10 + text_height(edit_error_, f, sw - 42);
    const float foot_h = 1 + err_h + 12 + 24 + 16 + 1;  // its rule ... the sheet's border
    // the title, the tabs and their margins: the sheet's border 1, h2's 16 +
    // line + 12, the tabs' -4 + (padding 4 + line + 6 + their 2 px rule, 1
    // of it over the tabs' own) + 1 + 12
    const float l13 = css_line(13 * 1.35f), l14 = css_line(14 * 1.35f);
    const float kHead = 1 + 16 + l14 + 12 - 4 + (4 + l13 + 6 + 2 - 1) + 1 + 12;
    const bool advanced = tab_ == "advanced";
    {
        // the body's height: laid out once, nothing kept
        const auto t = targets_;
        const auto o = order_;
        const bool d = draw_;
        draw_ = false;
        measure_ = true;
        body_content_ = grid({sx + 21, 0, sx + sw - 21, 0}, 0, advanced) + 6;  // padding 2, 4
        measure_ = false;
        draw_ = d;
        targets_ = t;
        order_ = o;
    }
    const float sh = std::min(maxh, kHead + body_content_ + foot_h);
    const Rect sheet = rect_at(sx, top, sw, sh);
    shadow(sheet, 10, 40, 12, .35f);
    fill(sheet, th_.sheet, 10);
    stroke(sheet, th_.line, 10);
    target("sheet", sheet);
    // the content inside the 1 px border and the padding of 20
    const float cl = sx + 21, cr = sx + sw - 21;
    text(edit_title_, Font{14, 600}, {cl, top + 17, cr, top + 17 + l14}, th_.text);
    // the tabs
    const float ty = top + 17 + l14 + 12 - 4, th = 4 + l13 + 6 + 2;
    hline(cl, cr, ty + th - 1, th_.line);
    float tx = cl;
    const std::string adv = adv_count_ ? "Advanced (" + std::to_string(adv_count_) + ")" : "Advanced";
    for (const auto& [name, label] : {std::pair<std::string, std::string>{"general", "General"}, {"advanced", adv}}) {
        const Rect r = rect_at(tx, ty, std::ceil(text_width(label, f)) + 20, th);
        tx = r.r + 2;
        const bool on = tab_ == name;
        text(label, f, {r.l + 10, r.t + 4, r.r - 10, r.t + 4 + l13}, on ? th_.text : th_.muted);
        if (on)
            fill({r.l, r.b - 2, r.r, r.b}, th_.accent);
        if (focused("tab:" + name))
            focus_ring(r, 4, 3);
        target("tab:" + name, r);
        order_.push_back("tab:" + name);
    }
    // the body, scrolled
    body_view_ = {sx + 1, top + kHead, sx + sw - 1, top + sh - foot_h};
    body_scroll_ = std::clamp(body_scroll_, 0.f, std::max(0.f, body_content_ - body_view_.h()));
    if (draw_)
        host_.push_clip(body_view_);
    clipping_ = true;
    seen_edits_.clear();
    grid({sx + 21, 0, sx + sw - 21, 0}, body_view_.t + 2 - body_scroll_, advanced);
    clipping_ = false;
    if (draw_)
        host_.pop_clip();
    for (auto& [k, e] : edits_)
        if (!seen_edits_.count(k) && !snapshot_)
            host_.hide_edit(k);
    scrollbar("scroll:body", body_view_, body_content_, body_scroll_);
    // the foot
    const float fy = top + sh - foot_h;
    hline(sx + 1, sx + sw - 1, fy, th_.line);
    if (!edit_error_.empty())
        text(edit_error_, f, {sx + 21, fy + 11, sx + sw - 21, fy + 1 + err_h + 1}, th_.error,
             Align::Leading, true);
    const float by = fy + 1 + err_h + 12;
    const float save_w = std::max(80.f, text_width("Save", f) + 26);
    const float cancel_w = std::max(80.f, text_width("Cancel", f) + 26);
    const Rect save_r = rect_at(sx + sw - 21 - save_w, by, save_w, 24);
    button("btn:cancel", "Cancel", rect_at(save_r.l - 10 - cancel_w, by, cancel_w, 24), 0);
    button("btn:save", "Save", save_r, 1);
}

void DrawnUi::delete_sheet()
{
    fill({0, 0, W_, H_}, {0, 0, 0, .25f});
    target("veil", {0, 0, W_, H_});
    const Font f = Font{13, 400};
    const float sw = std::min(440.f, W_ - 24), sx = std::floor((W_ - sw) / 2), top = 24;
    // in the border 1 and the padding 16 / 20: h2 and its 12, the text, the
    // buttons' 16 (the text's 14 collapsed into it), them
    const float l14 = css_line(14 * 1.35f);
    const float th = text_height(delete_text_, f, sw - 42);
    const float sh = 1 + 16 + l14 + 12 + th + 16 + 24 + 16 + 1;
    const Rect sheet = rect_at(sx, top, sw, sh);
    shadow(sheet, 10, 40, 12, .35f);
    fill(sheet, th_.sheet, 10);
    stroke(sheet, th_.line, 10);
    target("sheet", sheet);
    const float cl = sx + 21, cr = sx + sw - 21, ty = top + 17 + l14 + 12;
    text("Delete the connection?", Font{14, 600}, {cl, top + 17, cr, top + 17 + l14}, th_.text);
    text(delete_text_, f, {cl, ty, cr, ty + th + 1}, th_.text, Align::Leading, true);
    const float by = ty + th + 16;
    const float ok_w = std::max(80.f, text_width("Delete", f) + 26);
    const float cancel_w = std::max(80.f, text_width("Cancel", f) + 26);
    const Rect ok = rect_at(cr - ok_w, by, ok_w, 24);
    button("btn:del-cancel", "Cancel", rect_at(ok.l - 10 - cancel_w, by, cancel_w, 24), 0);
    button("btn:del-ok", "Delete", ok, 2);
}

void DrawnUi::dropdown()
{
    const Options& o = options_[drop_key_];
    const Font f = Font{13, 400};
    if (kAdwaitaControls) {
        // WebKitGTK's popup: a GTK3 popup window under the select, as wide as
        // it, a tree view (rows of 25, the text 5 in, the hovered row
        // selected) in a 1 px etched frame
        constexpr float kRow = 25;
        float w = drop_rect_.w();
        for (const auto& [v, l] : o)
            w = std::max(w, std::ceil(text_width(l, f)) + 12);
        const float h = static_cast<float>(o.size()) * kRow + 2;
        float top = drop_rect_.b;
        if (top + h > H_)
            top = std::max(0.f, drop_rect_.t - h);
        const float left = std::max(0.f, std::min(drop_rect_.l, W_ - w));
        const Rect m = rect_at(left, top, w, h);
        const bool dark = th_.dark;
        fill(m, dark ? rgb(0x1b1b1b) : rgb(0xcdc7c2));
        fill({m.l + 1, m.t + 1, m.r - 1, m.b - 1}, dark ? rgb(0x2d2d2d) : rgb(0xffffff));
        target("drop", m);
        for (size_t i = 0; i < o.size(); i++) {
            const Rect r = rect_at(left + 1, top + 1 + static_cast<float>(i) * kRow, w - 2, kRow);
            target("drop:" + std::to_string(i), r);
            const bool lit = drop_hover_ == static_cast<int>(i);
            if (lit)
                fill(r, dark ? rgb(0x15539e) : rgb(0x3584e4));
            // GTK's own font there: the default Sans 10 pt, 13.33 px at 96 dpi
            text(o[i].second, Font{40.f / 3, 400}, {r.l + 4, r.t, r.r - 4, r.b},
                 lit || dark ? rgb(0xffffff) : rgb(0x000000));
        }
        return;
    }
    float w = drop_rect_.w();
    for (const auto& [v, l] : o)
        w = std::max(w, text_width(l, f) + 4 + 20 + 8 + 4 + 2);  // padding, the check, the text's margin
    const float h = static_cast<float>(o.size()) * 22 + 8;
    float top = drop_rect_.b + 2;
    if (top + h > H_ - 4)
        top = std::max(4.f, drop_rect_.t - 2 - h);
    const float left = std::max(4.f, std::min(drop_rect_.l, W_ - w - 4));
    const Rect m = rect_at(left, top, w, h);
    shadow(m, 7, 24, 6, .25f);
    fill(m, th_.menu, 7);
    stroke(m, th_.line, 7);
    target("drop", m);
    const std::string& cur = selects_[drop_key_];
    for (size_t i = 0; i < o.size(); i++) {
        const Rect r = rect_at(left + 4, top + 4 + static_cast<float>(i) * 22, w - 8, 22);
        target("drop:" + std::to_string(i), r);
        const bool lit = drop_hover_ == static_cast<int>(i);
        if (lit)
            fill(r, th_.accent, 4);
        const bool chosen = o[i].first == cur;
        if (chosen) {
            const Color ink = lit ? rgb(0xffffff) : th_.text;
            const float cx = r.l + 7, cy = r.t + 11;
            line(cx, cy, cx + 2.5f, cy + 2.5f, ink, 1.5f);
            line(cx + 2.5f, cy + 2.5f, cx + 7, cy - 3, ink, 1.5f);
        }
        text(o[i].second, f, {r.l + 20, r.t, r.r - 8, r.b}, lit ? rgb(0xffffff) : th_.text);
    }
}

// ---- input

const DrawnUi::Target* DrawnUi::hit(float x, float y) const
{
    for (auto it = targets_.rbegin(); it != targets_.rend(); ++it)
        if (it->hit().has(x, y))
            return &*it;
    return nullptr;
}

void DrawnUi::mouse_move(float x, float y)
{
    if (!dragging_.empty()) {
        const bool body = dragging_ == "scroll:body";
        const Rect view = body ? body_view_ : main_view_;
        const float content = body ? body_content_ : content_h_;
        float len = 0, travel = 0;
        thumb_metrics(view, content, &len, &travel);
        const float k = travel > 0 ? (content - view.h()) / travel : 0;
        (body ? body_scroll_ : scroll_) = std::clamp(drag_scroll_ + (y - drag_y_) * k, 0.f, content - view.h());
        host_.invalidate();
        return;
    }
    if (kAdwaitaControls) {
        // the mouse moving in a scrolling area shows its scrollbar; out of it, hides
        const std::string area = editing_ ? (body_view_.has(x, y) ? "scroll:body" : "")
                                 : !modal() && main_view_.has(x, y) ? "scroll:main"
                                                                    : "";
        if (area != fade_area_ && !fade_area_.empty())
            fade_hide(fade_area_);
        fade_area_ = area;
        if (!area.empty())
            fade_show(area);
    }
    const Target* t = hit(x, y);
    std::string h = t ? t->name : "";
    int dh = drop_hover_;
    if (h.rfind("drop:", 0) == 0)
        dh = std::atoi(h.c_str() + 5);
    if (h != hover_ || dh != drop_hover_) {
        hover_ = h;
        drop_hover_ = dh;
        host_.invalidate();
    }
    update_tooltip(x, y);
}

// The pages' title attributes: the tools' names, a machine's subtitle (its
// error when it failed), the status bar's text
void DrawnUi::update_tooltip(float x, float y)
{
    std::string t;
    if (!login_ && dragging_.empty()) {
        if (hover_ == "tool:add")
            t = "New connection";
        else if (hover_ == "tool:icons")
            t = "Icons";
        else if (hover_ == "tool:list")
            t = "List";
        else if (hover_.rfind("item:", 0) == 0) {
            if (const Json* p = profile(hover_.substr(5))) {
                const bool failed = !p->flag("running", false) && !p->str("error").empty();
                t = failed ? p->str("error") : subtitle(*p);
            }
        } else if (hover_.empty() && !modal() && menu_ == Menu::None && y >= H_ - 23 && y < H_ && x >= 12) {
            std::string left, count;
            bool err = false;
            status_texts(left, err, count);
            const float cw = count.empty() ? 0 : text_width(count, Font{11, 400});
            if (x < W_ - 12 - cw - (cw > 0 ? 12 : 0))
                t = left;
        }
    }
    if (t != tooltip_) {
        tooltip_ = t;
        host_.tooltip(t);
    }
}

void DrawnUi::mouse_down(float x, float y)
{
    relayout();
    const Target* t = hit(x, y);
    const std::string name = t ? t->name : "";
    if (!drop_key_.empty()) {
        if (name.rfind("drop:", 0) == 0)
            pressed_ = name;
        else if (name != "drop")
            drop_key_.clear();
        host_.invalidate();
        return;
    }
    if (menu_ != Menu::None) {
        if (name.rfind("menu:", 0) == 0)
            pressed_ = name;
        else if (name != "menu")
            close_menu();
        return;
    }
    // the page's body takes it from a machine or a tool button
    if ((!t || name == "main") && (focus_ == "items" || focus_.rfind("tool:", 0) == 0)) {
        focus_.clear();
        host_.invalidate();
    }
    if (!t || !t->enabled)
        return;
    keyboard_ = false;
    if (kClickFocuses && name.rfind("item:", 0) == 0) {
        focus_ = "items";
        focus_item_ = name.substr(5);
    }
    // a clicked control takes the focus (unseen: :focus-visible is the keys'),
    // Tab goes on from it
    if (kClickFocuses) {
        for (const char* kind : {"tool:", "tab:", "btn:", "select:", "check:"})
            if (name.rfind(kind, 0) == 0)
                focus_ = name;
    }
    if (name.rfind("scroll:", 0) == 0) {
        dragging_ = name;
        drag_y_ = y;
        drag_scroll_ = name == "scroll:body" ? body_scroll_ : scroll_;
        host_.capture(true);
        return;
    }
    pressed_ = name;
    host_.capture(true);
    if (name.rfind("edit:", 0) == 0)
        set_focus(name);
    host_.invalidate();
}

void DrawnUi::mouse_up(float x, float y)
{
    // (letting the capture go may tell lost_capture, which forgets them)
    const std::string p = pressed_, dragged = dragging_;
    pressed_.clear();
    dragging_.clear();
    host_.capture(false);
    if (!dragged.empty()) {
        host_.invalidate();
        return;
    }
    relayout();
    const Target* t = hit(x, y);
    if (t && !p.empty() && t->name == p && t->enabled)
        activate(p);
    host_.invalidate();
}

void DrawnUi::right_click(float x, float y)
{
    relayout();
    if (modal())
        return;
    drop_key_.clear();
    const Target* t = hit(x, y);
    const std::string name = t ? t->name : "";
    if (name.rfind("item:", 0) == 0) {
        focus_ = "items";
        focus_item_ = name.substr(5);
        open_menu(Menu::Item, name.substr(5), x, y, false);
    } else if (name == "main") {
        if (focus_ == "items")
            focus_.clear();
        open_menu(Menu::Background, "", x, y, false);
    } else {
        close_menu();
    }
}

void DrawnUi::wheel(float x, float y, float d)
{
    if (!drop_key_.empty())
        return;
    if (editing_) {
        if (body_view_.has(x, y)) {
            body_scroll_ += d;
            fade_show("scroll:body");
        }
    } else if (deleting_.empty()) {
        close_menu();
        scroll_ += d;
        fade_show("scroll:main");
    }
    host_.invalidate();  // clamped as laid out
}

void DrawnUi::scroll_into_view(const std::string& name)
{
    for (const auto& t : targets_) {
        if (t.name != name)
            continue;
        const bool body = editing_;
        const Rect view = body ? body_view_ : main_view_;
        const float pad = body ? 4.f : 10.f;
        float& sc = body ? body_scroll_ : scroll_;
        if (t.r.t < view.t)
            sc -= view.t - t.r.t + pad;
        else if (t.r.b > view.b)
            sc += t.r.b - view.b + pad;
        sc = std::max(0.f, sc);
        return;
    }
}

void DrawnUi::set_focus(const std::string& name, bool by_tab)
{
    focus_ = name;
    relayout();
    scroll_into_view(name);
    relayout();
    if (name.rfind("edit:", 0) == 0) {
        const std::string key = name.substr(5);
        if (edits_.count(key) && !host_.edit_focused(key))
            host_.focus_edit(key, by_tab);
    } else {
        host_.focus_window();
    }
    host_.invalidate();
}

void DrawnUi::move_focus(int dir)
{
    relayout();
    if (order_.empty())
        return;
    // the login page has no Tab trap: WebKitGTK leaves it once (nothing
    // focused) before the first again
    std::vector<std::string> stops = order_;
    if (kAdwaitaControls && login_)
        stops.push_back("");
    const auto n = static_cast<int>(stops.size());
    const auto it = std::find(stops.begin(), stops.end(), focus_);
    int i = it == stops.end() ? (dir > 0 ? 0 : n - 1) : (static_cast<int>(it - stops.begin()) + dir + n) % n;
    set_focus(stops[static_cast<size_t>(i)], true);
}

void DrawnUi::toggle(const std::string& name)
{
    if (name.rfind("check:", 0) == 0) {
        bool& v = checks_[name.substr(6)];
        v = !v;
    } else if (name.rfind("codec:", 0) == 0) {
        const std::string rest = name.substr(6);
        const size_t c = rest.find(':');
        auto& set = codecs_[rest.substr(0, c)];
        const std::string codec = rest.substr(c + 1);
        if (!set.erase(codec))
            set.insert(codec);
    }
    host_.invalidate();
}

void DrawnUi::activate(const std::string& name)
{
    if (name.rfind("item:", 0) == 0) {
        focus_ = "items";
        focus_item_ = name.substr(5);
        connect(focus_item_);
    } else if (name == "tool:add") {
        open_edit(nullptr);
    } else if (name == "tool:icons" || name == "tool:list") {
        Json m = Json::object();
        m.set("cmd", Json::string("view"));
        m.set("mode", Json::string(name.substr(5)));
        send(m);
    } else if (name.rfind("menu:", 0) == 0) {
        menu_action(name.substr(5));
    } else if (name.rfind("drop:", 0) == 0) {
        const auto i = static_cast<size_t>(std::atoi(name.c_str() + 5));
        const std::string key = drop_key_;
        drop_key_.clear();
        if (i < options_[key].size())
            choose(key, options_[key][i].first);
    } else if (name.rfind("tab:", 0) == 0) {
        tab_ = name.substr(4);
        body_scroll_ = 0;
        set_focus(name);
    } else if (name.rfind("select:", 0) == 0) {
        set_focus(name);
        open_dropdown(name.substr(7));
    } else if (name.rfind("check:", 0) == 0 || name.rfind("codec:", 0) == 0) {
        set_focus(name);
        toggle(name);
    } else if (name.rfind("spin:", 0) == 0) {
        const size_t c = name.rfind(':');
        const std::string key = name.substr(5, c - 5);
        set_focus("edit:" + key);
        step(key, name.compare(c + 1, std::string::npos, "up") == 0 ? 1 : -1);
    } else if (name == "btn:cancel") {
        close_edit();
    } else if (name == "btn:save") {
        save();
    } else if (name == "btn:reset") {
        set_focus(name);
        reset_advanced();
    } else if (name == "btn:connect") {
        login_end("connect");
    } else if (name == "btn:login-cancel") {
        login_end("cancel");
    } else if (name == "btn:del-cancel") {
        close_delete();
    } else if (name == "btn:del-ok") {
        Json m = Json::object();
        m.set("cmd", Json::string("delete"));
        m.set("id", Json::string(deleting_));
        close_delete();
        send(m);
    } else if (name.rfind("edit:", 0) == 0) {
        set_focus(name);
    }
    host_.invalidate();
}

void DrawnUi::on_drop_key(Key k)
{
    const auto n = static_cast<int>(options_[drop_key_].size());
    if (k == Key::Down)
        drop_hover_ = std::min(n - 1, drop_hover_ + 1);
    else if (k == Key::Up)
        drop_hover_ = std::max(0, drop_hover_ - 1);
    else if ((k == Key::Enter || k == Key::Space) && drop_hover_ >= 0)
        activate("drop:" + std::to_string(drop_hover_));
    else if (k == Key::Escape || k == Key::Tab)
        drop_key_.clear();
    host_.invalidate();
}

void DrawnUi::on_menu_key(Key k)
{
    relayout();
    const auto n = static_cast<int>(menu_items_.size());
    const auto it = std::find(menu_items_.begin(), menu_items_.end(), menu_focus_);
    const int i = it == menu_items_.end() ? -1 : static_cast<int>(it - menu_items_.begin());
    hover_.clear();
    if (n && k == Key::Down)
        menu_focus_ = menu_items_[static_cast<size_t>((i + 1) % n)];
    else if (n && k == Key::Up)
        menu_focus_ = menu_items_[static_cast<size_t>(i <= 0 ? n - 1 : i - 1)];
    else if ((k == Key::Enter || k == Key::Space) && i >= 0)
        activate(menu_focus_);
    else if (k == Key::Escape || k == Key::Tab)
        close_menu();
    host_.invalidate();
}

void DrawnUi::on_main_key(Key k, bool shift)
{
    relayout();
    const Json& ps = profiles();
    std::vector<std::string> stops;
    if (state_.flag("writable", true))
        stops.push_back("tool:add");
    stops.push_back("tool:icons");
    stops.push_back("tool:list");
    // the page's buttons: every item a stop where Tab reaches buttons (not
    // WebKit on macOS: one stop there, the arrows between them); WebKitGTK
    // then leaves the page once (nothing focused) before the first again
    if (kClickFocuses) {
        for (const auto& p : ps.items)
            stops.push_back("item:" + p.str("id"));
        if (kAdwaitaControls)
            stops.push_back("");
    } else if (!ps.items.empty()) {
        stops.push_back("items");
    }
    if (k == Key::Tab) {
        const std::string cur = kClickFocuses && focus_ == "items" ? "item:" + focus_item_ : focus_;
        const auto n = static_cast<int>(stops.size());
        const auto it = std::find(stops.begin(), stops.end(), cur);
        const int i = it == stops.end() ? (shift ? n - 1 : 0)
                                        : (static_cast<int>(it - stops.begin()) + (shift ? -1 : 1) + n) % n;
        focus_ = stops[static_cast<size_t>(i)];
        if (focus_.rfind("item:", 0) == 0) {
            focus_item_ = focus_.substr(5);
            focus_ = "items";
        }
        if (focus_ == "items" && !profile(focus_item_))
            focus_item_ = ps.items.front().str("id");
        if (focus_ == "items")
            scroll_into_view("item:" + focus_item_);
        host_.invalidate();
        return;
    }
    if (focus_.rfind("tool:", 0) == 0) {
        if (k == Key::Enter || k == Key::Space)
            activate(focus_);
        return;
    }
    if (ps.items.empty())
        return;
    int i = -1;
    for (size_t j = 0; j < ps.items.size(); j++)
        if (ps.items[j].str("id") == focus_item_)
            i = static_cast<int>(j);
    const int n = static_cast<int>(ps.items.size());
    const bool list = state_.str("view") == "list";
    int to = i;
    switch (k) {
    case Key::Left: if (!list) to = std::max(0, i - 1); break;
    case Key::Right: if (!list) to = std::min(n - 1, i + 1); break;
    case Key::Up: to = std::max(0, i - (list ? 1 : cols_)); break;
    case Key::Down: to = i < 0 ? 0 : std::min(n - 1, i + (list ? 1 : cols_)); break;
    case Key::Home: to = 0; break;
    case Key::End: to = n - 1; break;
    case Key::Enter:
    case Key::Space:
        if (i >= 0 && focus_ == "items")
            connect(focus_item_);
        return;
    case Key::Delete:
    case Key::Back:
        if (i >= 0 && focus_ == "items" && !(profile(focus_item_) && profile(focus_item_)->flag("temporary", false)))
            ask_delete(focus_item_);
        return;
    default: return;
    }
    if (to < 0)
        to = 0;
    focus_ = "items";
    focus_item_ = ps.items[static_cast<size_t>(to)].str("id");
    scroll_into_view("item:" + focus_item_);
    host_.invalidate();
}

void DrawnUi::key(Key k, bool shift)
{
    if (!drop_key_.empty())
        return on_drop_key(k);
    if (menu_ != Menu::None)
        return on_menu_key(k);
    keyboard_ = true;
    if (login_)
        return login_key(k, shift);
    if (!modal())
        return on_main_key(k, shift);
    const bool button = focus_.rfind("btn:", 0) == 0 || focus_.rfind("tab:", 0) == 0;
    const bool check = focus_.rfind("check:", 0) == 0 || focus_.rfind("codec:", 0) == 0;
    const bool select = focus_.rfind("select:", 0) == 0;
    switch (k) {
    case Key::Escape:
        if (editing_)
            close_edit();
        else
            close_delete();
        break;
    case Key::Tab: move_focus(shift ? -1 : 1); break;
    case Key::Enter:
        if (button)
            activate(focus_);
        else if (select)
            open_dropdown(focus_.substr(7));
        else if (editing_)
            save();  // the form's submit
        break;
    case Key::Space:
        if (button)
            activate(focus_);
        else if (check)
            toggle(focus_);
        else if (select)
            open_dropdown(focus_.substr(7));
        break;
    case Key::Up:
    case Key::Down:
        if (select)
            select_step(focus_.substr(7), k == Key::Down ? 1 : -1);
        break;
    default: break;
    }
    host_.invalidate();
}

// ---- actions

void DrawnUi::connect(const std::string& id)
{
    close_menu();
    Json m = Json::object();
    m.set("cmd", Json::string("connect"));
    m.set("id", Json::string(id));
    send(m);
}

void DrawnUi::open_menu(Menu kind, const std::string& id, float x, float y, bool keys)
{
    menu_ = kind;
    menu_for_ = id;
    menu_x_ = x;
    menu_y_ = y;
    menu_focus_.clear();
    hover_.clear();
    // the page focuses the first enabled item of a machine's menu however it
    // opened, of the background's only from the keys
    if (keys || kind == Menu::Item) {
        relayout();
        if (!menu_items_.empty())
            menu_focus_ = menu_items_.front();
    }
    if (!tooltip_.empty()) {
        tooltip_.clear();
        host_.tooltip("");
    }
    host_.invalidate();
}

// the Apps key, Shift+F10
void DrawnUi::context_key()
{
    if (modal())
        return;
    relayout();
    keyboard_ = true;
    if (focus_ == "items" && profile(focus_item_)) {
        for (const auto& t : targets_)
            if (t.name == "item:" + focus_item_) {
                const Rect r = t.hit();
                open_menu(Menu::Item, focus_item_, r.l + 8, r.b - 8, true);
                return;
            }
    }
    open_menu(Menu::Background, "", main_view_.l + 10, main_view_.t + 10, true);
}

void DrawnUi::close_menu()
{
    if (menu_ == Menu::None)
        return;
    menu_ = Menu::None;
    menu_for_.clear();
    menu_focus_.clear();
    host_.invalidate();
}

void DrawnUi::menu_action(const std::string& item)
{
    const std::string id = menu_for_;
    close_menu();
    auto cmd = [&](const char* c) {
        Json m = Json::object();
        m.set("cmd", Json::string(c));
        m.set("id", Json::string(id));
        send(m);
    };
    if (item == "connect")
        connect(id);
    else if (item == "disconnect")
        cmd("disconnect");
    else if (item == "duplicate")
        cmd("duplicate");
    else if (item == "keep")
        cmd("keep");
    else if (item == "edit")
        open_edit(profile(id));
    else if (item == "delete")
        ask_delete(id);
    else if (item == "add")
        open_edit(nullptr);
    else if (item == "icons" || item == "list")
        activate("tool:" + item);
}

void DrawnUi::make_edit(const std::string& key, bool password, const std::string& cue)
{
    edits_[key] = {password, true, cue};
    host_.make_edit(key, password, cue);
}

void DrawnUi::enable_edit(const std::string& key, bool on)
{
    if (const auto it = edits_.find(key); it != edits_.end()) {
        it->second.enabled = on;
        host_.enable_edit(key, on);
    }
}

void DrawnUi::destroy_edits()
{
    host_.destroy_edits();
    edits_.clear();
    checks_.clear();
    selects_.clear();
    options_.clear();
    codecs_.clear();
}

static std::string value_text(const Json* v)
{
    if (!v)
        return {};
    if (v->type == Json::Type::String)
        return v->s;
    if (v->type == Json::Type::Int)
        return std::to_string(v->i);
    if (v->type == Json::Type::Bool)
        return v->b ? "on" : "off";
    return {};
}

void DrawnUi::build_advanced(const Json& values)
{
    for (const auto& s : table().items) {
        const std::string key = s.str("key"), kind = s.str("kind");
        const std::string v = value_text(values.get(key));
        if (kind == "number") {
            if (!edits_.count("a:" + key))
                make_edit("a:" + key, false, s.flag("auto", false) ? "auto" : "default");
            host_.set_edit_text("a:" + key, v);
        } else if (kind == "codecs") {
            auto& set = codecs_[key];
            set.clear();
            size_t a = 0;
            while (a < v.size()) {
                size_t b = v.find(',', a);
                if (b == std::string::npos)
                    b = v.size();
                if (b > a)
                    set.insert(v.substr(a, b - a));
                a = b + 1;
            }
        } else {
            Options o{{"", "Default"}};
            if (const Json* cs = s.get("choices"))
                for (const auto& c : cs->items) {
                    if (kind == "switch")
                        o.push_back({c.s, c.s == "on" ? "On" : "Off"});
                    else if (c.type == Json::Type::Array && c.items.size() >= 2)
                        o.push_back({c.items[0].s, (c.items[1].s)});
                }
            options_["a:" + key] = o;
            selects_["a:" + key] = v;
        }
    }
}

void DrawnUi::reset_advanced()
{
    build_advanced(Json::object());
    adv_count_ = 0;
    host_.invalidate();
}

void DrawnUi::open_edit(const Json* p)
{
    close_menu();
    if (!state_.flag("writable", true))
        return;
    destroy_edits();
    const Json base = p ? *p : Json::object();
    edit_profile_ = base;
    editing_ = true;
    edit_title_ = p ? ("Settings of " + title_of(base)) : "New connection";
    edit_error_.clear();
    const bool saved = base.flag("has_password", false);
    make_edit("host", false, "host name or address");
    make_edit("port", false, "3389");
    make_edit("name", false, "as the computer");
    make_edit("user", false, "");
    make_edit("domain", false, "");
    make_edit("password", true, saved ? "saved (type to change)" : "asked when connecting");
    make_edit("width", false, "");
    make_edit("height", false, "");
    // Logic.profileToForm
    const int64_t port = base.num("port").value_or(0);
    const int64_t w = base.num("width").value_or(0), h = base.num("height").value_or(0);
    auto set = [&](const char* k, const std::string& v) { host_.set_edit_text(k, v); };
    set("host", base.str("host"));
    set("port", port && port != 3389 ? std::to_string(port) : "");
    set("name", base.str("name"));
    set("user", base.str("user"));
    set("domain", base.str("domain"));
    set("width", w ? std::to_string(w) : "1280");
    set("height", h ? std::to_string(h) : "800");
    options_["size"] = {{"default", "Default size"}, {"custom", "Size:"}};
    selects_["size"] = w && h ? "custom" : "default";
    options_["cert"] = {{"default", "As in the settings file"}, {"verify", "Check it"},
                        {"trust", "Accept any (self-signed at home)"}};
    const Json* cert = base.get("trust_any_cert");
    selects_["cert"] = cert && cert->type == Json::Type::Bool ? (cert->b ? "trust" : "verify") : "default";
    checks_["forget"] = false;
    checks_["fullscreen"] = base.flag("fullscreen", false);
    checks_["audio"] = base.flag("audio", true);
    checks_["clipboard"] = base.flag("clipboard", true);
    checks_["resize"] = base.flag("remote_resize", true);
    password_hint_ = base.flag("running", false) ? "Changes apply from the next connection." : "";
    show_forget_ = saved;
    const Json* adv = base.get("advanced");
    build_advanced(adv && adv->type == Json::Type::Object ? *adv : Json::object());
    adv_count_ = adv && adv->type == Json::Type::Object ? static_cast<int>(adv->fields.size()) : 0;
    tab_ = "general";
    body_scroll_ = 0;
    sizes_enabled();
    set_focus("edit:host");
    host_.invalidate();
}

void DrawnUi::close_edit()
{
    editing_ = false;
    drop_key_.clear();
    destroy_edits();
    focus_ = profile(focus_item_) ? "items" : "";
    host_.focus_window();
    host_.invalidate();
}

void DrawnUi::sizes_enabled()
{
    const bool custom = selects_["size"] == "custom";
    for (const char* k : {"width", "height"})
        enable_edit(k, custom);
}

void DrawnUi::choose(const std::string& key, const std::string& value)
{
    selects_[key] = value;
    if (key == "size")
        sizes_enabled();
    host_.invalidate();
}

void DrawnUi::select_step(const std::string& key, int dir)
{
    const Options& o = options_[key];
    int i = 0;
    for (size_t k = 0; k < o.size(); k++)
        if (o[k].first == selects_[key])
            i = static_cast<int>(k);
    i = std::clamp(i + dir, 0, static_cast<int>(o.size()) - 1);
    if (!o.empty())
        choose(key, o[static_cast<size_t>(i)].first);
}

void DrawnUi::open_dropdown(const std::string& key)
{
    drop_key_ = key;
    drop_hover_ = -1;
    const Options& o = options_[key];
    for (size_t k = 0; k < o.size(); k++)
        if (o[k].first == selects_[key])
            drop_hover_ = static_cast<int>(k);
    host_.invalidate();
}

// Logic.formToProfile and formToAdvanced; then the page's save
void DrawnUi::save()
{
    auto v = [&](const std::string& k) { return trim((host_.edit_text(k))); };
    auto fail = [&](const std::string& m) {
        edit_error_ = (m);
        host_.invalidate();
    };
    // splitHost: "host:port" when host has no ':' or blank and port 1-5 digits
    const std::string host_text = v("host");
    std::string host = host_text;
    std::optional<int64_t> port;
    if (const size_t c = host_text.rfind(':'); c != std::string::npos && c > 0) {
        const std::string h = host_text.substr(0, c), pt = host_text.substr(c + 1);
        if (h.find_first_of(": \t\r\n") == std::string::npos && pt.size() <= 5 && all_digits(pt)) {
            host = h;
            port = std::stoll(pt);
        }
    }
    if (host.empty())
        return fail("Enter the computer to connect to.");
    const std::string port_text = v("port");
    if (!port_text.empty()) {
        if (!all_digits(port_text) || port_text.size() > 9)
            return fail("The port is a number from 1 to 65535.");
        if (!port)
            port = std::stoll(port_text);
    }
    const int64_t p = port.value_or(3389);
    if (p < 1 || p > 65535)
        return fail("The port is a number from 1 to 65535.");
    int64_t width = 0, height = 0;
    if (selects_["size"] == "custom") {
        const std::string ws = v("width"), hs = v("height");
        if (!all_digits(ws) || !all_digits(hs) || ws.size() > 6 || hs.size() > 6)
            return fail("The window size is 100 to 16384 each way.");
        width = std::stoll(ws);
        height = std::stoll(hs);
        if (width < 100 || height < 100 || width > 16384 || height > 16384)
            return fail("The window size is 100 to 16384 each way.");
    }
    Json adv = Json::object();
    for (const auto& s : table().items) {
        const std::string key = s.str("key"), kind = s.str("kind"), label = s.str("label");
        std::string val;
        if (kind == "codecs") {
            // in the table's order, as the page reads its boxes
            if (const Json* cs = s.get("choices"))
                for (const auto& c : cs->items)
                    if (codecs_[key].count(c.s))
                        val += (val.empty() ? "" : ",") + c.s;
        } else if (kind == "number") {
            val = v("a:" + key);
        } else {
            val = trim(selects_["a:" + key]);
        }
        if (val.empty())
            continue;
        if (kind == "number") {
            const bool can_auto = s.flag("auto", false);
            const int64_t lo = s.num("min").value_or(0), hi = s.num("max").value_or(0);
            if (lower(val) == "auto" && can_auto) {
                val = "auto";
            } else if (!all_digits(val, true) || val.size() > 12 || std::stoll(val) < lo || std::stoll(val) > hi) {
                return fail(label + ": a whole number from " + std::to_string(lo) + " to " + std::to_string(hi) +
                            (can_auto ? ", or auto" : "") + ".");
            } else {
                val = std::to_string(std::stoll(val));
            }
        } else if (kind == "choice" || kind == "switch") {
            bool ok = false;
            if (const Json* cs = s.get("choices"))
                for (const auto& c : cs->items)
                    ok = ok || (kind == "switch" ? c.s == val : !c.items.empty() && c.items[0].s == val);
            if (!ok)
                return fail(label + ": not one of the choices.");
        }
        adv.set(key, Json::string(val));
    }
    Json pr = Json::object();
    pr.set("id", Json::string(edit_profile_.str("id")));
    pr.set("name", Json::string(v("name")));
    pr.set("host", Json::string(host));
    pr.set("port", Json::integer(p));
    pr.set("user", Json::string(v("user")));
    pr.set("domain", Json::string(v("domain")));
    pr.set("width", Json::integer(width));
    pr.set("height", Json::integer(height));
    pr.set("fullscreen", Json::boolean(checks_["fullscreen"]));
    pr.set("audio", Json::boolean(checks_["audio"]));
    pr.set("clipboard", Json::boolean(checks_["clipboard"]));
    pr.set("remote_resize", Json::boolean(checks_["resize"]));
    const std::string cert = selects_["cert"];
    pr.set("trust_any_cert", cert == "trust" ? Json::boolean(true) : cert == "verify" ? Json::boolean(false) : Json{});
    pr.set("advanced", std::move(adv));
    edit_error_.clear();
    Json m = Json::object();
    m.set("cmd", Json::string("save"));
    m.set("profile", std::move(pr));
    std::string pw = host_.edit_text("password");
    m.set("password", Json::string((pw)));
    secure_zero(pw.data(), pw.size());
    m.set("forget_password", Json::boolean(checks_["forget"]));
    send(m);
    if (Json* f = const_cast<Json*>(m.get("password")))
        secure_zero(f->s.data(), f->s.size());
    host_.invalidate();
}

void DrawnUi::ask_delete(const std::string& id)
{
    close_menu();
    const Json* p = profile(id);
    if (!p || !state_.flag("writable", true))
        return;
    deleting_ = id;
    delete_text_ = ("\xe2\x80\x9c" + title_of(*p) + "\xe2\x80\x9d is removed from the list" +
                         (p->flag("running", false) ? " and disconnected" : "") +
                         (p->flag("has_password", false) ? ", with its saved password." : "."));
    focus_ = "btn:del-cancel";
    host_.focus_window();
    host_.invalidate();
}

void DrawnUi::close_delete()
{
    deleting_.clear();
    focus_ = profile(focus_item_) ? "items" : "";
    host_.invalidate();
}

// ---- the login dialog (ui/login.html)

void DrawnUi::login_scene()
{
    body_view_ = {0, 0, W_, H_};  // the edits show whole
    seen_edits_.clear();
    const Font f = Font{13, 400};
    const float pad = 20;
    float y = 4;
    // the header: the icon, the title, the server
    const Rect icon = rect_at(pad, y, 40, 40);
    shadow(icon, 10, 2, 1, .2f);
    if (draw_) {
        // linear-gradient(160deg, #5aa2ff, #0a5fd0)
        const float vx = 0.342f, vy = 0.940f, half = (40 * vx + 40 * vy) / 2;
        const float cx = icon.l + 20, cy = icon.t + 20;
        host_.gradient(icon, 10, rgb(0x5aa2ff), rgb(0x0a5fd0), cx - vx * half, cy - vy * half, cx + vx * half,
                       cy + vy * half);
        // the monitor, 24 x 24: rect 3,4 18x12 rx2; M8 20h8 M12 16v4
        const float ox = icon.l + 8, oy = icon.t + 8;
        const Color white = rgb(0xffffff);
        host_.stroke({ox + 3 - .9f, oy + 4 - .9f, ox + 21 + .9f, oy + 16 + .9f}, white, 2 + .9f, 1.8f);
        host_.line(ox + 8, oy + 20, ox + 16, oy + 20, white, 1.8f, true);
        host_.line(ox + 12, oy + 16, ox + 12, oy + 20, white, 1.8f, true);
    }
    const float tx = icon.r + 12, tw = W_ - pad - tx;
    const float server_h = login_server_.empty() ? 0 : text_height(login_server_, f, tw);
    const float block = 19 + (server_h > 0 ? 1 + server_h : 0);
    const float top = y + std::max(0.f, (40 - block) / 2);
    text("Log in to the remote desktop", Font{14, 600}, {tx, top, W_ - pad, top + 19},
         th_.text);
    text(login_server_, f, {tx, top + 20, W_ - pad, top + 20 + server_h + 1}, th_.muted, Align::Leading,
         true);
    y += std::max(40.f, block) + 16;
    // why it asks again
    if (!login_error_.empty()) {
        y -= 6;
        const float h = text_height(login_error_, f, W_ - 2 * pad);
        text(login_error_, f, {pad, y, W_ - pad, y + h + 1}, th_.error, Align::Leading, true);
        y += h + 10;
    }
    // the grid: gap 8 x 10
    const float lw = std::max(text_width("User name:", f), text_width("Password:", f));
    const float fx = pad + lw + 10;
    for (const auto& [key, label] : {std::pair<const char*, const char*>{"user", "User name:"},
                                     {"password", "Password:"}}) {
        text(label, f, {pad, y, pad + lw, y + 24}, th_.text, Align::Trailing);
        edit_at(key, {fx, y, W_ - pad, y + 24}, true);
        y += 24 + 8;
    }
    check_at("check:remember", "Remember password", fx, y, checks_["remember"], true);
    // the buttons, at the bottom
    const float by = H_ - 18 - 24;
    const float ok_w = std::max(80.f, text_width("Connect", f) + 26);
    const float cancel_w = std::max(80.f, text_width("Cancel", f) + 26);
    const Rect ok = rect_at(W_ - pad - ok_w, by, ok_w, 24);
    button("btn:login-cancel", "Cancel", rect_at(ok.l - 10 - cancel_w, by, cancel_w, 24), 0);
    button("btn:connect", "Connect", ok, 1);
}

void DrawnUi::login_key(Key k, bool shift)
{
    switch (k) {
    case Key::Escape: login_end("cancel"); break;
    case Key::Tab: move_focus(shift ? -1 : 1); break;
    case Key::Enter:
        // the form's submit; Enter on a button presses it
        login_end(focus_ == "btn:login-cancel" ? "cancel" : "connect");
        break;
    case Key::Space:
        if (focus_.rfind("btn:", 0) == 0)
            activate(focus_);
        else if (focus_ == "check:remember")
            toggle(focus_);
        break;
    default: break;
    }
    host_.invalidate();
}

// the page's answer: {action, user, password, remember}
void DrawnUi::login_end(const char* action)
{
    if (login_answer)
        return;
    FlatJson a;
    a.strings["action"] = action;
    a.strings["user"] = (host_.edit_text("user"));
    std::string pw = host_.edit_text("password");
    a.strings["password"] = pw;
    secure_zero(pw.data(), pw.size());
    a.flags["remember"] = checks_["remember"];
    login_answer = std::move(a);
    host_.close();
}

// ---- tests

std::string DrawnUi::describe()
{
    relayout();
    auto str = [](const std::string& w) { return Json::string(w); };
    Json j = Json::object();
    j.set("mode", Json::string(login_ ? "login" : "manager"));
    j.set("theme", Json::string(th_.dark ? "dark" : "light"));
    j.set("view", Json::string(state_.str("view") == "list" ? "list" : "icons"));
    j.set("dpi", Json::integer(std::lround(scale_ * 96)));
    Json items = Json::array();
    for (const auto& p : profiles().items) {
        Json i = Json::object();
        i.set("id", Json::string(p.str("id")));
        i.set("title", Json::string(title_of(p)));
        i.set("sub", Json::string(subtitle(p)));
        i.set("state", Json::string(state_text(p)));
        items.items.push_back(std::move(i));
    }
    j.set("items", std::move(items));
    std::string left, count;
    bool err = false;
    status_texts(left, err, count);
    j.set("status", str(left));
    j.set("status_error", Json::boolean(err));
    j.set("count", str(count));
    j.set("notice", Json::string(state_.str("notice")));
    j.set("focus", Json::string(focus_));
    j.set("focus_item", Json::string(focus_item_));
    j.set("menu", Json::string(menu_ == Menu::Item ? "item" : menu_ == Menu::Background ? "background" : ""));
    j.set("menu_for", Json::string(menu_for_));
    j.set("sheet", Json::string(editing_ ? "edit" : !deleting_.empty() ? "delete" : ""));
    j.set("dropdown", Json::string(drop_key_));
    j.set("tooltip", Json::string(tooltip_));
    if (editing_ || login_) {
        Json e = Json::object();
        e.set("title", str(edit_title_));
        e.set("tab", Json::string(tab_));
        e.set("advanced_count", Json::integer(adv_count_));
        e.set("scroll", Json::integer(std::lround(body_scroll_)));
        e.set("error", str(login_ ? login_error_ : edit_error_));
        if (login_)
            e.set("server", str(login_server_));
        e.set("password_hint", str(password_hint_));
        e.set("forget_row", Json::boolean(show_forget_));
        Json edits = Json::object();
        for (const auto& [k, ed] : edits_) {
            Json x = Json::object();
            x.set("id", Json::integer(host_.edit_id(k)));
            std::string t = host_.edit_text(k);
            if (ed.password) {
                int64_t n = 0;  // characters; never the text
                for (const char ch : t)
                    n += (static_cast<unsigned char>(ch) & 0xc0) != 0x80;
                x.set("length", Json::integer(n));
            } else {
                x.set("text", Json::string(t));
            }
            secure_zero(t.data(), t.size());
            x.set("enabled", Json::boolean(ed.enabled));
            x.set("visible", Json::boolean(host_.edit_visible(k)));
            edits.set(k, std::move(x));
        }
        e.set("edits", std::move(edits));
        Json checks = Json::object();
        for (const auto& [k, v] : checks_)
            checks.set(k, Json::boolean(v));
        e.set("checks", std::move(checks));
        Json selects = Json::object();
        for (const auto& [k, v] : selects_)
            selects.set(k, Json::string(v));
        e.set("selects", std::move(selects));
        Json codecs = Json::object();
        for (const auto& [k, set] : codecs_) {
            Json a = Json::array();
            for (const auto& c : set)
                a.items.push_back(Json::string(c));
            codecs.set(k, std::move(a));
        }
        e.set("codecs", std::move(codecs));
        j.set(login_ ? "login" : "edit", std::move(e));
    }
    j.set("delete_text", str(delete_text_));
    Json ts = Json::array();
    for (const auto& t : targets_) {
        const Rect r = t.hit();
        if (r.w() <= 0 || r.h() <= 0)
            continue;
        Json x = Json::object();
        x.set("name", Json::string(t.name));
        x.set("enabled", Json::boolean(t.enabled));
        Json rc = Json::array();
        for (const float v : {r.l, r.t, r.r, r.b})
            rc.items.push_back(Json::integer(std::lround(v * scale_)));
        x.set("rect", std::move(rc));
        ts.items.push_back(std::move(x));
    }
    j.set("targets", std::move(ts));
    return to_json(j);
}

}  // namespace urdpc
