// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter on macOS: the window view's
// CAMetalLayer (the AppKit frontend's view, or SDL's Metal view), the view's CADisplayLink for the refresh ticks, and each
// drawable's presentedTime for the screen times. Two ways to draw:
//
// - layers (the default): each picture's IOSurface is a Core Animation
//   layer's contents (app/layer_tree_apple.h), and the window server converts
//   and scales it as it composes, or the display hardware does when it can
//   scan the surface out. This process draws nothing of the pictures. The
//   CAMetalLayer below them is black and tiny (scaled up), presented with the
//   transaction that changes the layers, so its presentedTime is when they
//   reached the screen.
// - metal: pictures are drawn from the decoder's CVPixelBuffers through a
//   CVMetalTextureCache (the two NV12 planes as textures, no copy), converted
//   to RGB in the fragment shader, into a drawable of the window's size.
//
// Neither has a colour space: the values go to the display as they are, as
// SDL's renderer leaves them.
//
// The display link runs on the main run loop (the UI thread, which the
// frontend's event wait spins), in its common modes so it ticks through live resizes;
// its ticks give the grid of refreshes. It is paused while nobody wants them.
// A present asked for a time goes through presentDrawable:atTime:. Presented
// handlers run on Metal's threads and only queue screen times, under a lock,
// in state they share. While the presenter lives the process is latency
// critical: no App Nap, no timer coalescing (the UI thread's timer hands the
// presents over a few milliseconds before their refresh).
#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <SDL3/SDL_metal.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "app/layer_tree_apple.h"
#include "app/metal_draw_apple.h"
#include "app/presenter.h"
#include "present/viewport.h"

namespace urdpc {
class MetalPresenter;
}

// the display link's target: forwards ticks to the presenter
@interface UrdpcLinkTarget : NSObject
@property(nonatomic, assign) urdpc::MetalPresenter* presenter;
- (void)tick:(CADisplayLink*)link API_AVAILABLE(macos(14.0));
@end

namespace urdpc {

namespace {

int64_t steady_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Core Animation's time (CACurrentMediaTime, seconds) on the steady clock,
// and back
int64_t ca_to_steady(CFTimeInterval t)
{
    return steady_ns() - static_cast<int64_t>((CACurrentMediaTime() - t) * 1e9);
}

CFTimeInterval steady_to_ca(int64_t t)
{
    return CACurrentMediaTime() + static_cast<double>(t - steady_ns()) / 1e9;
}

// screen times from Metal's threads to the UI thread
struct Shared
{
    std::mutex mx;
    std::vector<Presenter::ScreenTime> times;
    // present() to the screen, since the last stats line
    double to_screen_sum_ms = 0;
    double to_screen_max_ms = 0;
    uint64_t to_screen_n = 0;
    uint64_t dropped = 0;
    double gpu_ms = 0;  // our command buffers' GPU time
};

constexpr CGFloat kProbeSize = 16;  // the layers mode's drawable, scaled up

}  // namespace

class MetalPresenter final : public Presenter
{
public:
    MetalPresenter(NativeView v, bool layers) : host_(std::move(v)), view_(host_.view), layers_mode_(layers) {}

    bool init(std::string* err)
    {
        id l = ((__bridge NSView*)view_).layer;
        layer_ = [l isKindOfClass:[CAMetalLayer class]] ? (CAMetalLayer*)l : nil;
        device_ = MTLCreateSystemDefaultDevice();
        if (!layer_ || !device_) {
            *err = "no Metal device or layer";
            return false;
        }
        layer_.device = device_;
        layer_.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer_.framebufferOnly = YES;
        layer_.displaySyncEnabled = YES;
        queue_ = [device_ newCommandQueue];
        draw_ = MetalDraw::make((__bridge void*)device_, err);
        if (!draw_)
            return false;
        if (layers_mode_) {
            layer_.presentsWithTransaction = YES;
            layer_.drawableSize = CGSizeMake(kProbeSize, kProbeSize);
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            tree_ = std::make_unique<LayerTree>((__bridge void*)layer_);
            [CATransaction commit];
        }
        if (@available(macOS 14.0, *)) {
            target_ = [UrdpcLinkTarget new];
            target_.presenter = this;
            NSView* nsview = (__bridge NSView*)view_;
            link_ = [nsview displayLinkWithTarget:target_ selector:@selector(tick:)];
            [link_ addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        }
        activity_ = [NSProcessInfo.processInfo
            beginActivityWithOptions:NSActivityLatencyCritical | NSActivityUserInitiatedAllowingIdleSystemSleep
                              reason:@"remote desktop presentation"];
        return true;
    }

    ~MetalPresenter() override
    {
        if (@available(macOS 14.0, *))
            [link_ invalidate];
        target_.presenter = nullptr;
        // the GPU done with every picture before the decoders take them back
        id<MTLCommandBuffer> last = [queue_ commandBuffer];
        [last commit];
        [last waitUntilCompleted];
        if (tree_) {
            [CATransaction begin];
            tree_.reset();
            [CATransaction commit];
        }
        if (activity_)
            [NSProcessInfo.processInfo endActivity:activity_];
        if (host_.release)
            host_.release();
    }

    bool queues_presents() const override { return !layers_mode_; }

    bool shows_rgb() const override { return true; }  // both modes, layers and render

    std::string describe() const override
    {
        return std::string(layers_mode_ ? "layers, " : "metal ") + device_.name.UTF8String +
               (link_ ? ", display link" : ", no display link");
    }

    std::string stats_text() const override
    {
        std::lock_guard lk(shared_->mx);
        Shared& s = *shared_;
        char t[96];
        std::snprintf(t, sizeof t, "to_screen_ms %.1f/%.1f dropped %llu gpu_ms %.1f",
                      s.to_screen_n ? s.to_screen_sum_ms / static_cast<double>(s.to_screen_n) : 0.0, s.to_screen_max_ms,
                      static_cast<unsigned long long>(s.dropped), s.gpu_ms);
        s.to_screen_sum_ms = s.to_screen_max_ms = s.gpu_ms = 0;
        s.to_screen_n = s.dropped = 0;
        return t;
    }

    void set_desktop(uint32_t width, uint32_t height, bool stretch) override
    {
        std::lock_guard lk(present_mx_);  // the presenting thread reads them
        desktop_w_ = width;
        desktop_h_ = height;
        stretch_ = stretch;
    }

    bool present(const std::vector<Layer>& layers, uint64_t number, int64_t at_ns,
                 const std::string& snapshot) override
    {
        if (layers_mode_)
            return present_layers(layers, number, snapshot);
        @autoreleasepool {
            int pw = 0, ph = 0;
            host_.pixel_size(&pw, &ph);
            if (pw <= 0 || ph <= 0)
                return false;
            const CGSize size = CGSizeMake(pw, ph);
            if (!CGSizeEqualToSize(layer_.drawableSize, size))
                layer_.drawableSize = size;
            set_viewport(Viewport::fit(desktop_w_, desktop_h_, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph),
                                       stretch_));
            id<CAMetalDrawable> drawable = [layer_ nextDrawable];
            if (!drawable)
                return false;
            id<MTLCommandBuffer> cb = [queue_ commandBuffer];
            auto keep = draw_->draw((__bridge void*)cb, (__bridge void*)drawable.texture, layers, viewport());
            id<MTLTexture> copy = nil;
            std::shared_ptr<void> keep_copy;
            if (!snapshot.empty())
                copy = draw_copy(cb, layers, pw, ph, &keep_copy);
            // the pictures and their textures stay until the GPU is done
            count_gpu(cb);
            [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
              (void)keep;
              (void)keep_copy;
            }];
            on_presented(drawable, number);
            draw_window_changes();
            if (at_ns)
                [cb presentDrawable:drawable atTime:steady_to_ca(at_ns)];
            else
                [cb presentDrawable:drawable];
            [cb commit];
            marks_.committed_ns = mark_ns();
            draw_late_window_changes();
            draw_->flush();
            if (copy)
                save_snapshot(cb, copy, snapshot);
            return true;
        }
    }

    // the layers mode presents off the UI thread (URDPC_AB_PRESENT_ON_UI=1: on it, for A/B)
    bool can_present_off_ui() const override
    {
        static const bool on_ui = std::getenv("URDPC_AB_PRESENT_ON_UI") != nullptr;
        return layers_mode_ && !on_ui;
    }

    bool present_off_ui(const std::vector<Layer>& layers, uint64_t number, int width, int height,
                        PresentMarks* marks) override
    {
        return present_layers_core(layers, number, width, height, false, marks);
    }

    void after_present_off_ui() override { draw_late_window_changes(); }

    void window_to_desktop(float wx, float wy, float* x, float* y) const override
    {
        const float d = host_.pixel_density();
        const Viewport v = viewport();
        *x = v.to_desktop_x(wx * d);
        *y = v.to_desktop_y(wy * d);
    }

    void desktop_to_window(float x, float y, float* wx, float* wy) const override
    {
        const float d = host_.pixel_density();
        const Viewport v = viewport();
        *wx = v.to_drawable_x(x) / d;
        *wy = v.to_drawable_y(y) / d;
    }

    float desktop_scale() const override { return viewport().scale_x(); }

    bool has_refresh_clock() const override { return link_ != nil; }

    std::vector<int64_t> take_ticks(int64_t* period_ns) override
    {
        *period_ns = period_ns_;
        return std::exchange(ticks_, {});
    }

    void want_refreshes() override
    {
        idle_ticks_ = 0;
        // only when paused: the setter goes through AppKit each time (a
        // call a frame on the UI thread)
        if (@available(macOS 14.0, *))
            if (link_paused_) {
                link_.paused = NO;
                link_paused_ = false;
            }
    }

    std::vector<ScreenTime> take_screen_times() override
    {
        std::lock_guard lk(shared_->mx);
        return std::exchange(shared_->times, {});
    }

    bool visible() const override
    {
        NSWindow* w = ((__bridge NSView*)view_).window;
        return w && (w.occlusionState & NSWindowOcclusionStateVisible);
    }

    // the display link, on the UI thread
    void tick(CFTimeInterval at, CFTimeInterval period)
    {
        ticks_.push_back(ca_to_steady(at));
        period_ns_ = static_cast<int64_t>(period * 1e9);
        if (ticks_.size() > 8)
            ticks_.erase(ticks_.begin());  // nobody took them: keep the newest
        if (++idle_ticks_ > kIdleTicks) {
            if (@available(macOS 14.0, *))
                if (!link_paused_) {
                    link_.paused = YES;  // want_refreshes() starts it again
                    link_paused_ = true;
                }
        }
    }

private:
    // the GPU time of `cb` to the stats
    void count_gpu(id<MTLCommandBuffer> cb)
    {
        auto shared = shared_;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
          const double ms = (b.GPUEndTime - b.GPUStartTime) * 1e3;
          std::lock_guard lk(shared->mx);
          shared->gpu_ms += ms > 0 ? ms : 0;
        }];
    }

    // the screen time of `drawable` to the UI thread, and the stats
    void on_presented(id<CAMetalDrawable> drawable, uint64_t number)
    {
        auto shared = shared_;
        const int64_t handed = steady_ns();
        [drawable addPresentedHandler:^(id<MTLDrawable> d) {
          const CFTimeInterval t = d.presentedTime;
          const int64_t on_screen = t > 0 ? ca_to_steady(t) : 0;
          std::lock_guard lk(shared->mx);
          shared->times.push_back({number, on_screen});
          if (!on_screen) {
              shared->dropped++;
              return;
          }
          const double ms = static_cast<double>(on_screen - handed) / 1e6;
          shared->to_screen_sum_ms += ms;
          shared->to_screen_max_ms = std::max(shared->to_screen_max_ms, ms);
          shared->to_screen_n++;
        }];
    }

    // The layers mode: the pictures into the layer tree and the black
    // drawable below them in one transaction, committed now (Core Animation
    // has no present at a time; the pacer hands over a lead before the
    // refresh it is for).
    bool present_layers(const std::vector<Layer>& layers, uint64_t number, const std::string& snapshot)
    {
        int pw = 0, ph = 0;
        host_.pixel_size(&pw, &ph);
        if (!present_layers_core(layers, number, pw, ph, true, &marks_))
            return false;
        draw_late_window_changes();
        if (!snapshot.empty()) {
            @autoreleasepool {
                std::lock_guard lk(present_mx_);
                id<MTLCommandBuffer> scb = [queue_ commandBuffer];
                std::shared_ptr<void> keep;
                id<MTLTexture> copy = draw_copy(scb, layers, pw, ph, &keep);
                [scb commit];
                save_snapshot(scb, copy, snapshot);  // waits for it
                draw_->flush();
            }
        }
        return true;
    }

    // The present itself, on the UI thread (`window_changes`: AppKit's in
    // the transaction) or on the presenting thread (none: those are the UI
    // thread's). Core Animation takes explicit transactions from any thread.
    bool present_layers_core(const std::vector<Layer>& layers, uint64_t number, int pw, int ph,
                             bool window_changes, PresentMarks* marks)
    {
        std::lock_guard lk(present_mx_);
        @autoreleasepool {
            const CGFloat bw = layer_.bounds.size.width;
            if (pw <= 0 || ph <= 0 || bw <= 0)
                return false;
            const Viewport vp = Viewport::fit(desktop_w_, desktop_h_, static_cast<uint32_t>(pw),
                                              static_cast<uint32_t>(ph), stretch_);
            set_viewport(vp);
            id<CAMetalDrawable> drawable = [layer_ nextDrawable];
            if (!drawable)
                return false;
            marks->drawable_ns = mark_ns();
            id<MTLCommandBuffer> cb = [queue_ commandBuffer];
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            on_presented(drawable, number);
            count_gpu(cb);
            [cb commit];
            [cb waitUntilScheduled];
            marks->scheduled_ns = mark_ns();
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            const size_t skipped = tree_->update(layers, vp, static_cast<float>(pw / bw));
            if (window_changes)
                draw_window_changes();
            [drawable present];
            [CATransaction commit];
            [CATransaction flush];  // not with the run loop's own transaction: now
            marks->committed_ns = mark_ns();
            tree_->committed();
            if (skipped && !told_skipped_) {
                std::fprintf(stderr, "urdpc: layers: %zu pictures not on IOSurfaces left out\n", skipped);
                told_skipped_ = true;
            }
            return true;
        }
    }

    Viewport viewport() const
    {
        std::lock_guard lk(viewport_mx_);
        return viewport_;
    }

    void set_viewport(const Viewport& v)
    {
        std::lock_guard lk(viewport_mx_);
        viewport_ = v;
    }

    static constexpr int kIdleTicks = 60;  // a second at 60 Hz without want_refreshes(): pause the link

    // the same picture into a texture the CPU can read (snapshots)
    id<MTLTexture> draw_copy(id<MTLCommandBuffer> cb, const std::vector<Layer>& layers, int w, int h,
                             std::shared_ptr<void>* keep)
    {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:static_cast<NSUInteger>(w)
                                                                                     height:static_cast<NSUInteger>(h)
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeManaged;
        id<MTLTexture> t = [device_ newTextureWithDescriptor:td];
        *keep = draw_->draw((__bridge void*)cb, (__bridge void*)t, layers, viewport());
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit synchronizeResource:t];
        [blit endEncoding];
        return t;
    }

    void save_snapshot(id<MTLCommandBuffer> cb, id<MTLTexture> t, const std::string& file)
    {
        [cb waitUntilCompleted];
        const int w = static_cast<int>(t.width);
        const int h = static_cast<int>(t.height);
        SDL_Surface* s = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);  // BGRA in memory
        if (s) {
            [t getBytes:s->pixels
                bytesPerRow:static_cast<NSUInteger>(s->pitch)
                 fromRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h))
                mipmapLevel:0];
        }
        if (s && SDL_SaveBMP(s, file.c_str()))
            std::fprintf(stderr, "urdpc: snapshot %s %dx%d\n", file.c_str(), w, h);
        else
            std::fprintf(stderr, "urdpc: snapshot failed: %s\n", SDL_GetError());
        SDL_DestroySurface(s);
    }

    NativeView host_;
    void* view_;  // the NSView
    bool layers_mode_;
    std::unique_ptr<LayerTree> tree_;  // the layers mode
    id<NSObject> activity_ = nil;
    CAMetalLayer* layer_ = nil;
    id<MTLDevice> device_ = nil;
    id<MTLCommandQueue> queue_ = nil;
    std::unique_ptr<MetalDraw> draw_;
    UrdpcLinkTarget* target_ = nil;
    CADisplayLink* link_ = nil;  // macOS 14+
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    std::vector<int64_t> ticks_;
    int64_t period_ns_ = 0;
    int idle_ticks_ = 0;
    bool link_paused_ = false;  // as link_ is (UI thread); a new link runs
    uint32_t desktop_w_ = 0;
    uint32_t desktop_h_ = 0;
    bool stretch_ = false;
    mutable std::mutex viewport_mx_;  // the presenting thread sets it, the UI thread maps the mouse with it
    Viewport viewport_;
    std::mutex present_mx_;  // one present at a time, UI thread or presenting thread
    bool told_skipped_ = false;

    // the window changes waiting, and AppKit's drawing of them now, not at
    // the end of the run loop's turn: in the transaction this present is in
    // the late ones, after the picture went
    void draw_late_window_changes()
    {
        if (!run_late_window_changes())
            return;
        if (NSWindow* w = ((__bridge NSView*)view_).window)
            [w displayIfNeeded];
        [CATransaction flush];
    }

    void draw_window_changes()
    {
        if (!run_window_changes())
            return;
        if (NSWindow* w = ((__bridge NSView*)view_).window)
            [w displayIfNeeded];
    }
};

std::unique_ptr<Presenter> make_view_presenter(NativeView v, NativeMode mode, std::string* err)
{
    auto p = std::make_unique<MetalPresenter>(std::move(v), mode != NativeMode::Render);
    if (!p->init(err))
        return nullptr;  // the destructor releases the view
    return p;
}

std::unique_ptr<Presenter> make_native_presenter(SDL_Window* window, NativeMode mode, std::string* err)
{
    SDL_MetalView view = SDL_Metal_CreateView(window);
    if (!view) {
        *err = std::string("SDL_Metal_CreateView: ") + SDL_GetError();
        return nullptr;
    }
    NativeView v;
    v.view = view;
    v.pixel_size = [window](int* w, int* h) { SDL_GetWindowSizeInPixels(window, w, h); };
    v.pixel_density = [window] { return SDL_GetWindowPixelDensity(window); };
    v.release = [view] { SDL_Metal_DestroyView(view); };
    return make_view_presenter(std::move(v), mode, err);
}

SDL_WindowFlags native_presenter_window_flag()
{
    return SDL_WINDOW_METAL;
}

bool native_presenter_shows_memory()
{
    return false;
}

}  // namespace urdpc

@implementation UrdpcLinkTarget
- (void)tick:(CADisplayLink*)link
{
    if (_presenter)
        _presenter->tick(link.timestamp, link.targetTimestamp - link.timestamp);
}
@end
