// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter on Windows: a flip model
// swap chain (DXGI_SWAP_EFFECT_FLIP_DISCARD) on the SDL window, drawn with
// Direct3D 11 on the device the hardware decoder shares (d3d11_device.h):
// its pictures go from the decoder to the screen on the GPU alone
// (d3d11_draw.h). While it lives decoders hand out such pictures.
//
// The refresh clock: a thread waits for each vertical blank of the window's
// display (IDXGIOutput::WaitForVBlank) and queues its time; it pauses after a
// second without want_refreshes(). Where there is no vertical blank to wait
// for (no output for the window, the wait fails, or it returns at once, as
// on a virtual machine's display) a timer ticks at the display's rate instead. Screen times come from the swap chain's
// frame statistics (the refresh the newest present reached the screen in;
// the ones before it a refresh apart each, as a flip model chain with sync
// interval 1 shows them); without statistics, the first refresh after the
// present. Presents queue (one per refresh); the pacer hands each over a
// lead before its refresh, as to Core Animation, so the time asked for is
// not needed here.
//
// The layers mode (dcomp_layers.h): the pictures go to DirectComposition
// visuals over the window, the window manager composes them (on overlay
// planes where the display has them); no swap chain on the window. The
// default where the display scans NV12 out on an overlay plane, else the
// render mode; --presenter layers / render picks one. Its screen times are
// those of the largest picture's swap chain.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "app/d3d11_device.h"  // windows.h without min and max, before SDL's headers
#include "app/presenter.h"

#include <dwmapi.h>
#include <dxgi1_3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "app/d3d11_device.h"
#include "app/d3d11_draw.h"
#include "app/dcomp_layers.h"
#include "present/viewport.h"

namespace urdpc {

namespace {

using d3d11::ComPtr;

int64_t steady_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// a QueryPerformanceCounter time on the steady clock
int64_t qpc_to_steady(int64_t qpc)
{
    static const int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<int64_t>(f.QuadPart);
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int64_t steady = steady_ns();
    return steady - static_cast<int64_t>(static_cast<double>(now.QuadPart - qpc) * 1e9 / static_cast<double>(freq));
}

constexpr UINT kBuffers = 2;
constexpr int64_t kIdleNs = 1'000'000'000;  // the clock pauses after this long unwanted

class D3d11Presenter final : public Presenter
{
public:
    D3d11Presenter(SDL_Window* window, NativeMode mode) : window_(window), mode_(mode) {}

    bool init(std::string* err)
    {
        hwnd_ = static_cast<HWND>(
            SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        if (!hwnd_) {
            *err = "no window handle";
            return false;
        }
        dev_ = d3d11::shared_device(err);
        if (!dev_)
            return false;
        draw_ = D3d11Draw::make(dev_->dev.Get(), dev_->ctx.Get(), err);
        if (!draw_)
            return false;
        ComPtr<IDXGIDevice1> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(dev_->dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            *err = "no DXGI factory";
            return false;
        }
        dxgi->SetMaximumFrameLatency(1);  // a present waits for the one before it, not for a queue of them
        overlays_ = nv12_overlays(*dev_, hwnd_);
        if (mode_ == NativeMode::Layers || (mode_ == NativeMode::Auto && overlays_)) {
            layers_ = DcompLayers::make(*dev_, hwnd_, draw_.get(), err);
            if (!layers_)
                return false;
            update_period();
            clock_ = std::thread([this] { clock_thread(); });
            d3d11::set_gpu_pictures(true);
            return true;
        }
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = static_cast<UINT>(std::max(pw, 1));
        sd.Height = static_cast<UINT>(std::max(ph, 1));
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = kBuffers;
        sd.Scaling = DXGI_SCALING_NONE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        HRESULT hr = factory->CreateSwapChainForHwnd(dev_->dev.Get(), hwnd_, &sd, nullptr, nullptr, &swap_);
        if (FAILED(hr)) {
            char b[64];
            std::snprintf(b, sizeof b, "CreateSwapChainForHwnd 0x%08lx", static_cast<unsigned long>(hr));
            *err = b;
            return false;
        }
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);  // SDL does full screen
        buf_w_ = sd.Width, buf_h_ = sd.Height;
        if (!make_target(err))
            return false;
        update_period();
        clock_ = std::thread([this] { clock_thread(); });
        d3d11::set_gpu_pictures(true);
        return true;
    }

    ~D3d11Presenter() override
    {
        d3d11::set_gpu_pictures(false);
        {
            std::lock_guard lk(clock_mx_);
            stop_ = true;
        }
        clock_cv_.notify_all();
        if (clock_.joinable())
            clock_.join();
        target_.Reset();
        swap_.Reset();
        layers_.reset();
        if (dev_)
            dev_->ctx->Flush();
    }

    std::string describe() const override
    {
        return std::string(layers_ ? "d3d11 layers, " : "d3d11 ") + dev_->adapter +
               (layers_ ? ", directcomposition" : ", flip discard") + ", vblank clock" +
               (overlays_ ? ", nv12 overlays" : ", no nv12 overlays");
    }

    std::string stats_text() const override
    {
        std::lock_guard lk(times_mx_);
        double vblank_ms = 0;
        {
            std::lock_guard ck(clock_mx_);
            if (recent_ticks_.size() > 1)
                vblank_ms = static_cast<double>(recent_ticks_.back() - recent_ticks_.front()) / 1e6 /
                            static_cast<double>(recent_ticks_.size() - 1);
        }
        char t[160];
        std::snprintf(t, sizeof t, "to_screen_ms %.1f/%.1f dropped %llu vblank_ms %.2f stats %s %s",
                      to_screen_n_ ? to_screen_sum_ms_ / static_cast<double>(to_screen_n_) : 0.0, to_screen_max_ms_,
                      static_cast<unsigned long long>(dropped_), vblank_ms, stats_ok_ ? "yes" : "no",
                      layers_ ? layers_->stats_text().c_str() : draw_->stats_text().c_str());
        to_screen_sum_ms_ = to_screen_max_ms_ = 0;
        to_screen_n_ = dropped_ = 0;
        return t;
    }

    bool shows_rgb() const override { return true; }
    bool device_lost() const override { return dev_ && d3d11::lost(*dev_); }

    void set_desktop(uint32_t width, uint32_t height, bool stretch) override
    {
        desktop_w_ = width;
        desktop_h_ = height;
        stretch_ = stretch;
    }

    bool present(const std::vector<Layer>& layers, uint64_t number, int64_t, const std::string& snapshot) override
    {
        // URDPC_TEST_D3D11_LOST=N (tests): the device taken for lost at the
        // N-th present, as after a reset
        if (test_lose_at_ && ++presents_ == test_lose_at_) {
            std::fprintf(stderr, "urdpc: d3d11: device taken for lost at present %ld (URDPC_TEST_D3D11_LOST)\n",
                         presents_);
            d3d11::test_lose(*dev_);
        }
        if (device_lost())
            return false;
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        if (pw <= 0 || ph <= 0)
            return false;
        if (layers_)
            return present_layers(layers, number, snapshot, static_cast<UINT>(pw), static_cast<UINT>(ph));
        if (static_cast<UINT>(pw) != buf_w_ || static_cast<UINT>(ph) != buf_h_) {
            target_.Reset();
            dev_->ctx->ClearState();
            std::string err;
            if (FAILED(swap_->ResizeBuffers(0, static_cast<UINT>(pw), static_cast<UINT>(ph), DXGI_FORMAT_UNKNOWN, 0)) ||
                !make_target(&err))
                return false;
            buf_w_ = static_cast<UINT>(pw), buf_h_ = static_cast<UINT>(ph);
        }
        viewport_ = Viewport::fit(desktop_w_, desktop_h_, buf_w_, buf_h_, stretch_);
        marks_ = {};
        marks_.drawable_ns = mark_ns();
        {
            d3d11::ContextLock lock(*dev_);  // the AVC444 pass sets the pipeline on another thread
            draw_->draw(target_.Get(), buf_w_, buf_h_, layers, viewport_);
        }
        if (draw_->skipped() && !told_skipped_) {
            std::fprintf(stderr, "urdpc: d3d11: pictures it cannot draw left out (a kind or a lost device's)\n");
            told_skipped_ = true;
        }
        if (!snapshot.empty()) {
            ComPtr<ID3D11Resource> back;
            target_->GetResource(&back);
            save_snapshot(snapshot, back.Get());
        }
        marks_.scheduled_ns = mark_ns();
        run_window_changes();
        const int64_t handed = steady_ns();
        const HRESULT hr = swap_->Present(1, 0);
        marks_.committed_ns = mark_ns();
        if (FAILED(hr))
            return false;
        UINT count = 0;
        swap_->GetLastPresentCount(&count);
        if (number) {
            std::lock_guard lk(times_mx_);
            pending_.push_back({number, count, handed, swap_});
        }
        run_late_window_changes();
        return true;
    }

    bool present_layers(const std::vector<Layer>& layers, uint64_t number, const std::string& snapshot, UINT pw, UINT ph)
    {
        buf_w_ = pw, buf_h_ = ph;
        viewport_ = Viewport::fit(desktop_w_, desktop_h_, buf_w_, buf_h_, stretch_);
        marks_ = {};
        marks_.drawable_ns = mark_ns();
        marks_.scheduled_ns = mark_ns();
        run_window_changes();
        const int64_t handed = steady_ns();
        const bool ok = layers_->update(layers, viewport_, buf_w_, buf_h_);
        marks_.committed_ns = mark_ns();
        if (!ok)
            return false;
        if (layers_->skipped() && !told_skipped_) {
            std::fprintf(stderr, "urdpc: d3d11: pictures it cannot draw left out (a kind or a lost device's)\n");
            told_skipped_ = true;
        }
        if (!snapshot.empty())
            snapshot_layers(layers, snapshot);
        UINT count = 0;
        IDXGISwapChain1* primary = layers_->primary(&count);
        if (number && primary) {
            std::lock_guard lk(times_mx_);
            pending_.push_back({number, count, handed, primary});
        }
        run_late_window_changes();
        return true;
    }

    void window_to_desktop(float wx, float wy, float* x, float* y) const override
    {
        const float d = SDL_GetWindowPixelDensity(window_);
        *x = viewport_.to_desktop_x(wx * d);
        *y = viewport_.to_desktop_y(wy * d);
    }

    void desktop_to_window(float x, float y, float* wx, float* wy) const override
    {
        const float d = SDL_GetWindowPixelDensity(window_);
        *wx = viewport_.to_drawable_x(x) / d;
        *wy = viewport_.to_drawable_y(y) / d;
    }

    float desktop_scale() const override { return viewport_.scale_x(); }

    bool has_refresh_clock() const override { return true; }

    std::vector<int64_t> take_ticks(int64_t* period_ns) override
    {
        update_period();
        *period_ns = period_ns_;
        std::lock_guard lk(clock_mx_);
        return std::exchange(ticks_, {});
    }

    void want_refreshes() override
    {
        wanted_ns_ = steady_ns();
        if (paused_.load())
            clock_cv_.notify_all();
    }

    std::vector<ScreenTime> take_screen_times() override
    {
        DXGI_FRAME_STATISTICS st{};
        IDXGISwapChain1* stats_of = nullptr;  // whose statistics st are
        bool stats = false;
        std::vector<int64_t> ticks;
        {
            std::lock_guard lk(clock_mx_);
            ticks = recent_ticks_;
        }
        const int64_t now = steady_ns();
        std::vector<ScreenTime> out;
        std::lock_guard lk(times_mx_);
        while (!pending_.empty()) {
            const Pending& p = pending_.front();
            if (p.swap.Get() != stats_of) {
                stats_of = p.swap.Get();
                st = {};
                stats = SUCCEEDED(stats_of->GetFrameStatistics(&st)) && st.PresentCount > 0;
                stats_ok_ = stats;
            }
            int64_t on_screen = -1;  // not known yet
            if (stats && p.count <= st.PresentCount) {
                // the newest present shown: in refresh PresentRefreshCount;
                // the sampled time is SyncRefreshCount's
                const int64_t shown = qpc_to_steady(st.SyncQPCTime.QuadPart) -
                                      static_cast<int64_t>(st.SyncRefreshCount - st.PresentRefreshCount) * period_ns_;
                on_screen = shown - static_cast<int64_t>(st.PresentCount - p.count) * period_ns_;
            } else if (!stats) {
                for (const int64_t t : ticks)
                    if (t > p.handed_ns) {
                        on_screen = t;
                        break;
                    }
            }
            if (on_screen < 0 && now - p.handed_ns > kIdleNs)
                on_screen = 0;  // never seen: dropped
            if (on_screen < 0)
                break;
            out.push_back({p.number, on_screen});
            if (on_screen == 0) {
                dropped_++;
            } else {
                const double ms = static_cast<double>(on_screen - p.handed_ns) / 1e6;
                to_screen_sum_ms_ += ms;
                to_screen_max_ms_ = std::max(to_screen_max_ms_, ms);
                to_screen_n_++;
            }
            pending_.pop_front();
        }
        return out;
    }

    bool visible() const override { return IsWindowVisible(hwnd_) && !IsIconic(hwnd_); }

private:
    struct Pending
    {
        uint64_t number;
        UINT count;  // the swap chain's present count
        int64_t handed_ns;
        ComPtr<IDXGISwapChain1> swap;  // whose
    };

    bool make_target(std::string* err)
    {
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back))) ||
            FAILED(dev_->dev->CreateRenderTargetView(back.Get(), nullptr, &target_))) {
            *err = "no render target for the swap chain";
            return false;
        }
        // the display the window is on now: the clock waits for its refreshes
        ComPtr<IDXGIOutput> output;
        if (SUCCEEDED(swap_->GetContainingOutput(&output))) {
            std::lock_guard lk(clock_mx_);
            output_ = output;
        }
        return true;
    }

    // the refresh period of the window's display (SDL's mode: the exact rate)
    void update_period()
    {
        const SDL_DisplayID d = SDL_GetDisplayForWindow(window_);
        if (d == display_ && period_ns_)
            return;
        display_ = d;
        const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(d);
        const double hz = m && m->refresh_rate > 0 ? m->refresh_rate : 60.0;
        period_ns_ = static_cast<int64_t>(1e9 / hz);
        // and the output, for the clock
        ComPtr<IDXGIOutput> output = containing_output();
        if (output) {
            std::lock_guard lk(clock_mx_);
            output_ = output;
        }
    }

    // the output the window is on: the swap chain's, in the layers mode the
    // one of the window's monitor
    ComPtr<IDXGIOutput> containing_output()
    {
        ComPtr<IDXGIOutput> output;
        if (swap_) {
            swap_->GetContainingOutput(&output);
            return output;
        }
        const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dev_->dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)))
            return nullptr;
        for (UINT i = 0; adapter->EnumOutputs(i, &output) != DXGI_ERROR_NOT_FOUND; i++, output.Reset()) {
            DXGI_OUTPUT_DESC d{};
            if (SUCCEEDED(output->GetDesc(&d)) && d.Monitor == mon)
                return output;
        }
        return nullptr;
    }

    void clock_thread()
    {
        const bool no_vblank = std::getenv("URDPC_AB_NO_VBLANK") != nullptr;  // A/B, tests: the timer
        // tests: a wait that returns at once, as a virtual machine's display has
        const bool hollow_wait = std::getenv("URDPC_AB_HOLLOW_VBLANK") != nullptr;
        bool told = false;
        int64_t due = 0;  // the timer's next refresh
        bool hollow = false;  // the wait returns at once: not a vertical blank
        int quick = 0;        // waits in a row that returned far sooner than a refresh
        int64_t prev = 0;
        for (;;) {
            ComPtr<IDXGIOutput> output;
            {
                std::unique_lock lk(clock_mx_);
                clock_cv_.wait(lk, [this] {
                    paused_ = steady_ns() - wanted_ns_.load() > kIdleNs;
                    return stop_ || !paused_;
                });
                if (stop_)
                    return;
                output = output_;
            }
            HRESULT hr = E_FAIL;
            if (output && !no_vblank && !hollow) {
                hr = hollow_wait ? S_OK : output->WaitForVBlank();
                // two blanks are a refresh apart; back to back far sooner, a few times
                // in a row: the wait does not wait
                const int64_t now = steady_ns();
                quick = SUCCEEDED(hr) && prev && now - prev < period_ns_.load() / 4 ? quick + 1 : 0;
                prev = now;
                if (quick >= 4) {
                    hollow = true;
                    hr = E_FAIL;
                }
            }
            if (FAILED(hr)) {
                if (!told) {
                    std::fprintf(stderr, "urdpc: d3d11: no vertical blank to wait for (%s), a timer at the display rate\n",
                                 no_vblank ? "URDPC_AB_NO_VBLANK" : hollow ? "the wait returns at once"
                                                                  : output ? "the wait fails" : "no output");
                    told = true;
                }
                // a period after the last one due (not after the wake-up, late
                // by the sleep's granularity); after a pause or a stall: from now
                const int64_t period = period_ns_.load();
                const int64_t now = steady_ns();
                due = due && due + period > now ? due + period : now + period;
                std::this_thread::sleep_for(std::chrono::nanoseconds(due - now));
            } else {
                due = 0;
            }
            const int64_t t = steady_ns();
            std::lock_guard lk(clock_mx_);
            ticks_.push_back(t);
            if (ticks_.size() > 8)
                ticks_.erase(ticks_.begin());  // nobody took them: the newest
            recent_ticks_.push_back(t);
            if (recent_ticks_.size() > 16)
                recent_ticks_.erase(recent_ticks_.begin());
        }
    }

    // the window as the window manager composed it (the layers' previous
    // update, maybe: it composes when it does); where it cannot be captured,
    // the layers drawn as the render mode draws them
    void snapshot_layers(const std::vector<Layer>& layers, const std::string& file)
    {
        if (capture_window(file))
            return;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = buf_w_;
        td.Height = buf_h_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> t;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(dev_->dev->CreateTexture2D(&td, nullptr, &t)) ||
            FAILED(dev_->dev->CreateRenderTargetView(t.Get(), nullptr, &rtv))) {
            std::fprintf(stderr, "urdpc: snapshot failed\n");
            return;
        }
        {
            d3d11::ContextLock lock(*dev_);
            draw_->draw(rtv.Get(), buf_w_, buf_h_, layers, viewport_);
        }
        save_snapshot(file, t.Get());
    }

    bool capture_window(const std::string& file)
    {
        DwmFlush();  // the updates committed composed
        HDC wdc = GetDC(hwnd_);
        HDC mdc = CreateCompatibleDC(wdc);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = static_cast<LONG>(buf_w_);
        bi.bmiHeader.biHeight = -static_cast<LONG>(buf_h_);
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = bmp ? SelectObject(mdc, bmp) : nullptr;
        bool ok = bmp && PrintWindow(hwnd_, mdc, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
        if (ok) {
            SDL_Surface* sf = SDL_CreateSurfaceFrom(static_cast<int>(buf_w_), static_cast<int>(buf_h_),
                                                    SDL_PIXELFORMAT_XRGB8888, bits, static_cast<int>(buf_w_) * 4);
            ok = sf && SDL_SaveBMP(sf, file.c_str());
            SDL_DestroySurface(sf);
            if (ok)
                std::fprintf(stderr, "urdpc: snapshot %s %ux%u (composed)\n", file.c_str(), buf_w_, buf_h_);
        }
        if (old)
            SelectObject(mdc, old);
        if (bmp)
            DeleteObject(bmp);
        DeleteDC(mdc);
        ReleaseDC(hwnd_, wdc);
        return ok;
    }

    void save_snapshot(const std::string& file, ID3D11Resource* back)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = buf_w_;
        td.Height = buf_h_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        D3D11_MAPPED_SUBRESOURCE m{};
        SDL_Surface* s = nullptr;
        if (SUCCEEDED(dev_->dev->CreateTexture2D(&td, nullptr, &staging))) {
            dev_->ctx->CopyResource(staging.Get(), back);
            if (SUCCEEDED(dev_->ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                s = SDL_CreateSurface(static_cast<int>(buf_w_), static_cast<int>(buf_h_), SDL_PIXELFORMAT_ARGB8888);
                if (s)
                    for (UINT r = 0; r < buf_h_; r++)
                        std::memcpy(static_cast<uint8_t*>(s->pixels) + static_cast<size_t>(r) * s->pitch,
                                    static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(r) * m.RowPitch,
                                    static_cast<size_t>(buf_w_) * 4);
                dev_->ctx->Unmap(staging.Get(), 0);
            }
        }
        if (s && SDL_SaveBMP(s, file.c_str()))
            std::fprintf(stderr, "urdpc: snapshot %s %ux%u\n", file.c_str(), buf_w_, buf_h_);
        else
            std::fprintf(stderr, "urdpc: snapshot failed\n");
        SDL_DestroySurface(s);
    }

    SDL_Window* window_;
    NativeMode mode_;
    HWND hwnd_ = nullptr;
    bool overlays_ = false;
    std::unique_ptr<DcompLayers> layers_;  // the layers mode
    const d3d11::Device* dev_ = nullptr;
    long test_lose_at_ = std::getenv("URDPC_TEST_D3D11_LOST") ? std::atol(std::getenv("URDPC_TEST_D3D11_LOST")) : 0;
    long presents_ = 0;
    std::unique_ptr<D3d11Draw> draw_;
    ComPtr<IDXGISwapChain1> swap_;
    ComPtr<ID3D11RenderTargetView> target_;
    UINT buf_w_ = 0, buf_h_ = 0;
    uint32_t desktop_w_ = 0, desktop_h_ = 0;
    bool stretch_ = false;
    Viewport viewport_;
    bool told_skipped_ = false;
    SDL_DisplayID display_ = 0;
    std::atomic<int64_t> period_ns_{0};  // the clock thread's timer reads it

    // the clock thread's
    std::thread clock_;
    mutable std::mutex clock_mx_;
    std::condition_variable clock_cv_;
    bool stop_ = false;
    ComPtr<IDXGIOutput> output_;
    std::vector<int64_t> ticks_;         // for take_ticks()
    std::vector<int64_t> recent_ticks_;  // the screen times without statistics
    std::atomic<int64_t> wanted_ns_{0};
    std::atomic<bool> paused_{false};

    std::atomic<bool> stats_ok_{false};
    mutable std::mutex times_mx_;
    std::deque<Pending> pending_;
    mutable double to_screen_sum_ms_ = 0;
    mutable double to_screen_max_ms_ = 0;
    mutable uint64_t to_screen_n_ = 0;
    mutable uint64_t dropped_ = 0;
};

}  // namespace

std::unique_ptr<Presenter> make_native_presenter(SDL_Window* window, NativeMode mode, std::string* err)
{
    if (std::getenv("URDPC_NO_D3D11_PRESENTER")) {  // A/B: SDL's renderer
        *err = "off (URDPC_NO_D3D11_PRESENTER)";
        return nullptr;
    }
    auto p = std::make_unique<D3d11Presenter>(window, mode);
    if (!p->init(err))
        return nullptr;
    return p;
}

SDL_WindowFlags native_presenter_window_flag()
{
    return 0;
}

std::unique_ptr<Presenter> make_view_presenter(NativeView, NativeMode, std::string* err)
{
    *err = "no native view frontend on Windows";
    return nullptr;
}

bool native_presenter_shows_memory()
{
    return true;
}

}  // namespace urdpc
