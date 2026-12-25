// What the sign-in host (`host.m`) and the embedded views (`embed.m`) share on macOS.
#pragma once
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

// ---- events for Blood ----

enum {
    EV_READY = 1, EV_FAILED, EV_SOURCE, EV_LOADED, EV_PROCESS_GONE, EV_ANSWER, EV_PROTOCOL, EV_DIALOG_MESSAGE, EV_DIALOG_CLOSED, EV_NEW_WINDOW,
};

typedef struct Event Event;
typedef struct {
    pthread_mutex_t lock;
    Event *first, *last;
} EventQueue;
#define EVENT_QUEUE_INIT { PTHREAD_MUTEX_INITIALIZER, NULL, NULL }

void push_event(EventQueue *queue, uint32_t kind, uint64_t target, uint64_t number, NSString *a, NSString *b);
// Fills { kind, target, number, bytes of a, bytes of b, token }. The token goes to `rt_webview_take`.
int32_t pop_event(EventQueue *queue, uint64_t *info, size_t len);

// ---- WebKit ----

static inline NSString *text_of(const uint8_t *text, size_t len) {
    return [[NSString alloc] initWithBytes:len > 0 ? text : (const uint8_t *)"" length:len encoding:NSUTF8StringEncoding] ?: @"";
}

// Lets the main thread work off what waits, when it is the caller.
void turn_main_loop(double seconds);

// The cookies and storage that belong to a profile folder, once `open_store` was there. Main thread only.
WKWebsiteDataStore *store_of(NSString *folder);
// Removes what is left of profiles that are gone, then gives `done` the store of this one.
void open_store(NSString *folder, void (^done)(WKWebsiteDataStore *store));
// Writes the cookies now, so they are there when the program ends at once.
void write_cookies(WKWebsiteDataStore *store, void (^done)(void));
WKWebViewConfiguration *configuration_for(WKWebsiteDataStore *store);
NSColor *color_of(uint32_t rgb);
void set_page_background(WKWebView *view, uint32_t rgb);
// Whether a page may go there. Everything else would be a program of the computer, such as Teams itself.
bool is_web_address(NSURL *url);
