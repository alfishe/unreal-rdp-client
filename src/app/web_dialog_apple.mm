// SPDX-License-Identifier: GPL-3.0-or-later
// Web dialogs on macOS: an NSWindow with a WKWebView, run modally.
#include "app/web_dialog.h"

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

@interface URDPCDialogController : NSObject <WKScriptMessageHandler, NSWindowDelegate>
@property(nonatomic) BOOL answered;
@property(nonatomic, copy) NSString* answer;
@end

@implementation URDPCDialogController
- (void)userContentController:(WKUserContentController*)ucc didReceiveScriptMessage:(WKScriptMessage*)message
{
    if (self.answered || ![message.body isKindOfClass:[NSString class]])
        return;
    self.answered = YES;
    self.answer = (NSString*)message.body;
    [NSApp stopModal];
}
- (BOOL)windowShouldClose:(NSWindow*)sender
{
    [NSApp stopModal];  // closed without an answer
    return YES;
}
@end

// The manager's window: messages from the page to the app, answers back
@interface URDPCWindowController : NSObject <WKScriptMessageHandler, NSWindowDelegate>
@property(nonatomic, assign) urdpc::WebApp* app;
@property(nonatomic, weak) WKWebView* web;
@property(nonatomic) BOOL closed;
- (void)deliver:(const std::vector<std::string>&)out;
- (void)tick:(NSTimer*)timer;
@end

@implementation URDPCWindowController
- (void)deliver:(const std::vector<std::string>&)out
{
    for (const auto& m : out) {
        // a JSON string literal of the message (json_quote: safe in a script)
        const std::string js = "window.urdpc_receive && urdpc_receive(" + urdpc::json_quote(m) + ")";
        NSString* s = [NSString stringWithUTF8String:js.c_str()];
        if (s)
            [self.web evaluateJavaScript:s completionHandler:nil];
    }
}
- (void)userContentController:(WKUserContentController*)ucc didReceiveScriptMessage:(WKScriptMessage*)message
{
    if (self.closed || !self.app || ![message.body isKindOfClass:[NSString class]])
        return;
    std::vector<std::string> out;
    self.app->on_message(std::string(((NSString*)message.body).UTF8String ?: ""), &out);
    [self deliver:out];
}
- (void)tick:(NSTimer*)timer
{
    if (self.closed || !self.app)
        return;
    std::vector<std::string> out;
    self.app->on_tick(&out);
    [self deliver:out];
}
- (void)windowWillClose:(NSNotification*)notification
{
    self.closed = YES;
    [NSApp stop:nil];
    // stop: takes effect after the next event
    NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0
                                   timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
    [NSApp postEvent:e atStart:YES];
}
@end

namespace {

// Quit, Close and the editing keys (Cmd+C/V/X/A/Z in the page's fields go
// through the menu)
void install_menu()
{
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

}  // namespace

namespace urdpc {

bool run_web_window(const WebDialog& d, WebApp& app, int min_width, int min_height)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        install_menu();
        // before any window: [NSApp run] would do it after ours were
        // ordered front, and they stay hidden then
        [NSApp finishLaunching];
        URDPCWindowController* ctl = [[URDPCWindowController alloc] init];
        ctl.app = &app;

        WKWebViewConfiguration* conf = [[WKWebViewConfiguration alloc] init];
        [conf.userContentController addScriptMessageHandler:ctl name:@"urdpc"];
        WKUserScript* bridge = [[WKUserScript alloc]
              initWithSource:@"window.urdpc_post = s => window.webkit.messageHandlers.urdpc.postMessage(String(s));"
               injectionTime:WKUserScriptInjectionTimeAtDocumentStart
            forMainFrameOnly:YES];
        [conf.userContentController addUserScript:bridge];

        const NSRect frame = NSMakeRect(0, 0, d.width, d.height);
        NSWindow* win = [[NSWindow alloc]
            initWithContentRect:frame
                      styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                                NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.title = [NSString stringWithUTF8String:d.title.c_str()] ?: @"urdpc";
        win.titleVisibility = NSWindowTitleHidden;
        win.titlebarAppearsTransparent = YES;
        win.releasedWhenClosed = NO;
        win.delegate = ctl;
        win.backgroundColor = NSColor.windowBackgroundColor;
        win.contentMinSize = NSMakeSize(min_width, min_height);
        win.frameAutosaveName = @"urdpc manager";  // size and place kept between runs

        const NSRect content = win.contentLayoutRect;
        WKWebView* web = [[WKWebView alloc] initWithFrame:content configuration:conf];
        web.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [web setValue:@NO forKey:@"drawsBackground"];
        if (@available(macOS 12.0, *))
            web.underPageBackgroundColor = NSColor.clearColor;
        [win.contentView addSubview:web];
        ctl.web = web;
        [web loadHTMLString:[NSString stringWithUTF8String:d.html.c_str()] baseURL:nil];

        NSTimer* timer = [NSTimer timerWithTimeInterval:0.25 target:ctl selector:@selector(tick:) userInfo:nil
                                                repeats:YES];
        [[NSRunLoop currentRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];

        if (![win setFrameUsingName:win.frameAutosaveName])
            [win center];
        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win makeFirstResponder:web];
        [NSApp run];
        [timer invalidate];
        [conf.userContentController removeScriptMessageHandlerForName:@"urdpc"];
        win.delegate = nil;
        ctl.app = nullptr;
        return true;
    }
}

bool activate_process(int64_t pid)
{
    NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)pid];
    return app && [app activateWithOptions:NSApplicationActivateAllWindows];
}

bool web_dialogs_available() { return true; }

std::optional<std::string> run_web_dialog(const WebDialog& d)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        URDPCDialogController* ctl = [[URDPCDialogController alloc] init];

        WKWebViewConfiguration* conf = [[WKWebViewConfiguration alloc] init];
        [conf.userContentController addScriptMessageHandler:ctl name:@"urdpc"];
        // the page calls urdpc_answer(string) on every platform
        WKUserScript* bridge = [[WKUserScript alloc]
              initWithSource:@"window.urdpc_answer = s => window.webkit.messageHandlers.urdpc.postMessage(String(s));"
               injectionTime:WKUserScriptInjectionTimeAtDocumentStart
            forMainFrameOnly:YES];
        [conf.userContentController addUserScript:bridge];

        // A normal titled window (dragged by its title bar) whose title bar
        // is see-through, over the system's window background; the page is
        // transparent, so frame and form are one surface in light and dark.
        const NSRect frame = NSMakeRect(0, 0, d.width, d.height);
        NSWindow* win = [[NSWindow alloc] initWithContentRect:frame
                                                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                              NSWindowStyleMaskFullSizeContentView
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        win.title = [NSString stringWithUTF8String:d.title.c_str()] ?: @"urdpc";
        win.titleVisibility = NSWindowTitleHidden;
        win.titlebarAppearsTransparent = YES;
        win.movableByWindowBackground = YES;
        win.releasedWhenClosed = NO;
        win.delegate = ctl;
        win.backgroundColor = NSColor.windowBackgroundColor;

        // the web view below the title bar, which stays the window's own and
        // so can be dragged
        const NSRect content = win.contentLayoutRect;
        WKWebView* web = [[WKWebView alloc] initWithFrame:content configuration:conf];
        web.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [web setValue:@NO forKey:@"drawsBackground"];
        if (@available(macOS 12.0, *))
            web.underPageBackgroundColor = NSColor.clearColor;
        [win.contentView addSubview:web];
        [web loadHTMLString:[NSString stringWithUTF8String:d.html.c_str()] baseURL:nil];

        [win center];
        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win makeFirstResponder:web];
        [NSApp runModalForWindow:win];
        [win orderOut:nil];
        [conf.userContentController removeScriptMessageHandlerForName:@"urdpc"];
        win.delegate = nil;
        if (!ctl.answered || !ctl.answer)
            return std::nullopt;
        return std::string(ctl.answer.UTF8String ?: "");
    }
}

}  // namespace urdpc
