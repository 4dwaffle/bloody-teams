// libmpv, loaded when the first video is opened. The app does not ship it: without it every call says so and the viewer
// offers to open the video in another app. Constants are from mpv's client.h and render.h, which are a stable ABI.
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <locale.h>
#include "../../store/native/posix/win_sync.h"
#endif
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct mpv_handle mpv_handle;
typedef struct mpv_render_context mpv_render_context;
typedef struct { int event_id; int error; uint64_t reply_userdata; void *data; } mpv_event;
typedef struct { const char *name; int format; void *data; } mpv_event_property;
typedef struct { int reason; int error; } mpv_event_end_file;
typedef struct { const char *name; uint64_t id; } mpv_event_hook;
typedef struct { int type; void *data; } mpv_render_param;

enum { FORMAT_FLAG = 3, FORMAT_INT64 = 4, FORMAT_DOUBLE = 5 };
enum { EVENT_NONE = 0, EVENT_SHUTDOWN = 1, EVENT_END_FILE = 7, EVENT_PROPERTY_CHANGE = 22, EVENT_HOOK = 25 };
// mpv 0.36 (API 2.1): has the software render API and `current-tracks/video/demux-rotation`.
#define MIN_API ((2ul << 16) | 1ul)

static struct {
    mpv_handle *(*create)(void);
    int (*initialize)(mpv_handle *);
    void (*terminate_destroy)(mpv_handle *);
    void (*release)(void *);
    int (*set_option_string)(mpv_handle *, const char *, const char *);
    int (*command)(mpv_handle *, const char **);
    int (*set_property)(mpv_handle *, const char *, int, void *);
    int (*set_property_string)(mpv_handle *, const char *, const char *);
    int (*get_property)(mpv_handle *, const char *, int, void *);
    char *(*get_property_string)(mpv_handle *, const char *);
    int (*observe_property)(mpv_handle *, uint64_t, const char *, int);
    int (*hook_add)(mpv_handle *, uint64_t, const char *, int);
    int (*hook_continue)(mpv_handle *, uint64_t);
    mpv_event *(*wait_event)(mpv_handle *, double);
    void (*set_wakeup_callback)(mpv_handle *, void (*)(void *), void *);
    const char *(*error_string)(int);
    int (*render_create)(mpv_render_context **, mpv_handle *, mpv_render_param *);
    void (*render_set_update)(mpv_render_context *, void (*)(void *), void *);
    uint64_t (*render_update)(mpv_render_context *);
    int (*render_render)(mpv_render_context *, mpv_render_param *);
    void (*render_swap)(mpv_render_context *);
    void (*render_free)(mpv_render_context *);
} api;

#ifdef _WIN32
typedef HMODULE library;
// Not from the current folder.
static library open_library(const char *name) { return LoadLibraryExA(name, NULL, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS); }
static void *symbol(library lib, const char *name) { return (void *)GetProcAddress(lib, name); }
static void close_library(library lib) { FreeLibrary(lib); }
#else
typedef void *library;
static library open_library(const char *name) { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
static void *symbol(library lib, const char *name) { return dlsym(lib, name); }
static void close_library(library lib) { dlclose(lib); }
#endif

static int loaded;

static int load_from(const char *name) {
    library lib = open_library(name);
    if (!lib) return 0;
    unsigned long (*version)(void) = (unsigned long (*)(void))symbol(lib, "mpv_client_api_version");
    if (!version || version() < MIN_API) { close_library(lib); return 0; }
    static const char *const names[] = {
        "mpv_create", "mpv_initialize", "mpv_terminate_destroy", "mpv_free", "mpv_set_option_string", "mpv_command",
        "mpv_set_property", "mpv_set_property_string", "mpv_get_property", "mpv_get_property_string", "mpv_observe_property",
        "mpv_hook_add", "mpv_hook_continue", "mpv_wait_event", "mpv_set_wakeup_callback", "mpv_error_string",
        "mpv_render_context_create", "mpv_render_context_set_update_callback", "mpv_render_context_update",
        "mpv_render_context_render", "mpv_render_context_report_swap", "mpv_render_context_free",
    };
    _Static_assert(sizeof api == sizeof names / sizeof names[0] * sizeof(void *), "one name per function");
    void *found[sizeof names / sizeof names[0]];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        found[i] = symbol(lib, names[i]);
        if (!found[i]) { close_library(lib); return 0; }
    }
    memcpy(&api, found, sizeof api);
    return 1;
}

#ifdef _WIN32
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK load_once(PINIT_ONCE o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    loaded = load_from("libmpv-2.dll") || load_from("mpv-2.dll");
    return TRUE;
}
#else
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void load_once(void) {
#ifdef __APPLE__
    // An app that the Finder starts does not look into the folders of Homebrew by itself.
    static const char *const names[] = {"libmpv.2.dylib", "/opt/homebrew/lib/libmpv.2.dylib", "/usr/local/lib/libmpv.2.dylib"};
#else
    static const char *const names[] = {"libmpv.so.2"};
#endif
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !loaded; i++) loaded = load_from(names[i]);
}
#endif

// Slow the first time: call it from a job.
uint32_t rt_viewers_mpv_available(void) {
#ifdef _WIN32
    InitOnceExecuteOnce(&once, load_once, NULL, NULL);
#else
    pthread_once(&once, load_once);
#endif
    return (uint32_t)loaded;
}

// Set once and taken by one waiter.
#ifdef _WIN32
typedef HANDLE event;
static int event_open(event *e) { return (*e = CreateEventW(NULL, FALSE, FALSE, NULL)) != NULL; }
static void event_set(event *e) { SetEvent(*e); }
static void event_wait(event *e) { WaitForSingleObject(*e, INFINITE); }
static void event_close(event *e) { CloseHandle(*e); }
#else
typedef struct { pthread_mutex_t lock; pthread_cond_t changed; int set; } event;
static int event_open(event *e) { return pthread_mutex_init(&e->lock, NULL) == 0 && pthread_cond_init(&e->changed, NULL) == 0; }
static void event_set(event *e) {
    pthread_mutex_lock(&e->lock);
    e->set = 1;
    pthread_cond_signal(&e->changed);
    pthread_mutex_unlock(&e->lock);
}
static void event_wait(event *e) {
    pthread_mutex_lock(&e->lock);
    while (!e->set) pthread_cond_wait(&e->changed, &e->lock);
    e->set = 0;
    pthread_mutex_unlock(&e->lock);
}
static void event_close(event *e) {
    pthread_cond_destroy(&e->changed);
    pthread_mutex_destroy(&e->lock);
}
#endif

// What the window and the player share: the commands for the player and the event it sleeps on. Two holders; the last
// one to let go frees it.
typedef struct { int64_t kind; double value; } order;
typedef struct {
    SRWLOCK lock;
    event wake;
    order *orders;
    size_t count, room;
    int holders;
    atomic_int frame_due;
} mailbox;

uint64_t rt_viewers_mailbox_open(void) {
    mailbox *m = calloc(1, sizeof *m);
    if (!m) return 0;
    InitializeSRWLock(&m->lock);
    m->holders = 2;
    if (!event_open(&m->wake)) { free(m); return 0; }
    return (uint64_t)(uintptr_t)m;
}

void rt_viewers_mailbox_release(uint64_t box) {
    mailbox *m = (mailbox *)(uintptr_t)box;
    if (!m) return;
    AcquireSRWLockExclusive(&m->lock);
    int left = --m->holders;
    ReleaseSRWLockExclusive(&m->lock);
    if (left) return;
    event_close(&m->wake);
    free(m->orders);
    free(m);
}

void rt_viewers_mailbox_post(uint64_t box, int64_t kind, double value) {
    mailbox *m = (mailbox *)(uintptr_t)box;
    if (!m) return;
    AcquireSRWLockExclusive(&m->lock);
    if (m->count == m->room) {
        size_t room = m->room ? m->room * 2 : 8;
        order *more = realloc(m->orders, room * sizeof *more);
        if (more) { m->orders = more; m->room = room; }
    }
    if (m->count < m->room) m->orders[m->count++] = (order){kind, value};
    ReleaseSRWLockExclusive(&m->lock);
    event_set(&m->wake);
}

// The next order, 0 when there is none. `value` gets its number.
int64_t rt_viewers_mailbox_take(uint64_t box, double *value, size_t value_len) {
    mailbox *m = (mailbox *)(uintptr_t)box;
    if (!m || value_len < 1) return 0;
    int64_t kind = 0;
    AcquireSRWLockExclusive(&m->lock);
    if (m->count) {
        kind = m->orders[0].kind;
        *value = m->orders[0].value;
        memmove(m->orders, m->orders + 1, --m->count * sizeof *m->orders);
    }
    ReleaseSRWLockExclusive(&m->lock);
    return kind;
}

// Sleeps until an order, an event of libmpv or a new frame is there.
void rt_viewers_mailbox_wait(uint64_t box) {
    mailbox *m = (mailbox *)(uintptr_t)box;
    if (m) event_wait(&m->wake);
}

typedef struct { mpv_handle *mpv; mpv_render_context *render; mailbox *box; } player;

static void on_event(void *data) { event_set(&((mailbox *)data)->wake); }

static void on_frame(void *data) {
    mailbox *m = data;
    atomic_store(&m->frame_due, 1);
    event_set(&m->wake);
}

uint64_t rt_viewers_mpv_create(uint64_t box) {
    if (!rt_viewers_mpv_available() || !box) return 0;
    player *p = calloc(1, sizeof *p);
    if (!p) return 0;
    p->box = (mailbox *)(uintptr_t)box;
#ifndef _WIN32
    // libmpv refuses to run when a library such as GTK has set how numbers are written.
    setlocale(LC_NUMERIC, "C");
#endif
    p->mpv = api.create();
    if (!p->mpv) { free(p); return 0; }
    return (uint64_t)(uintptr_t)p;
}

void rt_viewers_mpv_close(uint64_t player_) {
    player *p = (player *)(uintptr_t)player_;
    if (!p) return;
    // libmpv wants the render context gone before the player.
    if (p->render) api.render_free(p->render);
    api.terminate_destroy(p->mpv);
    free(p);
}

// A copy of a Blood string that ends with NUL; NULL for text with a NUL inside.
static char *text(const uint8_t *bytes, size_t len) {
    if (memchr(bytes, 0, len)) return NULL;
    char *out = malloc(len + 1);
    if (out) { memcpy(out, bytes, len); out[len] = 0; }
    return out;
}

int32_t rt_viewers_mpv_option(uint64_t player_, const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len) {
    char *n = text(name, name_len), *v = text(value, value_len);
    int code = n && v ? api.set_option_string(((player *)(uintptr_t)player_)->mpv, n, v) : -4;
    free(n); free(v);
    return code;
}

int32_t rt_viewers_mpv_start(uint64_t player_) {
    player *p = (player *)(uintptr_t)player_;
    int code = api.initialize(p->mpv);
    if (code < 0) return code;
    api.set_wakeup_callback(p->mpv, on_event, p->box);
    mpv_render_param params[] = {{1, "sw"}, {0, NULL}};
    code = api.render_create(&p->render, p->mpv, params);
    if (code < 0) return code;
    api.render_set_update(p->render, on_frame, p->box);
    return 0;
}

int32_t rt_viewers_mpv_observe(uint64_t player_, uint64_t id, const uint8_t *name, size_t name_len, int32_t format) {
    char *n = text(name, name_len);
    int code = n ? api.observe_property(((player *)(uintptr_t)player_)->mpv, id, n, format) : -4;
    free(n);
    return code;
}

int32_t rt_viewers_mpv_hook(uint64_t player_, uint64_t tag, const uint8_t *name, size_t name_len) {
    char *n = text(name, name_len);
    int code = n ? api.hook_add(((player *)(uintptr_t)player_)->mpv, tag, n, 0) : -4;
    free(n);
    return code;
}

int32_t rt_viewers_mpv_hook_continue(uint64_t player_, uint64_t id) {
    return api.hook_continue(((player *)(uintptr_t)player_)->mpv, id);
}

// `words` are the parts of the command, each ended by a NUL.
int32_t rt_viewers_mpv_command(uint64_t player_, const uint8_t *words, size_t words_len) {
    const char *parts[9];
    size_t count = 0;
    if (!words_len || words[words_len - 1]) return -4;
    for (size_t at = 0; at < words_len; at += strlen((const char *)words + at) + 1) {
        if (count == 8) return -4;
        parts[count++] = (const char *)words + at;
    }
    parts[count] = NULL;
    return api.command(((player *)(uintptr_t)player_)->mpv, parts);
}

int32_t rt_viewers_mpv_set_flag(uint64_t player_, const uint8_t *name, size_t name_len, int32_t on) {
    char *n = text(name, name_len);
    int flag = on != 0;
    int code = n ? api.set_property(((player *)(uintptr_t)player_)->mpv, n, FORMAT_FLAG, &flag) : -4;
    free(n);
    return code;
}

int32_t rt_viewers_mpv_set_text(uint64_t player_, const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len) {
    char *n = text(name, name_len), *v = text(value, value_len);
    int code = n && v ? api.set_property_string(((player *)(uintptr_t)player_)->mpv, n, v) : -4;
    free(n); free(v);
    return code;
}

// A flag or a whole number. Negative when the property has no value now.
int32_t rt_viewers_mpv_get(uint64_t player_, const uint8_t *name, size_t name_len, int32_t format, int64_t *out, size_t out_len) {
    char *n = text(name, name_len);
    if (!n || out_len < 1) { free(n); return -4; }
    int flag = 0;
    int64_t whole = 0;
    int code = api.get_property(((player *)(uintptr_t)player_)->mpv, n, format, format == FORMAT_FLAG ? (void *)&flag : (void *)&whole);
    out[0] = format == FORMAT_FLAG ? flag : whole;
    free(n);
    return code;
}

// The length of the text, or -1 when there is none. At most `out_len` bytes are written.
int64_t rt_viewers_mpv_get_text(uint64_t player_, const uint8_t *name, size_t name_len, uint8_t *out, size_t out_len) {
    char *n = text(name, name_len);
    char *found = n ? api.get_property_string(((player *)(uintptr_t)player_)->mpv, n) : NULL;
    free(n);
    if (!found) return -1;
    size_t len = strlen(found);
    memcpy(out, found, len < out_len ? len : out_len);
    api.release(found);
    return (int64_t)len;
}

int64_t rt_viewers_mpv_error(int32_t code, uint8_t *out, size_t out_len) {
    const char *words = api.error_string(code);
    size_t len = strlen(words);
    memcpy(out, words, len < out_len ? len : out_len);
    return (int64_t)len;
}

// The next event: 0 none, 1 shutdown, 2 failed (out[0] the code), 3 a playlist, 4 a hook (tag, id), 5 a property
// (id, format or 0, value; a double goes to `real`), 6 anything else.
int32_t rt_viewers_mpv_poll(uint64_t player_, int64_t *out, size_t out_len, double *real, size_t real_len) {
    if (out_len < 3 || real_len < 1) return 0;
    mpv_event *event = api.wait_event(((player *)(uintptr_t)player_)->mpv, 0);
    switch (event->event_id) {
    case EVENT_NONE: return 0;
    case EVENT_SHUTDOWN: return 1;
    case EVENT_END_FILE: {
        mpv_event_end_file *end = event->data;
        if (end->reason == 4) { out[0] = end->error; return 2; }
        return end->reason == 5 ? 3 : 6;
    }
    case EVENT_HOOK:
        out[0] = (int64_t)event->reply_userdata;
        out[1] = (int64_t)((mpv_event_hook *)event->data)->id;
        return 4;
    case EVENT_PROPERTY_CHANGE: {
        mpv_event_property *property = event->data;
        out[0] = (int64_t)event->reply_userdata;
        out[1] = property->format;
        out[2] = 0;
        if (property->format == FORMAT_FLAG) out[2] = *(int *)property->data;
        else if (property->format == FORMAT_INT64) out[2] = *(int64_t *)property->data;
        else if (property->format == FORMAT_DOUBLE) *real = *(double *)property->data;
        else out[1] = 0;
        return 5;
    }
    default: return 6;
    }
}

// Whether a new frame waits. Asking clears it.
uint32_t rt_viewers_mpv_frame_due(uint64_t player_) {
    player *p = (player *)(uintptr_t)player_;
    if (!p->render || !atomic_exchange(&p->box->frame_due, 0)) return 0;
    return (api.render_update(p->render) & 1) != 0;
}

// Draws the frame in RGBA, rows from the top without padding, every pixel opaque.
int32_t rt_viewers_mpv_render(uint64_t player_, uint32_t width, uint32_t height, uint8_t *out, size_t out_len) {
    player *p = (player *)(uintptr_t)player_;
    size_t stride = (size_t)width * 4, bytes = stride * height;
    if (!p->render || !bytes || out_len < bytes) return -4;
    // libmpv wants the buffer aligned.
#ifdef _WIN32
    uint8_t *frame = _aligned_malloc(bytes, 64);
#else
    uint8_t *frame = aligned_alloc(64, (bytes + 63) / 64 * 64);
#endif
    if (!frame) return -2;
    int size[2] = {(int)width, (int)height};
    mpv_render_param params[] = {{17, size}, {18, "bgra"}, {19, &stride}, {20, frame}, {0, NULL}};
    int code = api.render_render(p->render, params);
    if (code >= 0) {
        api.render_swap(p->render);
        for (size_t i = 0; i < bytes; i += 4) {
            out[i] = frame[i + 2];
            out[i + 1] = frame[i + 1];
            out[i + 2] = frame[i];
            out[i + 3] = 255;
        }
    }
#ifdef _WIN32
    _aligned_free(frame);
#else
    free(frame);
#endif
    return code;
}
