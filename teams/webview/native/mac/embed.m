// Web views inside the main window. Everything here runs on the main thread. Events wait in one queue, as in `host.m`.
//
// A view sits in the window's content, above the layer the app draws into. Cutouts let the app's own menus and toasts show
// through, also for the pointer.
#include "common.h"
#import <QuartzCore/QuartzCore.h>

static EventQueue g_embed_events = EVENT_QUEUE_INIT;
static NSString *g_folder, *g_hosts;
static uint64_t g_next_id = 1;

@interface Container : NSView
@property NSArray<NSValue *> *holes; // in points from the top left
@end
@implementation Container
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point {
    NSPoint at = [self convertPoint:point fromView:self.superview];
    for (NSValue *hole in self.holes) if (NSPointInRect(at, hole.rectValue)) return nil;
    return [super hitTest:point];
}
@end

// True for plain https to one of `hosts` (one per line) or below it: no user info, no port, no odd characters.
// The same rule as `teams.session.trusted_url.is_trusted_https_url`; WebKit hands out addresses in their normal form, so a
// host is lower case here.
static bool is_trusted(NSString *address, NSString *hosts) {
    static const char scheme[] = "https://";
    const char *url = address.UTF8String;
    if (url == NULL || strncmp(url, scheme, sizeof(scheme) - 1) != 0) return false;
    const char *host = url + sizeof(scheme) - 1;
    size_t len = 0;
    for (; host[len] != 0 && host[len] != '/' && host[len] != '?' && host[len] != '#'; len++) {
        char c = host[len];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) return false;
    }
    for (NSString *line in [hosts componentsSeparatedByString:@"\n"]) {
        const char *rule = line.UTF8String;
        size_t n = rule != NULL ? strlen(rule) : 0;
        if (n > 0 && len >= n && strncmp(host + len - n, rule, n) == 0 && (len == n || (len > n + 1 && host[len - n - 1] == '.'))) return true;
    }
    return false;
}

@interface Embed : NSObject <WKNavigationDelegate, WKUIDelegate>
@property uint64_t id;
@property NSWindow *owner;
@property Container *container;
@property WKWebView *view;
// A page is on its way, and `URL` already names it.
@property bool on_the_way;
@property NSString *shown;
@end

@implementation Embed
- (void)tell_source {
    NSString *address = self.view.URL.absoluteString ?: @"";
    if (self.on_the_way || address.length == 0 || [address isEqualToString:self.shown]) return;
    self.shown = address;
    push_event(&g_embed_events, EV_SOURCE, self.id, 0, address, nil);
}
- (void)loaded {
    self.on_the_way = false;
    push_event(&g_embed_events, EV_LOADED, self.id, 0, nil, nil);
}
- (void)observeValueForKeyPath:(NSString *)path ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    (void)path; (void)object; (void)change; (void)context;
    [self tell_source];
}
// The embed shares the Teams profile and its session, so it may only show Microsoft pages.
- (void)webView:(WKWebView *)view decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    (void)view;
    bool whole = action.targetFrame.isMainFrame;
    // A new window (no frame yet) asks for itself, below. Frames of the page may show what the page wants.
    bool allowed = whole ? is_trusted(action.request.URL.absoluteString, g_hosts) : is_web_address(action.request.URL);
    decide(allowed ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
    // WebKit says nothing more about a refused navigation, but it is over.
    if (whole && !allowed) [self loaded];
}
- (void)webView:(WKWebView *)view didStartProvisionalNavigation:(WKNavigation *)navigation { (void)view; (void)navigation; self.on_the_way = true; }
- (void)webView:(WKWebView *)view didCommitNavigation:(WKNavigation *)navigation {
    (void)view; (void)navigation;
    self.on_the_way = false;
    [self tell_source];
}
- (void)webView:(WKWebView *)view didFinishNavigation:(WKNavigation *)navigation { (void)view; (void)navigation; [self loaded]; }
- (void)webView:(WKWebView *)view didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error { (void)view; (void)navigation; (void)error; [self loaded]; }
- (void)webView:(WKWebView *)view didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    (void)view; (void)navigation;
    if (![error.domain isEqualToString:NSURLErrorDomain] || error.code != NSURLErrorCancelled) [self loaded];
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)view { [view reload]; }
- (WKWebView *)webView:(WKWebView *)view createWebViewWithConfiguration:(WKWebViewConfiguration *)with forNavigationAction:(WKNavigationAction *)action
        windowFeatures:(WKWindowFeatures *)features {
    (void)view; (void)with; (void)features;
    // `javaScriptCanOpenWindowsAutomatically` is off for an embed, so the user clicked something.
    push_event(&g_embed_events, EV_NEW_WINDOW, self.id, 0, action.request.URL.absoluteString, nil);
    return nil;
}
@end

static NSMutableDictionary<NSNumber *, Embed *> *g_embeds;

static Embed *find(uint64_t id) { return [NSThread isMainThread] ? g_embeds[@(id)] : nil; }

// Pixels of the window for each point.
static CGFloat scale_of(Embed *e) { return e.owner.backingScaleFactor > 0 ? e.owner.backingScaleFactor : 1; }

// `folder` is that of the sign-in host. `hosts` holds one domain per line.
void rt_webview_embed_init(const uint8_t *loader, size_t loader_len, const uint8_t *folder, size_t folder_len, const uint8_t *arguments, size_t arguments_len,
    const uint8_t *hosts, size_t hosts_len, uint32_t os_sso) {
    (void)loader; (void)loader_len; (void)arguments; (void)arguments_len; (void)os_sso;
    g_folder = text_of(folder, folder_len);
    g_hosts = text_of(hosts, hosts_len);
}

// 0 when the window is not there.
uint64_t rt_webview_embed_open(int64_t parent, const uint8_t *url, size_t url_len, uint32_t background) {
    if (![NSThread isMainThread] || parent <= 0) return 0;
    @autoreleasepool {
        NSWindow *owner = [NSApp windowWithWindowNumber:(NSInteger)parent];
        NSURL *address = [NSURL URLWithString:text_of(url, url_len)];
        if (owner.contentView == nil || address == nil) return 0;
        if (g_embeds == nil) g_embeds = [NSMutableDictionary dictionary];
        Embed *e = [[Embed alloc] init];
        e.id = g_next_id++;
        e.owner = owner;
        e.shown = @"";
        e.container = [[Container alloc] initWithFrame:NSZeroRect];
        e.container.wantsLayer = YES;
        e.container.layer.backgroundColor = color_of(background).CGColor;
        // Until it is placed.
        e.container.hidden = YES;
        // It stays with the upper left corner while the window is resized.
        e.container.autoresizingMask = NSViewMinYMargin | NSViewMaxXMargin;
        WKWebViewConfiguration *with = configuration_for(store_of(g_folder));
        with.preferences.javaScriptCanOpenWindowsAutomatically = NO;
        e.view = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:with];
        e.view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        set_page_background(e.view, background);
        e.view.navigationDelegate = e;
        e.view.UIDelegate = e;
        [e.view addObserver:e forKeyPath:@"URL" options:0 context:NULL];
        [e.container addSubview:e.view];
        [owner.contentView addSubview:e.container];
        g_embeds[@(e.id)] = e;
        [e.view loadRequest:[NSURLRequest requestWithURL:address]];
        return e.id;
    }
}

void rt_webview_embed_place(uint64_t id, int32_t x, int32_t y, int32_t width, int32_t height, uint32_t visible) {
    @autoreleasepool {
        Embed *e = find(id);
        if (e == nil) return;
        CGFloat k = 1 / scale_of(e);
        NSView *content = e.container.superview;
        NSRect frame = NSMakeRect(x * k, y * k, width * k, height * k);
        if (!content.isFlipped) frame.origin.y = content.bounds.size.height - NSMaxY(frame);
        e.container.frame = frame;
        e.view.frame = e.container.bounds;
        e.container.hidden = !(visible != 0 && width > 0 && height > 0);
    }
}

// Four numbers per cutout: x, y, width, height, relative to the view and inside it.
void rt_webview_embed_cutouts(uint64_t id, const int32_t *numbers, size_t len) {
    @autoreleasepool {
        Embed *e = find(id);
        if (e == nil) return;
        CGFloat k = 1 / scale_of(e);
        NSMutableArray<NSValue *> *holes = [NSMutableArray array];
        CGPathRef shape = CGPathCreateWithRect(CGRectMake(0, 0, 100000, 100000), NULL);
        for (size_t i = 0; i + 3 < len; i += 4) {
            NSRect hole = NSMakeRect(numbers[i] * k, numbers[i + 1] * k, numbers[i + 2] * k, numbers[i + 3] * k);
            [holes addObject:[NSValue valueWithRect:hole]];
            // Taken out one by one, because holes may lie over each other.
            CGPathRef cut = CGPathCreateWithRect(hole, NULL);
            CGPathRef left = CGPathCreateCopyBySubtractingPath(shape, cut, false);
            CGPathRelease(cut);
            CGPathRelease(shape);
            shape = left;
        }
        CAShapeLayer *mask = holes.count > 0 ? [CAShapeLayer layer] : nil;
        mask.path = shape;
        CGPathRelease(shape);
        e.container.holes = holes;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        e.container.layer.mask = mask;
        [CATransaction commit];
    }
}

void rt_webview_embed_navigate(uint64_t id, const uint8_t *url, size_t url_len) {
    @autoreleasepool {
        NSURL *address = [NSURL URLWithString:text_of(url, url_len)];
        if (address != nil) [find(id).view loadRequest:[NSURLRequest requestWithURL:address]];
    }
}

void rt_webview_embed_close(uint64_t id) {
    @autoreleasepool {
        Embed *e = find(id);
        if (e == nil) return;
        [g_embeds removeObjectForKey:@(id)];
        [e.view removeObserver:e forKeyPath:@"URL"];
        e.view.navigationDelegate = nil;
        e.view.UIDelegate = nil;
        [e.view stopLoading];
        [e.container removeFromSuperview];
    }
}

int32_t rt_webview_embed_next(uint64_t *info, size_t len) { return pop_event(&g_embed_events, info, len); }

// For tests: a window far outside every screen, one turn of the main loop, and a view's container as
// { shape (0 whole, 3 with holes), visible, width, height }.
int64_t rt_webview_test_window(void) {
    if (![NSThread isMainThread]) return 0;
    @autoreleasepool {
        [NSApplication sharedApplication];
        static NSWindow *window;
        window = [[NSWindow alloc] initWithContentRect:NSMakeRect(-32000, -32000, 1000, 800) styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        [window orderBack:nil];
        return window.windowNumber;
    }
}

void rt_webview_test_pump(void) { turn_main_loop(0.001); }

int32_t rt_webview_test_container(uint64_t id, int32_t *out, size_t len) {
    Embed *e = find(id);
    if (e == nil || len < 4) return 0;
    out[0] = e.container.layer.mask != nil ? 3 : 0;
    out[1] = e.container.isHidden ? 0 : 1;
    out[2] = (int32_t)lround(e.container.frame.size.width * scale_of(e));
    out[3] = (int32_t)lround(e.container.frame.size.height * scale_of(e));
    return 1;
}

int32_t rt_webview_test_trusted(const uint8_t *url, size_t url_len, const uint8_t *hosts, size_t hosts_len) {
    @autoreleasepool { return is_trusted(text_of(url, url_len), text_of(hosts, hosts_len)) ? 1 : 0; }
}
