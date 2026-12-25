// One view of the sign-in host.
#pragma once
#include "common.h"

extern EventQueue g_events;

// What every page of the host may do.
@interface PageDelegate : NSObject <WKNavigationDelegate, WKUIDelegate, NSWindowDelegate>
@end

@interface Tab : PageDelegate <WKScriptMessageHandler>
@property NSUInteger index;
@property NSWindow *window;
@property WKWebView *view; // nil while the views are closed
- (void)create:(NSString *)address in:(WKWebsiteDataStore *)store;
- (void)drop;
// Carries out a method of the DevTools protocol and answers with EV_ANSWER.
- (void)call:(uint64_t)id method:(NSString *)method params:(NSString *)text;
@end

NSURLRequest *request_for(NSString *address);
void show_window(NSWindow *window);
void close_popups(void);
// The user closed the window of a view.
void tab_hidden(NSUInteger index);
