// Wake events, message queues and text helpers.
#include "rt.h"

wchar_t *rt_wide(const uint8_t *text, size_t len) {
    if (len > INT_MAX / 4) return NULL;
    int need = len == 0 ? 0 : MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, NULL, 0);
    if (len != 0 && need <= 0) return NULL;
    wchar_t *wide = calloc((size_t)need + 1, sizeof(wchar_t));
    if (wide != NULL && need > 0) {
        MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, wide, need);
    }
    return wide;
}

uint8_t *rt_utf8(const wchar_t *text, size_t *out_len) {
    *out_len = 0;
    int need = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    uint8_t *bytes = malloc((size_t)need);
    if (bytes == NULL) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, text, -1, (char *)bytes, need, NULL, NULL);
    *out_len = (size_t)need - 1;
    return bytes;
}

void rt_queue_push(rt_queue_t *queue, const uint32_t meta[3], const uint8_t *bytes, size_t len) {
    rt_message_t *message = malloc(sizeof(*message) + len);
    if (message == NULL) return;
    message->next = NULL;
    message->len = len;
    for (int i = 0; i < 3; i++) message->meta[i] = meta != NULL ? meta[i] : 0;
    if (len > 0) memcpy(message->bytes, bytes, len);
    AcquireSRWLockExclusive(&queue->lock);
    if (queue->tail != NULL) queue->tail->next = message; else queue->head = message;
    queue->tail = message;
    queue->count++;
    ReleaseSRWLockExclusive(&queue->lock);
}

int64_t rt_queue_take(rt_queue_t *queue, uint32_t meta[3], uint8_t *buf, size_t cap) {
    AcquireSRWLockExclusive(&queue->lock);
    rt_message_t *message = queue->head;
    if (message == NULL) {
        ReleaseSRWLockExclusive(&queue->lock);
        return -1;
    }
    int64_t len = (int64_t)message->len;
    bool fits = message->len <= cap;
    if (fits) {
        queue->head = message->next;
        if (queue->head == NULL) queue->tail = NULL;
        queue->count--;
    }
    if (meta != NULL) memcpy(meta, message->meta, sizeof(message->meta));
    if (fits && message->len > 0) memcpy(buf, message->bytes, message->len);
    ReleaseSRWLockExclusive(&queue->lock);
    if (fits) free(message);
    return len;
}

// ---- Wake events ----
// An auto-reset event per notification center: signals before the next wait collapse into one.
// Ids are never reused, so a late signal for a closed center does nothing.

typedef struct wake_event {
    struct wake_event *next;
    uint64_t id;
    HANDLE event;
} wake_event_t;

static SRWLOCK g_wake_lock = SRWLOCK_INIT;
static wake_event_t *g_wakes;
static uint64_t g_next_wake = 1;

uint64_t rt_desktop_wake_new(void) {
    wake_event_t *wake = calloc(1, sizeof(*wake));
    if (wake == NULL) return 0;
    wake->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (wake->event == NULL) {
        free(wake);
        return 0;
    }
    AcquireSRWLockExclusive(&g_wake_lock);
    wake->id = g_next_wake++;
    wake->next = g_wakes;
    g_wakes = wake;
    uint64_t id = wake->id;
    ReleaseSRWLockExclusive(&g_wake_lock);
    return id;
}

void rt_desktop_wake_signal(uint64_t id) {
    AcquireSRWLockShared(&g_wake_lock);
    for (wake_event_t *wake = g_wakes; wake != NULL; wake = wake->next) {
        if (wake->id == id) SetEvent(wake->event);
    }
    ReleaseSRWLockShared(&g_wake_lock);
}

// 1 when woken, 0 when the time ran out.
int32_t rt_desktop_wake_wait(uint64_t id, uint32_t timeout_ms) {
    HANDLE event = NULL;
    AcquireSRWLockShared(&g_wake_lock);
    for (wake_event_t *wake = g_wakes; wake != NULL; wake = wake->next) {
        if (wake->id == id) {
            // An own handle, so closing the center does not pull it away from a waiting thread.
            DuplicateHandle(GetCurrentProcess(), wake->event, GetCurrentProcess(), &event, 0, FALSE,
                            DUPLICATE_SAME_ACCESS);
        }
    }
    ReleaseSRWLockShared(&g_wake_lock);
    if (event == NULL) {
        Sleep(timeout_ms);
        return 0;
    }
    DWORD result = WaitForSingleObject(event, timeout_ms);
    CloseHandle(event);
    return result == WAIT_OBJECT_0 ? 1 : 0;
}

void rt_desktop_wake_close(uint64_t id) {
    AcquireSRWLockExclusive(&g_wake_lock);
    for (wake_event_t **slot = &g_wakes; *slot != NULL; slot = &(*slot)->next) {
        if ((*slot)->id == id) {
            wake_event_t *wake = *slot;
            *slot = wake->next;
            CloseHandle(wake->event);
            free(wake);
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_wake_lock);
}

static BOOL CALLBACK start_com(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)parameter;
    (void)context;
    CO_MTA_USAGE_COOKIE cookie;
    CoIncrementMTAUsage(&cookie);
    return TRUE;
}

void rt_com(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, start_com, NULL, NULL);
}
