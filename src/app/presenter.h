// SPDX-License-Identifier: GPL-3.0-or-later
// A backend that draws decoded pictures on the SDL window and presents them:
// the platform's own (Metal on macOS) where
// there is one, SDL's renderer everywhere else.
//
// The UI thread calls everything. A backend with a refresh clock reports the
// display's ticks and the screen times of its presents, and presents at a
// time asked for; the low-latency pacer (present/low_latency_pacer.h) decides
// from them which refresh a present is for and when to hand it over.
#pragma once

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app/native_mode.h"
#include "present/frame_sync.h"
#include "present/picture.h"
#include "present/viewport.h"

namespace urdpc {

class Presenter
{
public:
    struct ScreenTime
    {
        uint64_t number;       // as given to present()
        int64_t on_screen_ns;  // steady clock; 0: dropped, never shown
    };

    virtual ~Presenter() = default;

    // for the log
    virtual std::string describe() const = 0;
    // for the stats line, the backend's own counters
    virtual std::string stats_text() const { return {}; }

    // shows pictures of Kind::BGRA (AVC444 is advertised only then)
    virtual bool shows_rgb() const { return false; }
    // the desktop's size in pixels and how it fills the window
    virtual void set_desktop(uint32_t width, uint32_t height, Fit fit) = 0;
    void set_desktop(uint32_t width, uint32_t height, bool stretch)
    {
        set_desktop(width, height, stretch ? Fit::Stretch : Fit::Letterbox);
    }

    // Draws the layers in order over black and presents them, at `at_ns`
    // (steady clock; 0: at once; a backend without a refresh clock ignores
    // it). `number` identifies the present in take_screen_times();
    // `snapshot`: if not empty, what was drawn is saved there (BMP, window
    // pixels). False if nothing was presented (no drawable).
    virtual bool present(const std::vector<Layer>& layers, uint64_t number, int64_t at_ns,
                         const std::string& snapshot) = 0;

    // A window point (SDL's window coordinates) on the desktop, and back.
    virtual void window_to_desktop(float wx, float wy, float* x, float* y) const = 0;
    virtual void desktop_to_window(float x, float y, float* wx, float* wy) const = 0;
    // window pixels per desktop pixel
    virtual float desktop_scale() const = 0;

    // The display's refresh clock. None here: the caller paces by a timer.
    virtual bool has_refresh_clock() const { return false; }
    // presents are shown in order, one per refresh (a late one delays those
    // after it); false: a newer present replaces one not shown yet
    virtual bool queues_presents() const { return true; }
    // Ticks since the last call (steady clock, ns), and the refresh period.
    virtual std::vector<int64_t> take_ticks(int64_t* period_ns)
    {
        (void)period_ns;
        return {};
    }
    // Keep the clock ticking (it pauses after a second without this call).
    virtual void want_refreshes() {}
    // Screen times that came since the last call (presents of no number
    // left out).
    virtual std::vector<ScreenTime> take_screen_times() { return {}; }
    // Some of the window is on screen: presents of a hidden window are
    // dropped, and its refresh clock does not tick.
    virtual bool visible() const { return true; }
    // The last present's own steps (steady ns, 0: not known): the drawable
    // got, the GPU work scheduled. The frame log: where a slow present spent
    // its time (a slow one misses the window server's deadline).
    struct PresentMarks
    {
        int64_t drawable_ns = 0;
        int64_t scheduled_ns = 0;
        int64_t committed_ns = 0;
    };
    PresentMarks last_marks() const { return marks_; }

    // Presents off the UI thread: the
    // presenting thread draws `layers` for a window of width x height
    // pixels and presents them, without window changes (AppKit's: the UI
    // thread's). Called on that thread only, never at the same time as
    // present(). `marks`: its steps. False: nothing presented.
    virtual bool can_present_off_ui() const { return false; }
    virtual bool present_off_ui(const std::vector<Layer>& layers, uint64_t number, int width, int height,
                                PresentMarks* marks)
    {
        (void)layers, (void)number, (void)width, (void)height, (void)marks;
        return false;
    }
    // UI thread, after a present off it: the window changes that go after
    // the picture (FrameSync::Phase::AfterPresent)
    virtual void after_present_off_ui() {}

    // The GPU did not finish the backend's work in time (a device or driver
    // that hangs): nothing is presented again. Any thread.
    virtual bool failed() const { return false; }
    // The GPU's device was lost (reset or removed by the system: Windows'
    // TDR): nothing is presented again, but a new presenter (on a new
    // device) may work. Any thread.
    virtual bool device_lost() const { return false; }

    // Window changes posted to `sync` run inside each present, in its
    // window update (present/frame_sync.h); without one they run when
    // overdue only.
    void set_frame_sync(FrameSync* sync) { sync_ = sync; }

protected:
    // what waits in sync_, now; true if anything ran
    bool run_window_changes() { return sync_ && sync_->run_with_present() > 0; }
    // after the picture is committed: the expensive ones (the title)
    bool run_late_window_changes() { return sync_ && sync_->run_after_present() > 0; }

protected:
    PresentMarks marks_;

    static int64_t mark_ns()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

private:
    FrameSync* sync_ = nullptr;
};

// SDL's renderer; `vsync` waits for the refresh in present.
std::unique_ptr<Presenter> make_sdl_presenter(SDL_Window* window, bool vsync, std::string* err);

// The platform's own presenter for a window made with its flag
// (native_presenter_window_flag()), or null where there is none.
std::unique_ptr<Presenter> make_native_presenter(SDL_Window* window, NativeMode mode, std::string* err);
// The SDL window flag the native presenter needs (0: there is none).
SDL_WindowFlags native_presenter_window_flag();
// Whether the native presenter draws pictures in memory too (the software
// decoder's I420; Windows' D3D11), not only the system's surfaces.
bool native_presenter_shows_memory();

// A view the platform's presenter draws in, as a frontend has it (macOS: an
// NSView whose layer is a CAMetalLayer). The functions are called on the UI
// thread.
struct NativeView
{
    void* view = nullptr;
    std::function<void(int* width, int* height)> pixel_size;
    std::function<float()> pixel_density;  // pixels per point
    std::function<void()> release;         // when the presenter goes (may be empty)
};
// The platform's own presenter in `v`, null where there is none.
std::unique_ptr<Presenter> make_view_presenter(NativeView v, NativeMode mode, std::string* err);

}  // namespace urdpc
