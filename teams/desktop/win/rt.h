// Shared by the Windows shims of `teams.desktop`.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <objbase.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// NUL-terminated UTF-16 copy of UTF-8 text, or NULL. The caller frees it.
wchar_t *rt_wide(const uint8_t *text, size_t len);
// UTF-8 bytes of NUL-terminated UTF-16 text, or NULL. The caller frees them.
uint8_t *rt_utf8(const wchar_t *text, size_t *out_len);

// A queue of byte messages. `take` returns the size of the first message, or -1 when there is
// none, and removes it only when it fits into `buf`.
typedef struct rt_message {
    struct rt_message *next;
    uint32_t meta[3];
    size_t len;
    uint8_t bytes[];
} rt_message_t;
typedef struct {
    SRWLOCK lock;
    rt_message_t *head, *tail;
    size_t count;
} rt_queue_t;
#define RT_QUEUE_INIT { SRWLOCK_INIT, NULL, NULL, 0 }
void rt_queue_push(rt_queue_t *queue, const uint32_t meta[3], const uint8_t *bytes, size_t len);
int64_t rt_queue_take(rt_queue_t *queue, uint32_t meta[3], uint8_t *buf, size_t cap);

void rt_desktop_wake_signal(uint64_t id);

// BGRA, top-down, `size` square. The caller destroys the icon.
HICON rt_icon_from_bgra(const uint8_t *pixels, uint32_t size);

// Keeps a multithreaded COM apartment alive for the process, so threads that never set up COM
// themselves can use it. A thread with its own apartment keeps that one.
void rt_com(void);
