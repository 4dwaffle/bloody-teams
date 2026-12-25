// The sound devices of Linux for `sound.c`, over the PulseAudio interface that PipeWire answers too.
//
// Every stream has a connection and a main loop of its own, on its own thread.
#include "sound.h"

#include <pulse/pulseaudio.h>
#include <stdio.h>
#include <unistd.h>

#define CONNECT_MS 5000
#define PART_MS 10       // how much sound the server collects before it sends it
#define MAX_TAPS 32
#define TAP_START 1440   // samples a program has waiting before it is mixed in: 30 ms against uneven delivery
#define TAP_FULL 9600

void sound_thread_begins(void) {}
void sound_thread_ends(void) {}

// ---- a connection ----

typedef struct {
    pa_mainloop *loop;
    pa_context *context;
} server;

static void server_close(server *p) {
    if (p->context) {
        pa_context_set_state_callback(p->context, NULL, NULL);
        pa_context_set_subscribe_callback(p->context, NULL, NULL);
        pa_context_disconnect(p->context);
        pa_context_unref(p->context);
    }
    if (p->loop) pa_mainloop_free(p->loop);
    memset(p, 0, sizeof *p);
}
// Does what is due and waits up to `ms` for more. False when the connection is gone.
static int server_turn(server *p, uint32_t ms) {
    if (pa_mainloop_prepare(p->loop, (int)ms * 1000) < 0 || pa_mainloop_poll(p->loop) < 0 || pa_mainloop_dispatch(p->loop) < 0) return 0;
    return PA_CONTEXT_IS_GOOD(pa_context_get_state(p->context));
}
static int open_failed(server *p, char *detail, const char *what) {
    const int code = p->context ? pa_context_errno(p->context) : PA_ERR_CONNECTIONREFUSED;
    snprintf(detail, DETAIL_BYTES, "%s: %s", what, pa_strerror(code));
    return code == PA_ERR_ACCESS ? STATUS_DENIED : STATUS_FAILED;
}
static int server_open(server *p, char *detail) {
    p->loop = pa_mainloop_new();
    p->context = p->loop ? pa_context_new(pa_mainloop_get_api(p->loop), "Bloody Teams") : NULL;
    const uint64_t until = pf_now_ns() + CONNECT_MS * 1000000ull;
    if (p->context && pa_context_connect(p->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) >= 0) {
        while (server_turn(p, 50) && pa_context_get_state(p->context) != PA_CONTEXT_READY && pf_now_ns() < until) {}
        if (pa_context_get_state(p->context) == PA_CONTEXT_READY) return STATUS_OK;
    }
    const int status = open_failed(p, detail, "sound server");
    server_close(p);
    return status;
}
static void finish(server *p, pa_operation *o) {
    if (!o) return;
    while (pa_operation_get_state(o) == PA_OPERATION_RUNNING && server_turn(p, 100)) {}
    pa_operation_unref(o);
}

// ---- devices ----

typedef struct {
    char id[SOUND_ID], name[512];
    int found;
} device;

static void copy(char *out, size_t room, const char *text) { snprintf(out, room, "%s", text ? text : ""); }

typedef struct {
    char sink[SOUND_ID], source[SOUND_ID];
} defaults;
static void on_server(pa_context *c, const pa_server_info *i, void *user) {
    (void)c;
    defaults *d = user;
    if (!i) return;
    copy(d->sink, sizeof d->sink, i->default_sink_name);
    copy(d->source, sizeof d->source, i->default_source_name);
}
static defaults read_defaults(server *p) {
    defaults d = {0};
    finish(p, pa_context_get_server_info(p->context, on_server, &d));
    return d;
}
typedef struct {
    const char *wanted;
    device found, named;
} search;
static void on_source(pa_context *c, const pa_source_info *i, int end, void *user) {
    (void)c;
    search *s = user;
    // What an output plays is no microphone.
    if (end || !i || i->monitor_of_sink != PA_INVALID_INDEX) return;
    // WebRTC lists devices by their description, cut after 127 bytes, so that is what a saved choice holds.
    const size_t len = strlen(s->wanted);
    device *d = !strcmp(i->name, s->wanted) ? &s->found : i->description && (!strcmp(i->description, s->wanted) || (len >= 127 && !strncmp(i->description, s->wanted, len))) ? &s->named : NULL;
    if (!d || d->found) return;
    copy(d->id, sizeof d->id, i->name);
    copy(d->name, sizeof d->name, i->description);
    d->found = 1;
}
// An empty id is the default microphone.
static device find_microphone(server *p, const char *id) {
    search s = {.wanted = id};
    defaults own = {0};
    if (!id[0]) {
        own = read_defaults(p);
        s.wanted = own.source;
    }
    if (s.wanted[0]) finish(p, pa_context_get_source_info_list(p->context, on_source, &s));
    return s.found.found ? s.found : s.named;
}

size_t sound_default(int render, char *out, size_t room) {
    server p = {0};
    char detail[DETAIL_BYTES];
    if (server_open(&p, detail)) return 0;
    char id[SOUND_ID] = "";
    if (render) copy(id, sizeof id, read_defaults(&p).sink);
    else copy(id, sizeof id, find_microphone(&p, "").id);
    server_close(&p);
    const size_t len = strlen(id);
    if (len > room) return 0;
    memcpy(out, id, len);
    return len;
}

// ---- what other programs play, one by one ----

typedef struct {
    uint32_t index, sink;
    pa_stream *stream; // NULL for a free place
    int playing;
    int16_t samples[TAP_FULL];
    size_t used;
} tap;

struct sound_device {
    server at;
    pa_stream *stream; // one device, or NULL while programs are mixed
    stream *into;
    // mixing
    uint32_t process_id;
    int include, stale;
    uint64_t started_ns, mixed;
    tap taps[MAX_TAPS];
};

static uint32_t parent_of(uint32_t pid) {
    char path[64], text[512];
    snprintf(path, sizeof path, "/proc/%u/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    const size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    // The name in brackets can hold anything.
    const char *after = strrchr(text, ')');
    unsigned parent = 0;
    return after && sscanf(after + 1, " %*c %u", &parent) == 1 ? parent : 0;
}
static int is_of(uint32_t pid, uint32_t root) {
    for (int depth = 0; pid > 1 && depth < 64; depth++) {
        if (pid == root) return 1;
        pid = parent_of(pid);
    }
    return 0;
}

static void on_tap(pa_stream *stream, size_t bytes, void *user) {
    tap *t = user;
    (void)bytes;
    const void *data;
    size_t len;
    while (pa_stream_readable_size(stream) > 0 && pa_stream_peek(stream, &data, &len) >= 0 && len) {
        size_t count = len / 2;
        const int16_t *samples = data;
        if (count > TAP_FULL) {
            if (samples) samples += count - TAP_FULL;
            count = TAP_FULL;
        }
        if (t->used + count > TAP_FULL) {
            const size_t over = t->used + count - TAP_FULL;
            memmove(t->samples, t->samples + over, (t->used - over) * 2);
            t->used -= over;
        }
        if (samples) memcpy(t->samples + t->used, samples, count * 2);
        else memset(t->samples + t->used, 0, count * 2);
        t->used += count;
        pa_stream_drop(stream);
    }
}
static void tap_close(tap *t) {
    if (!t->stream) return;
    pa_stream_set_read_callback(t->stream, NULL, NULL);
    pa_stream_disconnect(t->stream);
    pa_stream_unref(t->stream);
    memset(t, 0, sizeof *t);
}

static pa_stream *new_stream(server *p, const char *role, uint32_t channels) {
    const pa_sample_spec format = {.format = PA_SAMPLE_S16LE, .rate = SAMPLE_RATE, .channels = (uint8_t)channels};
    pa_proplist *about = pa_proplist_new();
    if (role) pa_proplist_sets(about, PA_PROP_MEDIA_ROLE, role);
    pa_stream *stream = pa_stream_new_with_proplist(p->context, "Call", &format, NULL, about);
    pa_proplist_free(about);
    return stream;
}
static pa_buffer_attr small_parts(uint32_t channels) {
    return (pa_buffer_attr){.maxlength = (uint32_t)-1, .tlength = (uint32_t)-1, .prebuf = (uint32_t)-1, .minreq = (uint32_t)-1, .fragsize = SAMPLE_RATE / 1000 * PART_MS * 2 * channels};
}

typedef struct {
    uint32_t index, sink;
} playing;
typedef struct {
    sound_device *d;
    playing list[MAX_TAPS];
    int count;
} playing_list;
static void on_input(pa_context *c, const pa_sink_input_info *i, int end, void *user) {
    (void)c;
    playing_list *l = user;
    if (end || !i || l->count == MAX_TAPS) return;
    const char *text = pa_proplist_gets(i->proplist, PA_PROP_APPLICATION_PROCESS_ID);
    const uint32_t pid = text ? (uint32_t)strtoul(text, NULL, 10) : 0;
    // A sound without a program, such as one of the server itself, belongs to the others.
    if (is_of(pid, l->d->process_id) == l->d->include) l->list[l->count++] = (playing){i->index, i->sink};
}
static void on_sink(pa_context *c, const pa_sink_info *i, int end, void *user) {
    (void)c;
    if (!end && i) copy(user, SOUND_ID, i->monitor_source_name);
}

// Listens to the programs that play now.
static void follow_programs(sound_device *d) {
    playing_list now = {.d = d};
    d->stale = 0;
    finish(&d->at, pa_context_get_sink_input_info_list(d->at.context, on_input, &now));
    for (int i = 0; i < MAX_TAPS; i++) {
        tap *t = &d->taps[i];
        int kept = 0;
        for (int k = 0; t->stream && k < now.count; k++) {
            if (now.list[k].index != t->index || now.list[k].sink != t->sink || !PA_STREAM_IS_GOOD(pa_stream_get_state(t->stream))) continue;
            now.list[k] = now.list[--now.count];
            kept = 1;
            break;
        }
        if (!kept) tap_close(t);
    }
    for (int i = 0; i < MAX_TAPS && now.count; i++) {
        tap *t = &d->taps[i];
        if (t->stream) continue;
        const playing p = now.list[--now.count];
        char monitor[SOUND_ID] = "";
        finish(&d->at, pa_context_get_sink_info_by_index(d->at.context, p.sink, on_sink, monitor));
        pa_stream *stream = monitor[0] ? new_stream(&d->at, NULL, 1) : NULL;
        if (!stream) continue;
        const pa_buffer_attr parts = small_parts(1);
        *t = (tap){.index = p.index, .sink = p.sink, .stream = stream};
        pa_stream_set_read_callback(stream, on_tap, t);
        if (pa_stream_set_monitor_stream(stream, p.index) < 0 || pa_stream_connect_record(stream, monitor, &parts, PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_MOVE) < 0) tap_close(t);
    }
}
static void on_change(pa_context *c, pa_subscription_event_type_t type, uint32_t index, void *user) {
    (void)c, (void)type, (void)index;
    ((sound_device *)user)->stale = 1;
}

// Adds up what has come in for the time that has passed.
static void mix(sound_device *d) {
    const uint64_t due = (pf_now_ns() - d->started_ns) / 1000 * SAMPLE_RATE / 1000000;
    while (d->mixed < due) {
        int32_t sum[480] = {0};
        int16_t out[480];
        const size_t n = (size_t)pf_min(due - d->mixed, 480);
        for (int i = 0; i < MAX_TAPS; i++) {
            tap *t = &d->taps[i];
            if (!t->playing && t->used >= TAP_START) t->playing = 1;
            if (!t->stream || !t->playing) continue;
            const size_t have = (size_t)pf_min(n, t->used);
            for (size_t k = 0; k < have; k++) sum[k] += t->samples[k];
            t->used -= have;
            memmove(t->samples, t->samples + have, t->used * 2);
            if (have < n) t->playing = 0;
        }
        for (size_t k = 0; k < n; k++) out[k] = (int16_t)(sum[k] > 32767 ? 32767 : sum[k] < -32768 ? -32768 : sum[k]);
        stream_push(d->into, (const uint8_t *)out, n * 2);
        d->mixed += n;
    }
}

// ---- a stream ----

static void on_data(pa_stream *from, size_t bytes, void *user) {
    sound_device *d = user;
    (void)bytes;
    const void *data;
    size_t len;
    while (pa_stream_readable_size(from) > 0 && pa_stream_peek(from, &data, &len) >= 0 && len) {
        if (data) stream_push(d->into, data, len);
        else stream_silence(d->into, len); // a gap
        pa_stream_drop(from);
    }
}

// Waits until the stream runs.
static int stream_ready(server *p, pa_stream *stream) {
    const uint64_t until = pf_now_ns() + CONNECT_MS * 1000000ull;
    while (pa_stream_get_state(stream) == PA_STREAM_CREATING && pf_now_ns() < until && server_turn(p, 50)) {}
    return pa_stream_get_state(stream) == PA_STREAM_READY;
}

static int start(stream *s, sound_device *d) {
    const int status = server_open(&d->at, s->detail);
    if (status) return status;
    d->into = s;
    if (s->kind == KIND_EXCLUDE_PROCESS || s->kind == KIND_INCLUDE_PROCESS) {
        s->info = (sound_info){SAMPLE_RATE, 1, 0, 0};
        if (!stream_ring(s)) return STATUS_FAILED;
        d->process_id = s->process_id;
        d->include = s->kind == KIND_INCLUDE_PROCESS;
        d->started_ns = pf_now_ns();
        pa_context_set_subscribe_callback(d->at.context, on_change, d);
        finish(&d->at, pa_context_subscribe(d->at.context, PA_SUBSCRIPTION_MASK_SINK_INPUT, NULL, NULL));
        follow_programs(d);
        return STATUS_OK;
    }
    const uint32_t channels = s->kind == KIND_ENDPOINT ? 2 : 1;
    const char *from = "@DEFAULT_MONITOR@";
    device microphone = {0};
    if (s->kind != KIND_ENDPOINT) {
        microphone = find_microphone(&d->at, s->id);
        if (!microphone.found) {
            snprintf(s->detail, DETAIL_BYTES, s->id[0] ? "microphone: the chosen device is not an active capture device" : "default microphone: there is none");
            return STATUS_FAILED;
        }
        from = microphone.id;
    }
    s->info = (sound_info){SAMPLE_RATE, channels, 0, 0};
    if (!stream_ring(s)) return STATUS_FAILED;
    // The role is what lets the server switch a headset to its call profile and cancel echo, when it is set up for it.
    d->stream = new_stream(&d->at, s->kind == KIND_COMMUNICATIONS ? "phone" : NULL, channels);
    if (!d->stream) return open_failed(&d->at, s->detail, "stream");
    const pa_buffer_attr parts = small_parts(channels);
    pa_stream_set_read_callback(d->stream, on_data, d);
    if (pa_stream_connect_record(d->stream, from, &parts, PA_STREAM_ADJUST_LATENCY) < 0 || !stream_ready(&d->at, d->stream)) return open_failed(&d->at, s->detail, "open input");
    snprintf(s->detail, DETAIL_BYTES, "%s", microphone.name);
    // The first line is the name, further ones would be effects.
    for (char *p = s->detail; *p; p++) if (*p == '\n') *p = ' ';
    return STATUS_OK;
}

int sound_start(stream *s, sound_device **out) {
    sound_device *d = calloc(1, sizeof *d);
    if (!d) return STATUS_FAILED;
    const int status = start(s, d);
    if (status == STATUS_OK) *out = d;
    else sound_stop(d);
    return status;
}
int sound_pump(stream *s, sound_device *d) {
    (void)s;
    if (d->stream) return server_turn(&d->at, SOUND_WAIT_MS) && PA_STREAM_IS_GOOD(pa_stream_get_state(d->stream));
    if (!server_turn(&d->at, PART_MS)) return 0;
    if (d->stale) follow_programs(d);
    mix(d);
    return 1;
}
void sound_stop(sound_device *d) {
    if (d->stream) {
        pa_stream_set_read_callback(d->stream, NULL, NULL);
        pa_stream_disconnect(d->stream);
        pa_stream_unref(d->stream);
    }
    for (int i = 0; i < MAX_TAPS; i++) tap_close(&d->taps[i]);
    if (d->at.context) server_turn(&d->at, 0); // sends the goodbyes
    server_close(&d->at);
    free(d);
}

// ---- a microphone held open ----
//
// Only its connection to the device is made. Nothing is captured while it is corked.

int sound_hold(const char *id, sound_device **out, char *detail) {
    sound_device *d = calloc(1, sizeof *d);
    if (!d) return STATUS_FAILED;
    int status = server_open(&d->at, detail);
    if (status == STATUS_OK) {
        device microphone = find_microphone(&d->at, id);
        if (!microphone.found && id[0]) microphone = find_microphone(&d->at, "");
        d->stream = microphone.found ? new_stream(&d->at, "phone", 1) : NULL;
        if (!microphone.found) {
            snprintf(detail, DETAIL_BYTES, "default microphone: there is none");
            status = STATUS_FAILED;
        } else if (!d->stream || pa_stream_connect_record(d->stream, microphone.id, NULL, PA_STREAM_START_CORKED) < 0 || !stream_ready(&d->at, d->stream)) {
            status = open_failed(&d->at, detail, "initialize microphone");
        }
    }
    if (status == STATUS_OK) *out = d;
    else sound_stop(d);
    return status;
}
void sound_let_go(sound_device *d) { sound_stop(d); }

// ---- watching ----

typedef struct known {
    uint32_t index;
    int sink;
    char id[128]; // the name in the lists of WebRTC, which are cut like this
    struct known *next;
} known;

struct sound_watch {
    int32_t refs, stop;
    watcher *events;
    server at;
    known *all;
    defaults own;
    int changed;
};

static void watch_let_go(sound_watch *w) {
    if (pf_down(&w->refs)) return;
    watch_unref(w->events);
    free(w);
}
static void note(sound_watch *w, uint32_t index, int sink, const char *id) {
    for (known *k = w->all; k; k = k->next) if (k->index == index && k->sink == sink) return;
    known *k = calloc(1, sizeof *k);
    if (!k) return;
    k->index = index;
    k->sink = sink;
    copy(k->id, sizeof k->id, id);
    k->next = w->all;
    w->all = k;
    if (w->changed) watch_push(w->events, k->id);
}
static void on_known_sink(pa_context *c, const pa_sink_info *i, int end, void *user) {
    (void)c;
    if (!end && i) note(user, i->index, 1, i->description);
}
static void on_known_source(pa_context *c, const pa_source_info *i, int end, void *user) {
    (void)c;
    if (!end && i && i->monitor_of_sink == PA_INVALID_INDEX) note(user, i->index, 0, i->description);
}
static void drop(pa_operation *o) {
    if (o) pa_operation_unref(o);
}
static void on_watched_server(pa_context *c, const pa_server_info *i, void *user) {
    sound_watch *w = user;
    defaults now = {0};
    on_server(c, i, &now);
    // The server also says that something changed when the defaults did not.
    if (!i || (!strcmp(now.sink, w->own.sink) && !strcmp(now.source, w->own.source))) return;
    w->own = now;
    watch_push(w->events, "");
}
static void on_watched(pa_context *c, pa_subscription_event_type_t type, uint32_t index, void *user) {
    sound_watch *w = user;
    const int what = type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK, how = type & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
    if (what == PA_SUBSCRIPTION_EVENT_SERVER) {
        drop(pa_context_get_server_info(c, on_watched_server, w));
    } else if (how == PA_SUBSCRIPTION_EVENT_NEW) {
        drop(what == PA_SUBSCRIPTION_EVENT_SINK ? pa_context_get_sink_info_by_index(c, index, on_known_sink, w) : pa_context_get_source_info_by_index(c, index, on_known_source, w));
    } else if (how == PA_SUBSCRIPTION_EVENT_REMOVE) {
        for (known **at = &w->all; *at; at = &(*at)->next) {
            known *k = *at;
            if (k->index != index || k->sink != (what == PA_SUBSCRIPTION_EVENT_SINK)) continue;
            watch_push(w->events, k->id);
            *at = k->next;
            free(k);
            break;
        }
    }
}

static void watch_thread(void *argument) {
    sound_watch *w = argument;
    char detail[DETAIL_BYTES];
    // The server can restart, and the list is another one then.
    while (!pf_get(&w->stop)) {
        if (server_open(&w->at, detail) == STATUS_OK) {
            pa_context_set_subscribe_callback(w->at.context, on_watched, w);
            finish(&w->at, pa_context_subscribe(w->at.context, PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE | PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL));
            finish(&w->at, pa_context_get_sink_info_list(w->at.context, on_known_sink, w));
            finish(&w->at, pa_context_get_source_info_list(w->at.context, on_known_source, w));
            w->own = read_defaults(&w->at);
            if (w->changed) watch_push(w->events, "");
            w->changed = 1;
            while (!pf_get(&w->stop) && server_turn(&w->at, 200)) {}
            server_close(&w->at);
            while (w->all) {
                known *k = w->all;
                w->all = k->next;
                free(k);
            }
        }
        for (int waited = 0; !pf_get(&w->stop) && waited < 2000; waited += 100) pf_sleep_ms(100);
    }
    watch_let_go(w);
}

sound_watch *sound_watch_start(watcher *events) {
    sound_watch *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->refs = 2;
    w->events = events;
    watch_ref(events);
    if (pf_thread(watch_thread, w)) return w;
    w->refs = 1;
    watch_let_go(w);
    return NULL;
}
void sound_watch_stop(sound_watch *w) {
    pf_set(&w->stop, 1);
    watch_let_go(w);
}
