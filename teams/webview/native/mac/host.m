// The windows of the sign-in host with WKWebView. The contract is that of `host.cpp`: commands go in through
// `rt_webview_post`, events come out through `rt_webview_next`. WebKit lives on the main thread, so each command is a block
// for it, and no Blood code runs in one.
#include "common.h"
#import "tab.h"
#include <stdatomic.h>

enum {
    OP_CREATE = 1, OP_CLOSE_VIEWS, OP_NAVIGATE, OP_RELOAD, OP_MEMORY_LEVEL, OP_RELEASE_MEMORY, OP_CALL, OP_SHOW, OP_HIDE,
    OP_DIALOG_OPEN, OP_DIALOG_POST, OP_DIALOG_RESIZE, OP_DIALOG_CLOSE,
};
#define MAX_VIEWS 8
#define WINDOW_WIDTH 1100
#define WINDOW_HEIGHT 800
#define ERROR_BUSY 1
#define ERROR_ARGUMENT 2

EventQueue g_events = EVENT_QUEUE_INIT;
static atomic_bool g_started;
static atomic_bool g_visible[MAX_VIEWS];

@class Dialog;
// Only the main thread touches these.
static NSMutableArray<Tab *> *g_tabs;
static NSMutableDictionary<NSNumber *, Dialog *> *g_dialogs;
static WKWebsiteDataStore *g_store;
// Counts creations and closings: a store that opens for older views is not used.
static uint64_t g_generation;

void tab_hidden(NSUInteger index) { if (index < MAX_VIEWS) atomic_store(&g_visible[index], false); }

static bool is_media_origin(NSString *address) {
    for (NSString *allowed in @[@"https://teams.microsoft.com/", @"https://teams.cloud.microsoft/", @"https://teams.live.com/"]) if ([address hasPrefix:allowed]) return true;
    return false;
}

static void close_views(void) {
    g_generation++;
    for (Tab *tab in g_tabs) [tab drop];
    close_popups();
    if (g_store != nil) write_cookies(g_store, ^{});
    g_store = nil;
}

// ---- Dialogs ----

static NSString *const HOST = @"bloodyHost";
// What WebView2 gives a page for talking to its program.
static NSString *const HOST_SCRIPT =
    @"(() => { if (window.chrome && window.chrome.webview) return; const target = new EventTarget();"
     " const handler = window.webkit.messageHandlers.bloodyHost;"
     " const webview = { postMessage: (message) => handler.postMessage(message),"
     " addEventListener: target.addEventListener.bind(target), removeEventListener: target.removeEventListener.bind(target),"
     " deliver: (data) => target.dispatchEvent(new MessageEvent('message', { data })) };"
     " window.chrome = Object.assign(window.chrome || {}, { webview }); })();";

@interface DialogWindow : NSWindow
@property bool closes_on_escape;
@end
@implementation DialogWindow
// Before the page sees the key.
- (void)sendEvent:(NSEvent *)event {
    if (self.closes_on_escape && event.type == NSEventTypeKeyDown && event.keyCode == 53) [self performClose:nil];
    else [super sendEvent:event];
}
@end

@interface Dialog : PageDelegate <WKScriptMessageHandler>
@property uint64_t id;
@property bool hosted;
@property NSString *address;
@property DialogWindow *window;
@property WKWebView *view;
@end

static void close_dialog(uint64_t id) {
    Dialog *d = g_dialogs[@(id)];
    if (d == nil) return;
    [g_dialogs removeObjectForKey:@(id)];
    [d.view.configuration.userContentController removeAllScriptMessageHandlers];
    d.view.navigationDelegate = nil;
    d.view.UIDelegate = nil;
    [d.view stopLoading];
    d.window.delegate = nil;
    [d.window.parentWindow removeChildWindow:d.window];
    [d.window close];
    push_event(&g_events, EV_DIALOG_CLOSED, id, 0, nil, nil);
}

@implementation Dialog
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)controller;
    // Only the page that was asked for may talk to the app.
    if (!message.frameInfo.isMainFrame || ![message.body isKindOfClass:[NSString class]]) return;
    NSString *source = self.view.URL.absoluteString ?: @"";
    if (self.hosted ? [source isEqualToString:self.address] : is_media_origin(source)) push_event(&g_events, EV_DIALOG_MESSAGE, self.id, 0, message.body, nil);
}
- (WKWebView *)webView:(WKWebView *)view createWebViewWithConfiguration:(WKWebViewConfiguration *)with forNavigationAction:(WKNavigationAction *)action
        windowFeatures:(WKWindowFeatures *)features {
    (void)view; (void)with; (void)features;
    push_event(&g_events, EV_NEW_WINDOW, self.id, 0, action.request.URL.absoluteString, nil);
    return nil;
}
- (void)webView:(WKWebView *)view requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type
    decisionHandler:(void (^)(WKPermissionDecision))decide {
    (void)view; (void)frame; (void)type;
    NSString *address = [NSString stringWithFormat:@"%@://%@/", origin.protocol, origin.host];
    decide(!self.hosted && origin.port == 0 && is_media_origin(address) ? WKPermissionDecisionGrant : WKPermissionDecisionPrompt);
}
- (void)webViewDidClose:(WKWebView *)view { (void)view; close_dialog(self.id); }
- (BOOL)windowShouldClose:(NSWindow *)window {
    (void)window;
    close_dialog(self.id);
    return NO;
}
@end

// A page says how large it wants to be. No screen has more points.
static CGFloat points(int64_t logical) { return logical < 1 ? 1 : logical > 16384 ? 16384 : (CGFloat)logical; }

static NSSize outer_size(NSWindow *window, CGFloat width, CGFloat height, NSRect work) {
    NSSize size = [window frameRectForContentRect:NSMakeRect(0, 0, width, height)].size;
    return NSMakeSize(fmin(size.width, work.size.width), fmin(size.height, work.size.height));
}

static NSRect work_area(NSWindow *window) { return (window.screen ?: NSScreen.screens.firstObject).visibleFrame; }

static void open_dialog(uint64_t id, const int64_t numbers[6], NSString *title, NSString *address, NSString *html, NSString *script) {
    if (g_store == nil) {
        push_event(&g_events, EV_DIALOG_CLOSED, id, 0, nil, nil);
        return;
    }
    Dialog *d = [[Dialog alloc] init];
    d.id = id;
    d.hosted = numbers[0] == 0;
    d.address = address;
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
    if (!d.hosted) style |= NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
    DialogWindow *window = [[DialogWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100) styleMask:style backing:NSBackingStoreBuffered defer:NO];
    window.closes_on_escape = d.hosted;
    window.releasedWhenClosed = NO;
    window.restorable = NO;
    window.title = title;
    window.backgroundColor = color_of((uint32_t)numbers[3]);
    window.delegate = d;
    d.window = window;
    NSWindow *owner = numbers[4] > 0 ? [NSApp windowWithWindowNumber:(NSInteger)numbers[4]] : nil;
    NSRect work = work_area(owner), anchor = owner != nil ? owner.frame : work;
    NSSize size = outer_size(window, points(numbers[1]), points(numbers[2]), work);
    CGFloat left = fmax(fmin(NSMidX(anchor) - size.width / 2, NSMaxX(work) - size.width), NSMinX(work));
    CGFloat bottom = fmax(fmin(NSMidY(anchor) - size.height / 2, NSMaxY(work) - size.height), NSMinY(work));
    [window setFrame:NSMakeRect(round(left), round(bottom), size.width, size.height) display:NO];

    WKWebViewConfiguration *with = configuration_for(g_store);
    [with.userContentController addScriptMessageHandler:d contentWorld:WKContentWorld.pageWorld name:HOST];
    for (NSString *source in @[HOST_SCRIPT, d.hosted ? @"" : script]) {
        if (source.length == 0) continue;
        [with.userContentController addUserScript:[[WKUserScript alloc] initWithSource:source injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES]];
    }
    d.view = [[WKWebView alloc] initWithFrame:window.contentView.bounds configuration:with];
    d.view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    set_page_background(d.view, (uint32_t)numbers[3]);
    d.view.navigationDelegate = d;
    d.view.UIDelegate = d;
    [window.contentView addSubview:d.view];
    g_dialogs[@(id)] = d;
    if (owner.isVisible) [owner addChildWindow:window ordered:NSWindowAbove];
    show_window(window);
    NSURLRequest *request = request_for(address);
    if (d.hosted) {
        // Answers the page's own address with its HTML, so the page has a https origin without a server.
        NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:request.URL statusCode:200 HTTPVersion:@"HTTP/1.1" headerFields:@{
            @"Content-Type": @"text/html; charset=utf-8", @"Cache-Control": @"no-store",
            @"Content-Security-Policy": @"frame-src https:; object-src 'none'; base-uri 'none'",
        }];
        [d.view loadSimulatedRequest:request response:response responseData:[html dataUsingEncoding:NSUTF8StringEncoding]];
    } else {
        [d.view loadRequest:request];
    }
    [window makeFirstResponder:d.view];
}

static void resize_dialog(uint64_t id, int64_t width, int64_t height) {
    NSWindow *window = g_dialogs[@(id)].window;
    if (window == nil) return;
    NSSize now = window.contentView.bounds.size;
    NSRect frame = window.frame;
    CGFloat top = NSMaxY(frame);
    frame.size = outer_size(window, width < 0 ? now.width : points(width), height < 0 ? now.height : points(height), work_area(window));
    frame.origin.y = top - frame.size.height;
    [window setFrame:frame display:YES];
}

// ---- Commands ----

static void create_all(NSString *folder, NSString *urls) {
    close_views();
    uint64_t generation = g_generation;
    open_store(folder, ^(WKWebsiteDataStore *store) {
        if (generation != g_generation) return;
        g_store = store;
        NSArray<NSString *> *addresses = [urls componentsSeparatedByString:@"\n"];
        for (NSUInteger i = 0; i < g_tabs.count; i++) [g_tabs[i] create:i < addresses.count ? addresses[i] : @"about:blank" in:store];
        push_event(&g_events, EV_READY, 0, 0, nil, nil);
    });
}

static void post_to_dialog(uint64_t id, NSString *json) {
    // JSON is JavaScript.
    NSString *script = [NSString stringWithFormat:@"window.chrome.webview.deliver(%@)", json];
    [g_dialogs[@(id)].view evaluateJavaScript:script completionHandler:^(NSObject *value, NSError *error) { (void)value; (void)error; }];
}

static void run(uint32_t op, uint64_t target, const int64_t numbers[6], NSArray<NSString *> *texts) {
    Tab *tab = target < g_tabs.count ? g_tabs[target] : nil;
    switch (op) {
    case OP_CREATE: create_all(texts[0], texts[2]); break;
    case OP_CLOSE_VIEWS:
        for (NSNumber *id in g_dialogs.allKeys) close_dialog(id.unsignedLongLongValue);
        close_views();
        break;
    case OP_NAVIGATE: [tab.view loadRequest:request_for(texts[0])]; break;
    case OP_RELOAD: [tab.view reload]; break;
    // WebKit shrinks the pages that nobody sees by itself.
    case OP_MEMORY_LEVEL: case OP_RELEASE_MEMORY: break;
    case OP_CALL: [tab call:(uint64_t)numbers[0] method:texts[0] params:texts[1]]; break;
    case OP_SHOW:
        if (tab == nil) break;
        atomic_store(&g_visible[target], true);
        show_window(tab.window);
        break;
    case OP_HIDE:
        if (tab == nil) break;
        [tab.window orderOut:nil];
        tab_hidden(target);
        break;
    case OP_DIALOG_OPEN: open_dialog(target, numbers, texts[0], texts[1], texts[2], texts[3]); break;
    case OP_DIALOG_POST: post_to_dialog(target, texts[0]); break;
    case OP_DIALOG_RESIZE: resize_dialog(target, numbers[0], numbers[1]); break;
    case OP_DIALOG_CLOSE: close_dialog(target); break;
    }
}

// Makes `views` hidden windows. 0, or the error that stopped it. The main thread makes them as soon as it can; what is
// posted meanwhile waits behind.
int32_t rt_webview_start(const uint8_t *title, size_t title_len, const uint8_t *loader, size_t loader_len, uint32_t views) {
    (void)loader;
    (void)loader_len;
    if (views == 0 || views > MAX_VIEWS) return ERROR_ARGUMENT;
    if (atomic_exchange(&g_started, true)) return ERROR_BUSY;
    NSString *name = text_of(title, title_len);
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSApplication sharedApplication];
        g_tabs = [NSMutableArray array];
        g_dialogs = [NSMutableDictionary dictionary];
        for (uint32_t i = 0; i < views; i++) {
            Tab *tab = [[Tab alloc] init];
            tab.index = i;
            tab.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, WINDOW_WIDTH, WINDOW_HEIGHT)
                                                     styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                       backing:NSBackingStoreBuffered defer:NO];
            tab.window.releasedWhenClosed = NO;
            tab.window.restorable = NO;
            tab.window.title = name;
            tab.window.delegate = tab;
            [tab.window center];
            [g_tabs addObject:tab];
        }
    });
    return 0;
}

// Queues one command. `numbers` and the texts depend on `op`. 0 when the host does not run.
int32_t rt_webview_post(uint32_t op, uint64_t target, const int64_t *numbers, size_t numbers_len, const uint8_t *a, size_t a_len,
    const uint8_t *b, size_t b_len, const uint8_t *c, size_t c_len, const uint8_t *d, size_t d_len) {
    if (!atomic_load(&g_started)) return 0;
    struct { int64_t at[6]; } all = { { 0 } };
    for (size_t i = 0; i < 6 && i < numbers_len; i++) all.at[i] = numbers[i];
    @autoreleasepool {
        NSArray<NSString *> *texts = @[text_of(a, a_len), text_of(b, b_len), text_of(c, c_len), text_of(d, d_len)];
        dispatch_async(dispatch_get_main_queue(), ^{ run(op, target, all.at, texts); });
    }
    return 1;
}

int32_t rt_webview_visible(uint32_t view) { return view < MAX_VIEWS && atomic_load(&g_visible[view]) ? 1 : 0; }

int32_t rt_webview_next(uint64_t *info, size_t len) {
    if (pop_event(&g_events, info, len)) return 1;
    // Asked from the main thread, nobody else would work off what waits for it.
    turn_main_loop(0);
    return pop_event(&g_events, info, len);
}

// Closes everything. The main thread may be waiting for the caller, so nobody waits for it.
void rt_webview_stop(void) {
    if (!atomic_exchange(&g_started, false)) return;
    for (NSUInteger i = 0; i < MAX_VIEWS; i++) tab_hidden(i);
    dispatch_async(dispatch_get_main_queue(), ^{
        for (NSNumber *id in g_dialogs.allKeys) close_dialog(id.unsignedLongLongValue);
        close_views();
        for (Tab *tab in g_tabs) {
            tab.window.delegate = nil;
            [tab.window close];
        }
        g_tabs = nil;
    });
    turn_main_loop(0.01);
}
