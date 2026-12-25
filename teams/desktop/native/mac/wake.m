// Wake events and message queues.
#include "rt.h"
#include <errno.h>
#include <time.h>

void rt_queue_push(rt_queue_t *queue, const uint32_t meta[3], const void *bytes, size_t len) {
    rt_message_t *message = malloc(sizeof(*message) + len);
    if (message == NULL) return;
    message->next = NULL;
    message->len = len;
    for (int i = 0; i < 3; i++) message->meta[i] = meta != NULL ? meta[i] : 0;
    if (len > 0) memcpy(message->bytes, bytes, len);
    pthread_mutex_lock(&queue->lock);
    if (queue->tail != NULL) queue->tail->next = message; else queue->head = message;
    queue->tail = message;
    pthread_mutex_unlock(&queue->lock);
}

int64_t rt_queue_take(rt_queue_t *queue, uint32_t meta[3], uint8_t *buf, size_t cap) {
    pthread_mutex_lock(&queue->lock);
    rt_message_t *message = queue->head;
    if (message == NULL) {
        pthread_mutex_unlock(&queue->lock);
        return -1;
    }
    int64_t len = (int64_t)message->len;
    bool fits = message->len <= cap;
    if (fits) {
        queue->head = message->next;
        if (queue->head == NULL) queue->tail = NULL;
        if (message->len > 0) memcpy(buf, message->bytes, message->len);
    }
    if (meta != NULL) memcpy(meta, message->meta, sizeof(message->meta));
    pthread_mutex_unlock(&queue->lock);
    if (fits) free(message);
    return len;
}

// ---- Wake events ----
// One flag per notification center: signals before the next wait collapse into one. Ids are never
// reused, so a late signal for a closed center does nothing.

typedef struct wake_event {
    struct wake_event *next;
    uint64_t id;
    bool set;
} wake_event_t;

static pthread_mutex_t g_wake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake_changed = PTHREAD_COND_INITIALIZER;
static wake_event_t *g_wakes;
static uint64_t g_next_wake = 1;

static wake_event_t *find_wake(uint64_t id) {
    wake_event_t *wake = g_wakes;
    while (wake != NULL && wake->id != id) wake = wake->next;
    return wake;
}

uint64_t rt_desktop_wake_new(void) {
    wake_event_t *wake = calloc(1, sizeof(*wake));
    if (wake == NULL) return 0;
    pthread_mutex_lock(&g_wake_lock);
    uint64_t id = wake->id = g_next_wake++;
    wake->next = g_wakes;
    g_wakes = wake;
    pthread_mutex_unlock(&g_wake_lock);
    return id;
}

void rt_desktop_wake_signal(uint64_t id) {
    pthread_mutex_lock(&g_wake_lock);
    wake_event_t *wake = find_wake(id);
    if (wake != NULL) {
        wake->set = true;
        pthread_cond_broadcast(&g_wake_changed);
    }
    pthread_mutex_unlock(&g_wake_lock);
}

// 1 when woken, 0 when the time ran out.
int32_t rt_desktop_wake_wait(uint64_t id, uint32_t timeout_ms) {
    uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)timeout_ms * 1000000u;
    int32_t woken = 0;
    pthread_mutex_lock(&g_wake_lock);
    for (;;) {
        // Looked up again after each wait: the center may be closed meanwhile.
        wake_event_t *wake = find_wake(id);
        if (wake != NULL && wake->set) {
            wake->set = false;
            woken = 1;
            break;
        }
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now >= until) break;
        struct timespec left = { .tv_sec = (time_t)((until - now) / 1000000000u), .tv_nsec = (long)((until - now) % 1000000000u) };
        pthread_cond_timedwait_relative_np(&g_wake_changed, &g_wake_lock, &left);
    }
    pthread_mutex_unlock(&g_wake_lock);
    return woken;
}

void rt_desktop_wake_close(uint64_t id) {
    pthread_mutex_lock(&g_wake_lock);
    for (wake_event_t **slot = &g_wakes; *slot != NULL; slot = &(*slot)->next) {
        if ((*slot)->id == id) {
            wake_event_t *wake = *slot;
            *slot = wake->next;
            free(wake);
            break;
        }
    }
    pthread_mutex_unlock(&g_wake_lock);
}
