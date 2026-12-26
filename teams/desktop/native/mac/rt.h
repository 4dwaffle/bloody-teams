// Shared by the macOS shims of `teams.desktop`. The contract of each function is that of the Windows shim in `win/`.
//
// Windows are named by the number the window server gives them (CGWindowID), which is what `ui` hands out as the native
// window and what a shared window of another program has too. Places are in points from the top left of the first screen;
// a point is the unit of the whole desktop here, so every scale is 1 (96 dpi).
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// A queue of byte messages. `take` returns the size of the first message, or -1 when there is
// none, and removes it only when it fits into `buf`.
typedef struct rt_message {
    struct rt_message *next;
    uint32_t meta[3];
    size_t len;
    uint8_t bytes[];
} rt_message_t;
typedef struct {
    pthread_mutex_t lock;
    rt_message_t *head, *tail;
} rt_queue_t;
#define RT_QUEUE_INIT { PTHREAD_MUTEX_INITIALIZER, NULL, NULL }
void rt_queue_push(rt_queue_t *queue, const uint32_t meta[3], const void *bytes, size_t len);
int64_t rt_queue_take(rt_queue_t *queue, uint32_t meta[3], uint8_t *buf, size_t cap);

void rt_desktop_wake_signal(uint64_t id);

#ifdef __OBJC__
#import <Foundation/Foundation.h>

static inline NSString *rt_text(const uint8_t *text, size_t len) {
    return [[NSString alloc] initWithBytes:len > 0 ? text : (const uint8_t *)"" length:len encoding:NSUTF8StringEncoding];
}

// Copies text into a buffer of the caller and gives its whole length.
static inline int64_t rt_give(NSString *text, uint8_t *buf, size_t cap) {
    const char *bytes = text.UTF8String;
    size_t len = bytes != NULL ? strlen(bytes) : 0;
    if (len > 0 && len <= cap) memcpy(buf, bytes, len);
    return (int64_t)len;
}

// AppKit belongs to the main thread. From another one the work is queued, and nobody waits for it.
static inline void rt_on_main(dispatch_block_t work) {
    if ([NSThread isMainThread]) {
        @autoreleasepool { work(); }
    } else {
        dispatch_async(dispatch_get_main_queue(), work);
    }
}
#endif
