// Shared by the Linux shims of `teams.desktop`. The contracts are those of `win/`.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <gio/gio.h>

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
void rt_queue_push(rt_queue_t *queue, const uint32_t meta[3], const uint8_t *bytes, size_t len);
int64_t rt_queue_take(rt_queue_t *queue, uint32_t meta[3], uint8_t *buf, size_t cap);

// Copies `text` when it fits and answers its length.
int64_t rt_give(const char *text, uint8_t *buf, size_t cap);

void rt_desktop_wake_signal(uint64_t id);

// The session bus, or NULL without one. The connection lives as long as the program.
GDBusConnection *rt_bus(void);
// Runs `work` on the thread that serves the tray and the notifications, and waits for it.
void rt_on_bus_thread(void (*work)(void *), void *arg);

// The windows of the `ui` package, when the program has one (vendor/ui/linux/window_linux.h).
#define RT_WEAK __attribute__((weak))
RT_WEAK void blood_linux_activation_token(const char *token);
RT_WEAK uint64_t blood_linux_front_window(void);
RT_WEAK uint64_t blood_linux_window_place(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h);
RT_WEAK uint64_t blood_linux_window_rect(uint64_t host, int32_t out[4]);
RT_WEAK uint64_t blood_linux_window_screen(uint64_t host, int32_t out[5]);
RT_WEAK uint64_t blood_linux_window_pointer_over(uint64_t host);
RT_WEAK uint64_t blood_linux_window_show(uint64_t host, uint64_t visible);
RT_WEAK uint64_t blood_linux_window_keyboard(uint64_t host, uint64_t on);
RT_WEAK uint64_t blood_linux_window_click_through(uint64_t host);
RT_WEAK uint64_t blood_linux_window_icon(uint64_t host, const uint8_t *bgra, uint32_t size);
RT_WEAK uint64_t blood_linux_own_windows(char *out, uint64_t cap);
RT_WEAK uint64_t blood_ui_window_state(uint64_t host);
RT_WEAK uint64_t blood_ui_window_op(uint64_t host, uint64_t op);

// Hands on what the desktop gives with a click, so that the next window of ours may come to the front.
void rt_activation_token(const char *token);
