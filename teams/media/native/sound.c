// Sound for a call outside WebRTC: our own microphone stream, the sound of the computer, an endpoint that is only held
// open, and a watch for devices that come and go. The devices themselves are in a file for each system:
// `sound_wasapi.c`, `mac/sound_coreaudio.m`, `linux/sound_pulse.c`.
//
// Every stream has a thread of its own that fills a ring; the reader polls the ring. A thread that
// hangs in a driver never holds its owner up: closing marks it and leaves, the thread frees the
// stream when the system lets it go.
#include "sound.h"

#include <stdio.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define STOP_WAIT_MS 2000

// Streams that were told to stop and still run. A new one waits for them, because many drivers
// refuse a second open.
static int32_t g_stopping;
static int32_t g_running;

// ---- a stream ----

static void stream_unref(stream *s) {
    if (pf_down(&s->refs)) return;
    pf_event_free(&s->ready);
    pf_lock_free(&s->lock);
    free(s->ring);
    free(s);
}

int stream_ring(stream *s) {
    s->size = (size_t)s->info.sample_rate * s->info.channels * (s->info.is_float ? 4 : 2);
    s->ring = s->size ? malloc(s->size) : NULL;
    return s->ring != NULL;
}

void stream_push(stream *s, const uint8_t *data, size_t bytes) {
    pf_enter(&s->lock);
    if (bytes > s->size) { // only the newest second counts
        data += bytes - s->size;
        bytes = s->size;
    }
    if (s->used + bytes > s->size) {
        size_t over = s->used + bytes - s->size;
        s->start = (s->start + over) % s->size;
        s->used -= over;
    }
    size_t at = (s->start + s->used) % s->size, first = pf_min(bytes, s->size - at);
    memcpy(s->ring + at, data, first);
    memcpy(s->ring, data + first, bytes - first);
    s->used += bytes;
    pf_leave(&s->lock);
}

void stream_silence(stream *s, size_t bytes) {
    static const uint8_t zero[4096];
    for (; bytes; bytes -= pf_min(bytes, sizeof zero)) stream_push(s, zero, pf_min(bytes, sizeof zero));
}

static void wait_for_stopping(void) {
    for (int waited = 0; pf_get(&g_stopping) > 0 && waited < STOP_WAIT_MS; waited += 5) pf_sleep_ms(5);
}

static void run_synthetic(stream *s) {
    uint16_t next = 0;
    while (!pf_get(&s->stop)) {
        int16_t frame[480];
        for (int i = 0; i < 480; i++) frame[i] = (int16_t)next++;
        stream_push(s, (const uint8_t *)frame, sizeof frame);
        pf_sleep_ms(5);
    }
}

static void stream_thread(void *argument) {
    stream *s = argument;
    wait_for_stopping();
    sound_thread_begins();
    if (s->kind == KIND_HANGING) {
        pf_event_set(&s->ready);
        while (!pf_get(&s->stop)) pf_sleep_ms(5);
        pf_sleep_ms(1800); // less than STOP_WAIT_MS
    } else if (s->kind == KIND_SYNTHETIC) {
        s->info = (sound_info){SAMPLE_RATE, 1, 0, 0};
        const int made = stream_ring(s);
        s->status = made ? STATUS_OK : STATUS_FAILED;
        snprintf(s->detail, DETAIL_BYTES, "Test microphone");
        pf_event_set(&s->ready);
        if (made) run_synthetic(s);
    } else {
        sound_device *device = NULL;
        s->status = sound_start(s, &device);
        pf_event_set(&s->ready);
        while (device && !pf_get(&s->stop) && sound_pump(s, device)) {}
        if (device) sound_stop(device);
    }
    sound_thread_ends();
    // The owner counts it as stopping when it closes; a stream that ends by itself waits for that.
    while (!pf_get(&s->stop)) pf_sleep_ms(20);
    pf_down(&g_stopping);
    pf_down(&g_running);
    stream_unref(s);
}

static void stream_stop(stream *s) {
    pf_up(&g_stopping);
    pf_set(&s->stop, 1);
    stream_unref(s);
}

static uint32_t own_process(void) {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}

// Waits until the device is open or failed to open. `detail` is the reason, or the name of the
// device and one line per effect of the system.
int32_t rt_media_sound_open(int32_t kind, uint32_t process_id, const uint8_t *id, uint64_t id_len, const uint8_t *policy, uint64_t policy_len, sound_info *info, uint64_t *handle, uint8_t *detail,
                            uint64_t detail_room, uint64_t *detail_len) {
    *handle = 0;
    *detail_len = 0;
    stream *s = calloc(1, sizeof *s);
    if (!s) return STATUS_FAILED;
    s->refs = 2;
    s->kind = kind;
    s->process_id = process_id ? process_id : own_process();
    pf_text(id, id_len, s->id, sizeof s->id);
    pf_text(policy, policy_len, s->policy, sizeof s->policy);
    pf_event_init(&s->ready);
    pf_lock_init(&s->lock);
    pf_up(&g_running);
    if (!pf_thread(stream_thread, s)) {
        pf_down(&g_running);
        s->refs = 1;
        stream_unref(s);
        return STATUS_FAILED;
    }
    pf_event_wait(&s->ready, PF_FOREVER);
    int status = s->status;
    *detail_len = pf_min(strnlen(s->detail, DETAIL_BYTES), detail_room);
    memcpy(detail, s->detail, (size_t)*detail_len);
    *info = s->info;
    if (status) stream_stop(s); else *handle = (uint64_t)(uintptr_t)s;
    return status;
}

// Takes what is there, whole frames only, and gives the count of samples.
static uint64_t take(stream *s, uint8_t *out, uint64_t samples, size_t width) {
    if (!s || !s->ring) return 0;
    pf_enter(&s->lock);
    size_t whole = s->info.channels * width;
    size_t bytes = pf_min((size_t)samples * width, s->used) / whole * whole;
    size_t first = pf_min(bytes, s->size - s->start);
    memcpy(out, s->ring + s->start, first);
    memcpy(out + first, s->ring, bytes - first);
    s->start = (s->start + bytes) % s->size;
    s->used -= bytes;
    pf_leave(&s->lock);
    return bytes / width;
}
uint64_t rt_media_sound_read_i16(uint64_t handle, int16_t *out, uint64_t samples) { return take((stream *)(uintptr_t)handle, (uint8_t *)out, samples, 2); }
uint64_t rt_media_sound_read_f32(uint64_t handle, float *out, uint64_t samples) { return take((stream *)(uintptr_t)handle, (uint8_t *)out, samples, 4); }

// Never waits for the driver.
void rt_media_sound_close(uint64_t handle) {
    if (handle) stream_stop((stream *)(uintptr_t)handle);
}
// Streams whose thread has not ended, for tests.
int32_t rt_media_sound_running(void) { return pf_get(&g_running); }

// ---- an endpoint held open ----
//
// WebRTC opens the microphone on the thread that also applies SDP, and a USB headset can take
// seconds. While this stream is held the system has the endpoint set up already. It is never
// started: it captures nothing.

typedef struct {
    int32_t refs;
    int32_t running;
    int kind; // 0 the device, 1 opens for a test after `delay`, 2 fails for a test
    uint32_t delay;
    char id[SOUND_ID];
    pf_event answered, released;
    int status;
    uint64_t took_ns;
    char detail[DETAIL_BYTES];
} held;

static int32_t g_held_open;

static void held_unref(held *h) {
    if (pf_down(&h->refs)) return;
    pf_event_free(&h->answered);
    pf_event_free(&h->released);
    free(h);
}

static void held_thread(void *argument) {
    held *h = argument;
    if (!pf_event_wait(&h->released, 0)) {
        sound_thread_begins();
        const uint64_t from = pf_now_ns();
        sound_device *device = NULL;
        if (h->kind) {
            pf_sleep_ms(h->delay);
            h->status = h->kind == 1 ? STATUS_OK : STATUS_FAILED;
            if (h->status) snprintf(h->detail, DETAIL_BYTES, "access denied");
        } else {
            h->status = sound_hold(h->id, &device, h->detail);
            if (h->status == STATUS_FAILED) {
                // A Bluetooth headset that switches its profile can refuse the first open.
                pf_sleep_ms(150);
                h->status = sound_hold(h->id, &device, h->detail);
            }
        }
        h->took_ns = pf_now_ns() - from;
        if (h->status == STATUS_OK) pf_up(&g_held_open);
        pf_event_set(&h->answered);
        if (h->status == STATUS_OK) {
            pf_event_wait(&h->released, PF_FOREVER);
            if (device) sound_let_go(device);
            pf_down(&g_held_open);
        }
        sound_thread_ends();
    }
    pf_set(&h->running, 0);
    held_unref(h);
}

uint64_t rt_media_hold_open(int32_t kind, uint32_t delay_ms, const uint8_t *id, uint64_t id_len) {
    held *h = calloc(1, sizeof *h);
    if (!h) return 0;
    h->refs = 2;
    h->running = 1;
    h->kind = kind;
    h->delay = delay_ms;
    pf_text(id, id_len, h->id, sizeof h->id);
    pf_event_init(&h->answered);
    pf_event_init(&h->released);
    if (!pf_thread(held_thread, h)) {
        h->running = 0;
        h->status = STATUS_FAILED;
        h->refs = 1;
        snprintf(h->detail, DETAIL_BYTES, "microphone thread ended");
        pf_event_set(&h->answered);
    }
    return (uint64_t)(uintptr_t)h;
}
// -1 while the open still runs.
int32_t rt_media_hold_answer(uint64_t handle, uint32_t wait_ms, uint64_t *took_ns, uint8_t *detail, uint64_t room, uint64_t *detail_len) {
    held *h = (held *)(uintptr_t)handle;
    *detail_len = 0;
    if (!h) return STATUS_FAILED;
    if (!pf_event_wait(&h->answered, wait_ms)) return -1;
    *took_ns = h->took_ns;
    *detail_len = pf_min(strnlen(h->detail, DETAIL_BYTES), room);
    memcpy(detail, h->detail, (size_t)*detail_len);
    return h->status;
}
// Lets the endpoint go without waiting. The handle stays valid until `free`, so its thread can
// still be asked after.
void rt_media_hold_release(uint64_t handle) {
    held *h = (held *)(uintptr_t)handle;
    if (h) pf_event_set(&h->released);
}
int32_t rt_media_hold_running(uint64_t handle) {
    held *h = (held *)(uintptr_t)handle;
    return h ? pf_get(&h->running) : 0;
}
void rt_media_hold_free(uint64_t handle) {
    held *h = (held *)(uintptr_t)handle;
    if (!h) return;
    pf_event_set(&h->released);
    held_unref(h);
}
int32_t rt_media_hold_count(void) { return pf_get(&g_held_open); }

// ---- default devices ----

uint64_t rt_media_default_endpoint(int32_t render, uint8_t *out, uint64_t room) { return sound_default(render != 0, (char *)out, (size_t)room); }

// ---- watching ----

#define WATCH_QUEUE 64
#define WATCH_ID 800

struct watcher {
    int32_t refs;
    sound_watch *source;
    pf_lock lock;
    pf_cond filled;
    char ids[WATCH_QUEUE][WATCH_ID];
    unsigned first, used;
};

void watch_ref(watcher *w) { pf_up(&w->refs); }
void watch_unref(watcher *w) {
    if (pf_down(&w->refs)) return;
    pf_cond_free(&w->filled);
    pf_lock_free(&w->lock);
    free(w);
}
void watch_push(watcher *w, const char *id) {
    pf_enter(&w->lock);
    // A full queue already says that everything has to be read again.
    if (w->used < WATCH_QUEUE) snprintf(w->ids[(w->first + w->used++) % WATCH_QUEUE], WATCH_ID, "%s", id);
    pf_wake(&w->filled);
    pf_leave(&w->lock);
}

uint64_t rt_media_devices_watch(void) {
    watcher *w = calloc(1, sizeof *w);
    if (!w) return 0;
    w->refs = 1;
    pf_lock_init(&w->lock);
    pf_cond_init(&w->filled);
    w->source = sound_watch_start(w);
    if (w->source) return (uint64_t)(uintptr_t)w;
    watch_unref(w);
    return 0;
}
// -1 when nothing happened in time, else the length of the endpoint id: 0 for a new default.
int64_t rt_media_devices_next(uint64_t handle, uint32_t wait_ms, uint8_t *out, uint64_t room) {
    watcher *w = (watcher *)(uintptr_t)handle;
    if (!w) return -1;
    int64_t len = -1;
    pf_enter(&w->lock);
    if (!w->used) pf_cond_wait(&w->filled, &w->lock, wait_ms);
    if (w->used) {
        const char *id = w->ids[w->first];
        len = (int64_t)strlen(id);
        // A cut id would name another device; without one everything is read again.
        if ((uint64_t)len > room) len = 0;
        memcpy(out, id, (size_t)len);
        w->first = (w->first + 1) % WATCH_QUEUE;
        w->used--;
    }
    pf_leave(&w->lock);
    return len;
}
void rt_media_devices_unwatch(uint64_t handle) {
    watcher *w = (watcher *)(uintptr_t)handle;
    if (!w) return;
    sound_watch_stop(w->source);
    watch_unref(w);
}
// Puts an event into the queue as the system would, for tests.
void rt_media_devices_test_event(uint64_t handle, const uint8_t *id, uint64_t id_len) {
    char text[WATCH_ID];
    pf_text(id, id_len, text, sizeof text);
    if (handle) watch_push((watcher *)(uintptr_t)handle, text);
}
