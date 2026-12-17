// SPDX-License-Identifier: GPL-3.0-or-later
// The drawn windows on macOS (app/drawn_ui.h): Core Graphics and the
// system's text drawing in a flipped view, the text fields borderless
// NSTextFields in drawn frames. As the web pages were shown: a titled
// window with a see-through title bar over the window's background, the
// content below it.
#include "app/native_dialog.h"

#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>

namespace urdpc {
namespace {
class MacWindow;
}
}  // namespace urdpc

// ---- the view

@interface URDPCDrawnView : NSView
@property(nonatomic, assign) urdpc::MacWindow* owner;
@end

// a text field that says when it takes the keys
@interface URDPCField : NSTextField
@property(nonatomic, assign) urdpc::MacWindow* owner;
@property(nonatomic, copy) NSString* key;
@end

@interface URDPCSecureField : NSSecureTextField
@property(nonatomic, assign) urdpc::MacWindow* owner;
@property(nonatomic, copy) NSString* key;
@end

@interface URDPCDrawnDelegate : NSObject <NSWindowDelegate, NSTextFieldDelegate>
@property(nonatomic, assign) urdpc::MacWindow* owner;
@end

namespace urdpc {
namespace {

NSString* ns(const std::string& s)
{
    return [NSString stringWithUTF8String:s.c_str()] ?: @"";
}

std::string str(NSString* s)
{
    return s ? std::string(s.UTF8String ?: "") : std::string();
}

NSColor* color(Color c)
{
    return [NSColor colorWithSRGBRed:c.r green:c.g blue:c.b alpha:c.a];
}

NSFont* font_of(const Font& f)
{
    const NSFontWeight w = f.weight >= 700   ? NSFontWeightBold
                           : f.weight >= 600 ? NSFontWeightSemibold
                           : f.weight >= 500 ? NSFontWeightMedium
                                             : NSFontWeightRegular;
    return [NSFont systemFontOfSize:f.size weight:w];
}

CGFloat natural_height(NSFont* f)
{
    return std::ceil(f.ascender - f.descender + f.leading);
}

// the attributed text for a box: aligned, trimmed with an ellipsis, wrapped
// lines of the page's line height (the extra spread above and below, as CSS)
NSAttributedString* attributed(const std::string& s, const Font& f, Color c, Align a, bool wrap)
{
    NSFont* font = font_of(f);
    NSMutableParagraphStyle* p = [[NSMutableParagraphStyle alloc] init];
    p.alignment = a == Align::Center ? NSTextAlignmentCenter : a == Align::Trailing ? NSTextAlignmentRight
                                                                                    : NSTextAlignmentLeft;
    p.lineBreakMode = wrap ? NSLineBreakByWordWrapping : NSLineBreakByTruncatingTail;
    NSMutableDictionary* attrs = [@{NSFontAttributeName : font, NSForegroundColorAttributeName : color(c),
                                    NSParagraphStyleAttributeName : p} mutableCopy];
    if (wrap) {
        const CGFloat line = f.line_height();
        p.minimumLineHeight = p.maximumLineHeight = line;
        attrs[NSBaselineOffsetAttributeName] = @((line - natural_height(font)) / 2);
    }
    return [[NSAttributedString alloc] initWithString:ns(s) attributes:attrs];
}

CGPathRef rounded(const Rect& r, float radius)
{
    const CGFloat k = std::max<CGFloat>(0, std::min<CGFloat>({radius, r.w() / 2, r.h() / 2}));
    return CGPathCreateWithRoundedRect(CGRectMake(r.l, r.t, std::max(0.f, r.w()), std::max(0.f, r.h())), k, k, nullptr);
}

void set_fill(CGContextRef ctx, Color c)
{
    CGContextSetRGBFillColor(ctx, c.r, c.g, c.b, c.a);
}

void set_stroke(CGContextRef ctx, Color c)
{
    CGContextSetRGBStrokeColor(ctx, c.r, c.g, c.b, c.a);
}

// the system's theme; URDPC_AB_THEME=light|dark for tests
std::optional<bool> forced_dark()
{
    if (const char* e = std::getenv("URDPC_AB_THEME"); e && *e)
        return std::string(e) == "dark";
    return std::nullopt;
}

// URDPC_AB_DISPLAY=<part of a display's name>: the window opens there
// (checks on a spare monitor)
NSScreen* ab_screen()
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

void center_on(NSWindow* w, NSScreen* s)
{
    const NSRect v = s.visibleFrame;
    NSRect f = w.frame;
    f.origin = NSMakePoint(std::round(NSMidX(v) - f.size.width / 2), std::round(NSMidY(v) - f.size.height / 2));
    [w setFrame:f display:NO];
}

std::map<void*, MacWindow*>& windows()  // the main thread's
{
    static std::map<void*, MacWindow*> m;
    return m;
}

// Quit, Close and the editing keys (Cmd+C/V/X/A/Z in the text fields go
// through the menu), where the app has no menu yet
void install_menu()
{
    if (NSApp.mainMenu)
        return;
    NSMenu* bar = [[NSMenu alloc] init];
    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    [bar addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"Hide" action:@selector(hide:) keyEquivalent:@"h"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    NSMenuItem* fileItem = [[NSMenuItem alloc] init];
    [bar addItem:fileItem];
    NSMenu* fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
    [fileMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
    fileItem.submenu = fileMenu;
    NSMenuItem* editItem = [[NSMenuItem alloc] init];
    [bar addItem:editItem];
    NSMenu* edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = edit;
    NSApp.mainMenu = bar;
}

class MacWindow : public DrawnHost
{
public:
    MacWindow(WebApp& app, std::string title) : ui_(*this, app, std::move(title)) {}
    explicit MacWindow(const FlatJson& init) : ui_(*this, init) {}
    bool run();
    std::optional<FlatJson> login_answer() const { return ui_.login_answer; }
    DrawnUi& ui() { return ui_; }

    // ---- DrawnHost
    void clear(Color c) override
    {
        set_fill(ctx_, c);
        CGContextFillRect(ctx_, CGRectMake(0, 0, width(), height()));
    }
    void fill(const Rect& r, Color c, float radius) override
    {
        set_fill(ctx_, c);
        if (radius <= 0) {
            CGContextFillRect(ctx_, CGRectMake(r.l, r.t, r.w(), r.h()));
            return;
        }
        CGPathRef p = rounded(r, radius);
        CGContextAddPath(ctx_, p);
        CGContextFillPath(ctx_);
        CGPathRelease(p);
    }
    void stroke(const Rect& r, Color c, float radius, float w) override
    {
        set_stroke(ctx_, c);
        CGContextSetLineWidth(ctx_, w);
        CGPathRef p = rounded(r.inset(w / 2), radius);
        CGContextAddPath(ctx_, p);
        CGContextStrokePath(ctx_);
        CGPathRelease(p);
    }
    void gradient(const Rect& r, float radius, Color from, Color to, float x0, float y0, float x1, float y1) override
    {
        CGContextSaveGState(ctx_);
        CGPathRef p = rounded(r, radius);
        CGContextAddPath(ctx_, p);
        CGContextClip(ctx_);
        CGPathRelease(p);
        const CGFloat comps[] = {from.r, from.g, from.b, from.a, to.r, to.g, to.b, to.a};
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGGradientRef g = CGGradientCreateWithColorComponents(cs, comps, nullptr, 2);
        CGContextDrawLinearGradient(ctx_, g, CGPointMake(x0, y0), CGPointMake(x1, y1),
                                    kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
        CGGradientRelease(g);
        CGColorSpaceRelease(cs);
        CGContextRestoreGState(ctx_);
    }
    void line(float x0, float y0, float x1, float y1, Color c, float w, bool round) override
    {
        set_stroke(ctx_, c);
        CGContextSetLineWidth(ctx_, w);
        CGContextSetLineCap(ctx_, round ? kCGLineCapRound : kCGLineCapButt);
        CGContextMoveToPoint(ctx_, x0, y0);
        CGContextAddLineToPoint(ctx_, x1, y1);
        CGContextStrokePath(ctx_);
        CGContextSetLineCap(ctx_, kCGLineCapButt);
    }
    void polygon(const std::vector<std::pair<float, float>>& pts, Color c) override
    {
        if (pts.size() < 3)
            return;
        set_fill(ctx_, c);
        CGContextMoveToPoint(ctx_, pts[0].first, pts[0].second);
        for (size_t i = 1; i < pts.size(); i++)
            CGContextAddLineToPoint(ctx_, pts[i].first, pts[i].second);
        CGContextClosePath(ctx_);
        CGContextFillPath(ctx_);
    }
    void push_clip(const Rect& r) override
    {
        CGContextSaveGState(ctx_);
        CGContextClipToRect(ctx_, CGRectMake(r.l, r.t, r.w(), r.h()));
    }
    void pop_clip() override { CGContextRestoreGState(ctx_); }
    void text(const std::string& s, const Font& f, const Rect& r, Color c, Align a, bool wrap) override
    {
        NSAttributedString* t = attributed(s, f, c, a, wrap);
        if (wrap) {
            CGContextSaveGState(ctx_);
            CGContextClipToRect(ctx_, CGRectMake(r.l, r.t, r.w(), r.h()));
            [t drawWithRect:NSMakeRect(r.l, r.t, r.w(), r.h())
                    options:NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingTruncatesLastVisibleLine];
            CGContextRestoreGState(ctx_);
            return;
        }
        const CGFloat h = natural_height(font_of(f));
        const CGFloat y = r.t + (r.h() - h) / 2;
        [t drawWithRect:NSMakeRect(r.l, y, r.w(), h)
                options:NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingTruncatesLastVisibleLine];
    }
    float text_width(const std::string& s, const Font& f) override
    {
        const NSSize sz = [ns(s) sizeWithAttributes:@{NSFontAttributeName : font_of(f)}];
        return static_cast<float>(std::ceil(sz.width));
    }
    float text_height(const std::string& s, const Font& f, float w, float max_h) override
    {
        NSAttributedString* t = attributed(s, f, Color{}, Align::Leading, true);
        const NSRect b = [t boundingRectWithSize:NSMakeSize(w, CGFLOAT_MAX)
                                         options:NSStringDrawingUsesLineFragmentOrigin];
        return std::min(static_cast<float>(std::ceil(b.size.height)), max_h);
    }
    float width() override { return static_cast<float>(view_.bounds.size.width); }
    float height() override { return static_cast<float>(view_.bounds.size.height); }
    void invalidate() override { view_.needsDisplay = YES; }
    void capture(bool) override {}  // AppKit sends the drag to the view a button went down in
    void focus_window() override
    {
        if (win_.firstResponder != view_)
            [win_ makeFirstResponder:view_];
    }
    void close() override
    {
        if (ui_.login())
            [NSApp stopModal];
        else
            [win_ close];
    }
    void make_edit(const std::string& key, bool password, const std::string& cue) override
    {
        NSTextField* f;
        if (password) {
            URDPCSecureField* s = [[URDPCSecureField alloc] initWithFrame:NSZeroRect];
            s.owner = this;
            s.key = ns(key);
            f = s;
        } else {
            URDPCField* t = [[URDPCField alloc] initWithFrame:NSZeroRect];
            t.owner = this;
            t.key = ns(key);
            f = t;
        }
        f.bordered = NO;
        f.bezeled = NO;
        f.drawsBackground = NO;
        f.focusRingType = NSFocusRingTypeNone;
        f.font = [NSFont systemFontOfSize:13];
        f.usesSingleLineMode = YES;
        f.lineBreakMode = NSLineBreakByClipping;
        f.cell.scrollable = YES;
        f.cell.wraps = NO;
        f.delegate = delegate_;
        f.tag = 1200 + static_cast<NSInteger>(edits_.size());
        f.hidden = YES;
        cues_[key] = cue;
        edits_[key] = f;
        [view_ addSubview:f];
        color_edit(key);
    }
    void destroy_edits() override
    {
        for (auto& [k, f] : edits_) {
            f.stringValue = @"";  // a password, maybe
            [f removeFromSuperview];
        }
        edits_.clear();
        cues_.clear();
        limits_.clear();
        if (win_)
            [win_ makeFirstResponder:view_];
    }
    std::string edit_text(const std::string& key) override
    {
        NSTextField* f = edit(key);
        if (!f)
            return {};
        if (NSText* e = f.currentEditor)
            return str(e.string);
        return str(f.stringValue);
    }
    void set_edit_text(const std::string& key, const std::string& text) override
    {
        NSTextField* f = edit(key);
        if (!f)
            return;
        f.stringValue = ns(text);
        if (NSText* e = f.currentEditor)
            e.string = ns(text);
    }
    void enable_edit(const std::string& key, bool on) override
    {
        if (NSTextField* f = edit(key)) {
            f.enabled = on;
            color_edit(key);
        }
    }
    void limit_edit(const std::string& key, int chars) override { limits_[key] = chars; }
    void place_edit(const std::string& key, const Rect& r) override
    {
        NSTextField* f = edit(key);
        if (!f)
            return;
        // the cell's own padding: 2 each side
        const CGFloat h = std::ceil(f.intrinsicContentSize.height);
        const NSRect want = NSMakeRect(r.l - 2, std::round(r.t + (r.h() - h) / 2), r.w() + 4, h);
        if (!NSEqualRects(f.frame, want))
            f.frame = want;
        if (f.hidden)
            f.hidden = NO;
    }
    void hide_edit(const std::string& key) override
    {
        NSTextField* f = edit(key);
        if (!f || f.hidden)
            return;
        if (edit_focused(key))
            [win_ makeFirstResponder:view_];
        f.hidden = YES;
    }
    bool edit_visible(const std::string& key) override
    {
        NSTextField* f = edit(key);
        return f && !f.hidden;
    }
    void focus_edit(const std::string& key, bool /*select_all: always, as before*/) override
    {
        if (NSTextField* f = edit(key))
            [f selectText:nil];
    }
    bool edit_focused(const std::string& key) override { return focused_key() == key && !key.empty(); }
    int64_t edit_id(const std::string& key) override
    {
        NSTextField* f = edit(key);
        return f ? f.tag : 0;
    }
    void tooltip(const std::string& t) override
    {
        view_.toolTip = t.empty() ? nil : [NSString stringWithUTF8String:t.c_str()];
    }
    void edit_colors(const Theme& th, Color) override
    {
        th_ = th;
        for (auto& [k, f] : edits_)
            color_edit(k);
    }

    // ---- from AppKit
    void draw()
    {
        ctx_ = NSGraphicsContext.currentContext.CGContext;
        ui_.paint();
        ctx_ = nullptr;
    }
    void scale_changed() { ui_.set_scale(static_cast<float>(win_.backingScaleFactor)); }
    void apply_theme()
    {
        const auto forced = forced_dark();
        if (forced)
            win_.appearance = [NSAppearance appearanceNamed:*forced ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
        else
            win_.appearance = nil;
        NSAppearance* a = forced ? win_.appearance : view_.effectiveAppearance;
        const bool dark = [a bestMatchFromAppearancesWithNames:@[ NSAppearanceNameAqua, NSAppearanceNameDarkAqua ]] ==
                          NSAppearanceNameDarkAqua;
        // the pages showed the window's background through them
        __block NSColor* bg = nil;
        [a performAsCurrentDrawingAppearance:^{
          bg = [NSColor.windowBackgroundColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        }];
        Color window{static_cast<float>(bg.redComponent), static_cast<float>(bg.greenComponent),
                     static_cast<float>(bg.blueComponent), 1};
        ui_.set_theme(dark, window);
    }
    std::string focused_key() const
    {
        NSResponder* r = win_.firstResponder;
        if ([r isKindOfClass:[NSTextView class]] && ((NSTextView*)r).isFieldEditor)
            r = (NSResponder*)((NSTextView*)r).delegate;
        for (const auto& [k, f] : edits_)
            if (r == f)
                return k;
        return {};
    }
    void field_changed(NSTextField* f)
    {
        for (const auto& [k, e] : edits_)
            if (e == f)
                if (const auto it = limits_.find(k); it != limits_.end() && f.stringValue.length > (NSUInteger)it->second)
                    f.stringValue = [f.stringValue substringToIndex:static_cast<NSUInteger>(it->second)];
    }
    void ended()
    {
        if (!ui_.login())
            [NSApp stop:nil];
    }
    bool snapshot(const std::string& path);
    NSWindow* window() const { return win_; }

private:
    NSTextField* edit(const std::string& key) const
    {
        const auto it = edits_.find(key);
        return it == edits_.end() ? nil : it->second;
    }
    void color_edit(const std::string& key)
    {
        NSTextField* f = edit(key);
        if (!f)
            return;
        f.textColor = color(faded(th_.text, f.enabled ? 1.f : .45f));
        const auto it = cues_.find(key);
        f.placeholderAttributedString = [[NSAttributedString alloc]
            initWithString:ns(it == cues_.end() ? "" : it->second)
                attributes:@{NSFontAttributeName : f.font, NSForegroundColorAttributeName : color(faded(th_.muted, f.enabled ? 1.f : .45f))}];
    }

    DrawnUi ui_;
    NSWindow* win_ = nil;
    URDPCDrawnView* view_ = nil;
    URDPCDrawnDelegate* delegate_ = nil;
    CGContextRef ctx_ = nullptr;
    Theme th_ = make_theme(false);
    std::map<std::string, NSTextField*> edits_;
    std::map<std::string, std::string> cues_;
    std::map<std::string, int> limits_;
};

bool MacWindow::snapshot(const std::string& path)
{
    const CGFloat scale = win_.backingScaleFactor;
    const size_t w = static_cast<size_t>(std::lround(width() * scale)), h = static_cast<size_t>(std::lround(height() * scale));
    if (!w || !h)
        return false;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef bmp = CGBitmapContextCreate(nullptr, w, h, 8, 0, cs,
                                             static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Little));
    CGColorSpaceRelease(cs);
    if (!bmp)
        return false;
    CGContextTranslateCTM(bmp, 0, static_cast<CGFloat>(h));
    CGContextScaleCTM(bmp, scale, -scale);
    NSGraphicsContext* g = [NSGraphicsContext graphicsContextWithCGContext:bmp flipped:YES];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = g;
    ctx_ = bmp;
    ui_.snapshot();
    ctx_ = nullptr;
    [NSGraphicsContext restoreGraphicsState];
    CGImageRef img = CGBitmapContextCreateImage(bmp);
    CGContextRelease(bmp);
    bool ok = false;
    if (img) {
        NSURL* url = [NSURL fileURLWithPath:ns(path)];
        CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, nullptr);
        if (d) {
            CGImageDestinationAddImage(d, img, nullptr);
            ok = CGImageDestinationFinalize(d);
            CFRelease(d);
        }
        CGImageRelease(img);
    }
    return ok;
}

bool MacWindow::run()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        const bool login = ui_.login();
        if (!login)
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        install_menu();
        [NSApp finishLaunching];  // before any window (else ours may stay hidden)

        delegate_ = [[URDPCDrawnDelegate alloc] init];
        delegate_.owner = this;
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskFullSizeContentView;
        if (!login)
            style |= NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        win_ = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, login ? 420 : 620, login ? 280 : 560)
                                           styleMask:style
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
        win_.title = ns(ui_.title());
        win_.titleVisibility = NSWindowTitleHidden;
        win_.titlebarAppearsTransparent = YES;
        win_.releasedWhenClosed = NO;
        win_.delegate = delegate_;
        win_.backgroundColor = NSColor.windowBackgroundColor;
        if (!login) {
            win_.contentMinSize = NSMakeSize(360, 300);
            win_.frameAutosaveName = @"urdpc manager";  // size and place kept between runs
        }
        // the content below the title bar, which stays the window's own
        view_ = [[URDPCDrawnView alloc] initWithFrame:win_.contentLayoutRect];
        view_.owner = this;
        view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [win_.contentView addSubview:view_];
        windows()[(__bridge void*)win_] = this;
        scale_changed();
        apply_theme();

        NSTimer* timer = nil;
        if (!login) {
            ui_.start();
            timer = [NSTimer timerWithTimeInterval:0.25 repeats:YES block:^(NSTimer*) { ui_.tick(); }];
            [[NSRunLoop currentRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
        }
        NSScreen* ab = ab_screen();
        if (ab)
            center_on(win_, ab);
        else if (login || ![win_ setFrameUsingName:win_.frameAutosaveName])
            [win_ center];
        [NSApp activateIgnoringOtherApps:YES];
        [win_ makeKeyAndOrderFront:nil];
        [win_ makeFirstResponder:view_];
        if (login)
            ui_.start();  // the fields, the focus
        native_dialog_shown((__bridge void*)win_);
        if (login)
            [NSApp runModalForWindow:win_];
        else
            [NSApp run];
        [timer invalidate];
        ui_.closing();
        windows().erase((__bridge void*)win_);
        [win_ orderOut:nil];
        win_.delegate = nil;
        view_.owner = nullptr;
        delegate_.owner = nullptr;
        win_ = nil;
        return true;
    }
}

MacWindow* window_of(void* w)
{
    const auto it = windows().find(w);
    return it == windows().end() ? nullptr : it->second;
}

// f on the main thread, waited for
void on_main(void (^f)())
{
    if ([NSThread isMainThread])
        f();
    else
        dispatch_sync(dispatch_get_main_queue(), f);
}

}  // namespace
}  // namespace urdpc

using urdpc::Key;

namespace {

Key key_of(NSEvent* e)
{
    switch (e.keyCode) {
    case 48: return Key::Tab;
    case 36:
    case 76: return Key::Enter;
    case 53: return Key::Escape;
    case 49: return Key::Space;
    case 126: return Key::Up;
    case 125: return Key::Down;
    case 123: return Key::Left;
    case 124: return Key::Right;
    case 115: return Key::Home;
    case 119: return Key::End;
    case 117: return Key::Delete;
    case 51: return Key::Back;
    default: return Key::Other;
    }
}

}  // namespace

@implementation URDPCDrawnView
- (BOOL)isFlipped
{
    return YES;
}
- (BOOL)isOpaque
{
    return YES;
}
- (BOOL)acceptsFirstResponder
{
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent*)event
{
    return YES;
}
- (BOOL)mouseDownCanMoveWindow
{
    return NO;
}
- (void)drawRect:(NSRect)dirty
{
    if (self.owner)
        self.owner->draw();
}
- (void)updateTrackingAreas
{
    for (NSTrackingArea* a in self.trackingAreas)
        [self removeTrackingArea:a];
    [self addTrackingArea:[[NSTrackingArea alloc]
                              initWithRect:NSZeroRect
                                   options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                           NSTrackingActiveAlways | NSTrackingInVisibleRect
                                     owner:self
                                  userInfo:nil]];
    [super updateTrackingAreas];
}
- (NSPoint)at:(NSEvent*)e
{
    return [self convertPoint:e.locationInWindow fromView:nil];
}
- (void)mouseMoved:(NSEvent*)e
{
    const NSPoint p = [self at:e];
    if (self.owner)
        self.owner->ui().mouse_move(static_cast<float>(p.x), static_cast<float>(p.y));
}
- (void)mouseDragged:(NSEvent*)e
{
    [self mouseMoved:e];
}
- (void)mouseExited:(NSEvent*)e
{
    if (self.owner)
        self.owner->ui().mouse_leave();
}
- (void)mouseDown:(NSEvent*)e
{
    const NSPoint p = [self at:e];
    if (!self.owner)
        return;
    if (e.modifierFlags & NSEventModifierFlagControl) {  // the context menu, as a right click
        self.owner->ui().right_click(static_cast<float>(p.x), static_cast<float>(p.y));
        return;
    }
    self.owner->ui().mouse_down(static_cast<float>(p.x), static_cast<float>(p.y));
}
- (void)mouseUp:(NSEvent*)e
{
    const NSPoint p = [self at:e];
    if (self.owner && !(e.modifierFlags & NSEventModifierFlagControl))
        self.owner->ui().mouse_up(static_cast<float>(p.x), static_cast<float>(p.y));
}
- (void)rightMouseDown:(NSEvent*)e
{
    const NSPoint p = [self at:e];
    if (self.owner)
        self.owner->ui().right_click(static_cast<float>(p.x), static_cast<float>(p.y));
}
- (void)scrollWheel:(NSEvent*)e
{
    const NSPoint p = [self at:e];
    const CGFloat dy = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY : e.scrollingDeltaY * 48;
    if (self.owner)
        self.owner->ui().wheel(static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(-dy));
}
- (void)keyDown:(NSEvent*)e
{
    const Key k = key_of(e);
    if (!self.owner || k == Key::Other) {
        [super keyDown:e];
        return;
    }
    self.owner->ui().key(k, (e.modifierFlags & NSEventModifierFlagShift) != 0);
}
- (void)setFrameSize:(NSSize)size
{
    [super setFrameSize:size];
    if (self.owner)
        self.owner->ui().resized();
}
- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    if (self.owner && self.window && !self.window.appearance)
        self.owner->apply_theme();
}
@end

@implementation URDPCField
- (BOOL)becomeFirstResponder
{
    const BOOL ok = [super becomeFirstResponder];
    if (ok && self.owner)
        self.owner->ui().edit_focused(urdpc::str(self.key));
    return ok;
}
@end

@implementation URDPCSecureField
- (BOOL)becomeFirstResponder
{
    const BOOL ok = [super becomeFirstResponder];
    if (ok && self.owner)
        self.owner->ui().edit_focused(urdpc::str(self.key));
    return ok;
}
@end

@implementation URDPCDrawnDelegate
// Tab, Enter and Escape in a text field: the window's
- (BOOL)control:(NSControl*)control textView:(NSTextView*)view doCommandBySelector:(SEL)cmd
{
    if (!self.owner)
        return NO;
    Key k = Key::Other;
    bool shift = false;
    if (cmd == @selector(insertTab:))
        k = Key::Tab;
    else if (cmd == @selector(insertBacktab:))
        k = Key::Tab, shift = true;
    else if (cmd == @selector(insertNewline:))
        k = Key::Enter;
    else if (cmd == @selector(cancelOperation:))
        k = Key::Escape;
    if (k == Key::Other)
        return NO;
    self.owner->ui().key(k, shift);
    return YES;
}
- (void)controlTextDidChange:(NSNotification*)n
{
    if (self.owner && [n.object isKindOfClass:[NSTextField class]])
        self.owner->field_changed((NSTextField*)n.object);
    if (self.owner)
        self.owner->invalidate();
}
- (void)windowDidChangeBackingProperties:(NSNotification*)n
{
    if (self.owner)
        self.owner->scale_changed();
}
- (BOOL)windowShouldClose:(NSWindow*)sender
{
    if (self.owner && self.owner->ui().login())
        [NSApp stopModal];  // closed: no answer
    return YES;
}
- (void)windowWillClose:(NSNotification*)n
{
    if (self.owner)
        self.owner->ended();
    // stop: takes effect after the next event
    NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0
                                   timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
    [NSApp postEvent:e atStart:YES];
}
@end

namespace urdpc {

bool activate_process(int64_t pid)
{
    NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)pid];
    if (!app)
        return false;
    // macOS 14 on: activation is cooperative, another app comes to the front
    // only once the active one (the manager) yields to it; else the request
    // is dropped and the manager stays in front
    if (@available(macOS 14.0, *)) {
        [NSApp yieldActivationToApplication:app];
        return [app activateFromApplication:NSRunningApplication.currentApplication
                                    options:NSApplicationActivateAllWindows];
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [app activateWithOptions:NSApplicationActivateAllWindows];
#pragma clang diagnostic pop
}

bool native_dialogs_available()
{
    static const bool ok = [] {
        if (std::getenv("URDPC_NO_NATIVE_DIALOGS"))
            return false;
        CFDictionaryRef s = CGSessionCopyCurrentDictionary();  // none: not in a window server session
        if (!s)
            return false;
        CFRelease(s);
        return true;
    }();
    return ok;
}

std::optional<FlatJson> run_native_login(const FlatJson& init)
{
    if (!native_dialogs_available())
        return std::nullopt;
    MacWindow w(init);
    if (!w.run())
        return std::nullopt;
    return w.login_answer();
}

bool run_native_manager(const std::string& title, WebApp& app)
{
    if (!native_dialogs_available())
        return false;
    MacWindow w(app, title);
    return w.run();
}

std::string native_manager_describe(void* window)
{
    __block std::string s;
    on_main(^{
      if (MacWindow* w = window_of(window))
          s = w->ui().describe();
    });
    return s;
}

bool native_manager_snapshot(void* window, const std::string& png)
{
    __block bool ok = false;
    on_main(^{
      if (MacWindow* w = window_of(window))
          ok = w->snapshot(png);
    });
    return ok;
}

void native_test_click(void* window, int x, int y, bool right)
{
    on_main(^{
      MacWindow* w = window_of(window);
      if (!w)
          return;
      NSWindow* win = w->window();
      NSView* v = win.contentView.subviews.firstObject;
      const CGFloat scale = win.backingScaleFactor;
      const NSPoint p = [v convertPoint:NSMakePoint(x / scale, y / scale) toView:nil];
      const NSTimeInterval t = NSProcessInfo.processInfo.systemUptime;
      for (const bool down : {true, false}) {
          const NSEventType type = right ? (down ? NSEventTypeRightMouseDown : NSEventTypeRightMouseUp)
                                         : (down ? NSEventTypeLeftMouseDown : NSEventTypeLeftMouseUp);
          NSEvent* e = [NSEvent mouseEventWithType:type location:p modifierFlags:0 timestamp:t
                                      windowNumber:win.windowNumber context:nil eventNumber:0 clickCount:1
                                          pressure:down ? 1 : 0];
          [NSApp postEvent:e atStart:NO];
      }
    });
}

void native_test_move(void* window, int x, int y)
{
    on_main(^{
      MacWindow* w = window_of(window);
      if (!w)
          return;
      NSWindow* win = w->window();
      NSView* v = win.contentView.subviews.firstObject;
      const CGFloat scale = win.backingScaleFactor;
      const NSPoint p = [v convertPoint:NSMakePoint(x / scale, y / scale) toView:nil];
      NSEvent* e = [NSEvent mouseEventWithType:NSEventTypeMouseMoved location:p modifierFlags:0
                                     timestamp:NSProcessInfo.processInfo.systemUptime
                                  windowNumber:win.windowNumber context:nil eventNumber:0 clickCount:0 pressure:0];
      [v mouseMoved:e];  // as the view's tracking area hands it over
    });
}

void native_test_key(void* window, Key k)
{
    unichar ch = 0;
    unsigned short code = 0;
    switch (k) {
    case Key::Tab: ch = '\t', code = 48; break;
    case Key::Enter: ch = '\r', code = 36; break;
    case Key::Escape: ch = 27, code = 53; break;
    case Key::Space: ch = ' ', code = 49; break;
    case Key::Up: ch = NSUpArrowFunctionKey, code = 126; break;
    case Key::Down: ch = NSDownArrowFunctionKey, code = 125; break;
    case Key::Left: ch = NSLeftArrowFunctionKey, code = 123; break;
    case Key::Right: ch = NSRightArrowFunctionKey, code = 124; break;
    case Key::Home: ch = NSHomeFunctionKey, code = 115; break;
    case Key::End: ch = NSEndFunctionKey, code = 119; break;
    case Key::Delete: ch = NSDeleteFunctionKey, code = 117; break;
    case Key::Back: ch = 127, code = 51; break;
    default: return;
    }
    on_main(^{
      MacWindow* w = window_of(window);
      if (!w)
          return;
      NSString* chars = [NSString stringWithCharacters:&ch length:1];
      NSEvent* e = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0
                                   timestamp:NSProcessInfo.processInfo.systemUptime
                                windowNumber:w->window().windowNumber context:nil characters:chars
                 charactersIgnoringModifiers:chars isARepeat:NO keyCode:code];
      [NSApp postEvent:e atStart:NO];
    });
}

void native_test_set_text(void* window, const std::string& key, const std::string& text)
{
    on_main(^{
      if (MacWindow* w = window_of(window)) {
          w->set_edit_text(key, text);
          w->invalidate();
      }
    });
}

std::string native_test_focus(void* window)
{
    __block std::string k;
    on_main(^{
      if (MacWindow* w = window_of(window))
          k = w->focused_key();
    });
    return k;
}

void native_test_close(void* window)
{
    dispatch_async(dispatch_get_main_queue(), ^{
      if (MacWindow* w = window_of(window))
          [w->window() performClose:nil];
    });
}

void native_test_theme_changed(void* window)
{
    on_main(^{
      if (MacWindow* w = window_of(window))
          w->apply_theme();
    });
}

}  // namespace urdpc
