// Cameras: the newest frame, the claims, the threads and the list. The driver calls are in a file of their own for each
// system: `camera_mf.c` and `camera_dshow.c`, `mac/camera_av.m`, `linux/camera_v4l2.c`.
//
// A camera has a thread of its own that does every driver call. It lists its formats, waits for
// the order to try them in, and then keeps the newest frame in a slot. Nobody else ever waits for
// a driver: every other call here has a limit, and closing a camera that hangs leaves its thread
// behind, which gives the camera free when the driver returns.
#include "camera.h"

#include <stdio.h>

#define STATUS_WAITING (-1)

#define BUSY_WAIT_MS 2000
#define MAX_FRAME_BYTES (256u * 1024 * 1024)

// ---- the newest frame ----

void slot_init(frame_slot *s) {
    memset(s, 0, sizeof *s);
    pf_lock_init(&s->lock);
    pf_cond_init(&s->ready);
}
void slot_free(frame_slot *s) {
    pf_cond_free(&s->ready);
    pf_lock_free(&s->lock);
    free(s->bytes);
}
// The generation a sample belongs to, or -1 while none are taken.
int64_t slot_admit(frame_slot *s) {
    pf_enter(&s->lock);
    int64_t g = s->stopped || s->flushing ? -1 : s->generation;
    pf_leave(&s->lock);
    return g;
}
void slot_push(frame_slot *s, const camera_format *format, const uint8_t *data, size_t len, int64_t generation) {
    if (!len || len > MAX_FRAME_BYTES) return;
    pf_enter(&s->lock);
    if (!s->stopped && !s->flushing && s->generation == generation) {
        if (s->room < len) {
            free(s->bytes);
            s->bytes = malloc(len);
            s->room = s->bytes ? len : 0;
        }
        if (s->bytes) {
            memcpy(s->bytes, data, len);
            s->len = len;
            s->format = *format;
            s->have = 1;
            pf_wake(&s->ready);
        }
    }
    pf_leave(&s->lock);
}
void slot_end(frame_slot *s) {
    pf_enter(&s->lock);
    s->ended = 1;
    pf_wake(&s->ready);
    pf_leave(&s->lock);
}
void slot_begin_flush(frame_slot *s) {
    pf_enter(&s->lock);
    s->flushing = 1;
    s->generation++;
    s->have = 0;
    s->ended = 0;
    pf_wake(&s->ready);
    pf_leave(&s->lock);
}
void slot_end_flush(frame_slot *s) {
    pf_enter(&s->lock);
    s->flushing = 0;
    pf_leave(&s->lock);
}
void slot_stop(frame_slot *s) {
    pf_enter(&s->lock);
    s->stopped = 1;
    s->have = 0;
    pf_wake(&s->ready);
    pf_leave(&s->lock);
}
void slot_problem(frame_slot *s, const char *text) {
    pf_enter(&s->lock);
    s->failed_reads++;
    snprintf(s->problem, sizeof s->problem, "%s", text);
    pf_leave(&s->lock);
}

// ---- which cameras are open ----

// The camera stays claimed until its thread is out of the driver, without blocking other cameras.
static pf_lock g_claims_lock = PF_LOCK_INIT;
static char g_claims[16][CAMERA_TEXT];

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
// Without ASCII case, as Windows compares device names.
static int same_name(const char *a, const char *b) {
    while (*a && lower(*a) == lower(*b)) a++, b++;
    return !*a && !*b;
}

static int claim(const char *id) {
    int slot = -1;
    pf_enter(&g_claims_lock);
    for (int i = 0; i < 16; i++) {
        if (g_claims[i][0] && same_name(g_claims[i], id)) {
            slot = -1;
            break;
        }
        if (!g_claims[i][0] && slot < 0) slot = i;
    }
    if (slot >= 0) snprintf(g_claims[slot], CAMERA_TEXT, "%s", id[0] ? id : "?");
    pf_leave(&g_claims_lock);
    return slot;
}
static void unclaim(int slot) {
    pf_enter(&g_claims_lock);
    g_claims[slot][0] = 0;
    pf_leave(&g_claims_lock);
}

// ---- numbers of a format ----

// MF_MT_FRAME_RATE holds the numerator above the denominator: 30000/1001 is 30.
int32_t rt_media_rounded_rate(uint64_t ratio) {
    uint64_t numerator = ratio >> 32, denominator = ratio & 0xffffffffu;
    return denominator ? (int32_t)pf_min((numerator + denominator / 2) / denominator, 0x7fffffffu) : 0;
}
// The visible part of a buffer: an empty target is all of it, one from the origin crops it, and
// any other is refused. 0 when refused, else width << 32 | height.
uint64_t rt_media_dshow_target_rect(int32_t left, int32_t top, int32_t right, int32_t bottom, uint32_t stride_pixels, uint32_t buffer_height) {
    if (!left && !top && !right && !bottom) return (uint64_t)stride_pixels << 32 | buffer_height;
    if (left || top || right <= 0 || bottom <= 0 || (uint32_t)right > stride_pixels || (uint32_t)bottom > buffer_height) return 0;
    return (uint64_t)right << 32 | (uint32_t)bottom;
}
// From 100-nanosecond units per frame, rounded. A source without a rate counts as 30 fps.
int32_t rt_media_dshow_rate(int64_t avg_time_per_frame) {
    if (avg_time_per_frame <= 0) return CAPTURE_FPS;
    int64_t rate = (10000000 + avg_time_per_frame / 2) / avg_time_per_frame;
    return rate < 1 ? 1 : (int32_t)rate;
}

// ---- a camera ----

static int32_t g_threads;

static void camera_unref(camera *c) {
    if (pf_down(&c->refs)) return;
    pf_event_free(&c->listed);
    pf_event_free(&c->ordered);
    pf_event_free(&c->started);
    slot_free(&c->slot);
    free(c);
}

int camera_wait_for_order(camera *c) {
    while (!pf_get(&c->stop)) {
        if (pf_event_wait(&c->ordered, 50)) return !pf_get(&c->stop);
    }
    return 0;
}

// Frames without a camera, for tests. The id says what goes wrong: `hang-open`, `hang-read`,
// `ends`, `below-30`.
static void run_synthetic(camera *c) {
    if (!strcmp(c->id, "hang-open")) {
        while (!pf_get(&c->stop)) pf_sleep_ms(10);
        pf_sleep_ms(1800);
        return;
    }
    int slow = !strcmp(c->id, "below-30");
    c->formats[0] = (camera_format){PIXEL_NV12, 64, 36, 64, 36, slow ? 15 : 30, 0, 0};
    c->formats[1] = (camera_format){PIXEL_YUY2, 64, 48, 64, 48, slow ? 15 : 30, 0, 0};
    c->format_count = 2;
    pf_event_set(&c->listed);
    if (!camera_wait_for_order(c)) return;
    c->start_status = STATUS_FAILED;
    snprintf(c->start_detail, sizeof c->start_detail, "no format of test-camera works");
    for (int i = 0; i < c->order_count && c->start_status; i++) {
        int index = c->order[i].index;
        if (index < 0 || index > 1 || (c->formats[index].frame_rate < CAPTURE_FPS && !c->order[i].any_rate)) continue;
        c->active = c->formats[index];
        c->start_status = STATUS_OK;
    }
    pf_event_set(&c->started);
    if (c->start_status || !strcmp(c->id, "hang-read")) {
        while (!pf_get(&c->stop)) pf_sleep_ms(10);
        return;
    }
    uint8_t data[64 * 48 * 2];
    size_t len = c->active.pixel == PIXEL_NV12 ? 64 * 36 * 3 / 2 : 64 * 48 * 2;
    for (int n = 0; !pf_get(&c->stop); n++) {
        if (!strcmp(c->id, "ends") && n == 3) {
            slot_problem(&c->slot, "the camera stream ended (flags 0x2)");
            return;
        }
        for (size_t i = 0; i < len; i++) data[i] = (uint8_t)(c->active.pixel == PIXEL_NV12 && i >= 64 * 36 ? 128 : 60 + (i + (size_t)n) % 100);
        slot_push(&c->slot, &c->active, data, len, c->slot.generation);
        pf_sleep_ms(10);
    }
}

static void camera_thread(void *argument) {
    camera *c = argument;
    camera_thread_begins();
    int slot = claim(c->id);
    for (int waited = 0; slot < 0 && waited < BUSY_WAIT_MS && !pf_get(&c->stop); waited += 5) {
        pf_sleep_ms(5);
        slot = claim(c->id);
    }
    if (slot < 0) {
        c->list_status = STATUS_BUSY;
        snprintf(c->list_detail, sizeof c->list_detail, "camera still in use");
    } else if (!pf_get(&c->stop)) {
        if (c->backend == BACKEND_SYNTHETIC) run_synthetic(c);
        else camera_run(c);
    }
    if (slot >= 0) unclaim(slot);
    pf_event_set(&c->listed);
    pf_event_set(&c->started);
    camera_thread_ends();
    pf_down(&g_threads);
    camera_unref(c);
}

static void give_text(const char *text, uint8_t *out, uint64_t room, uint64_t *len) {
    *len = pf_min((uint64_t)strlen(text), room);
    memcpy(out, text, (size_t)*len);
}

// Never waits. `path` is the device path of a DirectShow camera, used when its name is gone.
uint64_t rt_media_camera_open(int32_t backend, const uint8_t *id, uint64_t id_len, const uint8_t *path, uint64_t path_len) {
    camera *c = calloc(1, sizeof *c);
    if (!c) return 0;
    c->refs = 2;
    c->backend = backend;
    pf_text(id, id_len, c->id, CAMERA_TEXT);
    pf_text(path, path_len, c->path, CAMERA_TEXT);
    pf_event_init(&c->listed);
    pf_event_init(&c->ordered);
    pf_event_init(&c->started);
    slot_init(&c->slot);
    pf_up(&g_threads);
    if (!pf_thread(camera_thread, c)) {
        pf_down(&g_threads);
        c->refs = 1;
        camera_unref(c);
        return 0;
    }
    return (uint64_t)(uintptr_t)c;
}

int32_t rt_media_camera_formats(uint64_t handle, uint32_t wait_ms, camera_format *out, uint64_t room, uint64_t *count, uint8_t *detail, uint64_t detail_room, uint64_t *detail_len) {
    camera *c = (camera *)(uintptr_t)handle;
    *count = 0;
    *detail_len = 0;
    if (!c) return STATUS_FAILED;
    if (!pf_event_wait(&c->listed, wait_ms)) return STATUS_WAITING;
    *count = pf_min((uint64_t)c->format_count, room);
    memcpy(out, c->formats, (size_t)*count * sizeof *out);
    give_text(c->list_detail, detail, detail_room, detail_len);
    return c->list_status;
}

// The formats to try, best first, two numbers each: see `attempt`.
void rt_media_camera_start(uint64_t handle, const int32_t *order, uint64_t numbers) {
    camera *c = (camera *)(uintptr_t)handle;
    if (!c || pf_event_wait(&c->ordered, 0)) return;
    c->order_count = (int)pf_min(numbers / 2, (uint64_t)(CAMERA_FORMATS + 16));
    memcpy(c->order, order, (size_t)c->order_count * sizeof(attempt));
    pf_event_set(&c->ordered);
}

int32_t rt_media_camera_started(uint64_t handle, uint32_t wait_ms, camera_format *active, uint8_t *detail, uint64_t detail_room, uint64_t *detail_len) {
    camera *c = (camera *)(uintptr_t)handle;
    *detail_len = 0;
    if (!c) return STATUS_FAILED;
    if (!pf_event_wait(&c->started, wait_ms)) return STATUS_WAITING;
    *active = c->active;
    give_text(c->start_detail, detail, detail_room, detail_len);
    return c->start_status;
}

// 1 with a frame, 0 when none came in time, -1 when the stream is over, 2 when `room` is too
// small: then `len` says how much it takes and the frame stays.
int32_t rt_media_camera_read(uint64_t handle, uint32_t wait_ms, uint8_t *out, uint64_t room, camera_format *format, uint64_t *len) {
    camera *c = (camera *)(uintptr_t)handle;
    *len = 0;
    if (!c) return -1;
    frame_slot *s = &c->slot;
    int32_t result = 0;
    pf_enter(&s->lock);
    if (!s->have && !s->ended && !s->stopped && wait_ms) pf_cond_wait(&s->ready, &s->lock, wait_ms);
    if (s->have) {
        *format = s->format;
        *len = s->len;
        if (s->len > room) {
            result = 2;
        } else {
            memcpy(out, s->bytes, s->len);
            s->have = 0;
            result = 1;
        }
    } else if (s->ended || s->stopped) {
        result = -1;
    }
    pf_leave(&s->lock);
    return result;
}

// Reads that failed since the last call, and what the last one said.
uint64_t rt_media_camera_problems(uint64_t handle, uint8_t *detail, uint64_t detail_room, uint64_t *detail_len) {
    camera *c = (camera *)(uintptr_t)handle;
    *detail_len = 0;
    if (!c) return 0;
    pf_enter(&c->slot.lock);
    uint64_t failed = c->slot.failed_reads;
    c->slot.failed_reads = 0;
    give_text(c->slot.problem, detail, detail_room, detail_len);
    pf_leave(&c->slot.lock);
    return failed;
}

// Never waits for the driver.
void rt_media_camera_close(uint64_t handle) {
    camera *c = (camera *)(uintptr_t)handle;
    if (!c) return;
    pf_set(&c->stop, 1);
    pf_event_set(&c->ordered);
    slot_stop(&c->slot);
    camera_unref(c);
}
// Camera threads that still run, for tests.
int32_t rt_media_camera_running(void) { return pf_get(&g_threads); }

// ---- the list ----

void list_field(char *text, size_t room, size_t *used, const char *value, char end) {
    // The separators can't be part of a name.
    for (; *value && *used + 2 < room; value++) text[(*used)++] = *value == '\t' || *value == '\n' ? ' ' : *value;
    text[(*used)++] = end;
}

typedef struct {
    int32_t refs;
    int backend;
    pf_event done;
    int ok;
    size_t used;
    char text[32768];
} listing;

static void listing_unref(listing *l) {
    if (pf_down(&l->refs)) return;
    pf_event_free(&l->done);
    free(l);
}

static void listing_thread(void *argument) {
    listing *l = argument;
    camera_thread_begins();
    if (l->backend == BACKEND_SYNTHETIC) pf_sleep_ms(1800); // a driver that hangs
    else l->ok = camera_list(l->backend, l->text, sizeof l->text, &l->used);
    camera_thread_ends();
    pf_event_set(&l->done);
    listing_unref(l);
}

// Lists the cameras without opening one: lines `<id>\t<name>`, or for DirectShow
// `<display name>\t<name>\t<device path>`. The length, or -1 when the list failed or took longer
// than `limit_ms`.
int64_t rt_media_cameras_list(int32_t backend, uint32_t limit_ms, uint8_t *out, uint64_t room) {
    listing *l = calloc(1, sizeof *l);
    if (!l) return -1;
    l->refs = 2;
    l->backend = backend;
    pf_event_init(&l->done);
    if (!pf_thread(listing_thread, l)) {
        l->refs = 1;
        listing_unref(l);
        return -1;
    }
    int64_t result = -1;
    if (pf_event_wait(&l->done, limit_ms) && l->ok) {
        result = (int64_t)pf_min((uint64_t)l->used, room);
        memcpy(out, l->text, (size_t)result);
    }
    listing_unref(l);
    return result;
}
