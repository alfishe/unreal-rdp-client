// SPDX-License-Identifier: GPL-3.0-or-later
// The Linux presenter (app/vulkan_presenter.cpp) on a window of its own: its
// refresh clock ticks a display period apart; presents reach the screen
// (screen times come back), with present_wait where the device has it and
// with the timer's (URDPC_AB_NO_PRESENT_WAIT), with the driver's stage times
// where it has VK_EXT_present_timing (and without: URDPC_AB_NO_PRESENT_TIMING
// gives present_wait's wake-up); a snapshot holds what was
// presented, also after the window is resized (the swap chain made again).
// SDL's renderer, the fallback, presents on the same (Vulkan) window.
// On Wayland also the layers mode (app/wayland_layers.h): the presenter's
// screen times from presentation feedback and its snapshots, and the
// layers themselves: each picture in a subsurface buffer of its size, placed
// and scaled where the viewport puts it, its pixels the picture's, the
// window's surface told to commit when a layer is added, moved or removed.
// Exits 77 without a display (X11 or Wayland) or a Vulkan device that
// presents to it. Last, the GPU made to hang (work on the presenter's queue
// that never ends): the presenter gives up within the deadline and says it
// failed, instead of waiting for good.
#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "app/presenter.h"
#include "app/vulkan_api.h"
#include "app/vulkan_draw.h"
#include "app/wayland_layers.h"
#include "check.h"
#include "present/viewport.h"

using namespace urdpc;

namespace {

SDL_Window* window = nullptr;

// a flat B G R A picture
struct Rgb : RgbPicture
{
    std::vector<uint8_t> bytes;
};

Layer picture_layer(uint32_t w, uint32_t h)
{
    auto f = std::make_shared<Rgb>();
    f->bytes.resize(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = &f->bytes[(static_cast<size_t>(y) * w + x) * 4];
            const bool right = x >= w / 2;
            p[0] = right ? 200 : 128, p[1] = right ? 40 : 128, p[2] = right ? 10 : 128, p[3] = 255;
        }
    f->data = f->bytes.data();
    f->stride = static_cast<int>(w * 4);
    f->serial = 1;
    Layer l;
    l.picture.kind = DecodedPicture::Kind::Rgb;
    l.picture.handle = std::static_pointer_cast<void>(std::static_pointer_cast<RgbPicture>(f));
    l.picture.width = w, l.picture.height = h, l.picture.surface = 1;
    l.src_width = w, l.src_height = h, l.width = w, l.height = h;
    return l;
}

void pump()
{
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
    }
}

// the clock's ticks over `ms`, asked for all along
std::vector<int64_t> ticks_over(Presenter& p, int ms, int64_t* period)
{
    std::vector<int64_t> all;
    for (int i = 0; i < ms / 10; i++) {
        p.want_refreshes();
        pump();
        const auto t = p.take_ticks(period);
        all.insert(all.end(), t.begin(), t.end());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return all;
}

void check_clock(Presenter& p, const char* what)
{
    int64_t period = 0;
    ticks_over(p, 100, &period);  // started
    const auto t = ticks_over(p, 1000, &period);
    CHECK(period > 0);
    if (period <= 0)
        return;
    const double want = 1e9 / static_cast<double>(period);  // ticks in a second
    std::vector<double> gaps;
    for (size_t i = 1; i < t.size(); i++)
        gaps.push_back(static_cast<double>(t[i] - t[i - 1]));
    std::sort(gaps.begin(), gaps.end());
    // the average period: first to last tick over the refreshes between them,
    // refreshes missed counted in (a real vertical blank may miss one now and
    // then, a busy machine runs the clock's thread late and the tick after
    // that one goes a refresh later). A timer wakes late by the sleep's
    // granularity, on a virtual machine ~1 ms, but must not add that up: that
    // drifts the span, a late wake-up only moves its own tick.
    size_t n = 0;  // gaps of a missed refresh or more
    for (const double g : gaps)
        n += g < 1.5 * static_cast<double>(period);
    const double span = t.size() > 1 ? static_cast<double>(t.back() - t.front()) : 0;
    const double periods = std::round(span / static_cast<double>(period));
    const double avg = periods > 0 ? span / periods : 0;
    std::printf("%s: %zu ticks in 1 s (period %.2f ms), gaps avg %.2f (%zu missed) max %.2f ms\n", what, t.size(),
                static_cast<double>(period) / 1e6, avg / 1e6, gaps.size() - n, gaps.empty() ? 0 : gaps.back() / 1e6);
    // take_ticks keeps the newest 8 if not taken: taken every 10 ms, none lost
    CHECK(static_cast<double>(t.size()) > want * 0.8 && static_cast<double>(t.size()) < want * 1.2);
    CHECK(std::fabs(avg - static_cast<double>(period)) < static_cast<double>(period) * 0.02);  // no drift
}

// pictures presented come back with screen times
void check_presents(Presenter& p, const char* what)
{
    p.set_desktop(320, 240, false);
    const std::vector<Layer> layers = {picture_layer(320, 240)};
    std::vector<Presenter::ScreenTime> times;
    std::vector<int64_t> ticks;
    int64_t period = 0;
    for (uint64_t n = 1; n <= 30; n++) {
        p.want_refreshes();
        pump();
        const auto tk = p.take_ticks(&period);
        ticks.insert(ticks.end(), tk.begin(), tk.end());
        CHECK(p.present(layers, n, 0, ""));
        const auto t = p.take_screen_times();
        times.insert(times.end(), t.begin(), t.end());
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    for (int i = 0; i < 100 && times.size() < 30; i++) {
        pump();
        const auto t = p.take_screen_times();
        times.insert(times.end(), t.begin(), t.end());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    size_t shown = 0;
    for (const auto& t : times)
        shown += t.on_screen_ns > 0;
    std::printf("%s: 30 presented, %zu screen times, %zu shown; %s\n", what, times.size(), shown,
                p.stats_text().c_str());
    CHECK(times.size() == 30);
    CHECK(shown >= 25);
    // present timing: the driver reports each present's stage (its time
    // where a display shows it: none on a headless compositor), the screen
    // time then the stage's
    if (p.describe().find("present_timing") != std::string::npos) {
        const std::string st = p.stats_text();
        const size_t at = st.find("stage_times ");
        CHECK(at != std::string::npos);
        unsigned long timed = 0, reports = 0;
        if (at != std::string::npos)
            std::sscanf(st.c_str() + at, "stage_times %lu/%lu", &timed, &reports);
        std::printf("%s: %lu of %lu stage reports timed\n", what, timed, reports);
        CHECK(reports >= 25);
    }
    // the screen times move the clock's phase, never to two ticks at once
    int64_t closest = INT64_MAX;
    for (size_t i = 1; i < ticks.size(); i++)
        closest = std::min(closest, ticks[i] - ticks[i - 1]);
    std::printf("%s: %zu ticks while presenting, closest %.2f ms\n", what, ticks.size(),
                static_cast<double>(closest) / 1e6);
    CHECK(ticks.size() > 20 && closest > period / 2);
}

// a snapshot of a present: the window's pixels, the picture in them
void check_snapshot(Presenter& p, const char* what, const char* file)
{
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
    p.set_desktop(320, 240, true);  // stretched over the window: the halves at its halves
    std::remove(file);
    CHECK(p.present({picture_layer(320, 240)}, 0, 0, file));
    SDL_Surface* s = SDL_LoadBMP(file);
    CHECK(s != nullptr);
    if (!s) {
        std::printf("%s: no snapshot\n", what);
        return;
    }
    SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ARGB8888);
    SDL_DestroySurface(s);
    std::printf("%s: snapshot %dx%d, window %dx%d\n", what, c->w, c->h, pw, ph);
    CHECK(c->w == pw && c->h == ph);
    auto at = [&](int x, int y) {
        return static_cast<const uint8_t*>(c->pixels) + static_cast<size_t>(y) * c->pitch + static_cast<size_t>(x) * 4;
    };
    const uint8_t* l = at(c->w / 4, c->h / 2);
    const uint8_t* r = at(c->w * 3 / 4, c->h / 2);
    CHECK(l[0] == 128 && l[1] == 128 && l[2] == 128);
    CHECK(r[0] == 200 && r[1] == 40 && r[2] == 10);
    SDL_DestroySurface(c);
    std::remove(file);
}

// a surface mapped to a target of another size (MAP_SURFACE_TO_SCALED_OUTPUT):
// over just that target, its halves at the target's halves
void check_scaled(Presenter& p, const char* what, const char* file)
{
    p.set_desktop(320, 240, false);
    std::remove(file);
    Layer l = picture_layer(64, 48);
    l.x = 40, l.y = 100, l.width = 240, l.height = 60;  // wider and lower than it is
    CHECK(p.present({l}, 0, 0, file));
    SDL_Surface* s = SDL_LoadBMP(file);
    CHECK(s != nullptr);
    if (!s)
        return;
    SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ARGB8888);
    SDL_DestroySurface(s);
    const Viewport vp = Viewport::fit(320, 240, static_cast<uint32_t>(c->w), static_cast<uint32_t>(c->h), false);
    auto is = [&](float dx, float dy, int blue, int green, int red) {  // the desktop point's pixel
        const auto x = static_cast<size_t>(vp.to_drawable_x(dx)), y = static_cast<size_t>(vp.to_drawable_y(dy));
        const uint8_t* px = static_cast<const uint8_t*>(c->pixels) + y * static_cast<size_t>(c->pitch) + x * 4;
        const bool ok = px[0] == blue && px[1] == green && px[2] == red;
        if (!ok)
            std::printf("%s: scaled: (%.0f, %.0f) is %d %d %d\n", what, dx, dy, px[0], px[1], px[2]);
        return ok;
    };
    for (const float y : {102.f, 130.f, 157.f}) {
        CHECK(is(42, y, 128, 128, 128) && is(150, y, 128, 128, 128));
        CHECK(is(170, y, 200, 40, 10) && is(277, y, 200, 40, 10));
        CHECK(is(37, y, 0, 0, 0) && is(283, y, 0, 0, 0));
    }
    for (const float x : {60.f, 160.f, 260.f})
        CHECK(is(x, 97, 0, 0, 0) && is(x, 163, 0, 0, 0));
    std::printf("%s: scaled surface checked at %dx%d\n", what, c->w, c->h);
    SDL_DestroySurface(c);
    std::remove(file);
}

// the two halves side by side enlarged much: with the nearest pixel (and
// sharp) at most one pixel is neither, linear mixes them over many
void check_filters(Presenter& p, const char* what, const char* file)
{
    for (const ScaleFilter f : {ScaleFilter::Nearest, ScaleFilter::Sharp, ScaleFilter::Linear}) {
        p.set_desktop(320, 240, false);
        std::remove(file);
        Layer l = picture_layer(8, 6);
        l.width = 320, l.height = 240, l.filter = f;
        CHECK(p.present({l}, 0, 0, file));
        SDL_Surface* s = SDL_LoadBMP(file);
        CHECK(s != nullptr);
        if (!s)
            return;
        SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ARGB8888);
        SDL_DestroySurface(s);
        const uint8_t* row = static_cast<const uint8_t*>(c->pixels) + static_cast<size_t>(c->h / 2) * static_cast<size_t>(c->pitch);
        int mixed = 0;
        for (int x = 0; x < c->w; x++)
            mixed += row[x * 4] > 130 && row[x * 4] < 198;
        std::printf("%s: filter %d: %d mixed pixels at the edge\n", what, static_cast<int>(f), mixed);
        CHECK(f == ScaleFilter::Linear ? mixed > 20 : f == ScaleFilter::Sharp ? mixed <= 1 : mixed == 0);
        SDL_DestroySurface(c);
        std::remove(file);
    }
}

// 1:4 of a whole scale: 100x70 in the window at the largest whole multiple,
// in the middle, black around it
void check_whole(Presenter& p, const char* what, const char* file)
{
    p.set_desktop(100, 70, Fit::Whole);
    std::remove(file);
    CHECK(p.present({picture_layer(100, 70)}, 0, 0, file));
    SDL_Surface* s = SDL_LoadBMP(file);
    CHECK(s != nullptr);
    if (!s)
        return;
    SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ARGB8888);
    SDL_DestroySurface(s);
    const int k = std::min(c->w / 100, c->h / 70);
    int lit_w = 0, lit_h = 0;
    for (int x = 0; x < c->w; x++)
        lit_w += (static_cast<const uint8_t*>(c->pixels) + static_cast<size_t>(c->h / 2) * static_cast<size_t>(c->pitch))[x * 4] != 0;
    for (int y = 0; y < c->h; y++)
        lit_h += (static_cast<const uint8_t*>(c->pixels) + static_cast<size_t>(y) * static_cast<size_t>(c->pitch))[c->w / 2 * 4] != 0;
    std::printf("%s: whole scale: %dx%d lit of %dx%d, %d times\n", what, lit_w, lit_h, c->w, c->h, k);
    CHECK(lit_w == 100 * k && lit_h == 70 * k);
    SDL_DestroySurface(c);
    std::remove(file);
}

// the picture_layer() halves in a B G R A buffer of w x h
bool halves(const std::vector<uint8_t>& px, uint32_t w, uint32_t h)
{
    if (px.size() < static_cast<size_t>(w) * h * 4)
        return false;
    const uint8_t* l = &px[(static_cast<size_t>(h / 2) * w + w / 4) * 4];
    const uint8_t* r = &px[(static_cast<size_t>(h / 2) * w + w * 3 / 4) * 4];
    return l[0] == 128 && l[1] == 128 && l[2] == 128 && r[0] == 200 && r[1] == 40 && r[2] == 10;
}

// the layers on the window, `p` (a render-mode presenter) committing the
// window's surface
void check_layers(Presenter& p)
{
    const vk::Device* d = vk::device_if_made();
    CHECK(d != nullptr);
    if (!d)
        return;
    std::string err;
    auto draw = VulkanDraw::make(*d, VK_FORMAT_B8G8R8A8_UNORM, &err);
    CHECK(draw != nullptr);
    if (!draw)
        return;
    auto layers = WaylandLayers::make(*d, window, draw.get(), VK_FORMAT_B8G8R8A8_UNORM, &err);
    if (!layers) {
        std::printf("layers: %s\n", err.c_str());
        CHECK(!"no layers");
        return;
    }
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
    const float density = SDL_GetWindowPixelDensity(window);
    p.set_desktop(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), false);
    // the desktop at the window's size: a full one and a small one over it,
    // that one shown twice its size
    const Viewport vp = Viewport::fit(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), static_cast<uint32_t>(pw),
                                      static_cast<uint32_t>(ph), false);
    std::vector<Layer> two = {picture_layer(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph)),
                              picture_layer(64, 48)};
    two[1].x = 40, two[1].y = 20, two[1].width = 128, two[1].height = 96;
    std::vector<WaylandLayers::Presented> presented;
    bool parent = false, timed = false;
    uint64_t n = 0, timed_n = 0;
    for (int i = 0; i < 30; i++) {
        pump();
        CHECK(layers->update(two, vp, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), density, ++n, &parent,
                             &timed));
        timed_n += timed;
        if (i == 0)
            CHECK(parent);  // two added: placed by the window's commit
        else
            CHECK(!parent);  // nothing moved
        p.present({}, 0, 0, "");  // the window's surface (mapped, the layers placed)
        int64_t refresh = 0;
        const auto got = layers->take_presented(&refresh);
        presented.insert(presented.end(), got.begin(), got.end());
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    for (int i = 0; i < 50 && presented.size() < timed_n; i++) {
        pump();
        int64_t refresh = 0;
        const auto got = layers->take_presented(&refresh);
        presented.insert(presented.end(), got.begin(), got.end());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    size_t on_screen = 0;
    uint64_t last = 0;
    bool ordered = true;
    for (const auto& pr : presented) {
        on_screen += pr.ns > 0;
        ordered = ordered && pr.number > last;
        last = pr.number;
    }
    auto sh = layers->shown();
    std::printf("layers: %llu timed, %zu presented, %zu on screen; %s\n", static_cast<unsigned long long>(timed_n),
                presented.size(), on_screen, layers->stats_text().c_str());
    CHECK(timed_n >= 20);  // the largest layer drew a new buffer most times
    CHECK(presented.size() == timed_n);
    CHECK(on_screen >= timed_n * 3 / 4);
    CHECK(ordered);
    CHECK(sh.size() == 2);
    if (sh.size() == 2) {
        const auto lg = [&](float px) { return static_cast<int32_t>(std::lround(px / density)); };
        std::printf("layers: %ux%u at %d,%d as %dx%d mod %llx; %ux%u at %d,%d as %dx%d\n", sh[0].w, sh[0].h, sh[0].x,
                    sh[0].y, sh[0].dst_w, sh[0].dst_h, static_cast<unsigned long long>(sh[0].modifier), sh[1].w,
                    sh[1].h, sh[1].x, sh[1].y, sh[1].dst_w, sh[1].dst_h);
        CHECK(sh[0].w == static_cast<uint32_t>(pw) && sh[0].h == static_cast<uint32_t>(ph));
        CHECK(sh[0].x == 0 && sh[0].y == 0 && sh[0].dst_w == lg(static_cast<float>(pw)) &&
              sh[0].dst_h == lg(static_cast<float>(ph)));
        CHECK(sh[1].w == 64 && sh[1].h == 48);  // the picture's size, scaled by the compositor
        CHECK(sh[1].x == lg(40) && sh[1].y == lg(20) && sh[1].dst_w == lg(128) && sh[1].dst_h == lg(96));
        CHECK(halves(layers->read_layer(0), sh[0].w, sh[0].h));
        CHECK(halves(layers->read_layer(1), 64, 48));
    }
    // moved: the window commits; removed: too
    two[1].x = 60;
    CHECK(layers->update(two, vp, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), density, ++n, &parent, &timed));
    CHECK(parent);
    sh = layers->shown();
    CHECK(sh.size() == 2 && sh[1].x == static_cast<int32_t>(std::lround(60 / density)));
    two.pop_back();
    CHECK(layers->update(two, vp, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), density, ++n, &parent, &timed));
    CHECK(parent);
    CHECK(layers->shown().size() == 1);
    // the nearest pixel: the compositor would scale it linearly, so its buffer
    // has the size it is shown at, and only the picture's colours
    std::vector<Layer> crisp = {picture_layer(8, 6)};
    crisp[0].x = 10, crisp[0].y = 10, crisp[0].width = 100, crisp[0].height = 75;
    crisp[0].filter = ScaleFilter::Nearest;
    CHECK(layers->update(crisp, vp, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), density, 0, &parent, &timed));
    sh = layers->shown();
    CHECK(sh.size() == 1);
    if (sh.size() == 1) {
        CHECK(sh[0].w == static_cast<uint32_t>(std::lround(static_cast<float>(sh[0].dst_w) * density)) &&
              sh[0].h == static_cast<uint32_t>(std::lround(static_cast<float>(sh[0].dst_h) * density)));
        const auto px = layers->read_layer(0);
        size_t other = px.empty() ? 1 : 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4)
            other += px[i] != 128 && px[i] != 200;
        std::printf("layers: nearest drawn at %ux%u, %zu pixels of other colours\n", sh[0].w, sh[0].h, other);
        CHECK_EQ(other, size_t{0});
    }
    p.present({}, 0, 0, "");
    pump();
    // surfaces side by side, each scaled, at a scale that puts their edges
    // between pixels: each starts where the one before it ends
    std::vector<Layer> row;
    for (int i = 0; i < 5; i++) {
        row.push_back(picture_layer(64, 48));
        row.back().x = 101 * i, row.back().width = 101, row.back().height = 77;
        // some drawn at the size shown: new buffers at each step, while the
        // others' are drawn in the same frame
        row.back().filter = i % 2 ? ScaleFilter::Nearest : ScaleFilter::Linear;
    }
    size_t gaps = 0;
    for (uint32_t win = 300; win < 340; win++) {
        const Viewport fit = Viewport::fit(505, 77, 2 * win, 240, false);
        CHECK(layers->update(row, fit, 2 * win, 240, density, 0, &parent, &timed));
        sh = layers->shown();
        CHECK(sh.size() == 5);
        for (size_t i = 1; i < sh.size(); i++)
            gaps += sh[i - 1].x + sh[i - 1].dst_w != sh[i].x;
        p.present({}, 0, 0, "");
        pump();
    }
    std::printf("layers: %zu gaps or overlaps between surfaces side by side\n", gaps);
    CHECK_EQ(gaps, size_t{0});
    p.present({}, 0, 0, "");
    layers.reset();
    draw.reset();
}

// each presenter on a window of its own, as urdpc makes one per window: on
// one wl_surface a chain without present ids made after one with them
// (Mesa's Wayland WSI on Intel) or one with present timing (NVIDIA 580) had
// its images held by the compositor, vkAcquireNextImageKHR timing out for
// seconds now and then
bool fresh_window()
{
    if (window)
        SDL_DestroyWindow(window);
    window = SDL_CreateWindow("urdpc test", 320, 240, SDL_WINDOW_VULKAN);
    CHECK(window != nullptr);
    if (!window)
        return false;
    SDL_ShowWindow(window);
    SDL_SyncWindow(window);
    for (int i = 0; i < 5; i++) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// work on the presenter's queue that never ends (an event no one sets),
// then the window resized: the swap chain made again waits for the queue,
// up to the deadline; the presenter failed (main.cpp ends the session).
// The GPU let go afterwards: the presenter frees everything then (a swap
// chain left behind aborts the process at exit on NVIDIA 595).
void check_hang()
{
    if (!fresh_window())
        return;
    std::string err;
    auto p = make_native_presenter(window, NativeMode::Render, &err);
    const vk::Device* d = vk::device_if_made();
    CHECK(p && d);
    if (!p || !d)
        return;
    p->set_desktop(320, 240, false);
    CHECK(p->present({picture_layer(320, 240)}, 0, 0, ""));
    CHECK(!p->failed());
    VkEventCreateInfo ec{};
    ec.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
    VkEvent ev = VK_NULL_HANDLE;
    CHECK(d->vkCreateEvent(d->dev, &ec, nullptr, &ev) == VK_SUCCESS);
    auto blocker = VulkanDraw::make(*d, VK_FORMAT_B8G8R8A8_UNORM, &err);
    CHECK(blocker != nullptr);
    if (!ev || !blocker)
        return;
    VkCommandBuffer cmd = blocker->begin();
    d->vkCmdWaitEvents(cmd, 1, &ev, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, nullptr, 0,
                       nullptr, 0, nullptr);
    CHECK(blocker->submit(VK_NULL_HANDLE, VK_NULL_HANDLE));
    SDL_SetWindowSize(window, 400, 300);
    SDL_SyncWindow(window);
    pump();
    const auto t0 = std::chrono::steady_clock::now();
    const bool shown = p->present({picture_layer(320, 240)}, 0, 0, "");
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    std::printf("GPU made to hang: present %s after %d ms, presenter %s\n", shown ? "done" : "failed",
                static_cast<int>(ms.count()), p->failed() ? "failed" : "fine");
    CHECK(!shown && p->failed() && ms.count() < 6000);
    CHECK(!p->present({picture_layer(320, 240)}, 0, 0, ""));
    d->vkSetEvent(d->dev, ev);
    d->vkDeviceWaitIdle(d->dev);
    d->vkDestroyEvent(d->dev, ev, nullptr);
    blocker.reset();
    p.reset();
}

void run(const char* what, const char* file, NativeMode mode = NativeMode::Auto)
{
    if (!fresh_window())
        return;
    std::string err;
    auto p = make_native_presenter(window, mode, &err);
    CHECK(p != nullptr);
    if (!p) {
        std::printf("%s: %s\n", what, err.c_str());
        return;
    }
    std::printf("%s\n", p->describe().c_str());
    if (mode == NativeMode::Layers)
        CHECK(p->describe().find("layers") != std::string::npos);
    CHECK(p->has_refresh_clock());
    CHECK(p->shows_rgb());
    check_clock(*p, what);
    check_presents(*p, what);
    check_snapshot(*p, what, file);
    check_scaled(*p, what, file);
    check_filters(*p, what, file);
    check_whole(*p, what, file);
    // resized: a new swap chain, the snapshot the new size
    SDL_SetWindowSize(window, 400, 300);
    SDL_SyncWindow(window);
    for (int i = 0; i < 20; i++) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check_snapshot(*p, what, file);
    check_scaled(*p, what, file);
    check_filters(*p, what, file);
    check_whole(*p, what, file);
    check_presents(*p, what);
    SDL_SetWindowSize(window, 320, 240);
    SDL_SyncWindow(window);
    pump();
}

}  // namespace

int main(int argc, char** argv)
{
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) {
        std::printf("no display: skipped\n");
        return 77;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SDL: %s: skipped\n", SDL_GetError());
        return 77;
    }
    if (!(native_presenter_window_flag() & SDL_WINDOW_VULKAN)) {
        std::printf("no Vulkan loader: skipped\n");
        return 77;
    }
    if (!fresh_window())
        return test::result();
    const std::string file = std::string(argc > 1 ? argv[1] : ".") + "/test_vulkan_presenter.bmp";
    {
        std::string err;
        auto probe = make_native_presenter(window, NativeMode::Auto, &err);
        if (!probe) {
            std::printf("%s: skipped\n", err.c_str());
            SDL_DestroyWindow(window);
            SDL_Quit();
            return 77;
        }
    }
    // "layers": only the layers mode (a swap chain on NVIDIA in a headless
    // stock mutter 50 stalls for seconds: its frame clock)
    const bool only_layers = argc > 2 && std::strcmp(argv[2], "layers") == 0;
    if (only_layers) {
        if (std::strcmp(SDL_GetCurrentVideoDriver(), "wayland") != 0)
            return 77;
        run("vulkan layers", file.c_str(), NativeMode::Layers);
        std::string why;
        fresh_window();
        auto p = make_native_presenter(window, NativeMode::Render, &why);
        CHECK(p != nullptr);
        if (p) {
            p->present({picture_layer(320, 240)}, 0, 0, "");
            check_layers(*p);
        }
        return test::result();
    }
    run("vulkan", file.c_str());
    setenv("URDPC_AB_NO_PRESENT_WAIT", "1", 1);  // read by each presenter
    run("vulkan, timer screen times", file.c_str());
    unsetenv("URDPC_AB_NO_PRESENT_WAIT");
    if (const vk::Device* d = vk::device_if_made(); d && d->present_timing) {
        // the A/B switch (read by each presenter): present_wait's wake-ups.
        // After the timer's run: NVIDIA's driver (580) stalls a timer-run
        // chain (presents without ids) made after this one on the device
        // with present timing; urdpc keeps one mode per process
        setenv("URDPC_AB_NO_PRESENT_TIMING", "1", 1);
        std::string why;
        fresh_window();
        auto p = make_native_presenter(window, NativeMode::Auto, &why);
        CHECK(p && p->describe().find("present_wait screen times") != std::string::npos);
        if (p)
            check_presents(*p, "vulkan, no present timing");
        unsetenv("URDPC_AB_NO_PRESENT_TIMING");
    } else {
        std::printf("no present timing on the device\n");
    }
    if (std::strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
        run("vulkan layers", file.c_str(), NativeMode::Layers);
        std::string why;
        fresh_window();
        auto p = make_native_presenter(window, NativeMode::Render, &why);
        CHECK(p != nullptr);
        if (p) {
            p->present({picture_layer(320, 240)}, 0, 0, "");
            check_layers(*p);
        }
    } else {
        std::printf("not Wayland: no layers mode checked\n");
    }
    // the A/B switch: no Vulkan presenter (SDL's renderer then)
    setenv("URDPC_NO_VULKAN_PRESENTER", "1", 1);
    std::string err;
    CHECK(make_native_presenter(window, NativeMode::Auto, &err) == nullptr);
    CHECK(native_presenter_window_flag() == 0);
    unsetenv("URDPC_NO_VULKAN_PRESENTER");
    // the fallback where the Vulkan presenter cannot be made: SDL's renderer
    // on the Vulkan window presents
    {
        auto sdl = make_sdl_presenter(window, false, &err);
        CHECK(sdl != nullptr);
        if (sdl) {
            std::printf("fallback: %s\n", sdl->describe().c_str());
            check_snapshot(*sdl, "fallback", file.c_str());
            check_scaled(*sdl, "fallback", file.c_str());
            check_filters(*sdl, "fallback", file.c_str());
            check_whole(*sdl, "fallback", file.c_str());
        }
    }
    check_hang();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return test::result();
}
