// In-process native Linux shell dispatcher for ui (pkg/ui/linux/shell_linux.c), the counterpart
// of mac/shell_mac.m behind the same entry points. Owns the generation-tagged handle table,
// coalescing event inbox, wake pipe, shared XKB key decoding, scale snapping, headless runner,
// and public blood_linux_* / blood_ui_* entry points; delegates protocol specifics to
// wayland_linux.c (Wayland xdg-shell + text-input-v3) and x11_linux.c (XCB + RandR).
#define _POSIX_C_SOURCE 200809L
#include "ui_linux.h"
#include "../ui_ime.h"
#include "../ui_inbox.h"

UI_LINUX_DEP_LIB("wayland-client");
UI_LINUX_DEP_LIB("wayland-cursor");
UI_LINUX_DEP_LIB("xkbcommon");
UI_LINUX_DEP_LIB("xcb");
#if defined(__has_include)
#  if __has_include(<xcb/randr.h>)
#    define UI_LINUX_HAS_XRANDR 1
#    include <xcb/randr.h>
UI_LINUX_DEP_LIB("xcb-randr");
#  endif
#endif
#ifndef UI_LINUX_HAS_XRANDR
#  define UI_LINUX_HAS_XRANDR 0
#endif
#ifndef UI_LINUX_A11Y_ENABLED
#define UI_LINUX_A11Y_ENABLED 0
#endif
#include "../ui_clips.h"
#include "../ui_host_table.h"
#include "../ui_shell_core.h"

#ifndef UI_LINUX_SHELL_SEPARATE_TU
#define UI_LINUX_SHELL_UNITY 1
#endif
#include "shell_linux.h"
#include "window_linux.h"
#include <sys/eventfd.h>

_Static_assert(EV_TICK == UI_INBOX_EV_TICK, "EV_TICK must match UI_INBOX_EV_TICK");
_Static_assert(EV_RESIZE == UI_INBOX_EV_RESIZE, "EV_RESIZE must match UI_INBOX_EV_RESIZE");
_Static_assert(EV_MOVE == UI_INBOX_EV_MOVE, "EV_MOVE must match UI_INBOX_EV_MOVE");
_Static_assert(EV_DOWN == UI_INBOX_EV_DOWN, "EV_DOWN must match UI_INBOX_EV_DOWN");
_Static_assert(EV_UP == UI_INBOX_EV_UP, "EV_UP must match UI_INBOX_EV_UP");
_Static_assert(EV_SCROLL == UI_INBOX_EV_SCROLL, "EV_SCROLL must match UI_INBOX_EV_SCROLL");
_Static_assert(EV_KEY == UI_INBOX_EV_KEY, "EV_KEY must match UI_INBOX_EV_KEY");
_Static_assert(EV_TEXT == UI_INBOX_EV_TEXT, "EV_TEXT must match UI_INBOX_EV_TEXT");
_Static_assert(EV_QUIT == UI_INBOX_EV_QUIT, "EV_QUIT must match UI_INBOX_EV_QUIT");

static UiHostTable g_shells = UI_HOST_TABLE_INIT;

#define BORROW_SHELL(var, host) UI_HOST_BORROW(LinuxShell, var, &g_shells, (host))

static _Thread_local bool tl_linux_in_live_cb = false;

// Leaf lock guarding the per-slot generation handle, shell pointer and synthetic resize flag, so a
// slot lookup can read or update s->core live-poll depth without pinning s's lifetime. Lock order is
// always s->mu -> g_linux_slot_mu; never take s->mu or g_shells here.
static pthread_mutex_t g_linux_slot_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_linux_slot_handle[UI_MAX_WINDOWS];
static LinuxShell *g_linux_shell_at[UI_MAX_WINDOWS];
static bool g_linux_resize_synthetic[UI_MAX_WINDOWS];
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
static pthread_mutex_t g_linux_a11y_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

static uint32_t linux_host_slot(uint64_t host) {
    uint32_t slot = 0u;
    if (!ui_host_table_decode(host, &slot) || slot >= UI_MAX_WINDOWS) return UI_MAX_WINDOWS;
    return slot;
}

static void linux_clear_resize_synthetic(const LinuxShell *s) {
    if (!s) return;
    pthread_mutex_lock(&g_linux_slot_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        if (g_linux_shell_at[i] == s) g_linux_resize_synthetic[i] = false;
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
}

static void linux_set_resize_synthetic(uint64_t host, const LinuxShell *s, bool val) {
    if (!s) return;
    uint32_t slot = linux_host_slot(host);
    pthread_mutex_lock(&g_linux_slot_mu);
    if (slot < UI_MAX_WINDOWS && g_linux_slot_handle[slot] == host && g_linux_shell_at[slot] == s) {
        g_linux_resize_synthetic[slot] = val;
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
}

static bool linux_is_resize_synthetic(uint64_t host, const LinuxShell *s) {
    uint32_t slot = linux_host_slot(host);
    bool val = false;
    pthread_mutex_lock(&g_linux_slot_mu);
    if (slot < UI_MAX_WINDOWS && g_linux_slot_handle[slot] == host && g_linux_shell_at[slot] == s) {
        val = g_linux_resize_synthetic[slot];
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
    return val;
}

static bool ring_has_resize(const HostEvent *ring, uint32_t head, uint32_t tail) {
    for (uint32_t i = head; i != tail; i = (i + 1u) % INBOX_CAP) {
        if (ring[i].kind == EV_RESIZE) return true;
    }
    return false;
}

static void stamp_ring_resizes(HostEvent *ring, uint32_t head, uint32_t tail, int32_t a, int32_t b) {
    for (uint32_t i = head; i != tail; i = (i + 1u) % INBOX_CAP) {
        if (ring[i].kind != EV_RESIZE) continue;
        ring[i].a = a;
        ring[i].b = b;
    }
}

// Gives every queued resize the newest size, so the last one delivered carries it whichever
// queue goes first.
static void stamp_resizes_locked(LinuxShell *s, int32_t a, int32_t b) {
    stamp_ring_resizes(s->inbox, s->head, s->tail, a, b);
    stamp_ring_resizes(s->posts.ring, s->posts.head, s->posts.tail, a, b);
}

// With resizes in one queue alone, each keeps its own size.
static void order_resize_locked(LinuxShell *s, HostEvent ev) {
    if (ring_has_resize(s->inbox, s->head, s->tail)
        && ring_has_resize(s->posts.ring, s->posts.head, s->posts.tail)) {
        stamp_resizes_locked(s, ev.a, ev.b);
    }
}

static bool linux_live_enter(uint64_t host) {
    if (host == 0uLL) return false;
    uint32_t slot = linux_host_slot(host);
    if (slot >= UI_MAX_WINDOWS) return false;
    bool ok = false;
    {
        BORROW_SHELL(s, host);
        if (s) {
            pthread_mutex_lock(&g_linux_slot_mu);
            if (g_linux_slot_handle[slot] == host && g_linux_shell_at[slot] == s) {
                ok = ui_shell_core_live_enter(&s->core);
            }
            pthread_mutex_unlock(&g_linux_slot_mu);
        }
    }
    return ok;
}

static void linux_live_leave(uint64_t host) {
    uint32_t slot = linux_host_slot(host);
    if (slot >= UI_MAX_WINDOWS) return;
    pthread_mutex_lock(&g_linux_slot_mu);
    if (g_linux_slot_handle[slot] == host && g_linux_shell_at[slot] != NULL) {
        (void)ui_shell_core_live_leave(&g_linux_shell_at[slot]->core);
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
}

static bool linux_live_is_active(uint64_t host, const LinuxShell *s) {
    uint32_t slot = linux_host_slot(host);
    bool active = false;
    pthread_mutex_lock(&g_linux_slot_mu);
    if (slot < UI_MAX_WINDOWS) {
        active = (g_linux_slot_handle[slot] == host && g_linux_shell_at[slot] == s &&
                  ui_shell_core_live_active(&s->core));
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
    return active;
}

UI_LINUX_INTERNAL uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000uLL + (uint64_t)ts.tv_nsec;
}

static bool push_ring_locked(HostEvent *ring, uint32_t head, uint32_t *tail, HostEvent ev) {
    if (head != *tail) {
        HostEvent *prev = &ring[(*tail + INBOX_CAP - 1u) % INBOX_CAP];
        if (ev.kind == EV_RESIZE && prev->kind == EV_RESIZE && prev->mods == ev.mods) {
            prev->a = ev.a;
            prev->b = ev.b;
            prev->t_ns = ev.t_ns;
            return true;
        }
        if (ev.kind == EV_MOVE && prev->kind == EV_MOVE && prev->mods == ev.mods) {
            prev->a = ev.a;
            prev->b = ev.b;
            prev->t_ns = ev.t_ns;
            return true;
        }
        if (ev.kind == EV_TICK
            && prev->kind == EV_TICK && prev->mods == ev.mods && prev->a == ev.a && prev->b == ev.b) {
            prev->t_ns = ev.t_ns;
            return true;
        }
    }
    uint32_t next = (*tail + 1u) % INBOX_CAP;
    if (next == head) {
        if (ev.kind == EV_QUIT) return false;
        if (!ui_inbox_is_never_drop(ev.kind)) return false;
        if (!ui_inbox_evict_one(ring, INBOX_CAP, head, tail)) return false;
        next = (*tail + 1u) % INBOX_CAP;
    }
    ring[*tail] = ev;
    *tail = next;
    return true;
}

static bool push_core_locked(LinuxShell *s, HostEvent ev) {
    bool queued = push_ring_locked(s->inbox, s->head, &s->tail, ev);
    if (ev.kind == EV_RESIZE) {
        // The window has this size even when the event finds no room, so none queued may keep an older one.
        if (!queued) stamp_resizes_locked(s, ev.a, ev.b);
        else order_resize_locked(s, ev);
        linux_clear_resize_synthetic(s);
    }
    return queued;
}

static bool push_locked(LinuxShell *s, HostEvent ev) {
    if (ev.kind == EV_QUIT) {
        if (!s->quit_pending && push_core_locked(s, ev)) return true;
        ui_inbox_latch_quit(&s->quit_pending, &s->quit_pending_mods, &s->quit_pending_ns, ev.mods, ev.t_ns);
        return true;
    }
    return push_core_locked(s, ev);
}

static bool flush_quit_locked(LinuxShell *s) {
    if (!s->quit_pending) return false;
    if (push_core_locked(s, (HostEvent){ .kind = EV_QUIT, .mods = s->quit_pending_mods, .t_ns = s->quit_pending_ns })) {
        s->quit_pending = false;
        s->quit_pending_mods = 0u;
        s->quit_pending_ns = 0uLL;
        return true;
    }
    return false;
}

static bool repaint_live_locked(const LinuxShell *s) {
    return s->repaint_pending && !atomic_load_explicit(&s->dead, memory_order_acquire)
        && s->w_pt > 0u && s->h_pt > 0u;
}

// Caller holds s->mu. A queued resize that stands in for a repaint follows the window's size too.
static void linux_patch_synthetic_resize_locked(uint64_t host, LinuxShell *s) {
    if (!s || !(repaint_live_locked(s) || linux_is_resize_synthetic(host, s))) return;
    stamp_resizes_locked(s, (int32_t)(s->w_pt * 16u), (int32_t)(s->h_pt * 16u));
}

static bool repaint_ready_locked(const LinuxShell *s) {
    return repaint_live_locked(s) && ui_shell_core_is_visible(&s->core);
}

static bool resize_queued_locked(const LinuxShell *s) {
    return ring_has_resize(s->inbox, s->head, s->tail)
        || ring_has_resize(s->posts.ring, s->posts.head, s->posts.tail);
}

// A queued resize repaints too, so the repaint leaves it to go in its own place.
static bool repaint_due_locked(const LinuxShell *s) {
    return repaint_ready_locked(s) && !resize_queued_locked(s);
}

// With no shell event waiting, every queued post is older than the next one to arrive.
// Runs on posting threads too, so it reads only what s->mu guards.
static void sync_post_lead_locked(LinuxShell *s) {
    if (s->head != s->tail || s->repaint_pending) return;
    LinuxPosts *p = &s->posts;
    p->lead = (p->tail + INBOX_CAP - p->head) % INBOX_CAP + (p->quit_pending ? 1u : 0u);
}

// A quit latches only while the ring is full, so the next pop always has room to queue it.
static bool post_locked(LinuxShell *s, HostEvent ev) {
    LinuxPosts *p = &s->posts;
    if ((ev.kind == EV_QUIT && p->quit_pending) || !push_ring_locked(p->ring, p->head, &p->tail, ev)) {
        if (ev.kind != EV_QUIT) return false;
        ui_inbox_latch_quit(&p->quit_pending, &p->quit_pending_mods, &p->quit_pending_ns, ev.mods, ev.t_ns);
    } else if (ev.kind == EV_RESIZE) {
        order_resize_locked(s, ev);
        linux_clear_resize_synthetic(s);
    }
    sync_post_lead_locked(s);
    return true;
}

static HostEvent pop_post_locked(LinuxShell *s) {
    LinuxPosts *p = &s->posts;
    HostEvent ev = p->ring[p->head];
    p->head = (p->head + 1u) % INBOX_CAP;
    if (p->lead > 0u) p->lead--;
    if (p->quit_pending) {
        (void)push_ring_locked(p->ring, p->head, &p->tail, (HostEvent){
            .kind = EV_QUIT, .mods = p->quit_pending_mods, .t_ns = p->quit_pending_ns });
        p->quit_pending = false;
    }
    return ev;
}

// Adoption drops the previous owner's posts, but never a quit.
static void drop_posts_locked(LinuxShell *s) {
    LinuxPosts *p = &s->posts;
    while (p->head != p->tail) {
        HostEvent ev = pop_post_locked(s);
        if (ev.kind == EV_QUIT) {
            ui_inbox_latch_quit(&s->quit_pending, &s->quit_pending_mods, &s->quit_pending_ns, ev.mods, ev.t_ns);
        }
    }
    p->lead = 0u;
}

static void push(LinuxShell *s, HostEvent ev) {
    pthread_mutex_lock(&s->mu);
    (void)push_locked(s, ev);
    pthread_mutex_unlock(&s->mu);
}

static void signal_wake(LinuxShell *s) {
    if (!s || s->wake_fds[1] < 0) return;
    if (!ui_shell_wake_claim(&s->core.wake)) return;
    uint8_t one = 1u;
    for (;;) {
        ssize_t wr = write(s->wake_fds[1], &one, 1);
        if (wr == 1) return;
        if (wr < 0 && errno == EINTR) continue;
        if (!(wr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            ui_shell_wake_cancel(&s->core.wake);
        }
        return;
    }
}

static void wake_shell_for_close(void *ptr) {
    LinuxShell *s = (LinuxShell *)ptr;
    if (!s) return;
    if (s->mu_init) {
        pthread_mutex_lock(&s->mu);
        (void)ui_shell_core_begin_close(&s->core);
        pthread_mutex_unlock(&s->mu);
    } else {
        (void)ui_shell_core_begin_close(&s->core);
    }
    if (s->wake_fds[1] >= 0) {
        uint8_t one = 1u;
        for (;;) {
            ssize_t wr = write(s->wake_fds[1], &one, 1);
            if (wr == 1 || (wr < 0 && errno != EINTR)) break;
        }
    }
}

// Drain the pipe before clearing the wake flag so a byte written by a concurrent signal_wake after
// the clear cannot be consumed while the wake stays pending (lost-wake race). Every caller checks
// the inbox before it sleeps again, so any post coalesced before the clear is still observed.
UI_LINUX_INTERNAL void drain_wake(LinuxShell *s) {
    if (!s) return;
    if (s->wake_fds[0] >= 0) {
        uint8_t buf[64];
        for (;;) {
            ssize_t rd = read(s->wake_fds[0], buf, sizeof(buf));
            if (rd > 0) continue;
            if (rd < 0 && errno == EINTR) continue;
            break;
        }
    }
    ui_shell_wake_clear(&s->core.wake);
}

// Keyboard focus reaching or leaving the window, sent once per change as the Mac's key-window events.
UI_LINUX_INTERNAL void set_focus(LinuxShell *s, bool on) {
    compose_reset(s);
    if (s->focused == on) return;
    s->focused = on;
    push(s, (HostEvent){ .kind = on ? EV_FOCUS : EV_BLUR, .t_ns = mono_ns() });
}

UI_LINUX_INTERNAL int32_t clamp_fp16(double v) {
    if (!isfinite(v)) return 0;
    double scaled = v * 16.0;
    if (scaled < -160000000.0) return -160000000;
    if (scaled > 160000000.0) return 160000000;
    return (int32_t)llround(scaled);
}

UI_LINUX_INTERNAL void push_point(LinuxShell *s, uint32_t kind, uint32_t mods, double x_pt, double y_pt) {
    push(s, (HostEvent){ .kind = kind, .mods = mods, .a = clamp_fp16(x_pt), .b = clamp_fp16(y_pt), .t_ns = mono_ns() });
}

UI_LINUX_INTERNAL float ui_scale_of(const LinuxShell *s) {
    return (s && s->ui_scale > 0.0f) ? s->ui_scale : 1.0f;
}

UI_LINUX_INTERNAL float effective_scale(const LinuxShell *s) {
    float bs = (s && s->scale > 0.0f) ? s->scale : 1.0f;
    return bs * ui_scale_of(s);
}

static uint32_t clamp_side(double v) { return !(v >= 1.0) ? 1u : (v > 16384.0 ? 16384u : (uint32_t)v); }

// The surface that holds the points the app asked for.
UI_LINUX_INTERNAL void surface_from_points(LinuxShell *s) {
    double k = s->kind == UI_SURFACE_WAYLAND ? ui_scale_of(s) : effective_scale(s);
    s->surf_w = clamp_side(round((double)s->w_pt * k));
    s->surf_h = clamp_side(round((double)s->h_pt * k));
}

UI_LINUX_INTERNAL void resize_gpu_for_shell(LinuxShell *s) {
    if (!s || !s->gpu) return;
    uint32_t pw = 0u, ph = 0u; // headless: from the points
    if (s->kind == UI_SURFACE_WAYLAND) {
        wayland_apply_size(s);
        pw = clamp_side(floor((double)s->surf_w * (double)s->scale + 0.5));
        ph = clamp_side(floor((double)s->surf_h * (double)s->scale + 0.5));
    } else if (s->kind == UI_SURFACE_XCB) {
        pw = s->surf_w;
        ph = s->surf_h;
    }
    ui_gpu_resize(s->gpu, s->w_pt, s->h_pt, effective_scale(s), pw, ph);
}

UI_LINUX_INTERNAL bool ui_linux_push_locked(LinuxShell *s, HostEvent ev) {
    return push_locked(s, ev);
}

UI_LINUX_INTERNAL void ui_linux_push(LinuxShell *s, HostEvent ev) {
    push(s, ev);
}

UI_LINUX_INTERNAL void ui_linux_request_repaint(LinuxShell *s) {
    if (!s) return;
    bool wake = false;
    pthread_mutex_lock(&s->mu);
    if (!atomic_load_explicit(&s->dead, memory_order_acquire) && ui_shell_core_is_visible(&s->core)) {
        wake = !s->repaint_pending && s->w_pt > 0u && s->h_pt > 0u;
        s->repaint_pending = true;
        if (repaint_live_locked(s)) stamp_resizes_locked(s, (int32_t)(s->w_pt * 16u), (int32_t)(s->h_pt * 16u));
    }
    pthread_mutex_unlock(&s->mu);
    if (wake) signal_wake(s);
}

UI_LINUX_INTERNAL void ui_linux_ime_queue_commit_locked(LinuxShell *s, const uint8_t *bytes, uint32_t len, bool composed, uint64_t ts) {
    UiImeCommitQueue *q = &s->ime_commits;
    uint32_t queued = ui_ime_commit_queue_push(q, bytes, len);
    if (queued > 0u) {
        int32_t first = (int32_t)ui_utf8_first_scalar(bytes, queued);
        if (!push_locked(s, (HostEvent){
            .kind = UI_EV_COMMIT,
            .mods = composed ? UI_COMMIT_COMPOSED : 0u,
            .a = (int32_t)queued,
            .b = first,
            .t_ns = ts,
        })) {
            ui_ime_commit_queue_unpush(q);
        }
    }
}

// The window has this size now, in the units of its surface.
UI_LINUX_INTERNAL void take_surface_size(LinuxShell *s, uint32_t w, uint32_t h) {
    if (w < 1u || h < 1u) return;
    double k = s->kind == UI_SURFACE_WAYLAND ? ui_scale_of(s) : effective_scale(s);
    uint32_t w_pt = clamp_side(ceil((double)w / k - 0.01)), h_pt = clamp_side(ceil((double)h / k - 0.01));
    bool same = w_pt == s->w_pt && h_pt == s->h_pt;
    if (same && w == s->surf_w && h == s->surf_h) return;
    s->surf_w = w;
    s->surf_h = h;
    s->w_pt = w_pt;
    s->h_pt = h_pt;
    resize_gpu_for_shell(s);
    push(s, (HostEvent){ .kind = EV_RESIZE, .a = (int32_t)(w_pt * 16u), .b = (int32_t)(h_pt * 16u), .t_ns = mono_ns() });
}

// The compositor or X server has gone: tell the host to quit, once, and never poll the dead fd again.
UI_LINUX_INTERNAL void shell_die(LinuxShell *s) {
    pthread_mutex_lock(&s->mu);
    if (atomic_load_explicit(&s->dead, memory_order_acquire)) {
        pthread_mutex_unlock(&s->mu);
        return;
    }
    atomic_store_explicit(&s->dead, true, memory_order_release);
    HostEvent quit = { .kind = EV_QUIT, .t_ns = mono_ns() };
    (void)push_locked(s, quit);
    pthread_mutex_unlock(&s->mu);
}

// The HostEvent key code of a named key (pkg/ui/shell_core.blood's mac_key reads the same table):
// Tab 9, Enter 13, Escape 27, Backspace 127, Space 32, arrows 0xF700..0xF703, function keys
// 0xF704..0xF70F (F1..F12), and navigation/edit keys 0xF728..0xF72D (Delete, Home, End, PageUp,
// PageDown); 0 for any other key.
static int32_t named_key_code(xkb_keysym_t sym) {
    switch (sym) {
        case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: return 9;
        case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 13;
        case XKB_KEY_Escape: return 27;
        case XKB_KEY_BackSpace: return 127;
        case XKB_KEY_space: return 32;
        case XKB_KEY_Up: return 0xF700;
        case XKB_KEY_Down: return 0xF701;
        case XKB_KEY_Left: return 0xF702;
        case XKB_KEY_Right: return 0xF703;
        case XKB_KEY_F1:  return UI_KEY_F1;
        case XKB_KEY_F2:  return UI_KEY_F2;
        case XKB_KEY_F3:  return UI_KEY_F3;
        case XKB_KEY_F4:  return UI_KEY_F4;
        case XKB_KEY_F5:  return UI_KEY_F5;
        case XKB_KEY_F6:  return UI_KEY_F6;
        case XKB_KEY_F7:  return UI_KEY_F7;
        case XKB_KEY_F8:  return UI_KEY_F8;
        case XKB_KEY_F9:  return UI_KEY_F9;
        case XKB_KEY_F10: return UI_KEY_F10;
        case XKB_KEY_F11: return UI_KEY_F11;
        case XKB_KEY_F12: return UI_KEY_F12;
        case XKB_KEY_Delete: case XKB_KEY_KP_Delete: return 0xF728;
        case XKB_KEY_Home: case XKB_KEY_KP_Home: return 0xF729;
        case XKB_KEY_End: case XKB_KEY_KP_End: return 0xF72B;
        case XKB_KEY_Page_Up: case XKB_KEY_KP_Page_Up: return 0xF72C;
        case XKB_KEY_Page_Down: case XKB_KEY_KP_Page_Down: return 0xF72D;
        default: return 0;
    }
}

UI_LINUX_INTERNAL uint32_t xkb_mods(struct xkb_state *st) {
    if (!st) return 0u;
    uint32_t m = 0;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) m |= MOD_PRIMARY;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= MOD_SHIFT;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= MOD_ALT;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) m |= MOD_SUPER;
    return m;
}

// The character a US keyboard has at this place, 0 for none. `key` is an xkb keycode.
static uint32_t us_char(uint32_t key) {
    static const char us[] = "\0\0001234567890-=\0\0qwertyuiop[]\0\0asdfghjkl;'`\0\\zxcvbnm,./";
    return key >= 8u && key - 8u < sizeof(us) - 1u ? (uint32_t)(uint8_t)us[key - 8u] : 0u;
}

// What a shortcut calls this key. Letters go by their label, as long as it is a Latin one; digits and punctuation by
// their place, so that a shortcut stays on the same key in every layout.
static int32_t key_name(uint32_t key, xkb_keysym_t sym) {
    int32_t named = named_key_code(sym);
    if (named != 0) return named;
    uint32_t label = xkb_keysym_to_utf32(sym), place = us_char(key);
    if (label >= 'A' && label <= 'Z') label += 32u;
    if (label >= 'a' && label <= 'z') return (int32_t)label;
    if (place != 0u) return (int32_t)place;
    return label >= 32u && label < 0xF700u ? (int32_t)label : 0;
}

static void push_text(LinuxShell *s, uint32_t ch, uint32_t mods, uint64_t ts);

// Dead keys and Compose sequences, from the locale's Compose table. EV_TEXT is Unicode in every
// locale, so C and POSIX, like a locale with no table, use the en_US.UTF-8 one.
static void compose_open(LinuxShell *s) {
    if (!s->xkb_ctx || s->compose) return;
    const char *loc = getenv("LC_ALL");
    if (!loc || !loc[0]) loc = getenv("LC_CTYPE");
    if (!loc || !loc[0]) loc = getenv("LANG");
    struct xkb_compose_table *table = NULL;
    if (loc && loc[0] && strcmp(loc, "C") != 0 && strcmp(loc, "POSIX") != 0) {
        table = xkb_compose_table_new_from_locale(s->xkb_ctx, loc, XKB_COMPOSE_COMPILE_NO_FLAGS);
    }
    if (!table) table = xkb_compose_table_new_from_locale(s->xkb_ctx, "en_US.UTF-8", XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (!table) return;
    s->compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
    xkb_compose_table_unref(table);
}

static void compose_close(LinuxShell *s) {
    if (s->compose) xkb_compose_state_unref(s->compose);
    s->compose = NULL;
    s->compose_held = false;
}

// Drops an open sequence. compose_held stays, so a key still down keeps its repeats silent.
UI_LINUX_INTERNAL void compose_reset(LinuxShell *s) {
    if (s->compose) xkb_compose_state_reset(s->compose);
}

// Feeds one pressed key to the Compose state; true when a sequence took it. A key that breaks a
// sequence types nothing, as in Xlib.
static bool compose_key(LinuxShell *s, xkb_keysym_t sym, uint32_t mods, bool is_repeat, uint64_t ts) {
    if (!s->compose) return false;
    if (is_repeat) return s->compose_held;
    // Shift, AltGr and the other modifiers are ignored here and leave the sequence open.
    if (xkb_compose_state_feed(s->compose, sym) == XKB_COMPOSE_FEED_IGNORED) return false;
    if ((mods & (MOD_PRIMARY | MOD_ALT | MOD_SUPER)) != 0) {
        compose_reset(s);
        s->compose_held = false;
        return false;
    }
    enum xkb_compose_status status = xkb_compose_state_get_status(s->compose);
    if (status == XKB_COMPOSE_COMPOSED) {
        char out[256];
        int need = xkb_compose_state_get_utf8(s->compose, out, sizeof(out));
        size_t len = need > 0 ? strnlen(out, sizeof(out)) : 0u;
        len = ui_utf8_clamp((const uint8_t *)out, len, len);
        for (size_t i = 0u; i < len; i++) {
            if (((uint8_t)out[i] & 0xC0u) == 0x80u) continue;
            push_text(s, ui_utf8_scalar_at((const uint8_t *)out, len, i), mods, ts);
        }
    }
    if (status == XKB_COMPOSE_COMPOSED || status == XKB_COMPOSE_CANCELLED) compose_reset(s);
    s->compose_held = status != XKB_COMPOSE_NOTHING;
    return s->compose_held;
}

static inline uint32_t linux_key_event_mods(uint32_t mods, bool is_repeat) {
    return is_repeat ? (mods | MOD_REPEAT) : mods;
}

static bool is_text(uint32_t ch) {
    return ch >= 32u && ch != 127u && (ch < 0xD800u || ch > 0xDFFFu) && (ch < 0xF700u || ch > 0xF8FFu) && ch <= 0x10FFFFu;
}

// Typed text: a character that is not text on the wire is dropped.
static void push_text(LinuxShell *s, uint32_t ch, uint32_t mods, uint64_t ts) {
    if (is_text(ch)) push(s, (HostEvent){ .kind = EV_TEXT, .mods = mods, .b = (int32_t)ch, .t_ns = ts });
}

// One pressed key with its resolved keysym and its Unicode scalar for plain text, or 0. HostEvent.b carries the place of
// the key, HostEvent.a of a text the name of the key that typed it.
UI_LINUX_INTERNAL void key_down_sym_repeat(LinuxShell *s, uint32_t key, xkb_keysym_t sym, uint32_t text_ch, bool is_repeat) {
    if (!s->xkb_st) return;
    uint32_t mods = xkb_mods(s->xkb_st);
    uint32_t ev_mods = linux_key_event_mods(mods, is_repeat);
    uint64_t ts = mono_ns();
    if (compose_key(s, sym, mods, is_repeat, ts)) return;
    int32_t name = key_name(key, sym);
    if (named_key_code(sym) != 0 || (mods & (MOD_PRIMARY | MOD_ALT | MOD_SUPER)) != 0u) {
        if (name != 0) push(s, (HostEvent){ .kind = EV_KEY, .mods = ev_mods, .a = name, .b = (int32_t)(key - 8u), .t_ns = ts });
    } else if (is_text(text_ch)) {
        push(s, (HostEvent){ .kind = EV_TEXT, .mods = ev_mods, .a = name, .b = (int32_t)text_ch, .t_ns = ts });
    }
}

UI_LINUX_INTERNAL void key_up(LinuxShell *s, uint32_t key, xkb_keysym_t sym) {
    int32_t name = key_name(key, sym);
    if (name != 0) push(s, (HostEvent){ .kind = UI_EV_KEY_UP, .mods = xkb_mods(s->xkb_st), .a = name, .b = (int32_t)(key - 8u), .t_ns = mono_ns() });
}

// One pressed key (an xkb keycode) as the HostEvent the Mac host would send for it.
UI_LINUX_INTERNAL void key_down_repeat(LinuxShell *s, uint32_t key, bool is_repeat) {
    if (!s->xkb_st) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(s->xkb_st, key);
    key_down_sym_repeat(s, key, sym, xkb_state_key_get_utf32(s->xkb_st, key), is_repeat);
}

UI_LINUX_INTERNAL void key_down(LinuxShell *s, uint32_t key) {
    key_down_repeat(s, key, false);
}

// --- The frame of a window that draws its own title bar ---------------------------------------

// Whether the window has areas of its own: a borderless one, or a panel the user can drag.
static bool has_areas(const LinuxShell *s) { return s->borderless || (s->is_panel && s->area_n > 0u); }

// The last matching area wins, so a button declared inside a drag area stays clickable.
static uint32_t area_at(const LinuxShell *s, double x, double y) {
    uint32_t kind = UI_AREA_CLIENT;
    for (uint32_t i = 0u; i < s->area_n; i++) {
        const ClipRect *r = &s->areas[i];
        if (x < r->rect[0] || y < r->rect[1] || x >= r->rect[0] + r->rect[2] || y >= r->rect[1] + r->rect[3]) continue;
        kind = s->area_kinds[i];
    }
    return kind;
}

// The edges of the window a press at this place resizes. Compositors leave that to a window without their own frame.
static uint32_t edges_at(const LinuxShell *s, double x, double y) {
    if (!s->borderless || s->fullscreen || s->maximized) return 0u;
    double k = 1.0 / (double)ui_scale_of(s);
    if (s->kind == UI_SURFACE_XCB) k = 1.0 / (double)effective_scale(s);
    double w = (double)s->surf_w * k, h = (double)s->surf_h * k;
    double side = 4.0, corner = 12.0;
    // Over a caption button only half as much, so it stays easy to hit.
    double top = area_at(s, x, y) > UI_AREA_DRAG ? 2.0 : side;
    uint32_t e = 0u;
    if (y < top) e |= UI_EDGE_TOP;
    else if (y >= h - side) e |= UI_EDGE_BOTTOM;
    if (x < side) e |= UI_EDGE_LEFT;
    else if (x >= w - side) e |= UI_EDGE_RIGHT;
    if (e == UI_EDGE_TOP || e == UI_EDGE_BOTTOM) e |= x < corner ? UI_EDGE_LEFT : (x >= w - corner ? UI_EDGE_RIGHT : 0u);
    else if (e == UI_EDGE_LEFT || e == UI_EDGE_RIGHT) e |= y < corner ? UI_EDGE_TOP : (y >= h - corner ? UI_EDGE_BOTTOM : 0u);
    return e & ~s->tiled;
}

// The pointer's shape at its place: that of an edge, or what the app wants.
static uint32_t shape_at_pointer(const LinuxShell *s) {
    switch (s->held == 0u ? edges_at(s, s->ptr_x, s->ptr_y) : 0u) {
        case 0u: return s->cur_kind;
        case UI_EDGE_TOP: case UI_EDGE_BOTTOM: return UI_CURSOR_RESIZE_NS;
        case UI_EDGE_LEFT: case UI_EDGE_RIGHT: return UI_CURSOR_RESIZE_EW;
        case UI_EDGE_TOP | UI_EDGE_LEFT: case UI_EDGE_BOTTOM | UI_EDGE_RIGHT: return UI_CURSOR_NWSE;
        default: return UI_CURSOR_NESW;
    }
}

static uint64_t window_op(LinuxShell *s, uint64_t op);

static void begin_move(LinuxShell *s) {
    s->nc_buttons = 0u;
    if (s->kind == UI_SURFACE_WAYLAND) wayland_begin_move(s);
    else x11_begin_move_resize(s, 0u);
}

// Whether the press belongs to the frame. `button` is 0 left, 1 right, 2 middle.
static bool frame_press(LinuxShell *s, uint32_t button) {
    if (!has_areas(s) || s->held != 0u) return false;
    uint32_t edges = edges_at(s, s->ptr_x, s->ptr_y), area = edges ? UI_AREA_CLIENT : area_at(s, s->ptr_x, s->ptr_y);
    if (!edges && area == UI_AREA_CLIENT) return false;
    s->nc_buttons |= 1u << button;
    s->nc_pressed = 0u;
    if (edges) {
        if (button != 0u) return true;
        s->nc_buttons = 0u;
        if (s->kind == UI_SURFACE_WAYLAND) wayland_begin_resize(s, edges);
        else x11_begin_move_resize(s, edges);
        return true;
    }
    if (button == 1u && area == UI_AREA_DRAG && s->borderless && s->kind == UI_SURFACE_WAYLAND) wayland_window_menu(s);
    if (button != 0u) return true;
    uint64_t now = mono_ns();
    bool twice = area == UI_AREA_DRAG && s->borderless && now - s->nc_click_ns < 500000000uLL
        && fabs(s->ptr_x - s->nc_x) < 4.0 && fabs(s->ptr_y - s->nc_y) < 4.0;
    s->nc_click_ns = area == UI_AREA_DRAG && !twice ? now : 0uLL;
    s->nc_x = s->ptr_x;
    s->nc_y = s->ptr_y;
    if (twice) (void)window_op(s, UI_OP_TOGGLE_MAXIMIZE);
    else s->nc_pressed = area;
    return true;
}

static bool frame_release(LinuxShell *s, uint32_t button) {
    if ((s->nc_buttons & (1u << button)) == 0u) return false;
    s->nc_buttons &= ~(1u << button);
    uint32_t pressed = button == 0u ? s->nc_pressed : 0u;
    if (button == 0u) s->nc_pressed = 0u;
    if (pressed <= UI_AREA_DRAG || area_at(s, s->ptr_x, s->ptr_y) != pressed) return true;
    (void)window_op(s, pressed == UI_AREA_MINIMIZE ? UI_OP_MINIMIZE : (pressed == UI_AREA_MAXIMIZE ? UI_OP_TOGGLE_MAXIMIZE : UI_OP_CLOSE));
    return true;
}

// The window moves once the pointer has, so that a double click is none.
static void frame_motion(LinuxShell *s) {
    if (s->nc_pressed != UI_AREA_DRAG || (fabs(s->ptr_x - s->nc_x) < 4.0 && fabs(s->ptr_y - s->nc_y) < 4.0)) return;
    if (s->kind != UI_SURFACE_WAYLAND || s->xdg_top) s->nc_pressed = 0u;
    s->nc_click_ns = 0uLL;
    begin_move(s);
}

static void push_button(LinuxShell *s, uint32_t button, bool down, uint32_t mods) {
    s->fling_ns = 0uLL;
    if (down ? frame_press(s, button) : frame_release(s, button)) return;
    if (down) s->held |= 1u << button;
    else s->held &= ~(1u << button);
    push_point(s, down ? EV_DOWN : EV_UP, mods | (button << UI_BUTTON_SHIFT), s->ptr_x, s->ptr_y);
}

// Nothing is under a pointer that has left. While a button is held the app keeps what it drags.
static void push_pointer_gone(LinuxShell *s, uint32_t mods) {
    if (s->held == 0u) push_point(s, EV_MOVE, mods, -1000.0, -1000.0);
}

// The wheel turns what is under the pointer, also when the pointer has not moved since it came.
static void push_scroll(LinuxShell *s, uint32_t mods, double dx, double dy) {
    if (dx == 0.0 && dy == 0.0) return;
    uint64_t ts = mono_ns();
    push(s, (HostEvent){ .kind = EV_MOVE, .mods = mods & 15u, .a = clamp_fp16(s->ptr_x), .b = clamp_fp16(s->ptr_y), .t_ns = ts });
    push(s, (HostEvent){ .kind = EV_SCROLL, .mods = mods, .a = clamp_fp16(dx), .b = clamp_fp16(dy), .t_ns = ts });
}

static void fling_step(LinuxShell *s, uint64_t now) {
    double ms = (double)(now - s->fling_ns) / 1e6;
    if (ms < 1.0) return;
    push_scroll(s, xkb_mods(s->xkb_st) | UI_WHEEL_PRECISE, s->fling_x * ms, s->fling_y * ms);
    double keep = exp(-ms / 325.0);
    s->fling_x *= keep;
    s->fling_y *= keep;
    s->fling_ns = hypot(s->fling_x, s->fling_y) < 0.03 ? 0uLL : now;
}
#ifdef UI_LINUX_SHELL_UNITY
#include "clipboard_linux.c"
#include "wayland_linux.c"
#include "x11_linux.c"
#endif

// --- Shared dispatch -------------------------------------------------------------------------

static uint64_t toggle_fullscreen(LinuxShell *s) {
    if (s->is_panel) return 0;
    if (s->kind == UI_SURFACE_WAYLAND) return wayland_toggle_fullscreen(s);
    if (s->kind == UI_SURFACE_XCB) return x11_toggle_fullscreen(s);
    return 0;
}

static bool linux_cmdline_arg_complete(const char *buf, size_t n, size_t cap, const char *arg) {
    if (n + 1u < cap) return true;
    if (!buf || !arg || arg < buf) return false;
    size_t off = (size_t)(arg - buf);
    if (off >= n) return false;
    return memchr(arg, '\0', n - off) != NULL;
}

static void parse_frames_arg(const char *arg, int *script_len, int *live_frame_limit) {
    if (!arg || !script_len || !live_frame_limit) return;
    char *endp = NULL;
    errno = 0;
    long v = strtol(arg, &endp, 10);
    if (errno == 0 && endp && endp != arg && *endp == '\0') {
        *script_len = v < 16 ? 16 : (v > 100000 ? 100000 : (int)v);
        *live_frame_limit = v < 1 ? 1 : (v > 100000 ? 100000 : (int)v);
    }
}

static bool linux_live_frame_step(int limit, uint32_t *presented, bool *quit_sent) {
    if (limit <= 0 || !presented || !quit_sent || *quit_sent) return false;
    if (*presented < (uint32_t)limit) (*presented)++;
    if (*presented >= (uint32_t)limit) {
        *quit_sent = true;
        return true;
    }
    return false;
}

static bool linux_live_drive_ticks(bool animating, int limit, bool quit_sent, bool hidden, bool dead) {
    return animating || (limit > 0 && !quit_sent && !hidden && !dead);
}

static void read_cmdline(LinuxShell *s) {
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *argv[256];
    int argc = 0;
    for (size_t i = 0; i < n && argc < 256; i++) {
        argv[argc++] = buf + i;
        while (i < n && buf[i]) i++;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless-render") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            int wn = snprintf(s->png_buf, sizeof(s->png_buf), "%s", arg);
            if (wn > 0 && (size_t)wn < sizeof(s->png_buf) && n < sizeof(buf) - 1u) {
                s->png_path = s->png_buf;
            }
        } else if (strcmp(argv[i], "--headless-daemon") == 0) {
            s->headless_daemon = true;
            s->custom_headless = true;
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            if (linux_cmdline_arg_complete(buf, n, sizeof(buf), arg)) {
                parse_frames_arg(arg, &s->script_len, &s->live_frame_limit);
            }
        }
    }
}

static void destroy_shell(LinuxShell *s, bool save_png);
uint64_t blood_linux_open_kind(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len, uint64_t kind);
uint64_t blood_linux_set_visible(uint64_t host, uint64_t visible);

uint64_t blood_linux_open(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len) {
    return blood_linux_open_kind(w, h, title, title_len, 0);
}

// Opens the window; with UI_WINDOW_START_HIDDEN it stays unmapped (no buffer reaches a Wayland
// surface, no map request an X11 one) until blood_linux_set_visible(host, 1).
const UiPicture *g_opening_picture = NULL;

uint64_t blood_linux_open_kind(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len, uint64_t kind) {
    LinuxShell *s = calloc(1, sizeof(LinuxShell));
    if (!s) return 0;
    uint64_t base_kind = kind & UI_WINDOW_KIND_MASK;
    bool start_hidden = (kind & UI_WINDOW_START_HIDDEN) != 0;
    s->is_overlay = base_kind == UI_WINDOW_OVERLAY_HUD;
    s->is_panel = base_kind == UI_WINDOW_FLOATING_PANEL || s->is_overlay;
    s->borderless = (kind & UI_WINDOW_BORDERLESS) != 0uLL && !s->is_panel;
    s->no_key = (kind & UI_WINDOW_NO_KEY) != 0 || s->is_overlay;
    s->ignores_mouse = (kind & UI_WINDOW_IGNORES_MOUSE) != 0;
    s->activating = (kind & UI_WINDOW_ACTIVATING) != 0 && !s->no_key;
    s->theme_light = (kind & UI_WINDOW_LIGHT) != 0uLL;
    if ((kind & UI_WINDOW_HEADLESS_DAEMON) != 0) {
        s->headless_daemon = true;
        s->custom_headless = true;
    }
    s->wake_fds[0] = -1;
    s->wake_fds[1] = -1;
    ui_shell_core_init(&s->core, !start_hidden);
    atomic_init(&s->dead, false);
    if (pthread_mutex_init(&s->mu, NULL) != 0) { free(s); return 0; }
    s->mu_init = true;
    if (pipe(s->wake_fds) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(s->wake_fds[i], F_GETFL, 0);
            if (fl >= 0) (void)fcntl(s->wake_fds[i], F_SETFL, fl | O_NONBLOCK);
            int fdfl = fcntl(s->wake_fds[i], F_GETFD, 0);
            if (fdfl >= 0) (void)fcntl(s->wake_fds[i], F_SETFD, fdfl | FD_CLOEXEC);
        }
    }
    s->w_pt = w == 0uLL ? 800u : (w > 16384uLL ? 16384u : (uint32_t)w);
    s->h_pt = h == 0uLL ? 600u : (h > 16384uLL ? 16384u : (uint32_t)h);
    s->ui_scale = 1.0f;
    s->script_len = 240;
    s->rep_rate = 25;
    s->rep_delay_ms = 400;
    s->surf_w = s->w_pt;
    s->surf_h = s->h_pt;
    size_t tl = 0u;
    if (title && title_len > 0uLL) {
        size_t max_t = title_len < (uint64_t)(sizeof(s->title) - 1u) ? (size_t)title_len : (sizeof(s->title) - 1u);
        const uint8_t *nul = memchr(title, 0, max_t);
        if (nul) max_t = (size_t)(nul - title);
        tl = ui_utf8_clamp(title, max_t, max_t);
        if (tl > 0u) memcpy(s->title, title, tl);
    }
    // A window with no title still names itself: the process's own name stands in.
    if (tl == 0) {
        FILE *f = fopen("/proc/self/comm", "rb");
        size_t n = f ? fread(s->title, 1, sizeof(s->title) - 1, f) : 0;
        if (f) fclose(f);
        while (n > 0 && (s->title[n - 1] == '\n' || s->title[n - 1] == 0)) n--;
        s->title[n] = 0;
    }
    read_cmdline(s);
    s->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    bool ok = false;
    if (s->png_path || s->headless_daemon) {
        s->kind = UI_SURFACE_HEADLESS;
        s->scale = (kind & UI_WINDOW_SCALE_1X) != 0 ? 1.0f : 2.0f;
        s->gpu = ui_gpu_create(NULL, s->w_pt, s->h_pt, s->scale);
        ok = s->gpu != NULL;
    } else {
        if (!s->no_key) compose_open(s);
        const char *wl = getenv("WAYLAND_DISPLAY");
        const char *x = getenv("DISPLAY");
        ok = (wl && wl[0] && open_wayland(s)) || (!g_opening_picture && x && x[0] && open_x11(s));
        if (!ok && !g_opening_picture) fprintf(stderr, "ui linux: no Wayland (WAYLAND_DISPLAY) or X11 (DISPLAY) display to open a window on\n");
    }
    if (!ok) {
        destroy_shell(s, false);
        return 0uLL;
    }
    if (s->is_panel && (s->kind == UI_SURFACE_WAYLAND || s->x11_argb_colormap)) {
        ui_gpu_enable_transparency(s->gpu);
    }
    if (s->gpu) ui_gpu_set_theme(s->gpu, s->theme_light);
    uint64_t handle = ui_host_table_alloc(&g_shells, s);
    if (handle == 0uLL) {
        destroy_shell(s, false);
        return 0uLL;
    }
    uint32_t slot = linux_host_slot(handle);
    if (slot < UI_MAX_WINDOWS) {
        pthread_mutex_lock(&g_linux_slot_mu);
        g_linux_slot_handle[slot] = handle;
        g_linux_shell_at[slot] = s;
        g_linux_resize_synthetic[slot] = false;
        pthread_mutex_unlock(&g_linux_slot_mu);
    }
    return handle;
}

// One generic headless input script, so a window proves itself with no screen: a move to the
// centre, Tab, Space, Right, Down, a typed 'a' and Ctrl+Super+F, then 120 Hz ticks until
// script_len events have run, and a quit. The Mac host runs the same script.
static uint64_t headless_next_event(LinuxShell *s, HostEvent *ev_buf) {
    HostEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.t_ns = 1000000000uLL + (uint64_t)s->script_step * TICK_NS;
    int step = s->script_step++;
    switch (step) {
        case 0: ev.kind = EV_MOVE; ev.a = (int32_t)(s->w_pt * 8u); ev.b = (int32_t)(s->h_pt * 8u); break;
        case 1: ev.kind = EV_KEY; ev.a = 9; break;
        case 2: ev.kind = EV_KEY; ev.a = 32; break;
        case 3: ev.kind = EV_KEY; ev.a = 0xF703; break;
        case 4: ev.kind = EV_KEY; ev.a = 0xF701; break;
        case 5: ev.kind = EV_TEXT; ev.b = 'a'; break;
        case 6: ev.kind = EV_KEY; ev.mods = MOD_PRIMARY | MOD_SUPER; ev.a = 'f'; break;
        default: ev.kind = step < s->script_len ? EV_TICK : EV_QUIT; break;
    }
    ev_buf[0] = ev;
    return 1;
}

static int ms_until(uint64_t when, uint64_t now) {
    if (when <= now) return 0;
    uint64_t ms = (when - now + 999999uLL) / 1000000uLL;
    return ms > 2000u ? 2000 : (int)ms;
}

// How long the UI thread may sleep before this window has something to do by itself.
static int shell_wait_limit(LinuxShell *s) {
    uint64_t now = mono_ns();
    int limit = 2000;
    pthread_mutex_lock(&s->mu);
    if (s->head != s->tail || s->quit_pending || s->posts.head != s->posts.tail || repaint_ready_locked(s)) limit = 0;
    pthread_mutex_unlock(&s->mu);
    if (s->animating && ms_until(s->next_tick_ns, now) < limit) limit = ms_until(s->next_tick_ns, now);
    if (s->rep_active && ms_until(s->rep_next_ns, now) < limit) limit = ms_until(s->rep_next_ns, now);
    if (s->fling_ns != 0uLL && ms_until(s->fling_ns + TICK_NS, now) < limit) limit = ms_until(s->fling_ns + TICK_NS, now);
    return limit;
}

// Watches own a CLOEXEC duplicate, never the caller's fd or a shell pointer. A window
// can close before its watches; the full host handle isolates a reused window slot.
#define UI_FD_WATCH_CAP 256u
typedef struct {
    uint64_t host, handle;
    int fd, original;
    uint32_t kind;
    bool armed;
    uint64_t pending_ns;
} LinuxFdWatch;

static pthread_mutex_t g_fd_mu = PTHREAD_MUTEX_INITIALIZER;
static LinuxFdWatch g_fd_watches[UI_FD_WATCH_CAP];

// Caller holds g_fd_mu. A poll snapshot can outlive both the slot and its fd number.
static LinuxFdWatch *fd_watch_locked(uint64_t handle) {
    uint32_t slot = handle & 0xffffu;
    if (!slot || slot > UI_FD_WATCH_CAP) return NULL;
    LinuxFdWatch *w = &g_fd_watches[slot - 1u];
    return w->host && w->handle == handle ? w : NULL;
}

// Only interrupt a wait that already took its snapshot. Signalling unconditionally
// would make the first poll after watch/rearm return before the fd is readable.
static void notify_fd_change(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s) return;
    pthread_mutex_lock(&g_fd_mu);
    if (s->fd_waiting) signal_wake(s);
    pthread_mutex_unlock(&g_fd_mu);
}

uint64_t blood_ui_watch_fd(uint64_t host, int32_t fd, uint32_t event_kind) {
    BORROW_SHELL(s, host);
    if (!s || fd < 0) return 0;
    if (s->kind == UI_SURFACE_HEADLESS) {
        pthread_mutex_lock(&s->mu);
        bool scripted = !s->custom_headless;
        pthread_mutex_unlock(&s->mu);
        if (scripted) return 0;
    }
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return 0;
    uint64_t handle = 0;
    pthread_mutex_lock(&g_fd_mu);
    for (uint32_t i = 0; i < UI_FD_WATCH_CAP; i++) {
        LinuxFdWatch *w = &g_fd_watches[i];
        if (w->host) continue;
        uint32_t gen = (uint32_t)(w->handle >> 16) + 1u;
        if (!gen) gen = 1u;
        handle = ((uint64_t)gen << 16) | (i + 1u);
        *w = (LinuxFdWatch){ .host = host, .handle = handle, .fd = copy,
                             .original = fd, .kind = event_kind, .armed = true };
        if (s->fd_waiting) signal_wake(s);
        break;
    }
    pthread_mutex_unlock(&g_fd_mu);
    if (!handle) close(copy);
    return handle;
}

uint64_t blood_ui_rearm_fd(uint64_t watch) {
    uint64_t changed = 0;
    pthread_mutex_lock(&g_fd_mu);
    LinuxFdWatch *w = fd_watch_locked(watch);
    if (w && !w->armed) {
        w->armed = true;
        w->pending_ns = 0;
        changed = w->host;
    }
    pthread_mutex_unlock(&g_fd_mu);
    if (changed) notify_fd_change(changed);
    return w != NULL;
}

uint64_t blood_ui_unwatch_fd(uint64_t watch) {
    pthread_mutex_lock(&g_fd_mu);
    LinuxFdWatch *w = fd_watch_locked(watch);
    uint64_t host = w ? w->host : 0;
    int fd = w ? w->fd : -1;
    if (w) w->host = 0;
    pthread_mutex_unlock(&g_fd_mu);
    if (host) {
        notify_fd_change(host);
        close(fd);
    }
    return host != 0;
}

// Adoption starts a new owner on the same host handle. Unlike normal close,
// it must retire the previous owner's registrations, including undelivered wakes.
static void reset_fd_watches(uint64_t host) {
    int fds[UI_FD_WATCH_CAP];
    uint32_t count = 0;
    pthread_mutex_lock(&g_fd_mu);
    for (uint32_t i = 0; i < UI_FD_WATCH_CAP; i++) {
        LinuxFdWatch *w = &g_fd_watches[i];
        if (w->host != host) continue;
        fds[count++] = w->fd;
        w->host = 0;
    }
    pthread_mutex_unlock(&g_fd_mu);
    for (uint32_t i = 0; i < count; i++) close(fds[i]);
}

// ui.Waker: any thread ends the wait of the UI thread, with or without a window. An event descriptor remembers a wake that
// comes between two waits.
static atomic_int g_wake_fd = -1;
static int ui_wake_fd(void) {
    int fd = atomic_load_explicit(&g_wake_fd, memory_order_acquire);
    if (fd >= 0) return fd;
    int made = eventfd(0u, EFD_CLOEXEC | EFD_NONBLOCK), none = -1;
    if (atomic_compare_exchange_strong(&g_wake_fd, &none, made)) return made;
    if (made >= 0) close(made);
    return none;
}

static void ui_wake_take(void) {
    uint64_t count;
    (void)!read(ui_wake_fd(), &count, sizeof(count));
}

uint64_t blood_ui_wake(void) {
    uint64_t one = 1uLL;
    return write(ui_wake_fd(), &one, sizeof(one)) == (ssize_t)sizeof(one) ? 1uLL : 0uLL;
}

// The app waits in one window for all of them, and each window has a connection of its own: what comes for another window
// has to end the wait too. Answers how long the wait may be.
static int add_other_windows(const LinuxShell *self, struct pollfd *fds, nfds_t *n, int timeout) {
    if (self->kind == UI_SURFACE_HEADLESS || timeout == 0) return timeout;
    pthread_mutex_lock(&g_linux_slot_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        LinuxShell *o = g_linux_shell_at[i];
        if (!o || o == self || o->kind == UI_SURFACE_HEADLESS || atomic_load_explicit(&o->dead, memory_order_acquire)) continue;
        int limit = shell_wait_limit(o);
        if (o->kind == UI_SURFACE_WAYLAND) {
            // Events already read, by the graphics driver for example, make no descriptor readable.
            if (wl_display_prepare_read(o->wl_dpy) != 0) limit = 0;
            else wl_display_cancel_read(o->wl_dpy);
            (void)wl_display_flush(o->wl_dpy);
            fds[(*n)++] = (struct pollfd){ .fd = wl_display_get_fd(o->wl_dpy), .events = POLLIN };
        } else {
            if (limit > 100) limit = 100;
            fds[(*n)++] = (struct pollfd){ .fd = xcb_get_file_descriptor(o->xcb), .events = POLLIN };
        }
        fds[(*n)++] = (struct pollfd){ .fd = o->wake_fds[0], .events = POLLIN };
        if (limit < timeout) timeout = limit;
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
    return timeout;
}

// Wait on the display, wake pipe and this window's armed watches together. A zero
// host is a Wayland protocol-only wait: it must not consume a wake-only watch.
UI_LINUX_INTERNAL int ui_linux_poll_fds(LinuxShell *s, uint64_t host, struct pollfd *display, int timeout) {
    struct pollfd fds[2 + UI_FD_WATCH_CAP + 1 + 2 * UI_MAX_WINDOWS];
    uint64_t handles[UI_FD_WATCH_CAP];
    fds[0] = display ? *display : (struct pollfd){ .fd = -1 };
    fds[1] = (struct pollfd){ .fd = s->wake_fds[0], .events = POLLIN };
    nfds_t n = 2;
    if (host) {
        pthread_mutex_lock(&g_fd_mu);
        for (uint32_t i = 0; i < UI_FD_WATCH_CAP; i++) {
            LinuxFdWatch *w = &g_fd_watches[i];
            if (w->host != host) continue;
            if (w->pending_ns) timeout = 0;
            if (!w->armed) continue;
            handles[n - 2] = w->handle;
            fds[n++] = (struct pollfd){ .fd = w->fd, .events = POLLIN };
        }
        s->fd_waiting = timeout > 0;
        pthread_mutex_unlock(&g_fd_mu);
    }

    nfds_t watched = n;
    if (host) {
        timeout = add_other_windows(s, fds, &n, timeout);
        fds[n++] = (struct pollfd){ .fd = ui_wake_fd(), .events = POLLIN };
    }
    int ready = poll(fds, n, timeout);
    if (host && ready > 0 && (fds[n - 1].revents & POLLIN)) ui_wake_take();
    if (host) {
        pthread_mutex_lock(&g_fd_mu);
        s->fd_waiting = false;
        for (nfds_t i = 2; ready > 0 && i < watched; i++) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
            LinuxFdWatch *w = fd_watch_locked(handles[i - 2]);
            if (!w || !w->armed) continue;
            w->armed = false;
            if (w->kind) w->pending_ns = mono_ns();
        }
        pthread_mutex_unlock(&g_fd_mu);
    }
    if (ready > 0 && (fds[1].revents & POLLIN)) drain_wake(s);
    if (display && ready >= 0) display->revents = fds[0].revents;
    return ready;
}

// Keep readiness on the registration until delivery so cancellation also removes
// overflow. Round-robin prevents a repeatedly rearmed low slot starving later fds.
static uint64_t drain_fd_events(LinuxShell *s, uint64_t host, HostEvent *out, uint64_t cap) {
    uint64_t written = 0;
    pthread_mutex_lock(&g_fd_mu);
    uint32_t start = s->fd_next;
    for (uint32_t i = 0; i < UI_FD_WATCH_CAP && written < cap; i++) {
        uint32_t idx = (start + i) % UI_FD_WATCH_CAP;
        LinuxFdWatch *w = &g_fd_watches[idx];
        if (w->host != host || !w->pending_ns) continue;
        out[written++] = (HostEvent){ .kind = w->kind, .a = w->original, .t_ns = w->pending_ns };
        w->pending_ns = 0;
        s->fd_next = idx + 1u;
    }
    pthread_mutex_unlock(&g_fd_mu);
    return written;
}

static inline uint64_t linux_finish_drain_repaint(
    bool *pending, bool dead, bool visible, uint32_t w_pt, uint32_t h_pt,
    bool ring_empty, HostEvent *ev_buf, uint64_t written, uint64_t ev_cap, uint64_t now_ns
) {
    if (!pending || !*pending) return written;
    if (dead || w_pt == 0u || h_pt == 0u) {
        *pending = false;
        return written;
    }
    if (!ev_buf && written > 0u) return written;
    int32_t cur_a = (int32_t)(w_pt * 16u);
    int32_t cur_b = (int32_t)(h_pt * 16u);
    if (ring_empty) {
        if (!visible) {
            *pending = false;
        } else if (ev_buf && written < ev_cap) {
            ev_buf[written++] = (HostEvent){
                .kind = EV_RESIZE,
                .a = cur_a,
                .b = cur_b,
                .t_ns = now_ns,
            };
            *pending = false;
        }
    }
    return written;
}

// Posts older than the first waiting shell event (or repaint) go before it. After that the
// two queues take turns, so neither a busy producer nor a busy compositor starves the other.
// A repaint that a full buffer left behind waits for the shell events already queued, then goes
// ahead of newer ones. A resize waiting in either queue stands in for it. With no room at all
// this still records the repaint's turn.
static uint64_t drain_inbox(LinuxShell *s, HostEvent *ev_buf, uint64_t ev_cap) {
    uint64_t written = 0;
    pthread_mutex_lock(&s->mu);
    (void)flush_quit_locked(s);
    while (written < ev_cap) {
        bool shell_event = s->head != s->tail;
        bool post = s->posts.head != s->posts.tail;
        HostEvent popped;
        if (post && (s->posts.lead > 0u || !(shell_event || repaint_due_locked(s)))) {
            popped = pop_post_locked(s);
        } else if (s->repaint_turn == 1u && repaint_due_locked(s)) {
            written = linux_finish_drain_repaint(
                &s->repaint_pending, false, true, s->w_pt, s->h_pt, true, ev_buf, written, ev_cap, mono_ns()
            );
            s->posts.lead = 1u;
            continue;
        } else if (shell_event) {
            popped = s->inbox[s->head];
            s->head = (s->head + 1u) % INBOX_CAP;
            s->posts.lead = 1u;
            if (s->repaint_turn > 1u) s->repaint_turn--;
        } else {
            break;
        }
        if (popped.kind == EV_RESIZE) {
            if (popped.mods == 0u) linux_clear_resize_synthetic(s);
            if (repaint_live_locked(s)) s->repaint_pending = resize_queued_locked(s);
        }
        ev_buf[written++] = popped;
    }
    written = ui_inbox_finish_drain_quit(&s->quit_pending, &s->quit_pending_mods, &s->quit_pending_ns, s->head, s->tail, ev_buf, written, ev_cap);
    if (s->quit_pending) (void)flush_quit_locked(s);
    if (s->repaint_pending && !(repaint_live_locked(s) && resize_queued_locked(s))) {
        written = linux_finish_drain_repaint(
            &s->repaint_pending,
            atomic_load_explicit(&s->dead, memory_order_acquire),
            ui_shell_core_is_visible(&s->core),
            s->w_pt, s->h_pt, s->head == s->tail,
            ev_buf, written, ev_cap, mono_ns()
        );
    }
    uint32_t turn = 1u + (s->tail + INBOX_CAP - s->head) % INBOX_CAP;
    if (!s->repaint_pending) s->repaint_turn = 0u;
    else if (s->repaint_turn == 0u || s->repaint_turn > turn) s->repaint_turn = turn;
    sync_post_lead_locked(s);
    pthread_mutex_unlock(&s->mu);
    return written;
}

// A full inbox and ready fds must both progress even with a one-event buffer.
// A turn filled by ordinary input gives the next ready watch first chance.
static uint64_t drain_events(LinuxShell *s, uint64_t host, HostEvent *out, uint64_t cap) {
    uint64_t first = s->fd_first ? drain_fd_events(s, host, out, 1) : 0;
    uint64_t n = first;
    n += drain_inbox(s, out + n, cap - n);
    s->fd_first = !first && n == cap;
    if (n < cap) n += drain_fd_events(s, host, out + n, cap - n);
    return n;
}

uint64_t blood_linux_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    BORROW_SHELL(s, host);
    if (!s) return 0;
    HostEvent ev = { .kind = (uint32_t)kind, .mods = (uint32_t)mods, .a = (int32_t)a, .b = (int32_t)b, .t_ns = mono_ns() };
    pthread_mutex_lock(&s->mu);
    s->custom_headless = true;
    bool ok = post_locked(s, ev);
    pthread_mutex_unlock(&s->mu);
    if (ok) signal_wake(s);
    return ok ? 1u : 0u;
}

uint64_t blood_linux_poll(uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap) {
    BORROW_SHELL(s, host);
    if (!s || !ev_buf || ev_cap == 0) return 0;
    if (s->kind == UI_SURFACE_HEADLESS) {
        pthread_mutex_lock(&s->mu);
        bool custom = s->custom_headless;
        bool empty = s->head == s->tail && !s->quit_pending && s->posts.head == s->posts.tail;
        pthread_mutex_unlock(&s->mu);
        if (!custom) return headless_next_event(s, ev_buf);
        if (ui_shell_core_is_closing(&s->core)) return 0;
        int timeout = wait_ms > 2000u ? 2000 : (int)wait_ms;
        (void)ui_linux_poll_fds(s, host, NULL, empty ? timeout : 0);
        return drain_events(s, host, ev_buf, ev_cap);
    }
    if (ui_shell_core_is_closing(&s->core)) return 0;
    if (!s->dead && s->kind == UI_SURFACE_XCB) {
        pump_x11(s);
        if (xcb_connection_has_error(s->xcb)) shell_die(s);
    }

    uint64_t now = mono_ns();
    pthread_mutex_lock(&s->mu);
    bool is_dead = atomic_load_explicit(&s->dead, memory_order_acquire);
    bool inbox_empty = s->head == s->tail && !s->quit_pending;
    bool empty = inbox_empty && s->posts.head == s->posts.tail && !repaint_ready_locked(s);
    bool drive_ticks = linux_live_drive_ticks(s->animating, s->live_frame_limit, s->live_quit_sent, !ui_shell_core_is_visible(&s->core), is_dead);
    pthread_mutex_unlock(&s->mu);
    if (drive_ticks && s->next_tick_ns == 0uLL) s->next_tick_ns = now;
    // One compositor read can carry many events, so read only into an empty inbox. Posts have
    // their own queue: they can neither delay this read nor take the room its events need.
    bool read_wayland = s->kind == UI_SURFACE_WAYLAND && inbox_empty;
    if ((empty || read_wayland) && !ui_shell_core_is_closing(&s->core)) {
        int timeout = !empty ? 0 : (wait_ms > 2000u ? 2000 : (int)wait_ms);
        if (drive_ticks) {
            int t = ms_until(s->next_tick_ns, now);
            if (t < timeout) timeout = t;
        }
        if (s->rep_active) {
            int t = ms_until(s->rep_next_ns, now);
            if (t < timeout) timeout = t;
        }
        if (s->fling_ns != 0uLL) {
            int t = ms_until(s->fling_ns + TICK_NS, now);
            if (t < timeout) timeout = t;
        }
        if (s->dead) {
            // Its fd would report hangup at once on every read: sleep out the wait, never spin.
            (void)ui_linux_poll_fds(s, host, NULL, timeout);
        } else if (s->kind == UI_SURFACE_WAYLAND) {
            if (!wayland_wait(s, host, timeout)) shell_die(s);
        } else {
            x11_wait(s, host, timeout);
        }
    } else {
        (void)ui_linux_poll_fds(s, host, NULL, 0);
    }
    if (!s->dead) {
        if (s->kind == UI_SURFACE_WAYLAND) {
            if (read_wayland) wayland_dispatch_pending(s);
        } else {
            pump_x11(s);
            if (xcb_connection_has_error(s->xcb)) shell_die(s);
        }
    }
    now = mono_ns();
    // A repeat queued behind waiting input could keep the inbox from emptying, hiding the key's release.
    if (s->rep_active && inbox_empty && now >= s->rep_next_ns) {
        if (s->rep_rate <= 0) {
            s->rep_active = false;
        } else {
            key_down_repeat(s, s->rep_key, true);
            s->rep_next_ns = now + 1000000000uLL / (uint64_t)s->rep_rate;
        }
    }
    if (s->fling_ns != 0uLL && inbox_empty) fling_step(s, now);
    if (drive_ticks && now >= s->next_tick_ns) {
        push(s, (HostEvent){ .kind = EV_TICK, .t_ns = now });
        s->next_tick_ns = now + TICK_NS;
    }
    return drain_events(s, host, ev_buf, ev_cap);
}

// Lower `IconRun` entries into centered `TextRun`s (face 0) reusing per-shell scratch buffers.
// `UI_CAP_ICONS` stays unset because full-color BGRA8 icon atlasing and `blood_ui_evict_icon` are
// not implemented yet; this keeps SF Symbols, file icons, and emoji visible on Linux without adding
// a private PUA face slot.
#include "../ui_icons.h"

static void *linux_ensure_buf(void *ptr, size_t *cap, size_t need, size_t elem_size) {
    if (need <= *cap) return ptr;
    if (need > SIZE_MAX / elem_size) return NULL;
    size_t next = *cap ? *cap : 16u;
    while (next < need) {
        if (next > SIZE_MAX / 2u) { next = need; break; }
        next *= 2u;
    }
    if (next > SIZE_MAX / elem_size) next = need;
    void *grown = realloc(ptr, next * elem_size);
    if (!grown) return NULL;
    *cap = next;
    return grown;
}

static bool linux_utf8_valid(const uint8_t *s, size_t len) {
    return ui_utf8_clamp(s, len, len) == len;
}

static bool linux_caller_run_valid(const TextRun *tr, const uint8_t *text_bytes, uint64_t text_len, uint32_t orig_cn) {
    if (tr->size_milli == 0u || tr->rgba[3] == 0u) return false;
    if (!isfinite(tr->rect[0]) || !isfinite(tr->rect[1]) || !isfinite(tr->rect[2]) || !isfinite(tr->rect[3])) return false;
    if (!(tr->rect[2] > 1.0f) || !(tr->rect[3] > 1.0f)) return false;
    if (tr->byte_len == 0u || !text_bytes || (uint64_t)tr->byte_off + (uint64_t)tr->byte_len > text_len) return false;
    if ((tr->align & UI_RUN_CLIP_INDEX) != 0u) {
        uint32_t ref_ix = 0u;
        memcpy(&ref_ix, &tr->clip, sizeof(ref_ix));
        bool banded = (tr->align & UI_RUN_BANDED) != 0u;
        if (!(banded && ref_ix == UI_NO_CLIP) && ref_ix >= orig_cn) return false;
    }
    return true;
}

static uint16_t linux_pack_size_milli(float pt) {
    if (!(pt >= 1.0f)) pt = 1.0f;
    if (pt > 4095.9375f) pt = 4095.9375f;
    long sm = lroundf(pt * 16.0f);
    if (sm < 1L) sm = 1L;
    if (sm > (long)UINT16_MAX) sm = (long)UINT16_MAX;
    return (uint16_t)sm;
}

typedef struct LinuxOobFilter {
    QuadInst   *quads;
    TriInst    *tris;
    ImageInst  *images;
    StrokeInst *strokes;
} LinuxOobFilter;

static void linux_oob_filter_free(LinuxOobFilter *f) {
    free(f->quads);
    free(f->tris);
    free(f->images);
    free(f->strokes);
}

// Only called when synthesized banded-icon clips expanded `eff_cn` past `orig_cn`.
// Zero copies on valid frames; on malformed frames with OOB clip indices in [orig_cn, eff_cn),
// drops the OOB entries into temporary buffers (or returns false on OOM to drop synthesized clips).
static bool linux_filter_oob_caller_clips(
    uint32_t orig_cn,
    const QuadInst **quads, uint32_t *qn,
    const TriInst **tris, uint32_t *tn,
    const ImageInst **images, uint32_t *in_n,
    const StrokeInst **strokes, uint32_t *sn,
    LinuxOobFilter *owned
) {
    if (*quads && *qn > 0u) {
        uint32_t keep = 0u;
        for (uint32_t i = 0u; i < *qn; i++) if (inst_clip_ok((*quads)[i].flags, orig_cn)) keep++;
        if (keep < *qn) {
            if (keep > 0u) {
                owned->quads = (QuadInst *)malloc((size_t)keep * sizeof(QuadInst));
                if (!owned->quads) return false;
                uint32_t w = 0u;
                for (uint32_t i = 0u; i < *qn; i++) if (inst_clip_ok((*quads)[i].flags, orig_cn)) owned->quads[w++] = (*quads)[i];
                *quads = owned->quads;
            }
            *qn = keep;
        }
    }
    if (*tris && *tn > 0u) {
        uint32_t keep = 0u;
        for (uint32_t i = 0u; i < *tn; i++) if (clip_ok((*tris)[i].meta[0], orig_cn)) keep++;
        if (keep < *tn) {
            if (keep > 0u) {
                owned->tris = (TriInst *)malloc((size_t)keep * sizeof(TriInst));
                if (!owned->tris) return false;
                uint32_t w = 0u;
                for (uint32_t i = 0u; i < *tn; i++) if (clip_ok((*tris)[i].meta[0], orig_cn)) owned->tris[w++] = (*tris)[i];
                *tris = owned->tris;
            }
            *tn = keep;
        }
    }
    if (*images && *in_n > 0u) {
        uint32_t keep = 0u;
        for (uint32_t i = 0u; i < *in_n; i++) if (inst_clip_ok((*images)[i].flags, orig_cn)) keep++;
        if (keep < *in_n) {
            if (keep > 0u) {
                owned->images = (ImageInst *)malloc((size_t)keep * sizeof(ImageInst));
                if (!owned->images) return false;
                uint32_t w = 0u;
                for (uint32_t i = 0u; i < *in_n; i++) if (inst_clip_ok((*images)[i].flags, orig_cn)) owned->images[w++] = (*images)[i];
                *images = owned->images;
            }
            *in_n = keep;
        }
    }
    if (*strokes && *sn > 0u) {
        uint32_t keep = 0u;
        for (uint32_t i = 0u; i < *sn; i++) if (clip_ok((*strokes)[i].meta[0], orig_cn)) keep++;
        if (keep < *sn) {
            if (keep > 0u) {
                owned->strokes = (StrokeInst *)malloc((size_t)keep * sizeof(StrokeInst));
                if (!owned->strokes) return false;
                uint32_t w = 0u;
                for (uint32_t i = 0u; i < *sn; i++) if (clip_ok((*strokes)[i].meta[0], orig_cn)) owned->strokes[w++] = (*strokes)[i];
                *strokes = owned->strokes;
            }
            *sn = keep;
        }
    }
    return true;
}

static void linux_lower_icons(
    LinuxShell *s,
    const IconRun *icons, uint64_t icon_count,
    const TextRun *runs, uint32_t rn,
    const uint8_t *text_bytes, uint64_t text_len,
    const ClipRect *clips, uint32_t cn,
    const QuadInst **eff_quads, uint32_t *eff_qn,
    const TriInst **eff_tris, uint32_t *eff_tn,
    const ImageInst **eff_images, uint32_t *eff_in,
    const StrokeInst **eff_strokes, uint32_t *eff_sn,
    const TextRun **eff_runs, uint32_t *eff_rn,
    const uint8_t **eff_text, uint64_t *eff_tlen,
    const ClipRect **eff_clips, uint32_t *eff_cn,
    uint32_t *out_ic_prefix,
    LinuxOobFilter *oob_owned
) {
    if (!s || !icons || icon_count == 0uLL) return;
    if (!text_bytes && text_len > 0uLL) text_len = 0uLL;
    if (text_len > (uint64_t)SIZE_MAX) return;
    uint32_t in_n = (uint32_t)(icon_count < (uint64_t)UINT32_MAX ? icon_count : (uint64_t)UINT32_MAX);
    float scale = effective_scale(s);
    UiText *txt = ui_gpu_text(s->gpu);
    bool copied_text = false;
    bool copied_clips = false;
    uint32_t ic_out = 0u;
    size_t out_tlen = (size_t)text_len;
    uint32_t orig_cn = (clips && cn > 0u) ? (cn < UI_CLIP_CAP ? cn : UI_CLIP_CAP) : 0u;
    uint32_t out_cn = orig_cn;
    uint32_t caller_rn = (runs && rn > 0u) ? rn : 0u;
    uint32_t caller_res = 0u;
    for (uint32_t i = 0u; i < caller_rn && caller_res < UI_CLIP_CAP; i++) {
        if (linux_caller_run_valid(&runs[i], text_bytes, text_len, orig_cn)) caller_res++;
    }

    for (uint32_t i = 0u; i < in_n; i++) {
        // Stop once even a single 0-clip lowered icon would displace a valid caller TextRun.
        if ((uint64_t)out_cn + (uint64_t)ic_out + (uint64_t)caller_res + 1uLL > (uint64_t)UI_CLIP_CAP) break;
        const IconRun *ic = &icons[i];
        uint8_t base_kind = ic->kind & UI_ICON_KIND_MASK;
        if (base_kind == UI_ICON_PREWARM || ic->rgba[3] == 0u) continue;
        if (ic->byte_len == 0u || !text_bytes || (uint64_t)ic->byte_off + (uint64_t)ic->byte_len > text_len) continue;
        if (!isfinite(ic->rect[0]) || !isfinite(ic->rect[1]) ||
            !isfinite(ic->rect[2]) || !isfinite(ic->rect[3])) continue;
        if (!(ic->rect[2] > 1.0f) || !(ic->rect[3] > 1.0f)) continue;

        TextRun tr;
        memset(&tr, 0, sizeof(tr));
        tr.rect = ic->rect;
        tr.align = 1u | UI_RUN_TRIM_CAP | (((ic->kind & UI_ICON_OVERLAY) != 0u) ? UI_RUN_OVERLAY : 0u);

        // Validate clip and draw band without committing out_cn until all allocations succeed.
        bool clip_indexed = (ic->kind & UI_ICON_CLIP_INDEX) != 0u;
        uint32_t band = ui_icon_band(ic);
        bool need_synth_clip = false;
        uint32_t reuse_synth_slot = UI_NO_CLIP;
        if (clip_indexed) {
            uint32_t ref_ix = 0u;
            memcpy(&ref_ix, &ic->clip, sizeof(ref_ix));
            // Reject every indexed icon with ref_ix >= orig_cn (including UI_NO_CLIP).
            if (ref_ix >= orig_cn) continue;
            tr.align |= (uint8_t)(UI_RUN_CLIP_INDEX | (band != 0u ? UI_RUN_BANDED : 0u));
            memcpy(&tr.clip, &ref_ix, sizeof(ref_ix));
            memcpy((uint8_t *)&tr.clip + sizeof(uint32_t), &band, sizeof(band));
        } else {
            bool has_clip = (ic->clip[0] != 0.0f || ic->clip[1] != 0.0f ||
                             ic->clip[2] != 0.0f || ic->clip[3] != 0.0f);
            if (has_clip) {
                if (!isfinite(ic->clip[0]) || !isfinite(ic->clip[1]) ||
                    !isfinite(ic->clip[2]) || !isfinite(ic->clip[3]) ||
                    !(ic->clip[2] > 0.0f) || !(ic->clip[3] > 0.0f)) continue;
            }
            if (band != 0u) {
                if (has_clip) {
                    if (copied_clips && out_cn > orig_cn) {
                        uint32_t scan_lo = (out_cn - orig_cn > 64u) ? (out_cn - 64u) : orig_cn;
                        for (uint32_t k = out_cn; k > scan_lo; k--) {
                            uint32_t idx = k - 1u;
                            if (s->icon_clips[idx].rect[0] == ic->clip[0] && s->icon_clips[idx].rect[1] == ic->clip[1] &&
                                s->icon_clips[idx].rect[2] == ic->clip[2] && s->icon_clips[idx].rect[3] == ic->clip[3]) {
                                reuse_synth_slot = idx;
                                break;
                            }
                        }
                    }
                    if (reuse_synth_slot != UI_NO_CLIP) {
                        tr.align |= (uint8_t)(UI_RUN_CLIP_INDEX | UI_RUN_BANDED);
                        memcpy(&tr.clip, &reuse_synth_slot, sizeof(reuse_synth_slot));
                        memcpy((uint8_t *)&tr.clip + sizeof(uint32_t), &band, sizeof(band));
                    } else {
                        need_synth_clip = true;
                    }
                } else {
                    uint32_t none = UI_NO_CLIP;
                    tr.align |= (uint8_t)(UI_RUN_CLIP_INDEX | UI_RUN_BANDED);
                    memcpy(&tr.clip, &none, sizeof(none));
                    memcpy((uint8_t *)&tr.clip + sizeof(uint32_t), &band, sizeof(band));
                }
            } else {
                tr.clip = ic->clip;
            }
        }

        if ((uint64_t)out_cn + (uint64_t)ic_out + (uint64_t)caller_res + (need_synth_clip ? 2uLL : 1uLL) > (uint64_t)UI_CLIP_CAP) {
            continue;
        }

        // Native-tinted file/emoji/multicolor icons encode rgb=(0,0,0) with alpha; use theme ink.
        memcpy(tr.rgba, ic->rgba, 4u);
        bool native_tint = (base_kind == UI_ICON_FILE || base_kind == UI_ICON_EMOJI ||
                            (ic->weight & UI_ICON_MULTICOLOR) != 0u);
        if (native_tint && tr.rgba[0] == 0u && tr.rgba[1] == 0u && tr.rgba[2] == 0u) {
            uint8_t ink = s->theme_light ? 28u : 235u;
            tr.rgba[0] = ink; tr.rgba[1] = ink; tr.rgba[2] = ink;
        }

        const uint8_t *name = text_bytes + ic->byte_off;
        const char *glyph = NULL;
        char svg_text[4];
        uint8_t face = 0u;
        bool passthrough = (base_kind == UI_ICON_EMOJI)
                        || (base_kind == UI_ICON_SYMBOL && ((name[0] & 0x80u) != 0u || ui_is_ascii_keycap(name, ic->byte_len)));
        if (passthrough) {
            if (!linux_utf8_valid(name, ic->byte_len)) continue;
            tr.byte_off = ic->byte_off;
            tr.byte_len = ic->byte_len;
        } else if (base_kind == UI_ICON_FILE) {
            glyph = ui_icon_is_folder(name, ic->byte_len) ? "\xE2\x96\xA0" : "\xE2\x96\xA1";
        } else {
            int32_t svg = ui_icon_find(name, ic->byte_len);
            if (svg >= 0) {
                uint32_t cp = 0xE000u + (uint32_t)svg;
                svg_text[0] = (char)(0xE0u | (cp >> 12));
                svg_text[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                svg_text[2] = (char)(0x80u | (cp & 0x3Fu));
                svg_text[3] = '\0';
                glyph = svg_text;
                face = (uint8_t)UI_FACE_SVG;
            } else {
                glyph = ui_lookup_symbol(name, ic->byte_len);
            }
        }
        tr.face = face;

        // File and emoji icons ignore size_milli (matching macOS). Symbol icons clamp explicit
        // size_milli to 0.95*side, and glyphs are fitted against actual shaped advance so wide
        // emoji/VS16/keycap sequences never ellipsize while narrow symbols keep their full size.
        float side = fminf(ic->rect[2], ic->rect[3]);
        float pt;
        if (base_kind == UI_ICON_SYMBOL && ic->size_milli != 0u) {
            float cap_pt = fmaxf(side * 0.95f, 1.0f);
            float req_pt = (float)ic->size_milli / 16.0f;
            pt = req_pt < cap_pt ? req_pt : cap_pt;
        } else {
            pt = side * ((base_kind == UI_ICON_EMOJI) ? 0.65f : 0.8f);
        }
        if (txt && side > 1.0f && face != UI_FACE_SVG) {
            const uint8_t *gb = glyph ? (const uint8_t *)glyph : name;
            uint64_t gl_m = glyph ? (uint64_t)strlen(glyph) : (uint64_t)ic->byte_len;
            float fit_pt = pt < 1.0f ? 1.0f : (pt > 4095.9375f ? 4095.9375f : pt);
            float adv = ui_text_measure(txt, scale, gb, gl_m, fit_pt, 0u, NULL, 0u);
            if (isfinite(adv) && adv > side) pt = fit_pt * (side * 0.96f) / adv;
        }
        // An SVG icon fills the size it was asked for.
        if (face == UI_FACE_SVG) pt = ic->size_milli != 0u ? (float)ic->size_milli / 16.0f : side;
        tr.size_milli = linux_pack_size_milli(pt);

        size_t gl = glyph ? strlen(glyph) : 0u;
        if (ic_out == UINT32_MAX || (gl > 0u && out_tlen > (size_t)UINT32_MAX - gl)) break;

        TextRun *nr = (TextRun *)linux_ensure_buf(s->icon_runs, &s->icon_runs_cap, (size_t)ic_out + 1u, sizeof(TextRun));
        if (!nr) break;
        s->icon_runs = nr;

        if (gl > 0u) {
            uint8_t *nt = (uint8_t *)linux_ensure_buf(s->icon_text, &s->icon_text_cap, out_tlen + gl, 1u);
            if (!nt) break;
            s->icon_text = nt;
        }

        if (need_synth_clip) {
            ClipRect *nc = (ClipRect *)linux_ensure_buf(s->icon_clips, &s->icon_clips_cap, (size_t)out_cn + 1u, sizeof(ClipRect));
            if (!nc) break;
            s->icon_clips = nc;
            if (!copied_clips) {
                if (clips && orig_cn > 0u) memcpy(s->icon_clips, clips, (size_t)orig_cn * sizeof(ClipRect));
                copied_clips = true;
            }
            uint32_t slot = out_cn++;
            s->icon_clips[slot] = (ClipRect){ .rect = ic->clip, .radii = { 0.0f, 0.0f, 0.0f, 0.0f } };
            tr.align |= (uint8_t)(UI_RUN_CLIP_INDEX | UI_RUN_BANDED);
            memcpy(&tr.clip, &slot, sizeof(slot));
            memcpy((uint8_t *)&tr.clip + sizeof(uint32_t), &band, sizeof(band));
        }

        if (gl > 0u) {
            if (!copied_text) {
                if (text_bytes && text_len > 0uLL) memcpy(s->icon_text, text_bytes, (size_t)text_len);
                copied_text = true;
            }
            memcpy(s->icon_text + out_tlen, glyph, gl);
            tr.byte_off = (uint32_t)out_tlen;
            tr.byte_len = (uint32_t)gl;
            out_tlen += gl;
        }
        s->icon_runs[ic_out++] = tr;
    }

    if (ic_out == 0u) return;
    uint32_t lowered_count = ic_out;

    // Place lowered icon runs ahead of caller TextRuns (RANK_ICON < RANK_GLYPH) while validating
    // caller runs against the original text_len and orig_cn so OOB runs cannot alias appended data.
    if (caller_rn > UINT32_MAX - ic_out) return;
    if (caller_rn > 0u) {
        TextRun *nr = (TextRun *)linux_ensure_buf(s->icon_runs, &s->icon_runs_cap, (size_t)ic_out + (size_t)caller_rn, sizeof(TextRun));
        if (!nr) return;
        s->icon_runs = nr;
        for (uint32_t i = 0u; i < caller_rn; i++) {
            if (!linux_caller_run_valid(&runs[i], text_bytes, text_len, orig_cn)) continue;
            s->icon_runs[ic_out++] = runs[i];
        }
    }

    *eff_runs = s->icon_runs;
    *eff_rn = ic_out;
    if (out_ic_prefix) *out_ic_prefix = lowered_count;
    if (copied_text) {
        *eff_text = s->icon_text;
        *eff_tlen = (uint64_t)out_tlen;
    }
    if (copied_clips && out_cn > orig_cn) {
        const QuadInst *fq = *eff_quads; uint32_t fqn = *eff_qn;
        const TriInst *ft = *eff_tris; uint32_t ftn = *eff_tn;
        const ImageInst *fi = *eff_images; uint32_t fin = *eff_in;
        const StrokeInst *fs = *eff_strokes; uint32_t fsn = *eff_sn;
        if (linux_filter_oob_caller_clips(orig_cn, &fq, &fqn, &ft, &ftn, &fi, &fin, &fs, &fsn, oob_owned)) {
            *eff_quads = fq; *eff_qn = fqn;
            *eff_tris = ft; *eff_tn = ftn;
            *eff_images = fi; *eff_in = fin;
            *eff_strokes = fs; *eff_sn = fsn;
            *eff_clips = s->icon_clips;
            *eff_cn = out_cn;
        } else {
            linux_oob_filter_free(oob_owned);
            memset(oob_owned, 0, sizeof(*oob_owned));
        }
    }
}
// Every slice is lent for this call only: ui_gpu_render copies them, and keeps no pointer.
static uint64_t present_scene(
    const TriInst *tris, uint64_t tri_count,
    const IconRun *icons, uint64_t icon_count,
    uint64_t host,
    const QuadInst *quads, uint64_t quad_count,
    const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count,
    const ClipRect *clips, uint64_t clip_count,
    uint64_t flags,
    uint64_t sidebar_w_milli
) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || atomic_load_explicit(&s->dead, memory_order_acquire) || ui_shell_core_is_closing(&s->core)) return 0;
    bool offscreen_only = (flags & UI_PRESENT_OFFSCREEN) != 0uLL;
    // A hidden window takes no frame: on Wayland the first buffer would map it.
    if (!offscreen_only && !ui_shell_core_is_visible(&s->core) && s->kind != UI_SURFACE_HEADLESS) {
        if (!offscreen_only && (flags & 1uLL) == 0uLL) s->animating = false;
        return 0;
    }
    bool limited_live = !offscreen_only && s->kind != UI_SURFACE_HEADLESS && s->live_frame_limit > 0;
    if (limited_live) {
        pthread_mutex_lock(&s->mu);
        bool done = s->live_quit_sent;
        pthread_mutex_unlock(&s->mu);
        if (done) return 0;
    }
    if (!offscreen_only) {
        bool active = (flags & 1uLL) != 0;
        if (active && !s->animating) s->next_tick_ns = mono_ns() + TICK_NS;
        s->animating = active;
    }
    if (s->kind == UI_SURFACE_WAYLAND && !offscreen_only) {
        // A resize that arrived during the wait is queued, and this scene is laid out for the old size.
        uint32_t w = s->w_pt, h = s->h_pt;
        // Measuring frames must not measure the screen.
        if (getenv("BLOOD_UI_NO_VSYNC")) wayland_drop_frame(s);
        if (!wayland_frame_ready(s) || s->w_pt != w || s->h_pt != h) return 0;
        wayland_request_frame(s);
    }
    uint32_t tn = (uint32_t)(tri_count < UINT32_MAX ? tri_count : UINT32_MAX);
    uint32_t qn = (uint32_t)(quad_count < UINT32_MAX ? quad_count : UINT32_MAX);
    uint32_t rn = (uint32_t)(run_count < UINT32_MAX ? run_count : UINT32_MAX);
    uint32_t sn = (uint32_t)(stroke_count < UINT32_MAX ? stroke_count : UINT32_MAX);
    uint32_t in = (uint32_t)(image_count < UINT32_MAX ? image_count : UINT32_MAX);
    uint32_t cn = (uint32_t)(clip_count < UINT32_MAX ? clip_count : UINT32_MAX);
    const QuadInst *eff_quads = quads; uint32_t eff_qn = qn;
    const TriInst *eff_tris = tris; uint32_t eff_tn = tn;
    const ImageInst *eff_images = images; uint32_t eff_in = in;
    const StrokeInst *eff_strokes = strokes; uint32_t eff_sn = sn;
    const TextRun *eff_runs = runs; uint32_t eff_rn = rn;
    const uint8_t *eff_text = text_bytes; uint64_t eff_tlen = text_len;
    const ClipRect *eff_clips = clips; uint32_t eff_cn = cn;
    uint32_t ic_prefix = 0u;
    LinuxOobFilter oob_owned;
    memset(&oob_owned, 0, sizeof(oob_owned));
    if (icons && icon_count > 0uLL) {
        linux_lower_icons(
            s, icons, icon_count,
            runs, rn, text_bytes, text_len, clips, cn,
            &eff_quads, &eff_qn, &eff_tris, &eff_tn,
            &eff_images, &eff_in, &eff_strokes, &eff_sn,
            &eff_runs, &eff_rn, &eff_text, &eff_tlen,
            &eff_clips, &eff_cn, &ic_prefix, &oob_owned
        );
    }
    ui_gpu_set_icon_run_prefix(s->gpu, ic_prefix);
    ui_gpu_draw_aside(s->gpu, offscreen_only);
    uint64_t us = ui_gpu_render_scene(
        s->gpu, eff_tris, eff_tn, eff_quads, eff_qn, eff_runs, eff_rn, eff_text, eff_tlen,
        eff_strokes, eff_sn, eff_images, eff_in, eff_clips, eff_cn, (float)sidebar_w_milli / 256.0f
    );
    linux_oob_filter_free(&oob_owned);
    // No frame, no commit: the compositor will never answer this request.
    // A frame beside the screen has asked for nothing and brings the surface nothing.
    if (!offscreen_only && us == 0 && s->kind == UI_SURFACE_WAYLAND) wayland_drop_frame(s);
    if (!offscreen_only && us > 0) s->wl_scale_pending = false;
    if (s->kind == UI_SURFACE_WAYLAND && wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) {
        shell_die(s);
    }
    if (limited_live && us > 0uLL) {
        bool send_quit = false;
        pthread_mutex_lock(&s->mu);
        if (!atomic_load_explicit(&s->dead, memory_order_acquire) &&
            linux_live_frame_step(s->live_frame_limit, &s->live_frames_presented, &s->live_quit_sent)) {
            (void)push_locked(s, (HostEvent){ .kind = EV_QUIT, .t_ns = mono_ns() });
            send_quit = true;
        }
        pthread_mutex_unlock(&s->mu);
        if (send_quit) signal_wake(s);
    }
    if (s->kind == UI_SURFACE_HEADLESS) {
        uint64_t kind_bits = flags & 6uLL;
        s->last_quads = qn; s->last_runs = rn; s->last_strokes = sn; s->last_images = in;
        if (kind_bits == 2uLL) s->paint_n++;
        if (kind_bits == 4uLL) s->relayout_n++;
        if (kind_bits == 6uLL) s->rebuild_n++;
        if (s->gpu_n < BENCH_MAX) s->gpu_us[s->gpu_n++] = us;
    }
    return us;
}

uint64_t blood_linux_present(
    uint64_t host,
    const QuadInst *quads, uint64_t quad_count,
    const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count,
    const ClipRect *clips, uint64_t clip_count,
    uint64_t flags,
    uint64_t sidebar_w_milli
) {
    return present_scene(NULL, 0, NULL, 0, host, quads, quad_count, runs, run_count, text_bytes, text_len,
                         strokes, stroke_count, images, image_count, clips, clip_count, flags, sidebar_w_milli);
}

// Shows or hides the window; 1 when it changed. Wayland unmaps by committing no buffer, and maps
// again once the compositor configures the next commit and a present attaches a frame.
uint64_t blood_linux_set_visible(uint64_t host, uint64_t visible) {
    BORROW_SHELL(s, host);
    bool want_visible = visible != 0;
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS || ui_shell_core_is_visible(&s->core) == want_visible) return 0;
    ui_shell_core_set_visible(&s->core, want_visible);
    if (s->kind == UI_SURFACE_XCB) {
        x11_set_visible(s);
        return 1;
    }
    if (s->kind == UI_SURFACE_WAYLAND) return wayland_set_visible(s);
    return 1;
}

uint64_t blood_linux_toggle_fullscreen(uint64_t host) {
    BORROW_SHELL(s, host);
    return s ? toggle_fullscreen(s) : 0;
}

uint64_t blood_linux_font(uint64_t host, uint64_t face, const uint8_t *spec, uint64_t spec_len, uint64_t weight) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || face > 255u) return 0;
    return ui_gpu_register_face(s->gpu, (uint32_t)face, spec, spec_len, (uint32_t)(weight > 15u ? 3u : weight)) ? 1u : 0u;
}

uint64_t blood_linux_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || image > UINT32_MAX || w > UINT32_MAX || h > UINT32_MAX) return 0;
    return ui_gpu_upload_image(s->gpu, (uint32_t)image, rgba, rgba_len, (uint32_t)w, (uint32_t)h);
}

uint64_t blood_linux_image_release(uint64_t host, uint64_t image) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || image == 0 || image > UINT32_MAX) return 0;
    ui_gpu_release_image(s->gpu, (uint32_t)image);
    return 1;
}

uint64_t blood_linux_screenshot(uint64_t host, const uint8_t *path, uint64_t path_len) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || !path || path_len == 0 || path_len >= 4096u) return 0;
    if (memchr(path, 0, (size_t)path_len) != NULL) return 0;
    char cpath[4096];
    memcpy(cpath, path, (size_t)path_len);
    cpath[path_len] = '\0';
    return ui_gpu_save_png(s->gpu, cpath) ? 1u : 0u;
}

uint64_t blood_linux_post_next(uint64_t host, UiLinuxPostPass fn, void *ctx) {
    BORROW_SHELL(s, host);
    return s && s->gpu && ui_gpu_post_next(s->gpu, fn, ctx);
}

uint64_t blood_linux_read_pixels(uint64_t host, uint8_t *dst, uint64_t dst_cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0uLL;
    return ui_gpu_read_pixels(s->gpu, dst, dst_cap);
}

uint64_t blood_linux_display_at_pointer(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !out || out_cap < 1u) return 0u;
    // Wayland does not expose global pointer coordinates; report the surface's active wl_output.
    if (s->kind == UI_SURFACE_WAYLAND) return fill_wayland_display(s, out);
    if (s->kind == UI_SURFACE_XCB) return fill_x11_display(s, true, out);
    return 0u;
}

uint64_t blood_linux_window_display(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !out || out_cap < 1u) return 0u;
    if (s->kind == UI_SURFACE_WAYLAND) return fill_wayland_display(s, out);
    if (s->kind == UI_SURFACE_XCB) return fill_x11_display(s, false, out);
    return 0u;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void destroy_shell(LinuxShell *s, bool save_png) {
    if (!s) return;
    if (save_png && s->kind == UI_SURFACE_HEADLESS && s->gpu && !s->headless_daemon && s->png_path) {
        bool ok = ui_gpu_save_png(s->gpu, s->png_path);
        printf("saved PNG: %s (%s)\n", s->png_path, ok ? "ok" : "FAILED");
        printf("ui headless run (Blood + owned wgpu-native Vulkan + FreeType R8 atlas):\n");
        printf("  last frame: %u quads, %u text runs, %u strokes, %u images, viewport %ux%u@%.0fx\n",
               s->last_quads, s->last_runs, s->last_strokes, s->last_images, s->w_pt, s->h_pt, (double)s->scale);
        printf("  frames: %u paint, %u relayout, %u rebuild\n", s->paint_n, s->relayout_n, s->rebuild_n);
        if (s->gpu_n > 0) {
            qsort(s->gpu_us, s->gpu_n, sizeof(uint64_t), cmp_u64);
            printf("  GPU submit: n=%u min=%llu us p50=%llu us p99=%llu us max=%llu us\n", s->gpu_n,
                   (unsigned long long)s->gpu_us[0], (unsigned long long)s->gpu_us[(s->gpu_n * 50u) / 100u],
                   (unsigned long long)s->gpu_us[(s->gpu_n * 99u) / 100u], (unsigned long long)s->gpu_us[s->gpu_n - 1u]);
        }
    }
    // The renderer goes first: its swapchain presents to the surface torn down below.
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    pthread_mutex_lock(&g_linux_a11y_mu);
    ui_linux_a11y_destroy(s->a11y);
    s->a11y = NULL;
    pthread_mutex_unlock(&g_linux_a11y_mu);
#endif
    ui_gpu_destroy(s->gpu);
    teardown_wayland(s);
    teardown_x11(s);
    compose_close(s);
    if (s->xkb_ctx) xkb_context_unref(s->xkb_ctx);
    if (s->wake_fds[0] >= 0) close(s->wake_fds[0]);
    if (s->wake_fds[1] >= 0) close(s->wake_fds[1]);
    pthread_mutex_lock(&g_linux_slot_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        if (g_linux_shell_at[i] == s) {
            g_linux_shell_at[i] = NULL;
            g_linux_slot_handle[i] = 0uLL;
            g_linux_resize_synthetic[i] = false;
        }
    }
    pthread_mutex_unlock(&g_linux_slot_mu);
    free(s->icon_runs);
    free(s->icon_text);
    free(s->icon_clips);
    free(s->areas);
    free(s->area_kinds);
    free(s->drop_paths);
    if (s->mu_init) pthread_mutex_destroy(&s->mu);
    free(s);
}

static void close_shell_deferred(void *ptr) {
    destroy_shell((LinuxShell *)ptr, true);
}

uint64_t blood_linux_close(uint64_t host) {
    (void)ui_host_table_close(&g_shells, host, wake_shell_for_close, close_shell_deferred);
    return 0;
}


uint64_t blood_ui_capabilities(void) {
    uint64_t caps = UI_CAP_UI_SCALE;
    // Before open, only an X11-only session guarantees positioning. Window.open
    // also probes the selected backend in case Wayland falls back to X11.
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x = getenv("DISPLAY");
    if (x && *x && !(wl && *wl)) caps |= UI_CAP_PANEL_ORIGIN;
    // UI_CAP_A11Y stays gated off until a real org.a11y.Bus AT-SPI2 adapter with object
    // registration and siiva{sv} signals is wired (UI_LINUX_A11Y_ENABLED == 0).
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    caps |= UI_CAP_A11Y;
#endif
    caps |= UI_CAP_IME;
    return caps;
}

static bool match_scripted_headless(void *ptr, void *ctx) {
    (void)ctx;
    LinuxShell *cand = (LinuxShell *)ptr;
    if (cand->kind != UI_SURFACE_HEADLESS) return false;
    pthread_mutex_lock(&cand->mu);
    bool scripted = !cand->custom_headless;
    pthread_mutex_unlock(&cand->mu);
    return scripted;
}

uint64_t blood_ui_now_ns(void) {
    return ui_host_table_for_each(&g_shells, match_scripted_headless, NULL) ? 0uLL : mono_ns();
}

// The window that shows the first picture and waits for the program to open its own, which then is this one (bloody-teams patch, see
// ui_first_picture.h). Only the thread of the windows uses it.
static uint64_t g_early_host = 0uLL;

static uint64_t take_early_window(const uint8_t *title, uint64_t title_len, uint64_t kind) {
    uint64_t host = g_early_host;
    if (host == 0uLL || (kind & UI_WINDOW_KIND_MASK) != UI_WINDOW_STANDARD || (kind & UI_WINDOW_HEADLESS_DAEMON) != 0uLL
        || (kind & UI_WINDOW_BORDERLESS) == 0uLL) return 0uLL;
    g_early_host = 0uLL;
    bool ok = false;
    {
        BORROW_SHELL(s, host);
        ok = s && !s->dead && wayland_attach_renderer(s);
        if (ok) {
            s->theme_light = (kind & UI_WINDOW_LIGHT) != 0uLL;
            ui_gpu_set_theme(s->gpu, s->theme_light);
            // The program lays out for the size it asked for until it hears of the one there is.
            push(s, (HostEvent){ .kind = EV_RESIZE, .a = (int32_t)(s->w_pt * 16u), .b = (int32_t)(s->h_pt * 16u), .t_ns = mono_ns() });
        }
    }
    if (!ok) {
        (void)blood_linux_close(host);
        return 0uLL;
    }
    (void)blood_ui_set_title(host, title, title_len);
    return host;
}

uint64_t blood_ui_first_picture_show(const uint8_t *path, uint64_t path_len, const uint8_t *key, uint64_t key_len, const uint8_t *title, uint64_t title_len) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (g_early_host != 0uLL || !wl || !wl[0]) return 0uLL;
    UiPicture *p = ui_picture_load(path, path_len, key, key_len);
    if (!p) return 0uLL;
    double k = (double)p->head.scale_milli / 1000.0;
    g_opening_picture = p;
    uint64_t host = blood_linux_open_kind((uint64_t)(p->head.px_w / k + 0.5), (uint64_t)(p->head.px_h / k + 0.5), title, title_len,
                                          UI_WINDOW_STANDARD | UI_WINDOW_BORDERLESS);
    g_opening_picture = NULL;
    uint64_t shown = 0uLL;
    if (host != 0uLL) {
        g_early_host = host;
        (void)blood_ui_set_ui_scale(host, p->head.ui_scale_milli);
        BORROW_SHELL(s, host);
        // A compositor that gives the window another size means no picture. The window is not on screen yet and is an ordinary one then.
        if (s && wayland_show_picture(s, p)) shown = 1uLL;
    }
    ui_picture_free(p);
    return shown;
}

static uint64_t keep_picture(uint64_t host, const uint8_t *path, uint64_t path_len, const uint8_t *key, uint64_t key_len) {
    UiPictureHead h = { 0 };
    if (!ui_picture_key(h.key, key, key_len) || blood_ui_window_placement(host, h.place, 5uLL) != 1uLL) return 0uLL;
    BORROW_SHELL(s, host);
    if (!s || s->dead || !s->gpu || s->kind != UI_SURFACE_WAYLAND || s->fullscreen) return 0uLL;
    uint64_t size = ui_gpu_read_pixels(s->gpu, NULL, 0uLL);
    h.px_w = (uint32_t)(size >> 32);
    h.px_h = (uint32_t)size;
    h.scale_milli = (uint32_t)lroundf(s->scale * 1000.0f);
    h.ui_scale_milli = (uint32_t)lroundf(ui_scale_of(s) * 1000.0f);
    uint64_t bytes = (uint64_t)h.px_w * h.px_h * 4u;
    uint32_t *px = bytes ? malloc((size_t)bytes) : NULL;
    bool ok = px && ui_gpu_read_pixels(s->gpu, (uint8_t *)px, bytes) == bytes && ui_picture_save(path, path_len, h, px);
    free(px);
    return ok ? 1uLL : 0uLL;
}

uint64_t blood_ui_first_picture_keep(uint64_t host, const uint8_t *path, uint64_t path_len, const uint8_t *key, uint64_t key_len) {
    uint64_t kept = keep_picture(host, path, path_len, key, key_len);
    // Also when it did not keep it: the frame beside the screen was drawn before anyone asked.
    BORROW_SHELL(s, host);
    if (s && s->gpu && s->kind != UI_SURFACE_HEADLESS) {
        ui_gpu_draw_aside(s->gpu, false);
        ui_gpu_drop_offscreen(s->gpu);
    }
    return kept;
}

void blood_ui_first_picture_discard(void) {
    uint64_t host = g_early_host;
    g_early_host = 0uLL;
    if (host != 0uLL) (void)blood_linux_close(host);
}

uint64_t blood_ui_open(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len, uint64_t kind) {
    uint64_t early = take_early_window(title, title_len, kind);
    if (early != 0uLL) return early;
    return blood_linux_open_kind(w, h, title, title_len, kind);
}
uint64_t blood_ui_close(uint64_t host) { return blood_linux_close(host); }
uint64_t blood_ui_adopt(uint64_t host) {
    if (host == 0uLL || tl_linux_in_live_cb) return 0uLL;
    if (linux_host_slot(host) >= UI_MAX_WINDOWS) return 0uLL;
    BORROW_SHELL(s, host);
    if (!s || atomic_load_explicit(&s->dead, memory_order_acquire) || ui_shell_core_is_closing(&s->core)) return 0uLL;
    if (linux_live_is_active(host, s)) return 0uLL;
    if (s->kind == UI_SURFACE_XCB) {
        if (!s->xcb || !s->xwin) return 0uLL;
        if (xcb_connection_has_error(s->xcb)) { shell_die(s); return 0uLL; }
    }
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    UiLinuxA11y *old_a11y = NULL;
    pthread_mutex_lock(&g_linux_a11y_mu);
#endif
    pthread_mutex_lock(&s->mu);
    if (atomic_load_explicit(&s->dead, memory_order_acquire) ||
        ui_shell_core_is_closing(&s->core) ||
        linux_live_is_active(host, s)) {
        pthread_mutex_unlock(&s->mu);
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
        pthread_mutex_unlock(&g_linux_a11y_mu);
#endif
        return 0uLL;
    }
    bool focused = s->kind == UI_SURFACE_HEADLESS ? true : s->focused;
    s->fd_next = 0;
    s->fd_first = false;
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    old_a11y = s->a11y;
    s->a11y = NULL;
#endif
    if (s->gpu) (void)ui_gpu_post_next(s->gpu, NULL, NULL);
    if (s->kind == UI_SURFACE_HEADLESS) s->custom_headless = true;
    s->rep_active = false;
    compose_reset(s);
    s->ime_preedit_len = 0u;
    s->ime_preedit[0] = '\0';
    s->ime_commits = (UiImeCommitQueue){ 0 };
    s->ti_pending_preedit = false;
    s->ti_pending_commit = false;
    s->ti_preedit_pend_len = 0u;
    s->ti_commit_pend_len = 0u;
    bool had_pending = s->quit_pending;
    uint32_t saved_mods = s->quit_pending_mods;
    uint64_t saved_ns = s->quit_pending_ns;
    s->quit_pending = false;
    s->quit_pending_mods = 0u;
    s->quit_pending_ns = 0uLL;
    s->repaint_pending = false;
    s->repaint_turn = 0u;
    for (uint32_t src = s->head; src != s->tail; src = (src + 1u) % INBOX_CAP) {
        if (s->inbox[src].kind == EV_QUIT) {
            ui_inbox_latch_quit(&s->quit_pending, &s->quit_pending_mods, &s->quit_pending_ns, s->inbox[src].mods, s->inbox[src].t_ns);
        }
    }
    if (had_pending) {
        ui_inbox_latch_quit(&s->quit_pending, &s->quit_pending_mods, &s->quit_pending_ns, saved_mods, saved_ns);
    }
    s->tail = s->head;
    drop_posts_locked(s);
    linux_set_resize_synthetic(host, s, false);
    (void)flush_quit_locked(s);
    uint64_t ts = mono_ns();
    bool resize_queued = push_locked(s, (HostEvent){
        .kind = EV_RESIZE,
        .mods = 0u,
        .a = (int32_t)(s->w_pt * 16u),
        .b = (int32_t)(s->h_pt * 16u),
        .t_ns = ts,
    });
    linux_set_resize_synthetic(host, s, resize_queued);
    (void)push_locked(s, (HostEvent){
        .kind = focused ? EV_FOCUS : EV_BLUR,
        .mods = 0u,
        .a = 0,
        .b = 0,
        .t_ns = ts,
    });
    pthread_mutex_unlock(&s->mu);
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    pthread_mutex_unlock(&g_linux_a11y_mu);
    if (old_a11y) ui_linux_a11y_destroy(old_a11y);
#endif
    if (s->kind == UI_SURFACE_WAYLAND) (void)wayland_sync_ime_cursor(s, (UiImeCursor){ 0 });
    bool cursor_ok = true;
    if (s->kind == UI_SURFACE_XCB) cursor_ok = x11_set_cursor(s, UI_CURSOR_DEFAULT) != 0uLL;
    if (!cursor_ok) shell_die(s);
    reset_fd_watches(host);
    signal_wake(s);
    return cursor_ok ? host : 0uLL;
}
uint64_t blood_ui_set_visible(uint64_t host, uint64_t visible) { return blood_linux_set_visible(host, visible); }

uint64_t blood_ui_set_title(uint64_t host, const uint8_t *title, uint64_t title_len) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || (title_len > 0uLL && !title)) return 0u;
    size_t tl = 0u;
    if (title && title_len > 0uLL) {
        size_t max_t = title_len < (uint64_t)(sizeof(s->title) - 1u) ? (size_t)title_len : (sizeof(s->title) - 1u);
        const uint8_t *nul = memchr(title, 0, max_t);
        if (nul) max_t = (size_t)(nul - title);
        tl = ui_utf8_clamp(title, max_t, max_t);
        if (tl > 0u) memcpy(s->title, title, tl);
    }
    s->title[tl] = '\0';
    if (s->kind == UI_SURFACE_WAYLAND) wayland_set_title(s);
    else if (s->kind == UI_SURFACE_XCB) x11_set_title(s);
    return s->dead ? 0u : 1u;
}

uint64_t blood_ui_set_theme(uint64_t host, uint64_t light) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || light > 1uLL) return 0u;
    s->theme_light = light != 0uLL;
    if (s->gpu) ui_gpu_set_theme(s->gpu, s->theme_light);
    return s->kind == UI_SURFACE_HEADLESS ? 1u : 0u;
}

uint64_t blood_ui_set_window_level(uint64_t host, uint64_t level) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || level > UI_WINDOW_LEVEL_SCREEN_SAVER) return 0u;
    if (s->kind == UI_SURFACE_XCB) return x11_set_window_level(s, level);
    return s->kind == UI_SURFACE_HEADLESS ? 1u : 0u;
}

void blood_ui_set_logical_size(uint64_t host, uint32_t w_pt, uint32_t h_pt) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || w_pt < 10u || h_pt < 10u) return;
    if (w_pt > 16384u) w_pt = 16384u;
    if (h_pt > 16384u) h_pt = 16384u;
    uint32_t min_w_u = s->min_w_pt > 0.0f ? (uint32_t)ceilf(s->min_w_pt) : 0u;
    uint32_t min_h_u = s->min_h_pt > 0.0f ? (uint32_t)ceilf(s->min_h_pt) : 0u;
    if (w_pt < min_w_u) w_pt = min_w_u;
    if (h_pt < min_h_u) h_pt = min_h_u;
    if (w_pt > 16384u) w_pt = 16384u;
    if (h_pt > 16384u) h_pt = 16384u;
    // The app repeats the size it was told; the surface may be a part of a point smaller.
    if (w_pt == s->w_pt && h_pt == s->h_pt) return;
    s->w_pt = w_pt;
    s->h_pt = h_pt;
    surface_from_points(s);
    configure_x11_window_size(s);
    resize_gpu_for_shell(s);
    pthread_mutex_lock(&s->mu);
    linux_patch_synthetic_resize_locked(host, s);
    pthread_mutex_unlock(&s->mu);
}

uint64_t blood_ui_set_min_size(uint64_t host, float min_w_pt, float min_h_pt) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !isfinite(min_w_pt) || !isfinite(min_h_pt)) return 0u;
    s->min_w_pt = !(min_w_pt > 0.0f) ? 0.0f : (min_w_pt > 16384.0f ? 16384.0f : min_w_pt);
    s->min_h_pt = !(min_h_pt > 0.0f) ? 0.0f : (min_h_pt > 16384.0f ? 16384.0f : min_h_pt);
    uint32_t min_w_u = s->min_w_pt > 0.0f ? (uint32_t)ceilf(s->min_w_pt) : 0u;
    uint32_t min_h_u = s->min_h_pt > 0.0f ? (uint32_t)ceilf(s->min_h_pt) : 0u;
    if (min_w_u > s->w_pt || min_h_u > s->h_pt) {
        if (min_w_u > s->w_pt) s->w_pt = min_w_u;
        if (min_h_u > s->h_pt) s->h_pt = min_h_u;
        surface_from_points(s);
        configure_x11_window_size(s);
        resize_gpu_for_shell(s);
        pthread_mutex_lock(&s->mu);
        linux_patch_synthetic_resize_locked(host, s);
        pthread_mutex_unlock(&s->mu);
    }
    sync_wayland_min_size(s);
    sync_x11_min_size(s);
    return 1u;
}

uint64_t blood_ui_set_cursor(uint64_t host, uint32_t kind) {
    if (kind > UI_CURSOR_RESIZE_NS) return 0u;
    BORROW_SHELL(s, host);
    if (!s || s->dead) return 0u;
    if (s->kind == UI_SURFACE_WAYLAND) return wayland_set_cursor(s, kind);
    if (s->kind == UI_SURFACE_XCB) return x11_set_cursor(s, kind);
    return s->kind == UI_SURFACE_HEADLESS ? 1u : 0u;
}

uint64_t blood_ui_set_overlay_hits(uint64_t host, const ClipRect *rects, uint64_t rects_len, uint64_t blocking_len) {
    if (blocking_len > rects_len) return 0uLL;
    if (rects_len > (uint64_t)UI_OVERLAY_HIT_CAP || (rects_len > 0uLL && !rects)) return 0uLL;
    BORROW_SHELL(s, host);
    if (!s || s->dead) return 0uLL;
    return 1uLL;
}

uint64_t blood_ui_toggle_fullscreen(uint64_t host) { return blood_linux_toggle_fullscreen(host); }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    return blood_linux_post_event(host, kind, mods, a, b);
}
uint64_t blood_ui_poll(uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap) {
    if (tl_linux_in_live_cb) return 0u;
    return blood_linux_poll(host, wait_ms, ev_buf, ev_cap);
}
uint64_t blood_ui_poll_live(
    uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap,
    UiLiveEventFn on_live, uint64_t ctx
) {
    if (!ev_buf || ev_cap == 0 || tl_linux_in_live_cb) return 0u;
    bool live_entered = on_live ? linux_live_enter(host) : false;
    uint64_t n = blood_linux_poll(host, wait_ms, ev_buf, ev_cap);
    if (!on_live || n == 0u) {
        if (live_entered) linux_live_leave(host);
        return n;
    }
    uint64_t dst = 0u;
    for (uint64_t i = 0u; i < n; i++) {
        HostEvent ev = ev_buf[i];
        if (ev.kind == EV_RESIZE) {
            bool live = false;
            {
                BORROW_SHELL(s, host);
                if (s) {
                    live = true;
                    if (!atomic_load_explicit(&s->dead, memory_order_acquire)) {
                        float rw = (float)ev.a / 16.0f;
                        float rh = (float)ev.b / 16.0f;
                        if (s->kind == UI_SURFACE_HEADLESS) {
                            if (rw < 10.0f) rw = 10.0f;
                            if (rh < 10.0f) rh = 10.0f;
                            if (s->min_w_pt > rw) rw = s->min_w_pt;
                            if (s->min_h_pt > rh) rh = s->min_h_pt;
                            if (rw > 16384.0f) rw = 16384.0f;
                            if (rh > 16384.0f) rh = 16384.0f;
                            uint32_t nw = (uint32_t)lroundf(rw);
                            uint32_t nh = (uint32_t)lroundf(rh);
                            if (nw != s->w_pt || nh != s->h_pt) {
                                s->w_pt = nw;
                                s->h_pt = nh;
                                resize_gpu_for_shell(s);
                            }
                        } else {
                            if (rw < 1.0f) rw = 1.0f;
                            if (rh < 1.0f) rh = 1.0f;
                            if (rw > 16384.0f) rw = 16384.0f;
                            if (rh > 16384.0f) rh = 16384.0f;
                        }
                        ev.a = (int32_t)lroundf(rw * 16.0f);
                        ev.b = (int32_t)lroundf(rh * 16.0f);
                    }
                }
            }
            if (!live) {
                if (live_entered) linux_live_leave(host);
                return dst;
            }
            bool inner_entered = linux_live_enter(host);
            tl_linux_in_live_cb = true;
            uint64_t handled = on_live(host, &ev, ctx);
            tl_linux_in_live_cb = false;
            if (inner_entered) linux_live_leave(host);
            if (handled != 0u) continue;
        }
        ev_buf[dst++] = ev;
    }
    if (live_entered) linux_live_leave(host);
    return dst;
}

uint64_t blood_ui_present_frame(
    uint64_t host, const QuadInst *quads, uint64_t quad_count, const TriInst *tris, uint64_t tri_count,
    const IconRun *icons, uint64_t icon_count, const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len, const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count, const ClipRect *clips, uint64_t clip_count,
    uint64_t flags, uint64_t sidebar_w_milli
) {
    // Full CAP_TRIS requires analytic edge antialiasing too.
    return present_scene(tris, tri_count, icons, icon_count,
        host, quads, quad_count, runs, run_count, text_bytes, text_len,
        strokes, stroke_count, images, image_count, clips, clip_count, flags, sidebar_w_milli
    );
}

uint64_t blood_ui_font(uint64_t host, uint64_t face, const uint8_t *spec, uint64_t spec_len, uint64_t weight) {
    return blood_linux_font(host, face, spec, spec_len, weight);
}
float blood_ui_measure_text(
    uint64_t host, const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight,
    const uint8_t *family, uint64_t family_len
) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0.0f;
    return ui_text_measure(
        ui_gpu_text(s->gpu), effective_scale(s), text, text_len, size_pt,
        (uint32_t)(weight < UI_FACE_SLOTS ? weight : 0u), family, family_len
    );
}
uint64_t blood_ui_font_metrics(uint64_t host, float size_pt, uint64_t face, float *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || !out || out_cap < 4uLL || face > (uint64_t)UINT32_MAX) return 0uLL;
    UiText *t = ui_gpu_text(s->gpu);
    if (!t) return 0uLL;
    float m[4] = { 0 };
    if (!ui_text_font_metrics(t, size_pt, (uint32_t)face, m)) return 0uLL;
    memcpy(out, m, sizeof m);
    return 4uLL;
}
uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h) {
    return blood_linux_image(host, image, rgba, rgba_len, w, h);
}
uint64_t blood_ui_image_release(uint64_t host, uint64_t image) { return blood_linux_image_release(host, image); }
uint64_t blood_ui_screenshot(uint64_t host, const uint8_t *path, uint64_t path_len) {
    return blood_linux_screenshot(host, path, path_len);
}
uint64_t blood_ui_read_pixels(uint64_t host, uint8_t *dst, uint64_t dst_cap) {
    return blood_linux_read_pixels(host, dst, dst_cap);
}
uint64_t blood_ui_display_at_pointer(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap) {
    return blood_linux_display_at_pointer(host, out, out_cap);
}
uint64_t blood_ui_window_display(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap) {
    return blood_linux_window_display(host, out, out_cap);
}

uint64_t blood_ui_set_ui_scale(uint64_t host, uint64_t scale_milli) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || scale_milli == 0uLL) return 0u;
    if (scale_milli < 500uLL) scale_milli = 500uLL;
    if (scale_milli > 4000uLL) scale_milli = 4000uLL;
    float next_ui = (float)scale_milli / 1000.0f;
    if (fabsf(next_ui - ui_scale_of(s)) < 0.0005f) return 1u;
    s->ui_scale = next_ui;
    sync_wayland_min_size(s);
    sync_x11_min_size(s);
    if (!s->is_panel && s->kind != UI_SURFACE_HEADLESS) {
        // Zoom as a browser does: the window keeps its size and the content gets more or less room.
        uint32_t w = s->surf_w, h = s->surf_h;
        s->surf_w = 0u;
        take_surface_size(s, w, h);
        return 1u;
    }
    surface_from_points(s);
    configure_x11_window_size(s);
    resize_gpu_for_shell(s);
    return 1u;
}

float blood_ui_ui_scale(uint64_t host) {
    BORROW_SHELL(s, host);
    return ui_scale_of(s);
}

// Capability-gated hooks (return 0 cleanly while their UI_CAP_* bits are unset on Linux).
uint64_t blood_ui_register_hotkey(uint64_t host, uint64_t id, uint64_t key_code, uint64_t mods) {
    (void)host; (void)id; (void)key_code; (void)mods; return 0u;
}
uint64_t blood_ui_unregister_hotkey(uint64_t host, uint64_t id) { (void)host; (void)id; return 0u; }
uint64_t blood_ui_set_glass(uint64_t host, const GlassKnobs *knobs, uint64_t count) {
    (void)host; (void)knobs; (void)count; return 0u;
}
uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
) {
    (void)host; (void)slot; (void)pixels; (void)pixels_len; (void)w; (void)h; (void)row_bytes; (void)order;
    return 0u;
}
uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot) { (void)host; (void)slot; return 0u; }
// This backend has no external texture leases.
uint64_t blood_ui_gpu_fence(uint64_t host, uint64_t token) { (void)host; (void)token; return 0u; }
uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len) {
    (void)host; (void)key; (void)key_len; return 0u;
}
uint64_t blood_ui_haptic(uint64_t host, uint64_t kind) { (void)host; (void)kind; return 0u; }
uint64_t blood_ui_set_screen_share_private(uint64_t host, uint64_t hidden) { (void)host; (void)hidden; return 0u; }
uint64_t blood_ui_set_dock_icon_visible(uint64_t host, uint64_t visible) { (void)host; (void)visible; return 0u; }
uint64_t blood_ui_panel_has_key_focus(uint64_t host) {
    BORROW_SHELL(s, host);
    return s && !s->dead && s->kind == UI_SURFACE_XCB && s->is_panel
        && ui_shell_core_is_visible(&s->core) && s->focused;
}

uint64_t blood_ui_panel_origin(uint64_t host, float *xy_out, uint64_t xy_cap) {
    BORROW_SHELL(s, host);
    return s && !s->dead && s->kind == UI_SURFACE_XCB && xy_out && xy_cap >= 2
        && x11_panel_origin(s, xy_out);
}

uint64_t blood_ui_set_panel_origin(uint64_t host, float x, float y) {
    BORROW_SHELL(s, host);
    return s && !s->dead && s->kind == UI_SURFACE_XCB && x11_set_panel_origin(s, x, y);
}
uint64_t blood_ui_hide_to_app(uint64_t host, int32_t target_pid) { (void)host; (void)target_pid; return 0u; }
int32_t  blood_ui_launch_prev_pid(uint64_t host) { (void)host; return 0; }
uint64_t blood_ui_reload_shaders(uint64_t host, const uint8_t *msl_src, uint64_t msl_len) {
    (void)host; (void)msl_src; (void)msl_len; return 0u;
}
uint64_t blood_ui_shader_reload_status(uint64_t host, uint8_t *msg_out, uint64_t msg_cap) {
    (void)host; (void)msg_out; (void)msg_cap; return 0u;
}
uint64_t blood_ui_a11y_update(
    uint64_t host,
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len,
    uint64_t focus_id, uint64_t focus_changed
) {
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    BORROW_SHELL(s, host);
    if (!s || s->dead) return 0u;
    pthread_mutex_lock(&g_linux_a11y_mu);
    if (!s->a11y) s->a11y = ui_linux_a11y_create(s->title);
    uint64_t ok = 0u;
    if (s->a11y) {
        ok = ui_linux_a11y_update(
            s->a11y, nodes, node_count, removed, removed_count, text_bytes, text_len,
            focus_id, focus_changed != 0uLL
        ) ? 1u : 0u;
    }
    pthread_mutex_unlock(&g_linux_a11y_mu);
    return ok;
#endif
#if !(UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED)
    (void)host; (void)nodes; (void)node_count; (void)removed; (void)removed_count;
    (void)text_bytes; (void)text_len; (void)focus_id; (void)focus_changed;
    errno = ENOSYS;
    return 0u;
#endif
}
uint64_t blood_ui_a11y_announce(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t polite) {
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    BORROW_SHELL(s, host);
    if (!s || s->dead || !text || text_len == 0u) return 0u;
    pthread_mutex_lock(&g_linux_a11y_mu);
    if (!s->a11y) s->a11y = ui_linux_a11y_create(s->title);
    uint64_t ok = 0u;
    if (s->a11y) ok = ui_linux_a11y_announce(s->a11y, text, text_len, polite != 0uLL) ? 1u : 0u;
    pthread_mutex_unlock(&g_linux_a11y_mu);
    return ok;
#endif
#if !(UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED)
    (void)host; (void)text; (void)text_len; (void)polite;
    errno = ENOSYS;
    return 0u;
#endif
}

uint64_t blood_ui_set_ime_cursor(uint64_t host, const UiImeCursor *cursor, uint64_t count) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !cursor || count == 0u) return 0u;
    UiImeCursor next = cursor[0];
    if (next.active == 0u) {
        pthread_mutex_lock(&s->mu);
        s->ime_preedit_len = 0u;
        s->ime_preedit[0] = '\0';
        pthread_mutex_unlock(&s->mu);
    }
    if (s->kind == UI_SURFACE_HEADLESS) return 1u;
    return s->kind == UI_SURFACE_WAYLAND ? wayland_sync_ime_cursor(s, next) : 0u;
}
uint64_t blood_ui_ime_preedit(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !out || out_cap == 0u) return 0u;
    size_t cap = out_cap > (uint64_t)UI_IME_BUF_CAP ? (size_t)UI_IME_BUF_CAP : (size_t)out_cap;
    uint64_t n = 0u;
    pthread_mutex_lock(&s->mu);
    if (s->ime_preedit_len > 0u) {
        n = (uint64_t)ui_utf8_clamp((const uint8_t *)s->ime_preedit, s->ime_preedit_len, cap);
        if (n > 0u) memcpy(out, s->ime_preedit, (size_t)n);
        if (n < cap) out[n] = 0u;
    }
    pthread_mutex_unlock(&s->mu);
    return n;
}
uint64_t blood_ui_ime_commit(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !out || out_cap == 0u) return 0u;
    size_t cap = out_cap > (uint64_t)UI_IME_BUF_CAP ? (size_t)UI_IME_BUF_CAP : (size_t)out_cap;
    uint64_t n = 0u;
    pthread_mutex_lock(&s->mu);
    n = (uint64_t)ui_ime_commit_queue_pop(&s->ime_commits, out, cap);
    pthread_mutex_unlock(&s->mu);
    return n;
}
uint64_t blood_ui_font_features(uint64_t host, uint64_t face, const uint8_t *features, uint64_t features_len) {
    (void)host; (void)face; (void)features; (void)features_len; return 0uLL;
}
void blood_ui_wait(uint64_t wait_ms) {
    if (wait_ms == 0uLL || tl_linux_in_live_cb) return;
    int timeout = wait_ms > 2000uLL ? 2000 : (int)wait_ms;
    struct pollfd pfd = { .fd = ui_wake_fd(), .events = POLLIN };
    if (poll(&pfd, 1, timeout) > 0) ui_wake_take();
}

// --- Window state, caption areas and dropped files (bloody-teams patch, see PATCH.md) -----------

static uint64_t window_op(LinuxShell *s, uint64_t op) {
    switch (op) {
        case UI_OP_CLOSE:
            push(s, (HostEvent){ .kind = EV_QUIT, .t_ns = mono_ns() });
            signal_wake(s);
            return 1uLL;
        // Full screen by name: blood_ui_toggle_fullscreen needs the state first, which can change in between.
        case UI_OP_ENTER_FULLSCREEN:
        case UI_OP_LEAVE_FULLSCREEN: {
            bool full = op == UI_OP_ENTER_FULLSCREEN;
            if (s->fullscreen == full) return 1uLL;
            return s->kind == UI_SURFACE_WAYLAND ? wayland_set_fullscreen(s, full) : toggle_fullscreen(s);
        }
        default: return s->kind == UI_SURFACE_WAYLAND ? wayland_window_op(s, op) : x11_window_op(s, op);
    }
}

uint64_t blood_ui_window_op(uint64_t host, uint64_t op) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS || op > UI_OP_LEAVE_FULLSCREEN) return 0uLL;
    if (op == UI_OP_ACTIVATE) (void)blood_linux_set_visible(host, 1uLL);
    return window_op(s, op);
}

uint64_t blood_ui_window_state(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS) return 0uLL;
    bool minimized = false;
    if (s->kind == UI_SURFACE_XCB) x11_read_state(s, &minimized);
    uint64_t bits = 0uLL;
    if (s->maximized) bits |= UI_STATE_MAXIMIZED;
    if (minimized) bits |= UI_STATE_MINIMIZED;
    if (s->fullscreen) bits |= UI_STATE_FULLSCREEN;
    if (ui_shell_core_is_visible(&s->core)) bits |= UI_STATE_VISIBLE;
    if (s->focused || s->active) bits |= UI_STATE_FOREGROUND;
    return bits;
}

// Linux has no one kind of window handle, so this is the host itself, for the calls of window_linux.h. 0 when headless.
uint64_t blood_ui_native_window(uint64_t host) {
    BORROW_SHELL(s, host);
    return s && s->kind != UI_SURFACE_HEADLESS ? host : 0uLL;
}

uint64_t blood_ui_set_window_areas(uint64_t host, const ClipRect *rects, uint64_t rects_len, const uint32_t *kinds, uint64_t kinds_len) {
    if (rects_len != kinds_len || rects_len > (uint64_t)UI_OVERLAY_HIT_CAP) return 0uLL;
    if (rects_len > 0uLL && (!rects || !kinds)) return 0uLL;
    BORROW_SHELL(s, host);
    if (!s) return 0uLL;
    if (rects_len > 0uLL) {
        ClipRect *areas = linux_ensure_buf(s->areas, &s->areas_cap, (size_t)rects_len, sizeof(ClipRect));
        if (areas) s->areas = areas;
        uint32_t *area_kinds = linux_ensure_buf(s->area_kinds, &s->area_kinds_cap, (size_t)rects_len, sizeof(uint32_t));
        if (area_kinds) s->area_kinds = area_kinds;
        if (!areas || !area_kinds) { s->area_n = 0u; return 0uLL; }
        memcpy(s->areas, rects, (size_t)rects_len * sizeof(ClipRect));
        memcpy(s->area_kinds, kinds, (size_t)rects_len * sizeof(uint32_t));
    }
    s->area_n = (uint32_t)rects_len;
    return 1uLL;
}

uint64_t blood_ui_drop_paths(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s) return 0uLL;
    pthread_mutex_lock(&s->mu);
    uint64_t len = s->drop_len;
    if (out && out_cap >= len && len > 0uLL) memcpy(out, s->drop_paths, (size_t)len);
    pthread_mutex_unlock(&s->mu);
    return len;
}

// out: x, y, width and height of the restored window, then 1 when it is maximized. The place is 0, 0 on Wayland, which
// tells no program where its windows are.
uint64_t blood_ui_window_placement(uint64_t host, int32_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS || !out || out_cap < 5uLL) return 0uLL;
    float at[2] = { 0.0f, 0.0f };
    if (s->kind == UI_SURFACE_XCB) {
        x11_read_state(s, NULL);
        (void)x11_panel_origin(s, at);
    }
    bool floating = !s->maximized && !s->fullscreen;
    out[0] = (int32_t)lroundf(at[0] * s->scale);
    out[1] = (int32_t)lroundf(at[1] * s->scale);
    out[2] = (int32_t)(floating || s->rest_w == 0u ? s->surf_w : s->rest_w);
    out[3] = (int32_t)(floating || s->rest_h == 0u ? s->surf_h : s->rest_h);
    out[4] = s->maximized ? 1 : 0;
    return 1uLL;
}

uint64_t blood_ui_set_window_placement(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h, uint64_t maximized) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS || w < 1 || h < 1 || w > 16384 || h > 16384) return 0uLL;
    if (s->kind == UI_SURFACE_XCB) {
        // False when the place is on no screen any more.
        if (!x11_set_panel_origin(s, (float)x / s->scale, (float)y / s->scale)) return 0uLL;
        s->surf_w = (uint32_t)w;
        s->surf_h = (uint32_t)h;
        uint32_t size[2] = { (uint32_t)w, (uint32_t)h };
        xcb_configure_window(s->xcb, s->xwin, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
        xcb_flush(s->xcb);
        s->surf_w = 0u;
    }
    s->rest_w = (uint32_t)w;
    s->rest_h = (uint32_t)h;
    if (!s->maximized && !s->fullscreen && s->tiled == 0u) take_surface_size(s, (uint32_t)w, (uint32_t)h);
    if ((maximized != 0uLL) != s->maximized) (void)window_op(s, UI_OP_TOGGLE_MAXIMIZE);
    return 1uLL;
}

// --- window_linux.h ---------------------------------------------------------------------------

uint64_t blood_linux_front_window(void) { return clip_window(); }

uint64_t blood_linux_window_show(uint64_t host, uint64_t visible) { return blood_linux_set_visible(host, visible); }

uint64_t blood_linux_window_pointer_over(uint64_t host) {
    BORROW_SHELL(s, host);
    return s && !s->dead && s->ptr_inside ? 1uLL : 0uLL;
}

uint64_t blood_linux_window_screen(uint64_t host, int32_t out[5]) {
    UiDisplayMetrics m;
    if (!out || blood_linux_window_display(host, &m, 1uLL) == 0uLL) return 0uLL;
    for (int i = 0; i < 4; i++) out[i] = (int32_t)lroundf(m.visible[i]);
    out[4] = (int32_t)lroundf(m.scale * 1000.0f);
    return 1uLL;
}

uint64_t blood_linux_window_place(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !s->is_panel || w < 1 || h < 1) return 0uLL;
    s->w_pt = clamp_side(round((double)w / (double)ui_scale_of(s)));
    s->h_pt = clamp_side(round((double)h / (double)ui_scale_of(s)));
    surface_from_points(s);
    if (s->kind == UI_SURFACE_WAYLAND) {
        bool placed = wayland_place_layer(s, x, y);
        resize_gpu_for_shell(s);
        ui_linux_request_repaint(s);
        return placed ? 1uLL : 0uLL;
    }
    if (s->kind != UI_SURFACE_XCB) return 0uLL;
    configure_x11_window_size(s);
    return x11_set_panel_origin(s, (float)x, (float)y) ? 1uLL : 0uLL;
}

uint64_t blood_linux_window_rect(uint64_t host, int32_t out[4]) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !out) return 0uLL;
    float at[2] = { 0.0f, 0.0f };
    bool known = s->kind == UI_SURFACE_WAYLAND ? wayland_layer_origin(s, at) : (s->kind == UI_SURFACE_XCB && x11_panel_origin(s, at));
    double k = s->kind == UI_SURFACE_XCB ? 1.0 / (double)s->scale : 1.0;
    out[0] = (int32_t)lroundf(at[0]);
    out[1] = (int32_t)lroundf(at[1]);
    out[2] = (int32_t)lround((double)s->surf_w * k);
    out[3] = (int32_t)lround((double)s->surf_h * k);
    return known ? 1uLL : 0uLL;
}

uint64_t blood_linux_window_keyboard(uint64_t host, uint64_t on) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !s->is_panel || s->is_overlay) return 0uLL;
    if (s->no_key == (on == 0uLL)) return 1uLL;
    s->no_key = on == 0uLL;
    if (!s->no_key) compose_open(s);
    if (s->kind == UI_SURFACE_WAYLAND) wayland_set_keyboard(s);
    else if (s->kind == UI_SURFACE_XCB) x11_set_keyboard(s);
    if (s->no_key) set_focus(s, false);
    return 1uLL;
}

uint64_t blood_linux_window_icon(uint64_t host, const uint8_t *bgra, uint32_t size) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || s->kind != UI_SURFACE_XCB || !bgra || size == 0u || size > 512u) return 0uLL;
    x11_set_icon(s, bgra, size);
    return 1uLL;
}

uint64_t blood_linux_own_windows(char *out, uint64_t cap) {
    uint64_t hosts[UI_MAX_WINDOWS], len = 0uLL;
    pthread_mutex_lock(&g_linux_slot_mu);
    memcpy(hosts, g_linux_slot_handle, sizeof(hosts));
    pthread_mutex_unlock(&g_linux_slot_mu);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        BORROW_SHELL(s, hosts[i]);
        if (!s || s->dead || s->kind == UI_SURFACE_HEADLESS || !ui_shell_core_is_visible(&s->core)) continue;
        int32_t rect[4] = { 0 };
        (void)blood_linux_window_rect(hosts[i], rect);
        char line[384], title[sizeof(s->title)];
        memcpy(title, s->title, sizeof(title));
        for (char *at = title; *at; at++) if (*at == '\t' || *at == '\n') *at = ' ';
        int n = snprintf(line, sizeof(line), "%llu\t%d\t%s\n", (unsigned long long)hosts[i], rect[1], title);
        if (n > 0 && len + (uint64_t)n <= cap) memcpy(out + len, line, (size_t)n);
        if (n > 0) len += (uint64_t)n;
    }
    return len;
}

uint64_t blood_linux_window_parent(uint64_t host, char *out, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || s->dead || !out || cap == 0uLL) return 0uLL;
    int n = 0;
    if (s->kind == UI_SURFACE_XCB) {
        n = snprintf(out, (size_t)cap, "x11:%x", s->xwin);
    } else {
        pthread_mutex_lock(&s->mu);
        if (s->foreign[0]) n = snprintf(out, (size_t)cap, "wayland:%s", s->foreign);
        pthread_mutex_unlock(&s->mu);
    }
    return n > 0 && (uint64_t)n < cap ? (uint64_t)n : 0uLL;
}


uint64_t blood_ui_field_offsets(uint64_t host, const uint8_t *text, uint64_t len, float size,
                                uint64_t face, const uint64_t *bytes, uint64_t count,
                                float *out, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || !text || !bytes || !out || count == 0uLL || cap < count || len > 0x10000uLL) return 0uLL;
    // 0 sends the caller to its own layout over measure_text.
    return ui_text_offsets(ui_gpu_text(s->gpu), text, (uint32_t)len, size, (uint32_t)face, bytes, count, out) ? count : 0uLL;
}
