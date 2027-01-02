// SPDX-License-Identifier: GPL-3.0-or-later
// The AppKit frontend (app/frontend.h), macOS: the same window, menus and
// input as the SDL frontend (SDL's Cocoa code is the reference for every
// behaviour here), without SDL's event queue on the UI thread.
//
// The run loop: the client's turn (Frontend::Driver::on_turn) runs from a
// run loop source (wake(), any thread), a timer (the time the turn asked
// for) and an observer before the loop sleeps (after events), all in the
// common modes. Live resizing, menus and the full screen animation run
// their own loops in other modes: the turns, and so the pictures, go on.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

#include "app/frontend.h"
#include "app/launcher.h"
#include "app/mac_input.h"
#include "app/presenter.h"
#include "app/window_place.h"
#include "client/rdp_client.h"

#if !__has_feature(objc_arc)
#error "frontend_apple.mm needs ARC (-fobjc-arc)"
#endif

namespace urdpc {
class AppleFrontend;
}

// The window's content: a CAMetalLayer the presenter draws in, and the
// mouse. Keys come through a local event monitor (key up with Command held
// never reaches a window).
@interface URDPCView : NSView
@property(nonatomic, assign) urdpc::AppleFrontend* frontend;
@property(nonatomic, strong) NSCursor* cursor;
@end

@interface URDPCWindowDelegate : NSObject <NSWindowDelegate, NSApplicationDelegate>
@property(nonatomic, assign) urdpc::AppleFrontend* frontend;
@end

namespace urdpc {
namespace {

uint64_t now_ms()
{
    return static_cast<uint64_t>(SDL_GetTicks());
}

}  // namespace

class AppleFrontend final : public Frontend
{
public:
    ~AppleFrontend() override
    {
        close();
        for (CFRunLoopSourceRef s : dead_sources_)
            CFRelease(s);
    }

    std::string name() const override { return "native"; }

    bool open(const std::string& title, int width, int height, bool fullscreen, const std::optional<PlaceRect>& at,
              std::string* err) override
    {
        @autoreleasepool {
            if (NSApp == nil)
                // before NSApp exists only (SDL's registerEarlyUserDefaults)
                [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"NSApplicationUpdateCycleEnabled" : @NO}];
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            // SDL's registerUserDefaults: no momentum (a flick would scroll
            // on after the fingers left), no restored windows
            [[NSUserDefaults standardUserDefaults] registerDefaults:@{
                @"AppleMomentumScrollSupported" : @NO,
                @"ApplePressAndHoldEnabled" : @YES,
                @"ApplePersistenceIgnoreState" : @YES,
                @"NSScreenLayoutAdjustOnWindowMove" : @NO,
            }];
            install_menus();
            static bool launched = false;
            if (!launched) {
                [NSApp finishLaunching];
                launched = true;
            }
            delegate_ = [[URDPCWindowDelegate alloc] init];
            delegate_.frontend = this;
            old_app_delegate_ = NSApp.delegate;
            NSApp.delegate = delegate_;  // Quit and shutdown: the session ends as with Close

            [NSWindow setAllowsAutomaticWindowTabbing:NO];
            NSRect content = NSMakeRect(0, 0, width, height);
            const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                            NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
            NSScreen* screen = place(content, at);
            window_ = [[NSWindow alloc] initWithContentRect:content
                                                  styleMask:style
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO
                                                     screen:screen];
            if (!window_) {
                *err = "cannot create the window";
                return false;
            }
            window_.releasedWhenClosed = NO;
            // the content's place in global coordinates (with a screen given,
            // the initializer takes them relative to that screen)
            [window_ setFrame:[window_ frameRectForContentRect:content] display:NO];
            window_.title = [NSString stringWithUTF8String:title.c_str()];
            window_.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
            window_.acceptsMouseMovedEvents = YES;
            window_.backgroundColor = [NSColor blackColor];
            window_.delegate = delegate_;
            view_ = [[URDPCView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
            view_.frontend = this;
            view_.cursor = [NSCursor arrowCursor];
            window_.contentView = view_;
            [window_ makeFirstResponder:view_];
            view_.layer.contentsScale = window_.backingScaleFactor;
            last_px_ = pixel_size();

            keys_.set_caps(([NSEvent modifierFlags] & NSEventModifierFlagCapsLock) != 0);

            key_monitor_ = [NSEvent
                addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskFlagsChanged
                                             handler:^NSEvent*(NSEvent* e) {
                                                 key_event(e);
                                                 return e;
                                             }];
            screen_observer_ = [[NSNotificationCenter defaultCenter]
                addObserverForName:NSApplicationDidChangeScreenParametersNotification
                            object:nil
                             queue:nil
                        usingBlock:^(NSNotification*) { event(UiEvent::Kind::DisplayChanged); }];

            if (ab_screen()) {
                [window_ orderFrontRegardless];  // a check beside someone's work: no focus taken
            } else {
                [window_ makeKeyAndOrderFront:nil];
                [NSApp activateIgnoringOtherApps:YES];
            }
            if (fullscreen)
                set_fullscreen(true);
        }
        return true;
    }

    void close() override
    {
        @autoreleasepool {
            stop_loop();
            if (key_monitor_)
                [NSEvent removeMonitor:key_monitor_];
            key_monitor_ = nil;
            if (screen_observer_)
                [[NSNotificationCenter defaultCenter] removeObserver:screen_observer_];
            screen_observer_ = nil;
            if (window_) {
                window_.delegate = nil;
                [window_ orderOut:nil];
                [window_ close];
            }
            if (view_)
                view_.frontend = nullptr;
            view_ = nil;
            window_ = nil;
            if (delegate_ && NSApp.delegate == delegate_)
                NSApp.delegate = old_app_delegate_;
            delegate_.frontend = nullptr;
            delegate_ = nil;
            old_app_delegate_ = nil;
        }
    }

    std::unique_ptr<Presenter> make_presenter(bool native, NativeMode mode, bool, std::string* err) override
    {
        if (!native) {
            *err = sdl_frontend_built() ? "the native frontend presents with Metal only (URDPC_FRONTEND=sdl for SDL)"
                                        : "this build presents with Metal only (built without the SDL frontend)";
            return nullptr;
        }
        NativeView v;
        v.view = (__bridge void*)view_;
        v.pixel_size = [this](int* w, int* h) {
            const Size s = pixel_size();
            *w = static_cast<int>(s.width);
            *h = static_cast<int>(s.height);
        };
        v.pixel_density = [this] { return pixel_density(); };
        return make_view_presenter(std::move(v), mode, err);
    }

    Size pixel_size() const override
    {
        if (!view_)
            return {};
        const NSSize s = [view_ convertRectToBacking:view_.bounds].size;
        return {static_cast<uint32_t>(std::max(0.0, std::round(s.width))),
                static_cast<uint32_t>(std::max(0.0, std::round(s.height)))};
    }

    float pixel_density() const override { return window_ ? static_cast<float>(window_.backingScaleFactor) : 1.0f; }
    float display_scale() const override { return pixel_density(); }

    double refresh_hz() const override
    {
        NSScreen* screen = window_.screen ?: [NSScreen mainScreen];
        if (!screen)
            return 0;
        const CGDirectDisplayID id = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        double hz = 0;
        if (CGDisplayModeRef m = CGDisplayCopyDisplayMode(id)) {
            hz = CGDisplayModeGetRefreshRate(m);  // exact: 59.94 is not 60
            CGDisplayModeRelease(m);
        }
        if (hz <= 0) {
            // built-in panels report 0: the display link's period (as SDL)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            CVDisplayLinkRef link = nullptr;
            if (CVDisplayLinkCreateWithCGDisplay(id, &link) == kCVReturnSuccess) {
                const CVTime t = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(link);
                if (!(t.flags & kCVTimeIsIndefinite) && t.timeValue > 0)
                    hz = static_cast<double>(t.timeScale) / static_cast<double>(t.timeValue);
                CVDisplayLinkRelease(link);
            }
#pragma clang diagnostic pop
        }
        if (hz <= 0)
            hz = static_cast<double>(screen.maximumFramesPerSecond);
        return hz;
    }

    void set_title(const std::string& title) override
    {
        @autoreleasepool {
            window_.title = [NSString stringWithUTF8String:title.c_str()];
        }
    }

    void set_size(int width, int height) override
    {
        // the top left corner stays (SDL)
        NSRect frame = window_.frame;
        const NSRect r = [window_ frameRectForContentRect:NSMakeRect(0, 0, width, height)];
        frame.origin.y += frame.size.height - r.size.height;
        frame.size = r.size;
        [window_ setFrame:frame display:YES];
    }

    void set_fullscreen(bool on) override
    {
        want_fullscreen_ = on;
        if (!in_transition_ && on != fullscreen())
            [window_ toggleFullScreen:nil];
    }

    bool fullscreen() const override { return (window_.styleMask & NSWindowStyleMaskFullScreen) != 0; }
    bool focused() const override { return window_.isKeyWindow; }

    void warp_pointer(float x, float y) override
    {
        const NSPoint w = [view_ convertPoint:to_view(NSMakePoint(x, y)) toView:nil];
        const NSPoint s = [window_ convertPointToScreen:w];
        const CGFloat top = NSMaxY([NSScreen screens].firstObject.frame);  // global: top left of the main display
        CGWarpMouseCursorPosition(CGPointMake(s.x, top - s.y));
        CGAssociateMouseAndMouseCursorPosition(true);
        // SDL reports the new position as a motion
        UiEvent u;
        u.kind = UiEvent::Kind::Motion;
        u.x = x;
        u.y = y;
        u.buttons = buttons_;
        send(u);
    }

    void hide_pointer() override { set_cursor(invisible_cursor()); }
    void default_pointer() override { set_cursor([NSCursor arrowCursor]); }

    void shape_pointer(const PointerEvent& p, float points) override
    {
        @autoreleasepool {
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
            CFDataRef data = CFDataCreate(nullptr, p.bgra.data(), static_cast<CFIndex>(p.bgra.size()));
            CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
            // premultiplied BGRA in memory: 32 bit little endian, alpha first
            CGImageRef img = CGImageCreate(p.width, p.height, 8, 32, size_t{p.width} * 4, cs,
                                           static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) | static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst), dp, nullptr,
                                           false, kCGRenderingIntentDefault);
            CGDataProviderRelease(dp);
            CFRelease(data);
            CGColorSpaceRelease(cs);
            if (!img)
                return;
            // `points` per pixel; the image keeps every pixel for dense displays
            const NSSize size = NSMakeSize(std::max(1.0f, p.width * points), std::max(1.0f, p.height * points));
            NSImage* image = [[NSImage alloc] initWithCGImage:img size:size];
            CGImageRelease(img);
            const NSPoint hot = NSMakePoint(std::min<CGFloat>(p.hot_x * points, size.width - 1),
                                            std::min<CGFloat>(p.hot_y * points, size.height - 1));
            set_cursor([[NSCursor alloc] initWithImage:image hotSpot:hot]);
        }
    }

    uint32_t lock_mods() const override { return keys_.lock_mods(); }

    void wake() override
    {
        // any thread; the source exists while run() runs
        if (CFRunLoopSourceRef s = source_.load()) {
            CFRunLoopSourceSignal(s);
            CFRunLoopWakeUp(CFRunLoopGetMain());
        }
    }

    void run(Driver& d) override
    {
        driver_ = &d;
        main_loop_ = CFRunLoopGetMain();
        CFRunLoopSourceContext sc{};
        sc.info = this;
        sc.perform = [](void* info) {
            auto* f = static_cast<AppleFrontend*>(info);
            f->pending_ = true;
            f->turn();
        };
        CFRunLoopSourceRef src = CFRunLoopSourceCreate(nullptr, 0, &sc);
        CFRunLoopAddSource(main_loop_, src, kCFRunLoopCommonModes);
        source_.store(src);
        CFRunLoopTimerContext tc{};
        tc.info = this;
        // repeating (a one-shot timer is invalid once fired), moved by every turn
        timer_ = CFRunLoopTimerCreate(nullptr, CFAbsoluteTimeGetCurrent() + 3600, 1e9, 0, 0,
                                      [](CFRunLoopTimerRef, void* info) {
                                          auto* f = static_cast<AppleFrontend*>(info);
                                          f->pending_ = true;
                                          f->turn();
                                      },
                                      &tc);
        CFRunLoopTimerSetTolerance(timer_, 0);
        CFRunLoopAddTimer(main_loop_, timer_, kCFRunLoopCommonModes);
        CFRunLoopObserverContext oc{};
        oc.info = this;
        // before Core Animation's commit (order 2000000): the turn's
        // pictures go out in the same pass
        observer_ = CFRunLoopObserverCreate(nullptr, kCFRunLoopBeforeWaiting, true, 1000000,
                                            [](CFRunLoopObserverRef, CFRunLoopActivity, void* info) {
                                                static_cast<AppleFrontend*>(info)->turn();
                                            },
                                            &oc);
        CFRunLoopAddObserver(main_loop_, observer_, kCFRunLoopCommonModes);

        pending_ = true;
        turn();
        while (d.running()) {
            @autoreleasepool {
                NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:[NSDate distantFuture]
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES];
                // a batch of events, then one turn (as SDL's wait and poll)
                while (e && d.running()) {
                    [NSApp sendEvent:e];
                    e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:[NSDate distantPast]
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES];
                }
                if (!d.running())
                    break;
                turn();
            }
        }
        stop_loop();
    }

    // URDPCView, URDPCWindowDelegate
    void event(UiEvent::Kind k)
    {
        UiEvent u;
        u.kind = k;
        send(u);
    }

    void send(const UiEvent& u)
    {
        if (!driver_ || !driver_->running())
            return;
        driver_->on_event(u);
        pending_ = true;
        if (!driver_->running())
            post_stop();
    }

    void resized()
    {
        if (!view_)
            return;
        view_.layer.contentsScale = window_.backingScaleFactor;
        const Size px = pixel_size();
        if (px != last_px_) {
            last_px_ = px;
            event(UiEvent::Kind::PixelSize);
        }
    }

    void fullscreen_changed(bool entered)
    {
        in_transition_ = false;
        event(UiEvent::Kind::Fullscreen);
        resized();
        if (want_fullscreen_ != entered)
            set_fullscreen(want_fullscreen_);
    }

    void fullscreen_starts() { in_transition_ = true; }

    void focus(bool gained)
    {
        if (!gained)
            keys_.release_all();  // SDL releases the keys held before it reports the focus lost
        event(gained ? UiEvent::Kind::FocusGained : UiEvent::Kind::FocusLost);
    }

    void mouse_event(NSEvent* e)
    {
        const NSPoint p = from_view([view_ convertPoint:e.locationInWindow fromView:nil]);
        UiEvent u;
        u.x = static_cast<float>(p.x);
        u.y = static_cast<float>(p.y);
        switch (e.type) {
        case NSEventTypeMouseMoved:
        case NSEventTypeLeftMouseDragged:
        case NSEventTypeRightMouseDragged:
        case NSEventTypeOtherMouseDragged:
            // outside the view only while a button is held (a drag)
            if (!buttons_ && !NSPointInRect(to_view(p), view_.bounds))
                return;
            u.kind = UiEvent::Kind::Motion;
            break;
        case NSEventTypeLeftMouseDown:
        case NSEventTypeRightMouseDown:
        case NSEventTypeOtherMouseDown:
        case NSEventTypeLeftMouseUp:
        case NSEventTypeRightMouseUp:
        case NSEventTypeOtherMouseUp: {
            u.kind = UiEvent::Kind::Button;
            u.down = e.type == NSEventTypeLeftMouseDown || e.type == NSEventTypeRightMouseDown ||
                     e.type == NSEventTypeOtherMouseDown;
            switch (e.buttonNumber) {
            case 0: u.button = kButtonLeft; break;
            case 1: u.button = kButtonRight; break;
            case 2: u.button = kButtonMiddle; break;
            case 3: u.button = kButtonX1; break;
            case 4: u.button = kButtonX2; break;
            default: return;
            }
            const uint32_t bit = 1u << (u.button - 1);
            if (u.down == ((buttons_ & bit) != 0))
                return;  // SDL drops what does not change the state
            buttons_ = u.down ? buttons_ | bit : buttons_ & ~bit;
            break;
        }
        case NSEventTypeScrollWheel: {
            // the direction setting is applied by the system already;
            // URDPC_AB_WHEEL_ACCEL=1 (A/B): macOS's wheel speed-up passed on
            static const bool accel = std::getenv("URDPC_AB_WHEEL_ACCEL") != nullptr;
            const WheelNotches w = mac_wheel(e.hasPreciseScrollingDeltas, e.deltaX, e.deltaY, e.scrollingDeltaX,
                                             e.scrollingDeltaY, accel);
            u.kind = UiEvent::Kind::Wheel;
            u.wheel_x = w.x;
            u.wheel_y = w.y;
            break;
        }
        default:
            return;
        }
        u.buttons = buttons_;
        send(u);
    }

    // view points (y up) to window points from the top left, and back
    NSPoint from_view(NSPoint p) const { return NSMakePoint(p.x, view_.bounds.size.height - p.y); }
    NSPoint to_view(NSPoint p) const { return NSMakePoint(p.x, view_.bounds.size.height - p.y); }

    void reset_cursor_rects()
    {
        if (view_.cursor)
            [view_ addCursorRect:view_.bounds cursor:view_.cursor];
    }

private:
    // as SDL: key events while the window has the keyboard (MacKeys)
    void key_event(NSEvent* e)
    {
        if (!window_ || e.window != window_ || !window_.isKeyWindow)
            return;
        if (e.type == NSEventTypeFlagsChanged) {
            keys_.flags_changed(static_cast<unsigned>(e.modifierFlags));
            return;
        }
        const bool iso = KBGetLayoutType(LMGetKbdType()) == kKeyboardISO;
        keys_.key(mac_scancode(e.keyCode, iso), e.type == NSEventTypeKeyDown);
    }

    // macOS's global coordinates have y up from the main display's bottom;
    // ours (app/window_place.h) y down from its top
    static double flip_y(double y)
    {
        NSArray<NSScreen*>* all = [NSScreen screens];
        return all.count ? all.firstObject.frame.size.height - y : -y;
    }

    // The window's content: at `at` (main.cpp chose it, app/window_place.h);
    // URDPC_AB_DISPLAY's display, else nothing chosen: centred on the main
    // display. The screen it is on.
    NSScreen* place(NSRect& content, const std::optional<PlaceRect>& at)
    {
        if (NSScreen* ab = ab_screen()) {
            const NSRect v = ab.visibleFrame;
            content.origin = NSMakePoint(std::round(v.origin.x + (v.size.width - content.size.width) / 2),
                                         std::round(v.origin.y + (v.size.height - content.size.height) / 2));
            return ab;
        }
        NSArray<NSScreen*>* screens = [NSScreen screens];
        if (at) {
            content = NSMakeRect(std::round(at->x), std::round(flip_y(at->y + at->h)), std::round(at->w),
                                 std::round(at->h));
            for (NSScreen* s in screens)
                if (NSPointInRect(NSMakePoint(content.origin.x + 20, NSMaxY(content) + 10), s.frame))
                    return s;
        }
        NSScreen* main = screens.firstObject;
        if (main && !at) {
            const NSRect v = main.visibleFrame;
            content.origin = NSMakePoint(std::round(v.origin.x + (v.size.width - content.size.width) / 2),
                                         std::round(v.origin.y + (v.size.height - content.size.height) / 2));
        }
        return main;
    }

public:
    std::vector<DisplayArea> displays() const override
    {
        std::vector<DisplayArea> out;
        @autoreleasepool {
            NSScreen* ab = ab_screen();
            for (NSScreen* s in ab ? @[ ab ] : [NSScreen screens]) {
                const NSRect v = s.visibleFrame;
                out.push_back({s.localizedName.UTF8String ?: "",
                               {v.origin.x, flip_y(NSMaxY(v)), v.size.width, v.size.height}});
            }
        }
        return out;
    }

    std::pair<double, double> pointer_position() const override
    {
        const NSPoint p = [NSEvent mouseLocation];
        return {p.x, flip_y(p.y)};
    }

    bool can_place() const override { return true; }

    std::optional<SavedPlace> place() const override
    {
        if (!window_ || window_.miniaturized || (window_.styleMask & NSWindowStyleMaskFullScreen) || in_transition_)
            return std::nullopt;
        const NSRect c = [window_ contentRectForFrameRect:window_.frame];
        return SavedPlace{window_.screen.localizedName.UTF8String ?: "",
                          {c.origin.x, flip_y(NSMaxY(c)), c.size.width, c.size.height}};
    }

    // the window moved or was resized: the place to keep (main.cpp)
    void moved() { event(UiEvent::Kind::Moved); }

private:
    // URDPC_AB_DISPLAY=<part of a display's name>: the window opens there
    // (side by side checks on a spare monitor)
    static NSScreen* ab_screen()
    {
        const char* want = std::getenv("URDPC_AB_DISPLAY");
        if (!want || !*want)
            return nil;
        NSString* w = [NSString stringWithUTF8String:want];
        for (NSScreen* s in [NSScreen screens])
            if ([s.localizedName rangeOfString:w options:NSCaseInsensitiveSearch].location != NSNotFound)
                return s;
        return nil;
    }

    void set_cursor(NSCursor* c)
    {
        if (!view_ || !c)
            return;
        view_.cursor = c;
        [window_ invalidateCursorRectsForView:view_];
        // now, not at the next move
        const NSPoint p = [view_ convertPoint:window_.mouseLocationOutsideOfEventStream fromView:nil];
        if (window_.isKeyWindow && NSPointInRect(p, view_.bounds))
            [c set];
    }

    static NSCursor* invisible_cursor()
    {
        static NSCursor* c = [[NSCursor alloc] initWithImage:[[NSImage alloc] initWithSize:NSMakeSize(16, 16)]
                                                     hotSpot:NSZeroPoint];
        return c;
    }

    // the client's turn: after events, a wake() or at the time it asked for
    void turn()
    {
        if (!driver_ || in_turn_)
            return;
        if (!pending_)
            return;
        pending_ = false;
        in_turn_ = true;
        uint64_t wake_at = 0;
        @autoreleasepool {
            wake_at = driver_->on_turn();
        }
        in_turn_ = false;
        if (!driver_->running()) {
            post_stop();
            return;
        }
        const uint64_t now = now_ms();
        const double in_s = wake_at > now ? static_cast<double>(wake_at - now) / 1000.0 : 0.0;
        CFRunLoopTimerSetNextFireDate(timer_, CFAbsoluteTimeGetCurrent() + std::min(in_s, 3600.0));
    }

    // out of nextEventMatchingMask when the session ended in a callback
    void post_stop()
    {
        NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSZeroPoint
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
        [NSApp postEvent:e atStart:NO];
    }

    void stop_loop()
    {
        if (observer_) {
            CFRunLoopRemoveObserver(main_loop_, observer_, kCFRunLoopCommonModes);
            CFRelease(observer_);
            observer_ = nullptr;
        }
        if (timer_) {
            CFRunLoopTimerInvalidate(timer_);
            CFRelease(timer_);
            timer_ = nullptr;
        }
        // invalidated, released only with the frontend: wake() may still be
        // on its way from another thread (signalling an invalid source is a no-op)
        if (CFRunLoopSourceRef s = source_.exchange(nullptr)) {
            CFRunLoopSourceInvalidate(s);
            dead_sources_.push_back(s);
        }
        driver_ = nullptr;
    }

    void install_menus()
    {
        // SDL's CreateApplicationMenus, item for item
        NSString* app = [[NSProcessInfo processInfo] processName];
        NSMenu* bar = [[NSMenu alloc] init];
        NSMenu* apple = [[NSMenu alloc] initWithTitle:@""];
        [apple addItemWithTitle:[@"About " stringByAppendingString:app]
                         action:@selector(orderFrontStandardAboutPanel:)
                  keyEquivalent:@""];
        [apple addItem:[NSMenuItem separatorItem]];
        [apple addItemWithTitle:@"Preferences…" action:nil keyEquivalent:@","];
        [apple addItem:[NSMenuItem separatorItem]];
        NSMenu* services = [[NSMenu alloc] initWithTitle:@""];
        [[apple addItemWithTitle:@"Services" action:nil keyEquivalent:@""] setSubmenu:services];
        NSApp.servicesMenu = services;
        [apple addItem:[NSMenuItem separatorItem]];
        [apple addItemWithTitle:[@"Hide " stringByAppendingString:app] action:@selector(hide:) keyEquivalent:@"h"];
        NSMenuItem* others = [apple addItemWithTitle:@"Hide Others"
                                              action:@selector(hideOtherApplications:)
                                       keyEquivalent:@"h"];
        others.keyEquivalentModifierMask = NSEventModifierFlagOption | NSEventModifierFlagCommand;
        [apple addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
        [apple addItem:[NSMenuItem separatorItem]];
        [apple addItemWithTitle:[@"Quit " stringByAppendingString:app] action:@selector(terminate:) keyEquivalent:@"q"];
        NSMenuItem* appItem = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
        appItem.submenu = apple;
        [bar addItem:appItem];

        NSMenu* window = [[NSMenu alloc] initWithTitle:@"Window"];
        [window addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
        [window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
        [window addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
        NSMenuItem* fs = [[NSMenuItem alloc] initWithTitle:@"Toggle Full Screen"
                                                    action:@selector(toggleFullScreen:)
                                             keyEquivalent:@"f"];
        fs.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
        [window addItem:fs];
        NSMenuItem* windowItem = [[NSMenuItem alloc] initWithTitle:@"Window" action:nil keyEquivalent:@""];
        windowItem.submenu = window;
        [bar addItem:windowItem];
        NSApp.mainMenu = bar;
        NSApp.windowsMenu = window;
    }

    NSWindow* window_ = nil;
    URDPCView* view_ = nil;
    URDPCWindowDelegate* delegate_ = nil;
    id<NSApplicationDelegate> old_app_delegate_ = nil;
    id key_monitor_ = nil;
    id screen_observer_ = nil;

    Driver* driver_ = nullptr;
    CFRunLoopRef main_loop_ = nullptr;
    std::atomic<CFRunLoopSourceRef> source_{nullptr};
    std::vector<CFRunLoopSourceRef> dead_sources_;
    CFRunLoopTimerRef timer_ = nullptr;
    CFRunLoopObserverRef observer_ = nullptr;
    bool pending_ = false;
    bool in_turn_ = false;

    Size last_px_;
    bool want_fullscreen_ = false;
    bool in_transition_ = false;
    MacKeys keys_{[this](const UiEvent& u) { send(u); }};
    uint32_t buttons_ = 0;
};

std::unique_ptr<Frontend> make_native_frontend()
{
    return std::make_unique<AppleFrontend>();
}

bool native_frontend_built()
{
    return true;
}

}  // namespace urdpc

@implementation URDPCView

- (BOOL)wantsUpdateLayer
{
    return YES;
}

- (CALayer*)makeBackingLayer
{
    CAMetalLayer* l = [CAMetalLayer layer];
    l.opaque = YES;
    return l;
}

- (instancetype)initWithFrame:(NSRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
    }
    return self;
}

- (void)updateLayer
{
    // the presenter draws
}

// not flipped, as SDL's Metal view: a flipped view flips its backing layer,
// and with it the pictures' layers (the frontend turns mouse points itself)
- (BOOL)isFlipped
{
    return NO;
}

- (BOOL)acceptsFirstResponder
{
    return YES;
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event
{
    return NO;  // SDL: the first click only activates the window
}

- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    if (self.frontend) {
        self.frontend->resized();
        self.frontend->event(urdpc::UiEvent::Kind::Exposed);
    }
}

- (void)resetCursorRects
{
    if (self.frontend)
        self.frontend->reset_cursor_rects();
}

// keys come through the monitor; here only so that AppKit does not beep
- (void)keyDown:(NSEvent*)event
{
}
- (void)keyUp:(NSEvent*)event
{
}
- (void)flagsChanged:(NSEvent*)event
{
}
- (void)doCommandBySelector:(SEL)selector
{
}

#define URDPC_MOUSE(sel)                            \
    -(void)sel : (NSEvent*)event                    \
    {                                               \
        if (self.frontend)                          \
            self.frontend->mouse_event(event);      \
    }
URDPC_MOUSE(mouseMoved)
URDPC_MOUSE(mouseDown)
URDPC_MOUSE(mouseUp)
URDPC_MOUSE(mouseDragged)
URDPC_MOUSE(rightMouseDown)
URDPC_MOUSE(rightMouseUp)
URDPC_MOUSE(rightMouseDragged)
URDPC_MOUSE(otherMouseDown)
URDPC_MOUSE(otherMouseUp)
URDPC_MOUSE(otherMouseDragged)
URDPC_MOUSE(scrollWheel)
#undef URDPC_MOUSE

@end

@implementation URDPCWindowDelegate

- (BOOL)windowShouldClose:(NSWindow*)sender
{
    // the session ends; main() closes the window
    if (self.frontend)
        self.frontend->event(urdpc::UiEvent::Kind::Quit);
    return NO;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
    // Quit, log out, shut down: as SDL, a quit event, not exit()
    if (self.frontend)
        self.frontend->event(urdpc::UiEvent::Kind::Quit);
    return NSTerminateCancel;
}

// The app opened again while this session is the process the system knows
// it by (from Finder, Spotlight, the open command): the manager comes, not
// this window (started, or the running one to the front). Not for the Dock:
// this session's own icon there, clicked, is the same event and brings this
// window; nor for another session of ours coming up.
- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag
{
    NSAppleEventDescriptor* ev = [[NSAppleEventManager sharedAppleEventManager] currentAppleEvent];
    const pid_t from = [ev attributeDescriptorForKeyword:keySenderPIDAttr].int32Value;
    NSRunningApplication* app = from > 0 ? [NSRunningApplication runningApplicationWithProcessIdentifier:from] : nil;
    const std::string by = app.bundleIdentifier ? app.bundleIdentifier.UTF8String : "";
    if (urdpc::reopen_starts_manager(by, NSBundle.mainBundle.bundleIdentifier.UTF8String ?: ""))
        urdpc::start_manager();
    return YES;  // this window as before (the manager, if started, comes over it)
}

- (void)windowDidResize:(NSNotification*)n
{
    if (self.frontend) {
        self.frontend->resized();
        self.frontend->moved();
    }
}

- (void)windowDidMove:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->moved();
}

- (void)windowDidChangeBackingProperties:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->resized();
}

- (void)windowWillEnterFullScreen:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->fullscreen_starts();
}

- (void)windowWillExitFullScreen:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->fullscreen_starts();
}

- (void)windowDidEnterFullScreen:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->fullscreen_changed(true);
}

- (void)windowDidExitFullScreen:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->fullscreen_changed(false);
}

- (void)windowDidFailToEnterFullScreen:(NSWindow*)w
{
    if (self.frontend)
        self.frontend->fullscreen_changed(false);
}

- (void)windowDidFailToExitFullScreen:(NSWindow*)w
{
    if (self.frontend)
        self.frontend->fullscreen_changed(true);
}

- (void)windowDidMiniaturize:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->event(urdpc::UiEvent::Kind::Minimized);
}

- (void)windowDidDeminiaturize:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->event(urdpc::UiEvent::Kind::Restored);
}

- (void)windowDidBecomeKey:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->focus(true);
}

- (void)windowDidResignKey:(NSNotification*)n
{
    if (self.frontend)
        self.frontend->focus(false);
}

- (void)windowDidChangeOcclusionState:(NSNotification*)n
{
    NSWindow* w = n.object;
    if (self.frontend && (w.occlusionState & NSWindowOcclusionStateVisible))
        self.frontend->event(urdpc::UiEvent::Kind::Exposed);
}

- (void)windowDidChangeScreen:(NSNotification*)n
{
    if (self.frontend) {
        self.frontend->event(urdpc::UiEvent::Kind::DisplayChanged);
        self.frontend->resized();
    }
}

@end
