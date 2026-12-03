// SPDX-License-Identifier: GPL-3.0-or-later
// The Windows presenter (app/d3d11_presenter.cpp) on a window of its own:
// its refresh clock ticks a display period apart, also where there is no
// vertical blank to wait for (no output for the window, or a wait that
// returns at once, as on a virtual machine's display: the timer, forced
// here with URDPC_AB_NO_VBLANK and URDPC_AB_HOLLOW_VBLANK);
// presents reach the screen (screen times come back), in both modes,
// render and layers. Exits 77 without a desktop (a service session) or a
// D3D11 device.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "app/d3d11_device.h"
#include "app/presenter.h"
#include "check.h"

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
    f->bytes.assign(static_cast<size_t>(w) * h * 4, 128);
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
    // the average gap, refreshes missed left out (a real vertical blank may
    // miss one now and then; a timer wakes late by the sleep's granularity,
    // on a virtual machine ~1 ms, but must not add that up)
    double sum = 0;
    size_t n = 0;
    for (const double g : gaps)
        if (g < 1.5 * static_cast<double>(period))
            sum += g, n++;
    const double avg = n ? sum / static_cast<double>(n) : 0;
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
    int64_t period = 0;
    for (uint64_t n = 1; n <= 30; n++) {
        p.want_refreshes();
        pump();
        p.take_ticks(&period);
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
}

void run(NativeMode mode, const char* what)
{
    std::string err;
    auto p = make_native_presenter(window, mode, &err);
    CHECK(p != nullptr);
    if (!p) {
        std::printf("%s: %s\n", what, err.c_str());
        return;
    }
    std::printf("%s\n", p->describe().c_str());
    CHECK(p->has_refresh_clock());
    check_clock(*p, what);
    check_presents(*p, what);
}

}  // namespace

int main(int, char**)
{
    USEROBJECTFLAGS uf{};
    if (!GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &uf, sizeof uf, nullptr) ||
        !(uf.dwFlags & WSF_VISIBLE)) {
        std::printf("no interactive window station: skipped\n");
        return 77;
    }
    std::string err;
    if (!d3d11::shared_device(&err)) {
        std::printf("%s: skipped\n", err.c_str());
        return 77;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SDL: %s: skipped\n", SDL_GetError());
        return 77;
    }
    window = SDL_CreateWindow("urdpc test", 320, 240, 0);
    CHECK(window != nullptr);
    if (!window)
        return test::result();
    run(NativeMode::Render, "render");
    run(NativeMode::Layers, "layers");
    _putenv_s("URDPC_AB_NO_VBLANK", "1");  // read once, by the next clock thread
    run(NativeMode::Render, "render, timer");
    _putenv_s("URDPC_AB_NO_VBLANK", "");
    _putenv_s("URDPC_AB_HOLLOW_VBLANK", "1");  // the wait returns at once: found out, the timer
    run(NativeMode::Render, "render, hollow wait");
    run(NativeMode::Layers, "layers, hollow wait");
    SDL_DestroyWindow(window);
    SDL_Quit();
    return test::result();
}
