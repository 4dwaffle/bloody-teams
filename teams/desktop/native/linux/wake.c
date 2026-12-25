// Wake events, message queues and the thread of the session bus.
#define _GNU_SOURCE
#include "rt.h"
#include <errno.h>
#include <time.h>

void rt_queue_push(rt_queue_t *queue, const uint32_t meta[3], const uint8_t *bytes, size_t len) {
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
    }
    if (meta != NULL) memcpy(meta, message->meta, sizeof(message->meta));
    if (fits && message->len > 0) memcpy(buf, message->bytes, message->len);
    pthread_mutex_unlock(&queue->lock);
    if (fits) free(message);
    return len;
}

int64_t rt_give(const char *text, uint8_t *buf, size_t cap) {
    size_t len = strlen(text);
    if (len > 0 && len <= cap) memcpy(buf, text, len);
    return (int64_t)len;
}

void rt_activation_token(const char *token) {
    if (blood_linux_activation_token != NULL && token != NULL && token[0] != 0) blood_linux_activation_token(token);
}

// ---- Wake events ----
// Signals before the next wait collapse into one. Ids are never reused, so a late signal for a
// closed center does nothing.

typedef struct wake_event {
    struct wake_event *next;
    uint64_t id;
    bool set;
} wake_event_t;

static pthread_mutex_t g_wake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake_cond;
static pthread_once_t g_wake_once = PTHREAD_ONCE_INIT;
static wake_event_t *g_wakes;
static uint64_t g_next_wake = 1;

static void start_wakes(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_wake_cond, &attr);
    pthread_condattr_destroy(&attr);
}

static wake_event_t *find_wake(uint64_t id) {
    wake_event_t *wake = g_wakes;
    while (wake != NULL && wake->id != id) wake = wake->next;
    return wake;
}

uint64_t rt_desktop_wake_new(void) {
    pthread_once(&g_wake_once, start_wakes);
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
    pthread_once(&g_wake_once, start_wakes);
    pthread_mutex_lock(&g_wake_lock);
    wake_event_t *wake = find_wake(id);
    if (wake != NULL) {
        wake->set = true;
        pthread_cond_broadcast(&g_wake_cond);
    }
    pthread_mutex_unlock(&g_wake_lock);
}

// 1 when woken, 0 when the time ran out.
int32_t rt_desktop_wake_wait(uint64_t id, uint32_t timeout_ms) {
    pthread_once(&g_wake_once, start_wakes);
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    int32_t woken = 0;
    pthread_mutex_lock(&g_wake_lock);
    for (;;) {
        wake_event_t *wake = find_wake(id);
        if (wake != NULL && wake->set) {
            wake->set = false;
            woken = 1;
            break;
        }
        if (pthread_cond_timedwait(&g_wake_cond, &g_wake_lock, &until) == ETIMEDOUT) break;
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

// ---- The session bus ----

static GMainContext *g_context;

static gpointer bus_thread(gpointer unused) {
    (void)unused;
    // Signals and calls that are set up on this thread arrive on it.
    g_main_context_push_thread_default(g_context);
    for (;;) g_main_context_iteration(g_context, TRUE);
    return NULL;
}

static void start_bus_thread(void) {
    g_context = g_main_context_new();
    g_thread_unref(g_thread_new("desktop-bus", bus_thread, NULL));
}

typedef struct {
    void (*work)(void *);
    void *arg;
    bool done;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} bus_work_t;

static gboolean run_work(gpointer data) {
    bus_work_t *job = data;
    job->work(job->arg);
    pthread_mutex_lock(&job->lock);
    job->done = true;
    pthread_cond_signal(&job->cond);
    pthread_mutex_unlock(&job->lock);
    return G_SOURCE_REMOVE;
}

void rt_on_bus_thread(void (*work)(void *), void *arg) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_bus_thread);
    bus_work_t job = { .work = work, .arg = arg, .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    GSource *source = g_idle_source_new();
    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_callback(source, run_work, &job, NULL);
    g_source_attach(source, g_context);
    g_source_unref(source);
    pthread_mutex_lock(&job.lock);
    while (!job.done) pthread_cond_wait(&job.cond, &job.lock);
    pthread_mutex_unlock(&job.lock);
}

GDBusConnection *rt_bus(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static GDBusConnection *bus;
    pthread_mutex_lock(&lock);
    if (bus == NULL) {
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        // The program goes on without a session bus.
        if (bus != NULL) g_dbus_connection_set_exit_on_close(bus, FALSE);
    }
    pthread_mutex_unlock(&lock);
    return bus;
}
