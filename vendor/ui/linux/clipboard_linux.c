// The clipboard and files dragged in, for both backends (bloody-teams patch): what this program copied is kept once for all
// its windows, in any number of formats. Included by shell_linux.c.
#include "clipboard_linux.h"
#include <signal.h>

#define CLIP_ITEM_CAP   32u
#define CLIP_MIME_CAP   64u
#define CLIP_TEXT_MAX   (4u * 1024u * 1024u)
#define CLIP_MAX        (256u * 1024u * 1024u)
#define CLIP_TEXT_WAIT  300000000uLL
#define CLIP_WAIT       1000000000uLL
#define CLIP_WRITE_WAIT 2000000000uLL
#define CLIP_KEEP_NS    1000000000uLL
#define DROP_WAIT       500000000uLL

// The names text goes by, the best first.
static const char *const k_text_mimes[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING" };
#define TEXT_MIMES (sizeof(k_text_mimes) / sizeof(k_text_mimes[0]))

static bool is_text_mime(const char *mime) {
    for (size_t i = 0u; i < TEXT_MIMES; i++) if (strcmp(mime, k_text_mimes[i]) == 0) return true;
    return false;
}

// What this program put on the clipboard, and the window that offers it.
typedef struct { char *mime; uint32_t blob; } ClipItem;
typedef struct { uint8_t *data; size_t len; const uint8_t *from; } ClipBlob;
static struct {
    pthread_mutex_t   mu;
    const LinuxShell *owner;
    ClipItem          items[CLIP_ITEM_CAP];
    ClipBlob          blobs[CLIP_ITEM_CAP];
    uint32_t          n, blob_n;
    // The last thing read from another program: a caller asks for the length first.
    char             *last_mime;
    uint8_t          *last;
    size_t            last_len;
    uint64_t          last_ns;
} g_clip = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void clip_forget_last_locked(void) {
    free(g_clip.last_mime);
    free(g_clip.last);
    g_clip.last_mime = NULL;
    g_clip.last = NULL;
    g_clip.last_len = 0u;
}

static void clip_clear_locked(void) {
    for (uint32_t i = 0u; i < g_clip.n; i++) free(g_clip.items[i].mime);
    for (uint32_t i = 0u; i < g_clip.blob_n; i++) {
        ui_linux_scrub(g_clip.blobs[i].data, g_clip.blobs[i].len);
        free(g_clip.blobs[i].data);
    }
    memset(g_clip.items, 0, sizeof(g_clip.items));
    memset(g_clip.blobs, 0, sizeof(g_clip.blobs));
    g_clip.n = g_clip.blob_n = 0u;
    g_clip.owner = NULL;
}

// Another program copied something, or the window that offers this program's data closes.
static void clip_lost(const LinuxShell *s) {
    pthread_mutex_lock(&g_clip.mu);
    if (g_clip.owner == s) clip_clear_locked();
    clip_forget_last_locked();
    pthread_mutex_unlock(&g_clip.mu);
}

static bool clip_put_locked(const char *mime, uint32_t blob) {
    if (g_clip.n == CLIP_ITEM_CAP) return true;
    char *copy = strdup(mime);
    if (!copy) return false;
    g_clip.items[g_clip.n++] = (ClipItem){ .mime = copy, .blob = blob };
    return true;
}

static bool clip_store(const LinuxShell *owner, const BloodClipItem *items, uint32_t n) {
    pthread_mutex_lock(&g_clip.mu);
    clip_clear_locked();
    clip_forget_last_locked();
    bool ok = n <= CLIP_ITEM_CAP;
    int64_t text = -1;
    for (uint32_t i = 0u; ok && i < n; i++) {
        uint32_t at = 0u;
        while (at < g_clip.blob_n && !(g_clip.blobs[at].from == items[i].data && g_clip.blobs[at].len == items[i].len)) at++;
        if (at == g_clip.blob_n) {
            uint8_t *copy = malloc((size_t)items[i].len + 1u);
            if (!copy) { ok = false; break; }
            if (items[i].len > 0u) memcpy(copy, items[i].data, (size_t)items[i].len);
            g_clip.blobs[g_clip.blob_n++] = (ClipBlob){ .data = copy, .len = (size_t)items[i].len, .from = items[i].data };
        }
        ok = clip_put_locked(items[i].mime, at);
        if (text < 0 && is_text_mime(items[i].mime)) text = at;
    }
    // Programs ask for text under any of its names.
    for (size_t k = 0u; ok && text >= 0 && k < TEXT_MIMES; k++) {
        bool known = false;
        for (uint32_t i = 0u; i < g_clip.n; i++) known = known || strcmp(g_clip.items[i].mime, k_text_mimes[k]) == 0;
        if (!known) ok = clip_put_locked(k_text_mimes[k], (uint32_t)text);
    }
    for (uint32_t i = 0u; i < g_clip.blob_n; i++) g_clip.blobs[i].from = NULL;
    if (ok && n > 0u) g_clip.owner = owner;
    else clip_clear_locked();
    pthread_mutex_unlock(&g_clip.mu);
    return ok;
}

// A copy of this program's own data in `mime`, or NULL.
static uint8_t *clip_own_copy(const char *mime, size_t *len) {
    uint8_t *copy = NULL;
    pthread_mutex_lock(&g_clip.mu);
    for (uint32_t i = 0u; i < g_clip.n && !copy; i++) {
        if (strcmp(g_clip.items[i].mime, mime) != 0) continue;
        const ClipBlob *b = &g_clip.blobs[g_clip.items[i].blob];
        copy = malloc(b->len + 1u);
        if (!copy) break;
        memcpy(copy, b->data, b->len);
        *len = b->len;
    }
    pthread_mutex_unlock(&g_clip.mu);
    return copy;
}

static bool grow_append(uint8_t **buf, size_t *len, size_t *cap, const void *src, size_t n, size_t max) {
    if (n > max - *len) return false;
    if (n == 0u) return true;
    if (*len + n > *cap) {
        size_t next = *cap ? *cap : 65536u;
        while (next < *len + n) next *= 2u;
        uint8_t *p = realloc(*buf, next);
        if (!p) return false;
        *buf = p;
        *cap = next;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    return true;
}

static int hex_digit(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32u;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// The files of a `text/uri-list` as paths, each ended by NUL.
static char *paths_of_uris(const uint8_t *list, size_t len, uint32_t *out_len) {
    char *out = malloc(len + 2u);
    uint32_t n = 0u;
    for (size_t i = 0u; out && i < len;) {
        size_t end = i;
        while (end < len && list[end] != '\r' && list[end] != '\n' && list[end] != 0) end++;
        if (end - i > 7u && memcmp(list + i, "file://", 7u) == 0) {
            size_t at = i + 7u;
            // A host name may stand before the path.
            while (at < end && list[at] != '/') at++;
            for (; at < end; at++) {
                int hi = list[at] == '%' && at + 2u < end ? hex_digit(list[at + 1u]) : -1;
                int lo = hi >= 0 ? hex_digit(list[at + 2u]) : -1;
                if (lo >= 0 && hi * 16 + lo > 0) {
                    out[n++] = (char)(hi * 16 + lo);
                    at += 2u;
                } else {
                    out[n++] = (char)list[at];
                }
            }
            out[n++] = 0;
        }
        i = end + 1u;
    }
    *out_len = n;
    if (n == 0u) { free(out); out = NULL; }
    return out;
}

static bool take_drop_paths(LinuxShell *s, const uint8_t *list, size_t len) {
    uint32_t n = 0u;
    char *paths = paths_of_uris(list, len, &n);
    pthread_mutex_lock(&s->mu);
    free(s->drop_paths);
    s->drop_paths = paths;
    s->drop_len = n;
    pthread_mutex_unlock(&s->mu);
    return paths != NULL;
}

static void push_files(LinuxShell *s, uint32_t phase, double x_pt, double y_pt) {
    push_point(s, UI_EV_FILES, xkb_mods(s->xkb_st) | (phase << UI_BUTTON_SHIFT), x_pt, y_pt);
}

// --- Wayland ----------------------------------------------------------------------------------

typedef struct {
    struct wl_data_offer *offer;
    char                 *mimes[CLIP_MIME_CAP];
    uint32_t              n;
} WlOffer;

#define FRESH_CAP 8u
typedef struct {
    LinuxShell                    *owner;
    struct wl_data_device_manager *mgr;
    uint32_t                       mgr_ver;
    struct wl_data_device         *dev;
    struct wl_data_source         *src;
    WlOffer                        fresh[FRESH_CAP]; // announced, not yet named by a selection or a drag
    WlOffer                        sel, dnd;
    bool                           dnd_files;
    uint32_t                       last_serial;
    bool                           has_serial;
} WlClip;

static pthread_mutex_t g_wl_clip_mu = PTHREAD_MUTEX_INITIALIZER;
static WlClip          g_wl_clip[UI_MAX_WINDOWS];

static WlClip *wl_clip_find(const LinuxShell *s) {
    WlClip *found = NULL;
    pthread_mutex_lock(&g_wl_clip_mu);
    for (uint32_t i = 0u; s && i < UI_MAX_WINDOWS && !found; i++) if (g_wl_clip[i].owner == s) found = &g_wl_clip[i];
    pthread_mutex_unlock(&g_wl_clip_mu);
    return found;
}

static void offer_drop(WlOffer *o) {
    for (uint32_t i = 0u; i < o->n; i++) free(o->mimes[i]);
    if (o->offer) wl_data_offer_destroy(o->offer);
    memset(o, 0, sizeof(*o));
}

static bool offer_has(const WlOffer *o, const char *mime) {
    for (uint32_t i = 0u; i < o->n; i++) if (strcmp(o->mimes[i], mime) == 0) return true;
    return false;
}

static void fresh_remove(WlClip *cs, uint32_t at) {
    memmove(&cs->fresh[at], &cs->fresh[at + 1u], (FRESH_CAP - 1u - at) * sizeof(WlOffer));
    memset(&cs->fresh[FRESH_CAP - 1u], 0, sizeof(WlOffer));
}

static void wl_clip_release(const LinuxShell *s) {
    WlClip *cs = wl_clip_find(s);
    if (!cs) return;
    clip_lost(s);
    if (cs->src) wl_data_source_destroy(cs->src);
    offer_drop(&cs->sel);
    offer_drop(&cs->dnd);
    for (uint32_t i = 0u; i < FRESH_CAP; i++) offer_drop(&cs->fresh[i]);
    if (cs->dev && cs->mgr_ver >= 2u) wl_data_device_release(cs->dev);
    else if (cs->dev) wl_data_device_destroy(cs->dev);
    if (cs->mgr) wl_data_device_manager_destroy(cs->mgr);
    pthread_mutex_lock(&g_wl_clip_mu);
    memset(cs, 0, sizeof(*cs));
    pthread_mutex_unlock(&g_wl_clip_mu);
}

static void wl_clip_acquire(LinuxShell *s) {
    pthread_mutex_lock(&g_wl_clip_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) if (!g_wl_clip[i].owner) { g_wl_clip[i].owner = s; break; }
    pthread_mutex_unlock(&g_wl_clip_mu);
}

static void wl_clip_set_serial(const LinuxShell *s, uint32_t serial) {
    WlClip *cs = wl_clip_find(s);
    if (!cs) return;
    cs->last_serial = serial;
    cs->has_serial = true;
}

// The serial of the last key or button, which the compositor asks for before it moves or raises a window.
static bool wl_last_serial(const LinuxShell *s, uint32_t *serial) {
    WlClip *cs = wl_clip_find(s);
    if (!cs || !cs->has_serial) return false;
    *serial = cs->last_serial;
    return true;
}

static void offer_mime(void *d, struct wl_data_offer *offer, const char *mime) {
    WlClip *cs = d;
    for (uint32_t i = 0u; mime && i < FRESH_CAP; i++) {
        WlOffer *o = &cs->fresh[i];
        if (o->offer != offer || o->n == CLIP_MIME_CAP) continue;
        char *copy = strdup(mime);
        if (copy) o->mimes[o->n++] = copy;
    }
}
static void offer_actions(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_l = { .offer = offer_mime, .source_actions = offer_actions, .action = offer_actions };

static void dev_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *id) {
    (void)dev;
    WlClip *cs = d;
    if (!id) return;
    if (cs->fresh[FRESH_CAP - 1u].offer) {
        offer_drop(&cs->fresh[0]);
        fresh_remove(cs, 0u);
    }
    uint32_t at = 0u;
    while (cs->fresh[at].offer) at++;
    cs->fresh[at].offer = id;
    wl_data_offer_add_listener(id, &offer_l, cs);
}

static void take_fresh(WlClip *cs, struct wl_data_offer *id, WlOffer *into) {
    offer_drop(into);
    for (uint32_t i = 0u; id && i < FRESH_CAP; i++) {
        if (cs->fresh[i].offer != id) continue;
        *into = cs->fresh[i];
        fresh_remove(cs, i);
        return;
    }
}

// Reads what another program writes for `mime`. `patience` starts again whenever something came.
static uint8_t *offer_read(LinuxShell *s, const WlOffer *o, const char *mime, uint64_t patience, size_t max, size_t *out_len) {
    int fds[2];
    if (!o->offer || !offer_has(o, mime) || pipe(fds) != 0) return NULL;
    for (int i = 0; i < 2; i++) (void)fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    (void)fcntl(fds[0], F_SETFL, O_NONBLOCK);
    wl_data_offer_receive(o->offer, mime, fds[1]);
    close(fds[1]);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) {
        close(fds[0]);
        shell_die(s);
        return NULL;
    }
    uint8_t *buf = NULL, *chunk = malloc(65536u);
    size_t len = 0u, cap = 0u;
    bool eof = false;
    uint64_t deadline = mono_ns() + patience;
    while (chunk && !eof) {
        ssize_t got = read(fds[0], chunk, 65536u);
        if (got > 0) {
            if (!grow_append(&buf, &len, &cap, chunk, (size_t)got, max)) break;
            deadline = mono_ns() + patience;
        } else if (got == 0) {
            eof = true;
        } else if (errno != EINTR) {
            uint64_t now = mono_ns();
            if (errno != EAGAIN || now >= deadline) break;
            struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
            (void)poll(&pfd, 1, (int)((deadline - now + 999999uLL) / 1000000uLL));
        }
    }
    free(chunk);
    close(fds[0]);
    if (eof && len > 0u) { *out_len = len; return buf; }
    free(buf);
    return NULL;
}

static void drag_at(LinuxShell *s, wl_fixed_t x, wl_fixed_t y) {
    double us = (double)ui_scale_of(s);
    s->ptr_x = wl_fixed_to_double(x) / us;
    s->ptr_y = wl_fixed_to_double(y) / us;
}

static void dev_enter(void *d, struct wl_data_device *dev, uint32_t serial, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *id) {
    (void)dev; (void)sf;
    WlClip *cs = d;
    take_fresh(cs, id, &cs->dnd);
    cs->dnd_files = false;
    if (!id) return;
    bool files = offer_has(&cs->dnd, "text/uri-list");
    wl_data_offer_accept(id, serial, files ? "text/uri-list" : NULL);
    if (!files) return;
    if (cs->mgr_ver >= 3u) wl_data_offer_set_actions(id, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    size_t len = 0u;
    uint8_t *list = offer_read(cs->owner, &cs->dnd, "text/uri-list", DROP_WAIT, CLIP_TEXT_MAX, &len);
    cs->dnd_files = list && take_drop_paths(cs->owner, list, len);
    free(list);
    drag_at(cs->owner, x, y);
    if (cs->dnd_files) push_files(cs->owner, UI_FILES_OVER, cs->owner->ptr_x, cs->owner->ptr_y);
}

static void dev_leave(void *d, struct wl_data_device *dev) {
    (void)dev;
    WlClip *cs = d;
    if (cs->dnd_files) push_files(cs->owner, UI_FILES_LEAVE, -1000.0, -1000.0);
    cs->dnd_files = false;
    offer_drop(&cs->dnd);
}

static void dev_motion(void *d, struct wl_data_device *dev, uint32_t tm, wl_fixed_t x, wl_fixed_t y) {
    (void)dev; (void)tm;
    WlClip *cs = d;
    drag_at(cs->owner, x, y);
    if (cs->dnd_files) push_files(cs->owner, UI_FILES_OVER, cs->owner->ptr_x, cs->owner->ptr_y);
}

static void dev_drop(void *d, struct wl_data_device *dev) {
    (void)dev;
    WlClip *cs = d;
    if (cs->dnd_files) {
        push_files(cs->owner, UI_FILES_DROP, cs->owner->ptr_x, cs->owner->ptr_y);
        if (cs->mgr_ver >= 3u) wl_data_offer_finish(cs->dnd.offer);
    }
    cs->dnd_files = false;
    offer_drop(&cs->dnd);
}

static void dev_selection(void *d, struct wl_data_device *dev, struct wl_data_offer *id) {
    (void)dev;
    WlClip *cs = d;
    take_fresh(cs, id, &cs->sel);
    pthread_mutex_lock(&g_clip.mu);
    clip_forget_last_locked();
    pthread_mutex_unlock(&g_clip.mu);
}

static const struct wl_data_device_listener dev_l = {
    .data_offer = dev_offer, .enter = dev_enter, .leave = dev_leave, .motion = dev_motion, .drop = dev_drop, .selection = dev_selection,
};

// Another program takes the data on a thread of its own: a large picture must not hold up the window.
typedef struct { int fd; uint8_t *data; size_t len; } ClipSend;

static void *send_main(void *arg) {
    ClipSend *job = arg;
    // The other program may close early; the signal for that stays on this thread and ends with it.
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    (void)pthread_sigmask(SIG_BLOCK, &block, NULL);
    int fl = fcntl(job->fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(job->fd, F_SETFL, fl | O_NONBLOCK);
    uint64_t deadline = mono_ns() + CLIP_WRITE_WAIT;
    for (size_t off = 0u; off < job->len;) {
        ssize_t wr = write(job->fd, job->data + off, job->len - off);
        if (wr > 0) {
            off += (size_t)wr;
            deadline = mono_ns() + CLIP_WRITE_WAIT;
        } else if (wr < 0 && errno != EINTR) {
            uint64_t now = mono_ns();
            if (errno != EAGAIN || now >= deadline) break;
            struct pollfd pfd = { .fd = job->fd, .events = POLLOUT };
            (void)poll(&pfd, 1, (int)((deadline - now + 999999uLL) / 1000000uLL));
        }
    }
    close(job->fd);
    ui_linux_scrub(job->data, job->len);
    free(job->data);
    free(job);
    return NULL;
}

static void source_target(void *d, struct wl_data_source *src, const char *mime) { (void)d; (void)src; (void)mime; }
static void source_send(void *d, struct wl_data_source *src, const char *mime, int32_t fd) {
    WlClip *cs = d;
    ClipSend *job = calloc(1u, sizeof(*job));
    if (job && cs->src == src) job->data = clip_own_copy(mime, &job->len);
    pthread_t th;
    if (job && job->data) {
        job->fd = fd;
        if (pthread_create(&th, NULL, send_main, job) == 0) { pthread_detach(th); return; }
        free(job->data);
    }
    free(job);
    close(fd);
}
static void source_cancelled(void *d, struct wl_data_source *src) {
    WlClip *cs = d;
    if (cs->src == src) {
        cs->src = NULL;
        clip_lost(cs->owner);
    }
    wl_data_source_destroy(src);
}
static void source_done(void *d, struct wl_data_source *src) { (void)d; (void)src; }
static void source_action(void *d, struct wl_data_source *src, uint32_t a) { (void)d; (void)src; (void)a; }
static const struct wl_data_source_listener source_l = {
    .target = source_target, .send = source_send, .cancelled = source_cancelled,
    .dnd_drop_performed = source_done, .dnd_finished = source_done, .action = source_action,
};

static void wl_clip_ensure_device(LinuxShell *s) {
    WlClip *cs = wl_clip_find(s);
    if (!cs || cs->dev || !cs->mgr || !s->wl_seat) return;
    cs->dev = wl_data_device_manager_get_data_device(cs->mgr, s->wl_seat);
    if (cs->dev) wl_data_device_add_listener(cs->dev, &dev_l, cs);
}

// Offers what the store holds, or nothing.
static bool wl_clip_offer(LinuxShell *s) {
    WlClip *cs = wl_clip_find(s);
    if (!cs || !cs->dev || !cs->has_serial) return false;
    struct wl_data_source *src = NULL, *old = cs->src;
    pthread_mutex_lock(&g_clip.mu);
    if (g_clip.n > 0u) src = wl_data_device_manager_create_data_source(cs->mgr);
    if (src) wl_data_source_add_listener(src, &source_l, cs);
    for (uint32_t i = 0u; src && i < g_clip.n; i++) wl_data_source_offer(src, g_clip.items[i].mime);
    pthread_mutex_unlock(&g_clip.mu);
    cs->src = src;
    wl_data_device_set_selection(cs->dev, src, cs->last_serial);
    if (old) wl_data_source_destroy(old);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) { shell_die(s); return false; }
    return true;
}

// --- X11 --------------------------------------------------------------------------------------

typedef struct {
    LinuxShell *owner;
    xcb_atom_t clipboard, targets, incr, prop;
    // The answer being waited for.
    xcb_atom_t selection, target;
    bool       reading, done, ok, by_parts, progress;
    uint8_t   *buf;
    size_t     len, cap, max;
    // A drag over the window (XDND).
    xcb_atom_t dnd_enter, dnd_position, dnd_status, dnd_leave, dnd_drop, dnd_finished, dnd_selection, dnd_types, dnd_copy, uri_list;
    xcb_window_t dnd_from;
    bool       dnd_offered, dnd_files;
} X11Clip;

static pthread_mutex_t g_x11_clip_mu = PTHREAD_MUTEX_INITIALIZER;
static X11Clip         g_x11_clip[UI_MAX_WINDOWS];

static xcb_atom_t intern(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

static X11Clip *x11_clip_find(const LinuxShell *s) {
    X11Clip *found = NULL;
    pthread_mutex_lock(&g_x11_clip_mu);
    for (uint32_t i = 0u; s && i < UI_MAX_WINDOWS && !found; i++) if (g_x11_clip[i].owner == s) found = &g_x11_clip[i];
    pthread_mutex_unlock(&g_x11_clip_mu);
    return found;
}

static void x11_clip_acquire(LinuxShell *s) {
    X11Clip *cs = NULL;
    pthread_mutex_lock(&g_x11_clip_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS && !cs; i++) if (!g_x11_clip[i].owner) cs = &g_x11_clip[i];
    if (cs) cs->owner = s;
    pthread_mutex_unlock(&g_x11_clip_mu);
    if (!cs) return;
    cs->clipboard = intern(s->xcb, "CLIPBOARD");
    cs->targets = intern(s->xcb, "TARGETS");
    cs->incr = intern(s->xcb, "INCR");
    cs->prop = intern(s->xcb, "BLOOD_UI_CLIPBOARD");
    if (s->is_overlay || s->ignores_mouse) return;
    cs->dnd_enter = intern(s->xcb, "XdndEnter");
    cs->dnd_position = intern(s->xcb, "XdndPosition");
    cs->dnd_status = intern(s->xcb, "XdndStatus");
    cs->dnd_leave = intern(s->xcb, "XdndLeave");
    cs->dnd_drop = intern(s->xcb, "XdndDrop");
    cs->dnd_finished = intern(s->xcb, "XdndFinished");
    cs->dnd_selection = intern(s->xcb, "XdndSelection");
    cs->dnd_types = intern(s->xcb, "XdndTypeList");
    cs->dnd_copy = intern(s->xcb, "XdndActionCopy");
    cs->uri_list = intern(s->xcb, "text/uri-list");
    uint32_t version = 5u;
    xcb_change_property(s->xcb, XCB_PROP_MODE_REPLACE, s->xwin, intern(s->xcb, "XdndAware"), XCB_ATOM_ATOM, 32u, 1u, &version);
}

static void x11_clip_release(const LinuxShell *s) {
    X11Clip *cs = x11_clip_find(s);
    if (!cs) return;
    clip_lost(s);
    pthread_mutex_lock(&g_x11_clip_mu);
    free(cs->buf);
    memset(cs, 0, sizeof(*cs));
    pthread_mutex_unlock(&g_x11_clip_mu);
}

// Takes one answer out of the property. A long one comes in parts (INCR), and an empty part ends it.
static void x11_take_answer(LinuxShell *s, X11Clip *cs) {
    uint32_t at = 0u;
    for (;;) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(s->xcb,
            xcb_get_property(s->xcb, 0, s->xwin, cs->prop, XCB_GET_PROPERTY_TYPE_ANY, at, 1u << 20), NULL);
        if (!r) { cs->done = true; return; }
        if (r->type == cs->incr && !cs->by_parts) {
            cs->by_parts = cs->progress = true;
            free(r);
            break;
        }
        int n = xcb_get_property_value_length(r);
        uint32_t left = r->bytes_after;
        bool good = r->format == 8u && n >= 0 && grow_append(&cs->buf, &cs->len, &cs->cap, xcb_get_property_value(r), (size_t)n, cs->max);
        free(r);
        cs->progress = true;
        if (!good && !(cs->by_parts && n == 0)) { cs->done = true; break; }
        if (left > 0u) { at += (uint32_t)n / 4u; continue; }
        if (!cs->by_parts || (n == 0 && at == 0u)) cs->done = cs->ok = true;
        break;
    }
    // Deleting it asks the other program for the next part.
    xcb_delete_property(s->xcb, s->xwin, cs->prop);
    xcb_flush(s->xcb);
}

static uint8_t *x11_convert(LinuxShell *s, xcb_atom_t selection, xcb_atom_t target, uint64_t patience, size_t max, size_t *len) {
    X11Clip *cs = x11_clip_find(s);
    if (!cs || cs->reading || !target || !selection) return NULL;
    cs->reading = true;
    cs->done = cs->ok = cs->by_parts = cs->progress = false;
    cs->selection = selection;
    cs->target = target;
    cs->max = max;
    xcb_delete_property(s->xcb, s->xwin, cs->prop);
    xcb_convert_selection(s->xcb, s->xwin, selection, target, cs->prop, XCB_CURRENT_TIME);
    xcb_flush(s->xcb);
    uint64_t deadline = mono_ns() + patience;
    for (;;) {
        pump_x11(s);
        if (xcb_connection_has_error(s->xcb)) { shell_die(s); break; }
        uint64_t now = mono_ns();
        if (cs->progress) { cs->progress = false; deadline = now + patience; }
        if (cs->done || now >= deadline) break;
        struct pollfd pfd = { .fd = xcb_get_file_descriptor(s->xcb), .events = POLLIN };
        int ms = (int)((deadline - now + 999999uLL) / 1000000uLL);
        (void)poll(&pfd, 1, ms > 50 ? 50 : ms);
    }
    cs->reading = false;
    uint8_t *buf = cs->ok ? cs->buf : NULL;
    *len = cs->len;
    if (!buf) free(cs->buf);
    cs->buf = NULL;
    cs->len = cs->cap = 0u;
    return buf;
}

static bool x11_clip_offer(LinuxShell *s) {
    X11Clip *cs = x11_clip_find(s);
    if (!cs || !cs->clipboard) return false;
    pthread_mutex_lock(&g_clip.mu);
    bool any = g_clip.n > 0u;
    pthread_mutex_unlock(&g_clip.mu);
    xcb_set_selection_owner(s->xcb, any ? s->xwin : XCB_WINDOW_NONE, cs->clipboard, XCB_CURRENT_TIME);
    return xcb_flush(s->xcb) > 0 && !xcb_connection_has_error(s->xcb);
}

// Another program wants what this one copied.
static void x11_clip_answer(LinuxShell *s, X11Clip *cs, const xcb_selection_request_event_t *sr) {
    xcb_selection_notify_event_t notify = {
        .response_type = XCB_SELECTION_NOTIFY, .time = sr->time, .requestor = sr->requestor,
        .selection = sr->selection, .target = sr->target, .property = XCB_ATOM_NONE,
    };
    xcb_atom_t prop = sr->property ? sr->property : sr->target;
    xcb_atom_t atoms[CLIP_ITEM_CAP + 1u] = { cs->targets };
    char *names[CLIP_ITEM_CAP] = { NULL };
    uint32_t n = 0u;
    pthread_mutex_lock(&g_clip.mu);
    if (g_clip.owner == s && sr->selection == cs->clipboard) for (; n < g_clip.n; n++) names[n] = strdup(g_clip.items[n].mime);
    pthread_mutex_unlock(&g_clip.mu);
    const char *wanted = NULL;
    for (uint32_t i = 0u; i < n; i++) {
        atoms[i + 1u] = names[i] ? intern(s->xcb, names[i]) : XCB_ATOM_NONE;
        if (names[i] && atoms[i + 1u] == sr->target) wanted = names[i];
    }
    size_t len = 0u;
    uint8_t *data = wanted ? clip_own_copy(wanted, &len) : NULL;
    if (n > 0u && sr->target == cs->targets) {
        xcb_change_property(s->xcb, XCB_PROP_MODE_REPLACE, sr->requestor, prop, XCB_ATOM_ATOM, 32u, n + 1u, atoms);
        notify.property = prop;
    } else if (data) {
        // Longer data than one request takes is appended piece by piece.
        uint64_t room = (uint64_t)xcb_get_maximum_request_length(s->xcb) * 4uLL;
        size_t step = room > 65536uLL ? (size_t)(room - 1024uLL) : 32768u, off = 0u;
        do {
            size_t part = len - off < step ? len - off : step;
            xcb_change_property(s->xcb, off == 0u ? XCB_PROP_MODE_REPLACE : XCB_PROP_MODE_APPEND, sr->requestor, prop, sr->target, 8u, (uint32_t)part, data + off);
            off += part;
        } while (off < len);
        notify.property = prop;
    }
    free(data);
    for (uint32_t i = 0u; i < n; i++) free(names[i]);
    xcb_send_event(s->xcb, 0, sr->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&notify);
    xcb_flush(s->xcb);
}

static void x11_dnd_send(LinuxShell *s, const X11Clip *cs, xcb_atom_t type, uint32_t flags, xcb_atom_t action) {
    xcb_client_message_event_t cm = { .response_type = XCB_CLIENT_MESSAGE, .format = 32, .window = cs->dnd_from, .type = type };
    cm.data.data32[0] = s->xwin;
    cm.data.data32[1] = flags;
    cm.data.data32[type == cs->dnd_status ? 4 : 2] = action;
    xcb_send_event(s->xcb, 0, cs->dnd_from, XCB_EVENT_MASK_NO_EVENT, (const char *)&cm);
    xcb_flush(s->xcb);
}

static bool x11_dnd_message(LinuxShell *s, X11Clip *cs, const xcb_client_message_event_t *cm) {
    if (!cs->dnd_enter || cm->format != 32u) return false;
    const uint32_t *d = cm->data.data32;
    if (cm->type == cs->dnd_enter) {
        cs->dnd_from = d[0];
        cs->dnd_files = false;
        cs->dnd_offered = d[2] == cs->uri_list || d[3] == cs->uri_list || d[4] == cs->uri_list;
        if ((d[1] & 1u) != 0u) {
            xcb_get_property_reply_t *r = xcb_get_property_reply(s->xcb, xcb_get_property(s->xcb, 0, cs->dnd_from, cs->dnd_types, XCB_ATOM_ATOM, 0u, 1024u), NULL);
            const xcb_atom_t *types = r ? xcb_get_property_value(r) : NULL;
            for (int i = 0; r && i < xcb_get_property_value_length(r) / 4; i++) if (types[i] == cs->uri_list) cs->dnd_offered = true;
            free(r);
        }
    } else if (cm->type == cs->dnd_position) {
        cs->dnd_from = d[0];
        if (cs->dnd_offered && !cs->dnd_files) {
            size_t len = 0u;
            uint8_t *list = x11_convert(s, cs->dnd_selection, cs->uri_list, DROP_WAIT, CLIP_TEXT_MAX, &len);
            cs->dnd_offered = cs->dnd_files = list && take_drop_paths(s, list, len);
            free(list);
        }
        xcb_translate_coordinates_reply_t *tr = xcb_translate_coordinates_reply(s->xcb,
            xcb_translate_coordinates(s->xcb, s->xroot, s->xwin, (int16_t)(d[2] >> 16), (int16_t)(d[2] & 0xFFFFu)), NULL);
        if (tr) {
            s->ptr_x = tr->dst_x / effective_scale(s);
            s->ptr_y = tr->dst_y / effective_scale(s);
        }
        free(tr);
        x11_dnd_send(s, cs, cs->dnd_status, cs->dnd_files ? 3u : 0u, cs->dnd_files ? cs->dnd_copy : XCB_ATOM_NONE);
        if (cs->dnd_files) push_files(s, UI_FILES_OVER, s->ptr_x, s->ptr_y);
    } else if (cm->type == cs->dnd_leave || cm->type == cs->dnd_drop) {
        bool drop = cm->type == cs->dnd_drop;
        if (cs->dnd_files) push_files(s, drop ? UI_FILES_DROP : UI_FILES_LEAVE, drop ? s->ptr_x : -1000.0, drop ? s->ptr_y : -1000.0);
        if (drop) x11_dnd_send(s, cs, cs->dnd_finished, cs->dnd_files ? 1u : 0u, cs->dnd_files ? cs->dnd_copy : XCB_ATOM_NONE);
        cs->dnd_files = cs->dnd_offered = false;
        cs->dnd_from = XCB_WINDOW_NONE;
    } else {
        return false;
    }
    return true;
}

// Whether the event was about the clipboard or a drag.
static bool x11_clip_event(LinuxShell *s, const xcb_generic_event_t *ev) {
    X11Clip *cs = x11_clip_find(s);
    if (!cs) return false;
    switch (ev->response_type & 0x7Fu) {
        case XCB_CLIENT_MESSAGE:
            return x11_dnd_message(s, cs, (const xcb_client_message_event_t *)ev);
        case XCB_SELECTION_CLEAR:
            if (((const xcb_selection_clear_event_t *)ev)->selection == cs->clipboard) clip_lost(s);
            return true;
        case XCB_SELECTION_REQUEST:
            x11_clip_answer(s, cs, (const xcb_selection_request_event_t *)ev);
            return true;
        case XCB_SELECTION_NOTIFY: {
            const xcb_selection_notify_event_t *sn = (const xcb_selection_notify_event_t *)ev;
            if (!cs->reading || sn->selection != cs->selection || sn->target != cs->target) return true;
            if (sn->property == XCB_ATOM_NONE) cs->done = true;
            else x11_take_answer(s, cs);
            return true;
        }
        case XCB_PROPERTY_NOTIFY: {
            const xcb_property_notify_event_t *pn = (const xcb_property_notify_event_t *)ev;
            if (!cs->reading || !cs->by_parts || pn->window != s->xwin || pn->atom != cs->prop || pn->state != XCB_PROPERTY_NEW_VALUE) return false;
            x11_take_answer(s, cs);
            return true;
        }
        default: return false;
    }
}

// --- Both -------------------------------------------------------------------------------------

static bool clip_offer(LinuxShell *s) {
    return s->kind == UI_SURFACE_WAYLAND ? wl_clip_offer(s) : x11_clip_offer(s);
}

// Takes in what waits on the window's connection: the selection of this moment, not that of the last turn.
static void clip_catch_up(LinuxShell *s) {
    if (s->kind == UI_SURFACE_XCB) pump_x11(s);
    else if (wl_display_dispatch_pending(s->wl_dpy) < 0 || !wayland_wait(s, 0, 0) || wl_display_dispatch_pending(s->wl_dpy) < 0) shell_die(s);
}

// Whether this program owns the clipboard, after its window heard whether it lost it.
static bool clip_is_ours(void) {
    pthread_mutex_lock(&g_clip.mu);
    const LinuxShell *own = g_clip.owner;
    pthread_mutex_unlock(&g_clip.mu);
    uint64_t host = 0uLL;
    pthread_mutex_lock(&g_linux_slot_mu);
    for (uint32_t i = 0u; own && i < UI_MAX_WINDOWS; i++) if (g_linux_shell_at[i] == own) host = g_linux_slot_handle[i];
    pthread_mutex_unlock(&g_linux_slot_mu);
    if (host != 0uLL) {
        BORROW_SHELL(o, host);
        if (o && !o->dead) clip_catch_up(o);
    }
    pthread_mutex_lock(&g_clip.mu);
    bool ours = g_clip.owner != NULL;
    pthread_mutex_unlock(&g_clip.mu);
    return ours;
}

// The data in the first of `mimes` there is. The caller frees it.
static uint8_t *clip_read(LinuxShell *s, const char *const *mimes, size_t mime_n, uint64_t patience, size_t max, size_t *len) {
    bool ours = clip_is_ours();
    if (!ours) clip_catch_up(s);
    uint8_t *data = NULL;
    for (size_t i = 0u; i < mime_n && !data && !s->dead; i++) {
        if (ours) {
            data = clip_own_copy(mimes[i], len);
        } else if (s->kind == UI_SURFACE_WAYLAND) {
            WlClip *cs = wl_clip_find(s);
            data = cs ? offer_read(s, &cs->sel, mimes[i], patience, max, len) : NULL;
        } else {
            X11Clip *cs = x11_clip_find(s);
            data = cs ? x11_convert(s, cs->clipboard, intern(s->xcb, mimes[i]), patience, max, len) : NULL;
        }
    }
    return data;
}

// Copies out what was read and answers its length. A caller asks for the length first, so the data waits a moment for the
// second call.
static uint64_t clip_get(LinuxShell *s, const char *name, const char *const *mimes, size_t mime_n, uint64_t patience, size_t max, uint8_t *out, uint64_t cap) {
    pthread_mutex_lock(&g_clip.mu);
    bool known = g_clip.last && strcmp(g_clip.last_mime, name) == 0 && mono_ns() - g_clip.last_ns <= CLIP_KEEP_NS;
    pthread_mutex_unlock(&g_clip.mu);
    size_t len = 0u;
    uint8_t *data = known ? NULL : clip_read(s, mimes, mime_n, patience, max, &len);
    if (!known && !data) return 0uLL;
    pthread_mutex_lock(&g_clip.mu);
    if (data) {
        clip_forget_last_locked();
        g_clip.last_mime = strdup(name);
        g_clip.last = data;
        g_clip.last_len = len;
        g_clip.last_ns = mono_ns();
        if (!g_clip.last_mime) clip_forget_last_locked();
    }
    uint64_t got = g_clip.last_len;
    if (g_clip.last && out && got > 0uLL && cap >= got) {
        memcpy(out, g_clip.last, (size_t)got);
        clip_forget_last_locked();
    }
    pthread_mutex_unlock(&g_clip.mu);
    return got;
}

// The window with the keyboard, or else any on screen: 0 without one.
static uint64_t clip_window(void) {
    uint64_t host = 0uLL;
    pthread_mutex_lock(&g_linux_slot_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        const LinuxShell *s = g_linux_shell_at[i];
        if (!s || s->kind == UI_SURFACE_HEADLESS || atomic_load_explicit(&s->dead, memory_order_acquire)) continue;
        if (host == 0uLL || s->focused) host = g_linux_slot_handle[i];
        if (s->focused) break;
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
    return host;
}

uint64_t blood_linux_clip_set(const BloodClipItem *items, uint32_t n) {
    if (n > CLIP_ITEM_CAP || (n > 0u && !items)) return 0uLL;
    for (uint32_t i = 0u; i < n; i++) {
        if (!items[i].mime || !items[i].mime[0] || (items[i].len > 0u && !items[i].data) || items[i].len > CLIP_MAX) return 0uLL;
    }
    BORROW_SHELL(s, clip_window());
    if (!s || s->dead || !clip_store(s, items, n)) return 0uLL;
    return clip_offer(s) ? 1uLL : 0uLL;
}

uint64_t blood_linux_clip_get(const char *mime, uint8_t *out, uint64_t cap) {
    if (!mime || !mime[0]) return 0uLL;
    BORROW_SHELL(s, clip_window());
    return s && !s->dead ? clip_get(s, mime, &mime, 1u, CLIP_WAIT, CLIP_MAX, out, cap) : 0uLL;
}

// Headless shells return 0 to match macOS (!s->window) and Windows (s->headless) data-loss guards.
uint64_t blood_ui_clipboard_read(uint64_t host, uint8_t *out, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS) return 0uLL;
    uint64_t len = clip_get(s, "text", k_text_mimes, TEXT_MIMES, CLIP_TEXT_WAIT, CLIP_TEXT_MAX, out, cap);
    return out && cap > 0uLL && len > cap ? 0uLL : len;
}

uint64_t blood_ui_clipboard_write(uint64_t host, const uint8_t *text, uint64_t len) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS || (len > 0uLL && !text) || len > CLIP_TEXT_MAX) return 0uLL;
    if (len > 0uLL && ui_utf8_clamp(text, (size_t)len, (size_t)len) != (size_t)len) return 0uLL;
    BloodClipItem item = { .mime = k_text_mimes[0], .data = text, .len = len };
    if (!clip_store(s, &item, len > 0uLL ? 1u : 0u)) return 0uLL;
    return clip_offer(s) ? 1uLL : 0uLL;
}
