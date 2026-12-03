// SPDX-License-Identifier: GPL-3.0-or-later
// The client's windows drawn as its pages look (ui/login.html,
// ui/manager.html: their colours, sizes and behaviour), without a web
// view. This is the part every system shares: the scene (laid out, and
// drawn when painting), the input, the pages' logic, the tests'
// description. A host per system (DrawnHost) draws, measures text, and
// keeps the window and its text fields (the system's own edit controls,
// placed in drawn frames).
//
// The login dialog is ui/login.html: the server, why it asks again, user
// name, password, remember, Connect / Cancel; its answer as the page's.
// The connection manager is ui/manager.html: the saved connections as
// icons or a list; a click connects; the context menu connects,
// disconnects, edits, duplicates and deletes; the settings are a modal
// sheet with a General and an Advanced tab (built from the manager's
// table); light and dark follow the system. It talks to the manager
// (app/manager.h) in the page's messages.
//
// Coordinates are in device-independent units (DIPs, points); text is
// UTF-8.
#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "app/flat_json.h"
#include "app/json.h"
#include "app/web_dialog.h"

namespace urdpc {

struct Color
{
    float r = 0, g = 0, b = 0, a = 1;
};

Color rgb(uint32_t hex, float a = 1);
Color faded(Color c, float k);
// `top` over an opaque `base`
Color over(Color top, Color base);

struct Rect
{
    float l = 0, t = 0, r = 0, b = 0;
    float w() const { return r - l; }
    float h() const { return b - t; }
    bool has(float x, float y) const { return x >= l && x < r && y >= t && y < b; }
    Rect inset(float d) const { return {l + d, t + d, r - d, b - d}; }
    Rect inset(float dx, float dy) const { return {l + dx, t + dy, r - dx, b - dy}; }
    Rect clip(const Rect& o) const;
};

Rect rect_at(float x, float y, float w, float h);

// The pages' colours, light and dark
// The form controls as the pages' engine draws them: WebKitGTK paints
// selects, number fields' spin buttons and checkboxes in its own Adwaita
// look (whatever the CSS), WebKit on macOS and Blink by the page's CSS
#if defined(__APPLE__) || defined(_WIN32)
constexpr bool kAdwaitaControls = false;
#else
constexpr bool kAdwaitaControls = true;
#endif

struct Theme
{
    bool dark = false;
    Color window, text, muted, line, field, field_line, accent, focus, hover, selected, error, ok, button, menu, sheet;
};

Theme make_theme(bool dark);

enum class Align { Leading, Center, Trailing };

// A CSS line-height in pixels as the pages' engine lays it out: WebKit
// (macOS, Linux) keeps whole pixels of it (13 px x 1.35: 17), Blink
// (WebView2) the fraction
inline float css_line(float px)
{
#ifdef _WIN32
    return px;
#else
    return std::floor(px);
#endif
}

// 13 px, weight 400 (500 medium, 600 semibold, 700 bold); line 0: 1.35 x
// the size, the pages' line-height
struct Font
{
    float size = 13;
    int weight = 400;
    float line = 0;
    float line_height() const { return line > 0 ? line : css_line(size * 1.35f); }
};

// The keys the windows take
enum class Key { Other, Tab, Enter, Escape, Space, Up, Down, Left, Right, Home, End, Delete, Back };

// What a system gives: drawing (only while painting), measuring, the
// window, its text fields by key.
class DrawnHost
{
public:
    virtual ~DrawnHost() = default;

    // ---- drawing
    virtual void clear(Color c) = 0;
    virtual void fill(const Rect& r, Color c, float radius) = 0;
    // a line of `width` along r's inside
    virtual void stroke(const Rect& r, Color c, float radius, float width) = 0;
    // a linear gradient from (x0, y0) to (x1, y1)
    virtual void gradient(const Rect& r, float radius, Color from, Color to, float x0, float y0, float x1,
                          float y1) = 0;
    virtual void line(float x0, float y0, float x1, float y1, Color c, float width, bool round) = 0;
    // CSS's box-shadow of a rounded box (already moved by its offset): a
    // Gaussian of sigma around it in c. false: not done here, drawn by
    // layers of rounded boxes instead
    virtual bool shadow(const Rect& r, float radius, float sigma, Color c)
    {
        (void)r, (void)radius, (void)sigma, (void)c;
        return false;
    }
    virtual void polygon(const std::vector<std::pair<float, float>>& pts, Color c) = 0;
    virtual void push_clip(const Rect& r) = 0;
    virtual void pop_clip() = 0;
    // in r, centred vertically unless wrapped (then from the top),
    // trimmed with an ellipsis
    virtual void text(const std::string& s, const Font& f, const Rect& r, Color c, Align a, bool wrap) = 0;

    // ---- measuring, any time
    virtual float text_width(const std::string& s, const Font& f) = 0;
    virtual float text_height(const std::string& s, const Font& f, float w, float max_h) = 0;

    // ---- the window
    virtual float width() = 0;  // the content's, DIPs
    virtual float height() = 0;
    virtual void invalidate() = 0;
    virtual void capture(bool on) = 0;  // the mouse, while a button is down
    virtual void focus_window() = 0;    // the keys to the window, not a text field
    virtual void close() = 0;           // ends the window's loop

    // ---- text fields
    virtual void make_edit(const std::string& key, bool password, const std::string& cue) = 0;
    virtual void destroy_edits() = 0;  // emptied first (a password, maybe)
    virtual std::string edit_text(const std::string& key) = 0;
    virtual void set_edit_text(const std::string& key, const std::string& text) = 0;
    virtual void enable_edit(const std::string& key, bool on) = 0;
    virtual void limit_edit(const std::string& key, int chars) = 0;
    // shown with its text inside r (centred vertically); hidden
    virtual void place_edit(const std::string& key, const Rect& r) = 0;
    virtual void hide_edit(const std::string& key) = 0;
    virtual bool edit_visible(const std::string& key) = 0;
    // the keys to a field: by Tab all its text selected (as a browser does),
    // else as the host's page engine leaves it
    virtual void focus_edit(const std::string& key, bool select_all) = 0;
    virtual bool edit_focused(const std::string& key) = 0;
    virtual int64_t edit_id(const std::string& key) = 0;  // tests: the control's id
    // the theme changed: the fields' colours (text on `base`)
    virtual void edit_colors(const Theme& th, Color base) = 0;

    // ---- the pointer's tooltip (the pages' title attributes); "" none
    virtual void tooltip(const std::string& text) = 0;
    // a paint again in about ms (an animation's next frame); hosts with no
    // animations to show may ignore it
    virtual void redraw_in(int /*ms*/) {}
};

// The scene, the input and the logic of a drawn window
class DrawnUi
{
public:
    // the connection manager; the login dialog (init: server, error, user,
    // remember)
    DrawnUi(DrawnHost& host, WebApp& app, std::string title);
    DrawnUi(DrawnHost& host, const FlatJson& login_init);

    bool login() const { return login_; }
    const std::string& title() const { return title_; }
    std::optional<FlatJson> login_answer;  // the login's, if it was answered

    // ---- from the host
    void set_theme(bool dark, std::optional<Color> window = std::nullopt);
    const Theme& theme() const { return th_; }
    Color edit_base() const { return login_ ? th_.window : th_.sheet; }
    void set_scale(float s) { scale_ = s; }  // pixels per DIP: the tests' rects
    // the window is up: the login's fields, the manager's "ready"
    void start();
    void paint();       // the scene, drawn (between the host's begin and end)
    void snapshot();    // the same, the fields' text drawn too
    void tick();        // a few times a second
    void mouse_move(float x, float y);
    void mouse_leave();
    void mouse_down(float x, float y);
    void mouse_up(float x, float y);
    void right_click(float x, float y);
    void wheel(float x, float y, float dy);  // DIPs, > 0 down
    void key(Key k, bool shift);
    void context_key();  // the Apps key, Shift+F10
    void lost_capture();
    void resized();
    void edit_focused(const std::string& key);  // a text field took the keys
    void window_focused();                      // the window did: back to the field
    void closing();                             // the window goes
    std::string describe();                     // tests: the state as JSON

private:
    // ---- the manager's messages
    std::vector<Json> send(const Json& msg);
    void take(const std::vector<std::string>& out, std::vector<Json>* rest = nullptr);
    void show_state(const Json& st);
    const Json* profile(const std::string& id) const;
    const Json& profiles() const;

    // ---- the scene: laid out, and drawn when draw_
    void scene();
    void relayout();
    void bar();
    void machines(const Rect& area);
    void status_bar(const Rect& area);
    void status_texts(std::string& left, bool& err, std::string& count) const;
    void menu();
    void edit_sheet();
    void delete_sheet();
    void dropdown();
    float grid(const Rect& area, float y, bool advanced);
    void pc_icon(const Rect& r, bool running, bool failed, bool list);
    void scrollbar(const std::string& name, const Rect& view, float content, float scroll);
    // the thumb's length and its travel over the track (WebKitGTK's: the
    // whole view, at least 40; else 2 in from each end, at least 24)
    void thumb_metrics(const Rect& view, float content, float* len, float* travel) const;
    // WebKitGTK's overlay scrollbars (ScrollbarsControllerGeneric): shown
    // (faded in over 1 s) on a scroll or the mouse moving in the area,
    // faded out 2 s after; the opacity now, the next paint asked for
    using Clock = std::chrono::steady_clock;
    struct Fade
    {
        bool present = false;  // the area scrolls (WebKit: has its scrollbar)
        double current = 0, source = 0, target = 0;
        Clock::time_point start{}, end{};
        bool running = false;
    };
    std::map<std::string, Fade> fades_;  // by the scrollbar's name
    std::string fade_area_;              // the one the mouse is in
    void fade_show(const std::string& name);
    void fade_hide(const std::string& name);
    double fade_now(const std::string& name);  // steps it, asks the next paint
    void login_scene();

    // drawing (no-ops when not drawing)
    void fill(const Rect& r, Color c, float radius = 0);
    void stroke(const Rect& r, Color c, float radius = 0, float width = 1);
    void hline(float x0, float x1, float y, Color c);
    void line(float x0, float y0, float x1, float y1, Color c, float width, bool round = false);
    void shadow(const Rect& r, float radius, float blur, float dy, float alpha);
    void text(const std::string& s, const Font& f, const Rect& r, Color c, Align a = Align::Leading,
              bool wrap = false);
    float text_width(const std::string& s, const Font& f) { return host_.text_width(s, f); }
    float text_height(const std::string& s, const Font& f, float w, float max_h = 1e6f)
    {
        return host_.text_height(s, f, w, max_h);
    }
    void target(const std::string& name, const Rect& r, bool enabled = true);
    void focus_ring(const Rect& r, float radius, float width);
    bool focused(const std::string& name) const
    {
        return focus_ == name && (keyboard_ || name.rfind("edit:", 0) == 0);
    }
    bool modal() const { return editing_ || !deleting_.empty(); }

    // controls of the sheets
    void field_frame(const std::string& key, const Rect& r, bool enabled);
    void edit_at(const std::string& key, const Rect& r, bool visible, bool spin = false);
    void spin_buttons(const std::string& key, const Rect& field, bool enabled);
    void step(const std::string& key, int by);
    void adw_arrow(const Rect& r, bool up, Color c);
    void select_at(const std::string& key, const Rect& r, bool enabled);
    float check_at(const std::string& name, const std::string& label, float x, float y, bool on, bool enabled,
                   float gap = 6);  // its width
    void button(const std::string& name, const std::string& label, const Rect& r, int kind);  // 0, primary, danger

    // ---- input
    struct Target
    {
        std::string name;
        Rect r;  // where it is drawn
        bool enabled = true;
        Rect clip{-1e9f, -1e9f, 1e9f, 1e9f};  // the part that can be clicked
        Rect hit() const { return r.clip(clip); }
    };
    const Target* hit(float x, float y) const;
    void activate(const std::string& name);
    void move_focus(int dir);
    void set_focus(const std::string& name, bool by_tab = false);
    void on_main_key(Key k, bool shift);
    void on_menu_key(Key k);
    void on_drop_key(Key k);
    void login_key(Key k, bool shift);
    void scroll_into_view(const std::string& name);
    void update_tooltip(float x, float y);
    // the open menu holds the keys: its item took the focus from the machine
    // (WebKitGTK and WebView2 focus a clicked button, the item blurs and the
    // status clears; WebKit on macOS does not focus it and the status stays)
    bool menu_has_focus() const { return kClickFocuses && menu_ != Menu::None && !menu_focus_.empty(); }
    // a press on a button focuses it (WebKitGTK, WebView2; not WebKit on
    // macOS); a press on what takes no focus blurs what had it everywhere
#ifdef __APPLE__
    static constexpr bool kClickFocuses = false;
#else
    static constexpr bool kClickFocuses = true;
#endif

    // ---- actions
    enum class Menu { None, Item, Background };
    void connect(const std::string& id);
    void open_menu(Menu kind, const std::string& id, float x, float y, bool keys);
    void close_menu();
    void menu_action(const std::string& item);
    void choose(const std::string& key, const std::string& value);
    void select_step(const std::string& key, int dir);
    void sizes_enabled();
    const Json& table() const;
    void open_edit(const Json* p);
    void toggle(const std::string& name);
    void close_edit();
    void save();
    void ask_delete(const std::string& id);
    void close_delete();
    void open_dropdown(const std::string& key);
    void make_edit(const std::string& key, bool password, const std::string& cue);
    void destroy_edits();
    void enable_edit(const std::string& key, bool on);
    void reset_advanced();
    void build_advanced(const Json& values);
    void login_end(const char* action);

    DrawnHost& host_;
    WebApp* app_ = nullptr;
    std::string title_;
    bool login_ = false;
    FlatJson login_init_;
    std::string login_server_, login_error_;
    float scale_ = 1;
    Theme th_;
    bool draw_ = false;
    bool snapshot_ = false;  // drawing a snapshot: the fields' text drawn too
    float W_ = 0, H_ = 0;

    // the state from the manager
    Json state_ = Json::object();
    // the main view
    std::vector<Target> targets_;
    std::string hover_, pressed_;
    std::string tooltip_;  // the one the host shows
    std::string focus_item_;  // the machine with the focus (focus_ "items")
    int cols_ = 1;            // icons in a row
    bool keyboard_ = false;   // focus shown (used from the keyboard)
    float scroll_ = 0, content_h_ = 0;
    Rect main_view_;
    // dragging a scroll bar
    std::string dragging_;
    float drag_y_ = 0, drag_scroll_ = 0;

    // the context menu
    Menu menu_ = Menu::None;
    std::string menu_for_;
    float menu_x_ = 0, menu_y_ = 0;
    std::vector<std::string> menu_items_;  // enabled ones, for the keys
    std::string menu_focus_;

    // the settings sheet
    using Options = std::vector<std::pair<std::string, std::string>>;  // value, shown
    struct Edit
    {
        bool password = false, enabled = true;
        std::string cue;
    };
    bool editing_ = false;
    Json edit_profile_;  // the profile edited; {} for a new one
    std::string edit_title_, edit_error_, password_hint_;
    bool show_forget_ = false;
    std::string tab_ = "general";
    std::map<std::string, Edit> edits_;
    std::map<std::string, bool> checks_;
    std::map<std::string, std::string> selects_;
    std::map<std::string, Options> options_;
    std::map<std::string, std::set<std::string>> codecs_;
    float body_scroll_ = 0, body_content_ = 0;
    Rect body_view_;
    bool clipping_ = false;  // targets in the sheet's body
    bool measure_ = false;   // laying out the body to measure it
    std::set<std::string> seen_edits_;
    int adv_count_ = 0;
    std::vector<std::string> order_;  // the sheet's focus order
    std::string focus_;               // the focused control: "items", "tool:add", a sheet's

    // the delete question
    std::string deleting_;
    std::string delete_text_;

    // a select's open list
    std::string drop_key_;
    Rect drop_rect_;
    int drop_hover_ = -1;
};

// Zeroes memory the compiler may not skip (passwords)
void secure_zero(void* p, size_t n);

}  // namespace urdpc
