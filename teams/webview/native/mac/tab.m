// A view of the sign-in host.
//
// Blood speaks the DevTools protocol of Chromium with the page. WebKit has no such thing for a program, so the few methods
// Blood uses are done here with the means of WKWebView.
#import "tab.h"

static NSString *encode(id value) {
    NSData *json = [NSJSONSerialization dataWithJSONObject:value options:NSJSONWritingFragmentsAllowed | NSJSONWritingWithoutEscapingSlashes error:NULL];
    return json != nil ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"null";
}

NSURLRequest *request_for(NSString *address) {
    return [NSURLRequest requestWithURL:[NSURL URLWithString:address] ?: [NSURL URLWithString:@"about:blank"]];
}

void show_window(NSWindow *window) {
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

static NSString *system_word(NSString *word) { return [[NSBundle bundleForClass:[NSApplication class]] localizedStringForKey:word value:word table:nil]; }

@implementation PageDelegate
- (void)webView:(WKWebView *)view decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    (void)view;
    decide(is_web_address(action.request.URL) ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
}
- (void)webView:(WKWebView *)view runJavaScriptAlertPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))done {
    (void)frame;
    if (!view.window.isVisible) { done(); return; }
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = message;
    [alert beginSheetModalForWindow:view.window completionHandler:^(NSModalResponse answer) { (void)answer; done(); }];
}
- (void)webView:(WKWebView *)view runJavaScriptConfirmPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))done {
    (void)frame;
    if (!view.window.isVisible) { done(NO); return; }
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = message;
    [alert addButtonWithTitle:system_word(@"OK")];
    [alert addButtonWithTitle:system_word(@"Cancel")];
    [alert beginSheetModalForWindow:view.window completionHandler:^(NSModalResponse answer) { done(answer == NSAlertFirstButtonReturn); }];
}
- (void)webView:(WKWebView *)view runOpenPanelWithParameters:(WKOpenPanelParameters *)parameters initiatedByFrame:(WKFrameInfo *)frame
    completionHandler:(void (^)(NSArray<NSURL *> *))done {
    (void)frame;
    if (!view.window.isVisible) { done(nil); return; }
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.allowsMultipleSelection = parameters.allowsMultipleSelection;
    panel.canChooseDirectories = parameters.allowsDirectories;
    [panel beginSheetModalForWindow:view.window completionHandler:^(NSModalResponse answer) { done(answer == NSModalResponseOK ? panel.URLs : nil); }];
}
@end

// ---- Windows a sign-in opens for itself, as some identity providers do ----

static NSMutableArray<NSWindow *> *g_popups;

@interface Popup : PageDelegate
@end
@implementation Popup
- (void)webViewDidClose:(WKWebView *)view { [view.window close]; }
- (void)windowWillClose:(NSNotification *)note { [g_popups removeObject:note.object]; }
@end

static WKWebView *open_popup(WKWebViewConfiguration *with, WKWindowFeatures *features) {
    static Popup *delegate;
    if (delegate == nil) {
        delegate = [[Popup alloc] init];
        g_popups = [NSMutableArray array];
    }
    NSRect frame = NSMakeRect(0, 0, features.width != nil ? features.width.doubleValue : 600, features.height != nil ? features.height.doubleValue : 700);
    NSWindow *window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                                                     backing:NSBackingStoreBuffered defer:NO];
    WKWebView *view = [[WKWebView alloc] initWithFrame:frame configuration:with];
    window.releasedWhenClosed = NO;
    window.restorable = NO;
    window.delegate = delegate;
    window.contentView = view;
    view.UIDelegate = delegate;
    view.navigationDelegate = delegate;
    [window center];
    [g_popups addObject:window];
    show_window(window);
    return view;
}

void close_popups(void) { for (NSWindow *popup in g_popups.copy) [popup close]; }

// ---- The view ----

static NSString *const BINDING = @"bloodyBinding";

static NSString *binding_script(NSString *name) {
    return [NSString stringWithFormat:@"globalThis[%@] = (payload) => { window.webkit.messageHandlers.%@.postMessage({ name: %@, payload: String(payload) }); };",
                                      encode(name), BINDING, encode(name)];
}

static NSHTTPCookie *cookie_of(NSDictionary *from) {
    NSMutableDictionary<NSHTTPCookiePropertyKey, id> *with = [NSMutableDictionary dictionary];
    with[NSHTTPCookieName] = from[@"name"];
    with[NSHTTPCookieValue] = from[@"value"];
    with[NSHTTPCookiePath] = from[@"path"] ?: @"/";
    // A domain without a dot in front stays with that one host.
    with[NSHTTPCookieDomain] = from[@"domain"] ?: [NSURL URLWithString:from[@"url"] ?: @""].host;
    if ([from[@"secure"] boolValue]) with[NSHTTPCookieSecure] = @"TRUE";
    if ([from[@"httpOnly"] boolValue]) with[@"HttpOnly"] = @"TRUE";
    if ([from[@"sameSite"] isEqual:@"Lax"]) with[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
    if ([from[@"sameSite"] isEqual:@"Strict"]) with[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteStrict;
    double expires = from[@"expires"] != nil ? [from[@"expires"] doubleValue] : -1;
    if (expires >= 0) with[NSHTTPCookieExpires] = [NSDate dateWithTimeIntervalSince1970:expires];
    return [NSHTTPCookie cookieWithProperties:with];
}

static NSDictionary *cookie_as_json(NSHTTPCookie *c) {
    NSMutableDictionary *one = [@{
        @"name": c.name, @"value": c.value, @"domain": c.domain, @"path": c.path, @"secure": @(c.isSecure), @"httpOnly": @(c.isHTTPOnly),
        @"session": @(c.expiresDate == nil), @"expires": c.expiresDate != nil ? @(floor(c.expiresDate.timeIntervalSince1970)) : @-1,
    } mutableCopy];
    NSString *policy = c.sameSitePolicy.lowercaseString;
    if ([policy isEqualToString:@"lax"]) one[@"sameSite"] = @"Lax";
    if ([policy isEqualToString:@"strict"]) one[@"sameSite"] = @"Strict";
    return one;
}

@interface Tab ()
@property bool page_enabled;
// A page is on its way, and `URL` already names it.
@property bool on_the_way;
@property NSString *shown;
@property NSMutableArray<NSString *> *bindings;
@property NSMutableDictionary<NSNumber *, NSString *> *scripts;
@property NSInteger next_script;
@end

@implementation Tab
- (void)create:(NSString *)address in:(WKWebsiteDataStore *)store {
    self.bindings = [NSMutableArray array];
    self.scripts = [NSMutableDictionary dictionary];
    self.next_script = 1;
    self.shown = @"";
    self.view = [[WKWebView alloc] initWithFrame:self.window.contentView.bounds configuration:configuration_for(store)];
    self.view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.view.navigationDelegate = self;
    self.view.UIDelegate = self;
    [self.window.contentView addSubview:self.view];
    [self.view addObserver:self forKeyPath:@"URL" options:0 context:NULL];
    [self.view loadRequest:request_for(address)];
}

- (void)drop {
    if (self.view == nil) return;
    [self.view removeObserver:self forKeyPath:@"URL"];
    [self.view.configuration.userContentController removeAllScriptMessageHandlers];
    self.view.navigationDelegate = nil;
    self.view.UIDelegate = nil;
    [self.view stopLoading];
    [self.view removeFromSuperview];
    self.view = nil;
    self.page_enabled = false;
    self.on_the_way = false;
}

- (void)tell_source {
    NSString *address = self.view.URL.absoluteString ?: @"";
    if (self.on_the_way || address.length == 0 || [address isEqualToString:self.shown]) return;
    self.shown = address;
    push_event(&g_events, EV_SOURCE, self.index, 0, address, nil);
}

- (void)loaded {
    self.on_the_way = false;
    push_event(&g_events, EV_LOADED, self.index, 0, nil, nil);
}

// A page changes its own address without a navigation too.
- (void)observeValueForKeyPath:(NSString *)path ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    (void)path; (void)object; (void)change; (void)context;
    [self tell_source];
}
- (void)webView:(WKWebView *)view didStartProvisionalNavigation:(WKNavigation *)navigation { (void)view; (void)navigation; self.on_the_way = true; }
- (void)webView:(WKWebView *)view didCommitNavigation:(WKNavigation *)navigation {
    (void)navigation;
    self.on_the_way = false;
    [self tell_source];
    if (!self.page_enabled) return;
    NSDictionary *frame = @{ @"frame": @{ @"id": @"main", @"url": view.URL.absoluteString ?: @"" } };
    push_event(&g_events, EV_PROTOCOL, self.index, 0, @"Page.frameNavigated", encode(frame));
}
- (void)webView:(WKWebView *)view didFinishNavigation:(WKNavigation *)navigation {
    (void)navigation;
    // A sign-in may just have ended here, and the program may end soon.
    write_cookies(view.configuration.websiteDataStore, ^{});
    [self loaded];
}
- (void)webView:(WKWebView *)view didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error { (void)view; (void)navigation; (void)error; [self loaded]; }
- (void)webView:(WKWebView *)view didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    (void)view; (void)navigation;
    // Another navigation took its place, and tells its own end.
    if (![error.domain isEqualToString:NSURLErrorDomain] || error.code != NSURLErrorCancelled) [self loaded];
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)view { [view reload]; }
- (WKWebView *)webView:(WKWebView *)view createWebViewWithConfiguration:(WKWebViewConfiguration *)with forNavigationAction:(WKNavigationAction *)action
        windowFeatures:(WKWindowFeatures *)features {
    (void)view; (void)action;
    // A page that is hidden itself does not open one.
    return self.window.isVisible ? open_popup(with, features) : nil;
}
- (BOOL)windowShouldClose:(NSWindow *)window {
    [window orderOut:nil];
    tab_hidden(self.index);
    return NO;
}

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)controller;
    // A frame of another site must not speak for the page.
    if (!message.frameInfo.isMainFrame && ![message.frameInfo.securityOrigin.host isEqualToString:self.view.URL.host ?: @""]) return;
    if (![message.body isKindOfClass:[NSDictionary class]]) return;
    id name = message.body[@"name"], payload = message.body[@"payload"];
    if (![name isKindOfClass:[NSString class]] || ![payload isKindOfClass:[NSString class]] || ![self.bindings containsObject:name]) return;
    push_event(&g_events, EV_PROTOCOL, self.index, 0, @"Runtime.bindingCalled", encode(@{ @"name": name, @"payload": payload, @"executionContextId": @1 }));
}

// ---- The protocol ----

- (void)answer:(uint64_t)id with:(NSDictionary *)result { push_event(&g_events, EV_ANSWER, 1, id, encode(result), nil); }

- (void)refuse:(uint64_t)id code:(int)code said:(NSString *)reason {
    push_event(&g_events, EV_ANSWER, 0, id, encode(@{ @"code": @(code), @"message": reason }), reason);
}

- (void)install_scripts {
    WKUserContentController *controller = self.view.configuration.userContentController;
    [controller removeAllUserScripts];
    NSMutableArray<NSString *> *sources = [NSMutableArray array];
    for (NSString *name in self.bindings) [sources addObject:binding_script(name)];
    for (NSNumber *id in [self.scripts.allKeys sortedArrayUsingSelector:@selector(compare:)]) [sources addObject:self.scripts[id]];
    for (NSString *source in sources) {
        [controller addUserScript:[[WKUserScript alloc] initWithSource:source injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO]];
    }
}

- (void)thrown:(uint64_t)id said:(NSString *)said {
    NSDictionary *error = @{ @"type": @"object", @"subtype": @"error", @"description": said };
    [self answer:id with:@{ @"result": error, @"exceptionDetails": @{ @"text": @"Uncaught", @"exception": error } }];
}

// Statements instead of an expression: they run as a program of their own, and a promise is not waited for.
- (void)run_statements:(uint64_t)id source:(NSString *)source {
    [self.view evaluateJavaScript:source inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(NSObject *value, NSError *error) {
        NSString *said = error.userInfo[@"WKJavaScriptExceptionMessage"];
        if (said != nil) {
            [self thrown:id said:said];
        } else if (error != nil && error.code != WKErrorJavaScriptResultTypeIsUnsupported) {
            [self refuse:id code:-32000 said:error.localizedDescription];
        } else {
            NSMutableDictionary *result = [NSMutableDictionary dictionaryWithObject:@"object" forKey:@"type"];
            if (value != nil && [NSJSONSerialization isValidJSONObject:@[value]]) result[@"value"] = value;
            [self answer:id with:@{ @"result": result }];
        }
    }];
}

// The page makes the JSON of the answer itself, so numbers and texts arrive as it has them.
- (void)evaluate:(uint64_t)id params:(NSDictionary *)params {
    NSString *expression = [params[@"expression"] isKindOfClass:[NSString class]] ? params[@"expression"] : @"";
    bool waits = [params[@"awaitPromise"] isKindOfClass:[NSNumber class]] && [params[@"awaitPromise"] boolValue];
    // It becomes part of a function, where an expression has no semicolon behind it.
    NSMutableCharacterSet *tail = [NSMutableCharacterSet whitespaceAndNewlineCharacterSet];
    [tail addCharactersInString:@";"];
    NSUInteger end = expression.length;
    while (end > 0 && [tail characterIsMember:[expression characterAtIndex:end - 1]]) end--;
    NSString *answer =
        @" } catch (error) { const said = error instanceof Error ? `${error.name}: ${error.message}\\n${error.stack}` : String(error);"
         " const what = { type: 'object', subtype: 'error', description: said };"
         " return JSON.stringify({ result: what, exceptionDetails: { text: 'Uncaught', exception: what } }); }"
         " const result = { type: typeof value };"
         " if (value !== undefined && !(value && typeof value.then === 'function')) result.value = value;"
         " return JSON.stringify({ result });";
    NSString *body = [NSString stringWithFormat:@"let value; try { value = (%@\n);%@%@", [expression substringToIndex:end], waits ? @" value = await value;" : @"", answer];
    [self.view callAsyncJavaScript:body arguments:nil inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(NSObject *json, NSError *error) {
        if ([json isKindOfClass:[NSString class]]) {
            push_event(&g_events, EV_ANSWER, 1, id, (NSString *)json, nil);
            return;
        }
        NSString *said = error.userInfo[@"WKJavaScriptExceptionMessage"];
        if ([said hasPrefix:@"SyntaxError"] && self.view != nil) [self run_statements:id source:expression];
        else [self refuse:id code:-32000 said:said ?: error.localizedDescription ?: @"the page went away"];
    }];
}

- (void)give_cookies:(uint64_t)id {
    [self.view.configuration.websiteDataStore.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *all) {
        NSMutableArray *list = [NSMutableArray array];
        for (NSHTTPCookie *cookie in all) [list addObject:cookie_as_json(cookie)];
        [self answer:id with:@{ @"cookies": list }];
    }];
}

- (void)take_cookies:(uint64_t)id from:(NSArray *)list {
    WKHTTPCookieStore *store = self.view.configuration.websiteDataStore.httpCookieStore;
    NSMutableArray<NSHTTPCookie *> *cookies = [NSMutableArray array];
    for (NSDictionary *one in [list isKindOfClass:[NSArray class]] ? list : @[]) {
        NSHTTPCookie *cookie = [one isKindOfClass:[NSDictionary class]] ? cookie_of(one) : nil;
        if (cookie == nil) {
            [self refuse:id code:-32602 said:@"Invalid cookie fields"];
            return;
        }
        [cookies addObject:cookie];
    }
    dispatch_group_t all = dispatch_group_create();
    for (NSHTTPCookie *cookie in cookies) {
        dispatch_group_enter(all);
        if (cookie.expiresDate != nil && cookie.expiresDate.timeIntervalSinceNow <= 0) [store deleteCookie:cookie completionHandler:^{ dispatch_group_leave(all); }];
        else [store setCookie:cookie completionHandler:^{ dispatch_group_leave(all); }];
    }
    WKWebsiteDataStore *profile = self.view.configuration.websiteDataStore;
    dispatch_group_notify(all, dispatch_get_main_queue(), ^{ write_cookies(profile, ^{ [self answer:id with:@{}]; }); });
}

- (void)add_binding:(uint64_t)id name:(NSString *)name {
    if (![name isKindOfClass:[NSString class]] || name.length == 0) {
        [self refuse:id code:-32602 said:@"Invalid parameters"];
        return;
    }
    if (self.bindings.count == 0) [self.view.configuration.userContentController addScriptMessageHandler:self contentWorld:WKContentWorld.pageWorld name:BINDING];
    if (![self.bindings containsObject:name]) [self.bindings addObject:name];
    [self install_scripts];
    [self.view evaluateJavaScript:binding_script(name) completionHandler:^(NSObject *value, NSError *error) {
        (void)value;
        (void)error;
        [self answer:id with:@{}];
    }];
}

- (void)call:(uint64_t)id method:(NSString *)method params:(NSString *)text {
    if (self.view == nil) {
        [self refuse:id code:-32000 said:@"the view is closed"];
        return;
    }
    NSObject *parsed = [NSJSONSerialization JSONObjectWithData:[text dataUsingEncoding:NSUTF8StringEncoding] options:NSJSONReadingFragmentsAllowed error:NULL];
    NSDictionary *params = [parsed isKindOfClass:[NSDictionary class]] ? (NSDictionary *)parsed : @{};
    NSString *source = [params[@"source"] isKindOfClass:[NSString class]] ? params[@"source"] : @"";
    if ([method isEqualToString:@"Runtime.evaluate"]) {
        [self evaluate:id params:params];
    } else if ([method isEqualToString:@"Runtime.addBinding"]) {
        [self add_binding:id name:params[@"name"]];
    } else if ([method isEqualToString:@"Storage.getCookies"]) {
        [self give_cookies:id];
    } else if ([method isEqualToString:@"Storage.setCookies"]) {
        [self take_cookies:id from:params[@"cookies"]];
    } else if ([method isEqualToString:@"Page.addScriptToEvaluateOnNewDocument"]) {
        NSNumber *number = @(self.next_script++);
        self.scripts[number] = source;
        [self install_scripts];
        [self answer:id with:@{ @"identifier": number.stringValue }];
    } else if ([method isEqualToString:@"Page.removeScriptToEvaluateOnNewDocument"]) {
        [self.scripts removeObjectForKey:@([params[@"identifier"] integerValue])];
        [self install_scripts];
        [self answer:id with:@{}];
    } else if ([method isEqualToString:@"Page.navigate"]) {
        [self.view loadRequest:request_for([params[@"url"] isKindOfClass:[NSString class]] ? params[@"url"] : @"")];
        [self answer:id with:@{ @"frameId": @"main" }];
    } else if ([method isEqualToString:@"Page.reload"]) {
        if ([params[@"ignoreCache"] boolValue]) [self.view reloadFromOrigin]; else [self.view reload];
        [self answer:id with:@{}];
    } else if ([method isEqualToString:@"Page.enable"] || [method isEqualToString:@"Page.disable"]) {
        self.page_enabled = [method isEqualToString:@"Page.enable"];
        [self answer:id with:@{}];
    } else if ([method isEqualToString:@"Runtime.enable"] || [method isEqualToString:@"Runtime.disable"]) {
        [self answer:id with:@{}];
    } else {
        [self refuse:id code:-32601 said:[NSString stringWithFormat:@"'%@' wasn't found", method]];
    }
}
@end
