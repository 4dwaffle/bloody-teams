// Wayland backend for the Linux ui host (pkg/ui/linux/wayland_linux.c):
// registry binding, seat/keyboard/pointer listeners, wl_output geometry & buffer_scale,
// xdg-shell + xdg-decoration, wlr-layer-shell, and optional zwp_text_input_v3 IME.
#include "shell_linux.h"

#ifndef UI_LINUX_SHELL_UNITY
UI_LINUX_DEP_LIB("wayland-client");
#endif

#include "protocols/wlr-layer-shell-unstable-v1-client-protocol.h"
// The host and its standalone smoke driver both build this backend via shell_linux.c.
#include "protocols/wlr-layer-shell-unstable-v1-protocol.c"
#undef WL_PRIVATE

// Matches ui.LayerRequest. Window.open_layer scopes this copy to one synchronous
// Window.open, clearing it even if the host never tries Wayland.
typedef struct {
    uint32_t layer, anchors;
    int32_t top, right, bottom, left, zone;
    uint32_t keyboard, output;
} LayerRequest;
static _Thread_local LayerRequest staged_layer;
static _Thread_local bool has_staged_layer;

void blood_linux_stage_layer(const LayerRequest *request, uint64_t count) {
    has_staged_layer = request && count == 1;
    if (has_staged_layer) staged_layer = *request;
}

// One registry per window. Keep the role and its remap state with that registry.
typedef struct {
    LinuxShell *shell;
    struct zwlr_layer_shell_v1 *manager;
    struct zwlr_layer_surface_v1 *surface;
    LayerRequest request;
    uint32_t requested_w, requested_h;
    bool closed;
    char app_id[256];
} WaylandRegistry;

static WaylandRegistry *wayland_registry(const LinuxShell *s) {
    return s->wl_reg ? wl_registry_get_user_data(s->wl_reg) : NULL;
}

#ifdef UI_LINUX_SHELL_UNITY
uint64_t blood_linux_layer_active(uint64_t handle) {
    BORROW_SHELL(s, handle);
    if (!s || s->dead || s->kind != UI_SURFACE_WAYLAND) return 0;
    WaylandRegistry *reg = wayland_registry(s);
    return reg && reg->surface;
}
#endif

static void toplevel_min_size(LinuxShell *s) {
    float ui_sc = ui_scale_of(s);
    int32_t mw = s->min_w_pt > 0.0f ? (int32_t)lroundf(s->min_w_pt * ui_sc) : 0;
    int32_t mh = s->min_h_pt > 0.0f ? (int32_t)lroundf(s->min_h_pt * ui_sc) : 0;
    xdg_toplevel_set_min_size(s->xdg_top, mw, mh);
}

UI_LINUX_INTERNAL void sync_wayland_min_size(LinuxShell *s) {
    if (!s || s->kind != UI_SURFACE_WAYLAND || !s->xdg_top) return;
    toplevel_min_size(s);
    // The shown buffer may not divide by a pending scale, a fatal error to commit: the next frame commits both.
    if (s->wl_surf && !s->wl_scale_pending) wl_surface_commit(s->wl_surf);
    if (s->wl_dpy) (void)wl_display_flush(s->wl_dpy);
}

// A keymap is `size` bytes and its trailing NUL is optional: niri sends none. NULs that pad the end
// are dropped; one inside the text is refused.
static struct xkb_keymap *parse_keymap(struct xkb_context *ctx, const char *text, size_t size) {
    size_t len = strnlen(text, size);
    for (size_t i = len; i < size; i++) {
        if (text[i] != '\0') return NULL;
    }
    if (len == 0u) return NULL;
    return xkb_keymap_new_from_buffer(ctx, text, len, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
}

static void kbd_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t size) {
    (void)k;
    LinuxShell *s = d;
    if (fmt == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
        compose_reset(s);
        if (s->xkb_st) { xkb_state_unref(s->xkb_st); s->xkb_st = NULL; }
        if (s->xkb_map) { xkb_keymap_unref(s->xkb_map); s->xkb_map = NULL; }
        if (fd >= 0) close(fd);
        return;
    }
    if (fmt == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && fd >= 0 && size > 0u && s->xkb_ctx) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size >= (uint64_t)size) {
            char *str = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (str != MAP_FAILED) {
                struct xkb_keymap *map = parse_keymap(s->xkb_ctx, str, (size_t)size);
                munmap(str, size);
                if (map) {
                    struct xkb_state *nst = xkb_state_new(map);
                    if (nst) {
                        compose_reset(s);
                        if (s->xkb_st) xkb_state_unref(s->xkb_st);
                        if (s->xkb_map) xkb_keymap_unref(s->xkb_map);
                        s->xkb_map = map;
                        s->xkb_st = nst;
                    } else {
                        xkb_keymap_unref(map);
                    }
                }
            }
        }
    }
    if (fd >= 0) close(fd);
}
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t ser, struct wl_surface *sf, struct wl_array *keys) {
    (void)k; (void)sf; (void)keys;
    LinuxShell *s = d;
    if (s->no_key) return;
    wl_clip_set_serial(s, ser);
    set_focus(s, true);
}
// The pointer may stay over the surface after the keyboard stops reporting modifiers.
static void reset_keyboard_state(LinuxShell *s) {
    // The release of a key held now goes to another window.
    if (s->rep_active && s->xkb_st) key_up(s, s->rep_key, xkb_state_key_get_one_sym(s->xkb_st, s->rep_key));
    if (xkb_mods(s->xkb_st) != 0u) ui_linux_push(s, (HostEvent){ .kind = EV_MODS, .t_ns = mono_ns() });
    s->rep_active = false;
    compose_reset(s);
    if (s->xkb_st) xkb_state_update_mask(s->xkb_st, 0, 0, 0, 0, 0, 0);
}
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t ser, struct wl_surface *sf) {
    (void)k; (void)ser; (void)sf;
    LinuxShell *s = d;
    reset_keyboard_state(s);
    set_focus(s, false);
}
static void kbd_key(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t t, uint32_t key, uint32_t state) {
    (void)k; (void)t;
    LinuxShell *s = d;
    if (s->no_key) return;
    uint32_t kc = key + 8u;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        wl_clip_set_serial(s, ser);
        s->fling_ns = 0uLL;
        key_down(s, kc);
        if (s->xkb_map && s->rep_rate > 0 && xkb_keymap_key_repeats(s->xkb_map, kc)) {
            s->rep_active = true;
            s->rep_key = kc;
            s->rep_next_ns = mono_ns() + (uint64_t)s->rep_delay_ms * 1000000uLL;
        }
    } else {
        if (s->rep_active && s->rep_key == kc) s->rep_active = false;
        if (s->xkb_st) key_up(s, kc, xkb_state_key_get_one_sym(s->xkb_st, kc));
    }
}
static void kbd_mods(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    (void)k; (void)ser;
    LinuxShell *s = d;
    if (s->no_key) return;
    if (s->xkb_st) {
        xkb_state_update_mask(s->xkb_st, dep, lat, lock, 0, 0, grp);
        ui_linux_push(s, (HostEvent){ .kind = EV_MODS, .mods = xkb_mods(s->xkb_st), .t_ns = mono_ns() });
    }
}
static void kbd_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)k;
    LinuxShell *s = d;
    if (rate <= 0) {
        s->rep_rate = 0;
        s->rep_active = false;
    } else {
        s->rep_rate = rate > 1000 ? 1000 : rate;
    }
    s->rep_delay_ms = delay > 0 ? delay : 400;
}
static const struct wl_keyboard_listener kbd_l = {
    .keymap = kbd_keymap, .enter = kbd_enter, .leave = kbd_leave,
    .key = kbd_key, .modifiers = kbd_mods, .repeat_info = kbd_repeat,
};

// A pointer shape out of the cursor theme, for compositors without cursor-shape.
static bool theme_cursor(LinuxShell *s, uint32_t kind) {
    static const char *const names[UI_CURSOR_COUNT][3] = {
        [UI_CURSOR_DEFAULT]   = { "default", "left_ptr", NULL },
        [UI_CURSOR_POINTER]   = { "pointer", "hand2", "hand1" },
        [UI_CURSOR_TEXT]      = { "text", "xterm", NULL },
        [UI_CURSOR_RESIZE_EW] = { "ew-resize", "sb_h_double_arrow", NULL },
        [UI_CURSOR_RESIZE_NS] = { "ns-resize", "sb_v_double_arrow", NULL },
        [UI_CURSOR_NWSE]      = { "nwse-resize", "bottom_right_corner", NULL },
        [UI_CURSOR_NESW]      = { "nesw-resize", "bottom_left_corner", NULL },
    };
    if (!s->wl_shm || !s->wl_comp) return false;
    int32_t sc = (int32_t)ceilf(s->scale);
    if (s->cur_theme && s->cur_theme_scale != sc) {
        wl_cursor_theme_destroy(s->cur_theme);
        s->cur_theme = NULL;
    }
    if (!s->cur_theme) {
        const char *px = getenv("XCURSOR_SIZE");
        long size = px ? strtol(px, NULL, 10) : 0L;
        if (size < 8L || size > 256L) size = 24L;
        s->cur_theme = wl_cursor_theme_load(getenv("XCURSOR_THEME"), (int)size * sc, s->wl_shm);
        s->cur_theme_scale = sc;
    }
    struct wl_cursor *cur = NULL;
    for (int i = 0; s->cur_theme && i < 3 && !cur; i++) if (names[kind][i]) cur = wl_cursor_theme_get_cursor(s->cur_theme, names[kind][i]);
    if (!cur && kind != UI_CURSOR_DEFAULT) return theme_cursor(s, UI_CURSOR_DEFAULT);
    struct wl_buffer *buf = cur ? wl_cursor_image_get_buffer(cur->images[0]) : NULL;
    if (!s->cur_surf) s->cur_surf = wl_compositor_create_surface(s->wl_comp);
    if (!buf || !s->cur_surf) return false;
    const struct wl_cursor_image *im = cur->images[0];
    if (s->wl_comp_ver >= 3u) wl_surface_set_buffer_scale(s->cur_surf, sc);
    wl_pointer_set_cursor(s->wl_ptr, s->ptr_serial, s->cur_surf, (int32_t)im->hotspot_x / sc, (int32_t)im->hotspot_y / sc);
    wl_surface_attach(s->cur_surf, buf, 0, 0);
    wl_surface_damage(s->cur_surf, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(s->cur_surf);
    return true;
}

// The compositor accepts only the latest enter serial, even for the default arrow.
static bool apply_cursor(LinuxShell *s, uint32_t kind) {
    static const uint32_t shapes[UI_CURSOR_COUNT] = {
        [UI_CURSOR_DEFAULT]   = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT,
        [UI_CURSOR_POINTER]   = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
        [UI_CURSOR_TEXT]      = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT,
        [UI_CURSOR_RESIZE_EW] = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE,
        [UI_CURSOR_RESIZE_NS] = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE,
        [UI_CURSOR_NWSE]      = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE,
        [UI_CURSOR_NESW]      = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE,
    };
    s->cur_shown = kind;
    if (!s->wl_ptr || !s->ptr_inside) return true;
    if (!s->cur_mgr) {
        if (!theme_cursor(s, kind)) return false;
    } else {
        if (!s->cur_dev) s->cur_dev = wp_cursor_shape_manager_v1_get_pointer(s->cur_mgr, s->wl_ptr);
        if (!s->cur_dev) return false;
        wp_cursor_shape_device_v1_set_shape(s->cur_dev, s->ptr_serial, shapes[kind]);
    }
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) { shell_die(s); return false; }
    return true;
}

static void refresh_cursor(LinuxShell *s) {
    uint32_t want = shape_at_pointer(s);
    if (want != s->cur_shown) (void)apply_cursor(s, want);
}

UI_LINUX_INTERNAL uint64_t wayland_set_cursor(LinuxShell *s, uint32_t kind) {
    if (!s || !s->wl_dpy) return 0uLL;
    s->cur_kind = kind;
    refresh_cursor(s);
    return 1uLL;
}

static void pointer_at(LinuxShell *s, wl_fixed_t x, wl_fixed_t y) {
    double us = (double)ui_scale_of(s);
    s->ptr_x = wl_fixed_to_double(x) / us;
    s->ptr_y = wl_fixed_to_double(y) / us;
}

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
    (void)p;
    LinuxShell *s = d;
    if (!sf || sf != s->wl_surf || !ui_shell_core_is_visible(&s->core)) return;
    s->ptr_serial = ser;
    s->ptr_inside = true;
    // A move or a resize the compositor did ends with the pointer coming back, and no release.
    s->nc_pressed = 0u;
    s->nc_buttons = 0u;
    pointer_at(s, x, y);
    (void)apply_cursor(s, shape_at_pointer(s));
    // Report the entry point so hover and a wheel before motion hit what is under the pointer.
    push_point(s, EV_MOVE, xkb_mods(s->xkb_st), s->ptr_x, s->ptr_y);
}
static void pointer_left(LinuxShell *s) {
    s->ptr_inside = false;
    s->fling_ns = 0uLL;
    push_pointer_gone(s, xkb_mods(s->xkb_st));
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *sf) {
    (void)p; (void)ser;
    LinuxShell *s = d;
    if (sf && sf != s->wl_surf) return;
    // A leave while a button is held means the compositor took the pointer: the release will not come.
    for (uint32_t b = 0u; b < 3u; b++) {
        if ((s->held & (1u << b)) != 0u) push_button(s, b, false, xkb_mods(s->xkb_st));
    }
    pointer_left(s);
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)t;
    LinuxShell *s = d;
    pointer_at(s, x, y);
    push_point(s, EV_MOVE, xkb_mods(s->xkb_st), s->ptr_x, s->ptr_y);
    refresh_cursor(s);
    frame_motion(s);
}
// A press and a release carry the point they happened at, so the host can tell a click from a drag.
static void ptr_button(void *d, struct wl_pointer *p, uint32_t ser, uint32_t t, uint32_t button, uint32_t state) {
    (void)p; (void)t;
    LinuxShell *s = d;
    bool down = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (down) {
        wl_clip_set_serial(s, ser);
        s->press_serial = ser;
    }
    // BTN_LEFT, BTN_RIGHT, BTN_MIDDLE.
    if (button >= 0x110u && button <= 0x112u) push_button(s, button - 0x110u, down, xkb_mods(s->xkb_st));
}

// Wayland scrolls down by positive points; the Mac's deltas run the other way.
static void flush_axis(LinuxShell *s) {
    // A notch goes as far as in a browser, whatever the compositor makes of it; a touchpad moves the content by its points.
    double k = 1.0 / (double)ui_scale_of(s);
    double dx = s->notch_x != 0.0 ? -s->notch_x * 100.0 : -s->axis_x * k, dy = s->notch_y != 0.0 ? -s->notch_y * 100.0 : -s->axis_y * k;
    uint64_t now = mono_ns();
    bool fine = s->axis_fine && s->notch_x == 0.0 && s->notch_y == 0.0;
    if (dx != 0.0 || dy != 0.0) {
        push_scroll(s, xkb_mods(s->xkb_st) | (fine ? UI_WHEEL_PRECISE : 0u), dx, dy);
        double ms = (double)(now - s->axis_ns) / 1e6;
        double mix = ms > 60.0 ? 1.0 : 0.5;
        if (ms < 4.0) ms = 4.0;
        if (ms > 60.0) ms = 16.0;
        s->fling_x = s->fling_x * (1.0 - mix) + dx / ms * mix;
        s->fling_y = s->fling_y * (1.0 - mix) + dy / ms * mix;
        s->axis_ns = now;
        s->fling_ns = 0uLL;
    }
    if (s->axis_stopped && fine && now - s->axis_ns < 60000000uLL && hypot(s->fling_x, s->fling_y) > 0.2) s->fling_ns = now;
    else if (s->axis_stopped) s->fling_ns = 0uLL;
    s->axis_x = s->axis_y = s->notch_x = s->notch_y = 0.0;
    s->axis_stopped = false;
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) {
    (void)p; (void)t;
    LinuxShell *s = d;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) s->axis_y += wl_fixed_to_double(v);
    else s->axis_x += wl_fixed_to_double(v);
    // Before version 5 there are no frames and no notches: ten points were one.
    if (s->wl_seat_ver >= WL_POINTER_FRAME_SINCE_VERSION) return;
    s->notch_x = s->axis_x / 10.0;
    s->notch_y = s->axis_y / 10.0;
    flush_axis(s);
}
static void ptr_frame(void *d, struct wl_pointer *p) { (void)p; flush_axis(d); }
static void ptr_source(void *d, struct wl_pointer *p, uint32_t source) {
    (void)p;
    ((LinuxShell *)d)->axis_fine = source == WL_POINTER_AXIS_SOURCE_FINGER || source == WL_POINTER_AXIS_SOURCE_CONTINUOUS;
}
static void ptr_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis) { (void)p; (void)t; (void)axis; ((LinuxShell *)d)->axis_stopped = true; }
static void add_notch(LinuxShell *s, uint32_t axis, double n) {
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) s->notch_y += n;
    else s->notch_x += n;
}
static void ptr_discrete(void *d, struct wl_pointer *p, uint32_t axis, int32_t v) { (void)p; add_notch(d, axis, (double)v); }
static void ptr_value120(void *d, struct wl_pointer *p, uint32_t axis, int32_t v) { (void)p; add_notch(d, axis, (double)v / 120.0); }
static const struct wl_pointer_listener ptr_l = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button, .axis = ptr_axis,
    .frame = ptr_frame, .axis_source = ptr_source, .axis_stop = ptr_stop, .axis_discrete = ptr_discrete, .axis_value120 = ptr_value120,
};
static void release_wl_keyboard(LinuxShell *s) {
    if (!s->wl_kbd) return;
    if (s->wl_seat_ver >= 3u) wl_keyboard_release(s->wl_kbd);
    else wl_keyboard_destroy(s->wl_kbd);
    s->wl_kbd = NULL;
    reset_keyboard_state(s);
}

static void release_wl_pointer(LinuxShell *s) {
    // An unplugged mouse sends no leave.
    s->held = 0u;
    if (s->ptr_inside) pointer_left(s);
    s->fling_ns = 0uLL;
    if (s->cur_dev) { wp_cursor_shape_device_v1_destroy(s->cur_dev); s->cur_dev = NULL; }
    if (!s->wl_ptr) return;
    if (s->wl_seat_ver >= 3u) wl_pointer_release(s->wl_ptr);
    else wl_pointer_destroy(s->wl_ptr);
    s->wl_ptr = NULL;
}

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
    LinuxShell *s = d;
    s->wl_seat_caps = caps;
    if (!s->no_key && (caps & WL_SEAT_CAPABILITY_KEYBOARD)) {
        if (!s->wl_kbd) {
            s->wl_kbd = wl_seat_get_keyboard(seat);
            if (s->wl_kbd) wl_keyboard_add_listener(s->wl_kbd, &kbd_l, s);
        }
    } else if (s->wl_kbd) {
        release_wl_keyboard(s);
    }
    if (!s->ignores_mouse && (caps & WL_SEAT_CAPABILITY_POINTER)) {
        if (!s->wl_ptr) {
            s->wl_ptr = wl_seat_get_pointer(seat);
            if (s->wl_ptr) wl_pointer_add_listener(s->wl_ptr, &ptr_l, s);
        }
    } else if (s->wl_ptr) {
        release_wl_pointer(s);
    }
}
static void seat_name(void *d, struct wl_seat *seat, const char *name) { (void)d; (void)seat; (void)name; }
static const struct wl_seat_listener seat_l = { .capabilities = seat_caps, .name = seat_name };

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model, int32_t tr) {
    (void)pw; (void)ph; (void)sub; (void)make; (void)model;
    LinuxShell *s = d;
    for (uint32_t i = 0; i < s->out_n; i++) {
        if (s->wl_out[i] == o) {
            s->out_x[i] = x;
            s->out_y[i] = y;
            s->out_transform[i] = tr;
        }
    }
}
static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)refresh;
    LinuxShell *s = d;
    for (uint32_t i = 0; i < s->out_n; i++) {
        if (s->wl_out[i] == o && ((flags & WL_OUTPUT_MODE_CURRENT) != 0u || s->out_w_px[i] == 0)) {
            s->out_w_px[i] = w;
            s->out_h_px[i] = h;
        }
    }
}
// As sharp as the sharpest output the window is on; on none, it keeps the scale it has.
static void follow_output_scale(LinuxShell *s) {
    if (s->wl_comp_ver < 3u || s->frac) return;
    int32_t sc = 0;
    for (uint32_t i = 0; i < s->out_n; i++) if (s->out_shows[i] && s->out_scale[i] > sc) sc = s->out_scale[i];
    if (sc > 4) sc = 4;
    if (sc < 1 || (float)sc == s->scale) return;
    s->scale = (float)sc;
    if (!s->gpu) return;
    resize_gpu_for_shell(s);
    ui_linux_request_repaint(s);
}
// The scale the compositor wants, in parts of 120.
static void frac_preferred(void *d, struct wp_fractional_scale_v1 *f, uint32_t scale) {
    (void)f;
    LinuxShell *s = d;
    float next = (float)scale / 120.0f;
    if (scale == 0u || next == s->scale) return;
    s->scale = next;
    if (!s->gpu) return;
    resize_gpu_for_shell(s);
    ui_linux_request_repaint(s);
}
static const struct wp_fractional_scale_v1_listener frac_l = { .preferred_scale = frac_preferred };

// Tells the compositor how large the surface is and what scale its next buffer has.
UI_LINUX_INTERNAL void wayland_apply_size(LinuxShell *s) {
    if (!s->wl_surf) return;
    if (s->viewport) {
        wp_viewport_set_destination(s->viewport, (int32_t)s->surf_w, (int32_t)s->surf_h);
    } else if (s->wl_comp_ver >= 3u && s->wl_buffer_scale != (int32_t)s->scale) {
        s->wl_buffer_scale = (int32_t)s->scale;
        wl_surface_set_buffer_scale(s->wl_surf, s->wl_buffer_scale);
        s->wl_scale_pending = true;
    }
}

static void out_done(void *d, struct wl_output *o) { (void)o; follow_output_scale(d); }
static void out_scale(void *d, struct wl_output *o, int32_t factor) {
    LinuxShell *s = d;
    for (uint32_t i = 0; i < s->out_n; i++) {
        if (s->wl_out[i] == o) s->out_scale[i] = factor;
    }
}
static const struct wl_output_listener out_l = { .geometry = out_geometry, .mode = out_mode, .done = out_done, .scale = out_scale };

static void output_left(LinuxShell *s, uint32_t out) {
    s->out_shows[out] = false;
    if (s->has_active_out && s->active_out == out) {
        s->has_active_out = false;
        for (uint32_t i = 0; i < s->out_n && !s->has_active_out; i++) {
            if (s->out_shows[i]) { s->active_out = i; s->has_active_out = true; }
        }
    }
    follow_output_scale(s);
}
// libwayland passes NULL for an output already destroyed here, and a removed output's slot is NULL too.
static void wl_surf_enter(void *d, struct wl_surface *surf, struct wl_output *o) {
    (void)surf;
    LinuxShell *s = d;
    for (uint32_t i = 0; o && i < s->out_n; i++) {
        if (s->wl_out[i] == o) {
            s->out_shows[i] = true;
            s->active_out = i;
            s->has_active_out = true;
            follow_output_scale(s);
            break;
        }
    }
}
static void wl_surf_leave(void *d, struct wl_surface *surf, struct wl_output *o) {
    (void)surf;
    LinuxShell *s = d;
    for (uint32_t i = 0; o && i < s->out_n; i++) {
        if (s->wl_out[i] == o) { output_left(s, i); break; }
    }
}
static const struct wl_surface_listener wl_surf_l = { .enter = wl_surf_enter, .leave = wl_surf_leave };

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t ser) { (void)d; xdg_wm_base_pong(b, ser); }
static const struct xdg_wm_base_listener wm_l = { .ping = wm_ping };

// A configure names the size and states the compositor wants; they take effect when it is acked.
static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    (void)t;
    LinuxShell *s = d;
    s->pending_w = w;
    s->pending_h = h;
    s->pending_full = s->pending_max = s->pending_active = false;
    s->pending_tiled = 0u;
    const uint32_t *st;
    wl_array_for_each(st, states) {
        switch (*st) {
            case XDG_TOPLEVEL_STATE_FULLSCREEN: s->pending_full = true; break;
            case XDG_TOPLEVEL_STATE_MAXIMIZED: s->pending_max = true; break;
            case XDG_TOPLEVEL_STATE_ACTIVATED: s->pending_active = true; break;
            case XDG_TOPLEVEL_STATE_TILED_LEFT: s->pending_tiled |= UI_EDGE_LEFT; break;
            case XDG_TOPLEVEL_STATE_TILED_RIGHT: s->pending_tiled |= UI_EDGE_RIGHT; break;
            case XDG_TOPLEVEL_STATE_TILED_TOP: s->pending_tiled |= UI_EDGE_TOP; break;
            case XDG_TOPLEVEL_STATE_TILED_BOTTOM: s->pending_tiled |= UI_EDGE_BOTTOM; break;
            default: break;
        }
    }
}
static void top_close(void *d, struct xdg_toplevel *t) {
    (void)t;
    ui_linux_push((LinuxShell *)d, (HostEvent){ .kind = EV_QUIT, .t_ns = mono_ns() });
}
static const struct xdg_toplevel_listener top_l = { .configure = top_configure, .close = top_close };

static void surf_configure(void *d, struct xdg_surface *xs, uint32_t ser) {
    LinuxShell *s = d;
    xdg_surface_ack_configure(xs, ser);
    bool was_full = s->fullscreen, was_max = s->maximized;
    // Only a change is news: a configure sent before a fullscreen request repeats the old state.
    if (s->acked_full != s->pending_full) s->fullscreen = s->acked_full = s->pending_full;
    s->maximized = s->pending_max;
    s->active = s->pending_active;
    s->tiled = s->pending_tiled;
    s->configured = true;
    bool floating = !s->pending_max && !s->pending_full;
    if (s->pending_w > 0 && s->pending_h > 0) {
        take_surface_size(s, (uint32_t)s->pending_w, (uint32_t)s->pending_h);
    } else if (floating && (was_max || was_full) && s->rest_w > 0u) {
        // The size is ours again: the one from before.
        take_surface_size(s, s->rest_w, s->rest_h);
    }
    if (floating && s->tiled == 0u) {
        s->rest_w = s->surf_w;
        s->rest_h = s->surf_h;
    }
    // The title bar shows the state.
    if (was_max != s->maximized || was_full != s->fullscreen) ui_linux_request_repaint(s);
}
static const struct xdg_surface_listener surf_l = { .configure = surf_configure };

static void ti_send_cursor(LinuxShell *s) {
    const UiImeCursor *cur = &s->ti_cursor;
    if (cur->active != 0u) {
        float k = ui_scale_of(s);
        float x = isfinite(cur->x) ? fminf(fmaxf(cur->x * k, -1000000.0f), 1000000.0f) : 0.0f;
        float y = isfinite(cur->y) ? fminf(fmaxf(cur->y * k, -1000000.0f), 1000000.0f) : 0.0f;
        float w = isfinite(cur->w) && cur->w > 0.0f ? fminf(fmaxf(cur->w * k, 1.0f), 1000000.0f) : 1.0f;
        float h = isfinite(cur->h) && cur->h > 0.0f ? fminf(fmaxf(cur->h * k, 1.0f), 1000000.0f) : 16.0f;
        zwp_text_input_v3_enable(s->ti);
        zwp_text_input_v3_set_content_type(s->ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
        zwp_text_input_v3_set_cursor_rectangle(s->ti, (int32_t)lroundf(x), (int32_t)lroundf(y), (int32_t)lroundf(w), (int32_t)lroundf(h));
    } else {
        zwp_text_input_v3_disable(s->ti);
    }
    zwp_text_input_v3_commit(s->ti);
}

static void ti_copy_str(char *dst, uint32_t *len_out, const char *src) {
    if (!src) {
        dst[0] = '\0';
        *len_out = 0u;
        return;
    }
    size_t n = ui_utf8_clamp((const uint8_t *)src, strlen(src), UI_IME_BUF_CAP - 1u);
    if (n > 0u) memcpy(dst, src, n);
    dst[n] = '\0';
    *len_out = (uint32_t)n;
}

// The state is gone with the focus, so the app's cursor is told again.
static void ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *surf) {
    (void)ti; (void)surf;
    LinuxShell *s = d;
    s->ti_inside = true;
    if (s->ti_cursor.active != 0u) ti_send_cursor(s);
}
static void ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *surf) {
    (void)surf;
    LinuxShell *s = d;
    s->ti_inside = false;
    zwp_text_input_v3_disable(ti);
    zwp_text_input_v3_commit(ti);
    s->ti_pending_preedit = false;
    s->ti_preedit_pend_len = 0u;
    s->ti_pending_commit = false;
    s->ti_commit_pend_len = 0u;
    pthread_mutex_lock(&s->mu);
    bool had = s->ime_preedit_len > 0u;
    s->ime_preedit_len = 0u;
    s->ime_preedit[0] = '\0';
    if (had) (void)ui_linux_push_locked(s, (HostEvent){ .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = mono_ns() });
    pthread_mutex_unlock(&s->mu);
}
static void ti_preedit(void *d, struct zwp_text_input_v3 *ti, const char *text, int32_t cb, int32_t ce) {
    (void)ti;
    LinuxShell *s = d;
    ti_copy_str(s->ti_preedit_pend, &s->ti_preedit_pend_len, text);
    s->ti_preedit_pend_begin = cb < 0 ? 0 : cb;
    s->ti_preedit_pend_end = ce < 0 ? s->ti_preedit_pend_begin : ce;
    s->ti_pending_preedit = true;
}
static void ti_commit(void *d, struct zwp_text_input_v3 *ti, const char *text) {
    (void)ti;
    LinuxShell *s = d;
    ti_copy_str(s->ti_commit_pend, &s->ti_commit_pend_len, text);
    s->ti_pending_commit = true;
}
static void ti_delete_surrounding(void *d, struct zwp_text_input_v3 *ti, uint32_t before, uint32_t after) {
    (void)d; (void)ti; (void)before; (void)after;
}
static void ti_done(void *d, struct zwp_text_input_v3 *ti, uint32_t serial) {
    (void)ti; (void)serial;
    LinuxShell *s = d;
    uint64_t ts = mono_ns();
    pthread_mutex_lock(&s->mu);
    if (s->ti_pending_commit) {
        if (s->ti_commit_pend_len > 0u) {
            ui_linux_ime_queue_commit_locked(s, (const uint8_t *)s->ti_commit_pend, s->ti_commit_pend_len, s->ime_preedit_len > 0u, ts);
        }
        if (!s->ti_pending_preedit && s->ime_preedit_len > 0u) {
            s->ime_preedit_len = 0u;
            s->ime_preedit[0] = '\0';
            (void)ui_linux_push_locked(s, (HostEvent){ .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = ts });
        }
        s->ti_pending_commit = false;
        s->ti_commit_pend_len = 0u;
    }
    if (s->ti_pending_preedit) {
        uint32_t plen = s->ti_preedit_pend_len;
        if (plen > 0u) memcpy(s->ime_preedit, s->ti_preedit_pend, plen);
        s->ime_preedit[plen] = '\0';
        s->ime_preedit_len = plen;
        size_t raw_cb = s->ti_preedit_pend_begin > 0 ? (size_t)s->ti_preedit_pend_begin : 0u;
        size_t raw_ce = s->ti_preedit_pend_end > 0 ? (size_t)s->ti_preedit_pend_end : 0u;
        int32_t cb = (int32_t)ui_utf8_clamp((const uint8_t *)s->ime_preedit, plen, raw_cb);
        int32_t ce = (int32_t)ui_utf8_clamp((const uint8_t *)s->ime_preedit, plen, raw_ce);
        if (cb > ce) { int32_t tmp = cb; cb = ce; ce = tmp; }
        (void)ui_linux_push_locked(s, (HostEvent){ .kind = UI_EV_PREEDIT, .mods = plen, .a = cb, .b = ce, .t_ns = ts });
        s->ti_pending_preedit = false;
    }
    pthread_mutex_unlock(&s->mu);
}
static const struct zwp_text_input_v3_listener ti_l = {
    .enter = ti_enter,
    .leave = ti_leave,
    .preedit_string = ti_preedit,
    .commit_string = ti_commit,
    .delete_surrounding_text = ti_delete_surrounding,
    .done = ti_done,
};

static void deco_configure(void *d, struct zxdg_toplevel_decoration_v1 *deco, uint32_t mode) { (void)d; (void)deco; (void)mode; }
static const struct zxdg_toplevel_decoration_v1_listener deco_l = { .configure = deco_configure };

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                            uint32_t serial, uint32_t width, uint32_t height) {
    LinuxShell *s = data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    s->configured = true;
    // Each zero dimension independently leaves the size up to the client.
    take_surface_size(s, width ? width : s->surf_w, height ? height : s->surf_h);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *surface) {
    (void)surface;
    LinuxShell *s = data;
    wayland_registry(s)->closed = true;
    if (s->gpu) shell_die(s);
}
static const struct zwlr_layer_surface_v1_listener layer_l = {
    .configure = layer_configure, .closed = layer_closed
};

static void layer_size(LinuxShell *s, WaylandRegistry *reg, bool initial) {
    uint32_t horizontal = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    uint32_t vertical = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    uint32_t edges = reg->request.anchors;
    // Only opposite anchors permit a compositor-assigned dimension.
    uint32_t w = (edges & horizontal) == horizontal ? 0 : s->surf_w;
    uint32_t h = (edges & vertical) == vertical ? 0 : s->surf_h;
    if (!initial && w == reg->requested_w && h == reg->requested_h) return;
    zwlr_layer_surface_v1_set_size(reg->surface, w, h);
    reg->requested_w = w;
    reg->requested_h = h;
}

static void layer_apply(LinuxShell *s, WaylandRegistry *reg) {
    const LayerRequest *r = &reg->request;
    struct zwlr_layer_surface_v1 *surface = reg->surface;
    zwlr_layer_surface_v1_set_anchor(surface, r->anchors);
    layer_size(s, reg, true);
    zwlr_layer_surface_v1_set_margin(surface, r->top, r->right, r->bottom, r->left);
    zwlr_layer_surface_v1_set_exclusive_zone(surface, r->zone);
    uint32_t keyboard = r->keyboard;
    if (s->no_key || (keyboard == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
        zwlr_layer_surface_v1_get_version(surface) < ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND_SINCE_VERSION))
        keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    zwlr_layer_surface_v1_set_keyboard_interactivity(surface, keyboard);
}

static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    WaylandRegistry *state = d;
    LinuxShell *s = state->shell;
    if (s->is_panel && !state->manager && strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        state->manager = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, ver < 4u ? ver : 4u);
    } else if (strcmp(iface, wl_compositor_interface.name) == 0 && !s->wl_comp) {
        uint32_t bind_ver = ver < 4u ? ver : 4u;
        s->wl_comp = wl_registry_bind(reg, name, &wl_compositor_interface, bind_ver);
        if (s->wl_comp) s->wl_comp_ver = bind_ver;
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && !s->xdg_base) {
        s->xdg_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, ver < 2u ? ver : 2u);
        if (s->xdg_base) xdg_wm_base_add_listener(s->xdg_base, &wm_l, s);
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0 && !s->deco_mgr) {
        s->deco_mgr = wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0 && !s->cur_mgr) {
        s->cur_mgr = wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
    } else if (strcmp(iface, wl_shm_interface.name) == 0 && !s->wl_shm) {
        s->wl_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0 && !s->viewporter) {
        s->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0 && !s->frac_mgr) {
        s->frac_mgr = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, xdg_activation_v1_interface.name) == 0 && !s->activation) {
        s->activation = wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1);
    } else if (strcmp(iface, zxdg_exporter_v2_interface.name) == 0 && !s->exporter) {
        s->exporter = wl_registry_bind(reg, name, &zxdg_exporter_v2_interface, 1);
    } else if (strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0 && !s->ti_mgr) {
        s->ti_mgr = wl_registry_bind(reg, name, &zwp_text_input_manager_v3_interface, 1);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        WlClip *cs = wl_clip_find(s);
        if (cs && !cs->mgr) {
            cs->mgr_ver = ver < 3u ? ver : 3u;
            cs->mgr = wl_registry_bind(reg, name, &wl_data_device_manager_interface, cs->mgr_ver);
            wl_clip_ensure_device(s);
        }
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !s->wl_seat) {
        uint32_t bind_ver = ver < 8u ? ver : 8u;
        s->wl_seat = wl_registry_bind(reg, name, &wl_seat_interface, bind_ver);
        if (s->wl_seat) {
            s->wl_seat_ver = bind_ver;
            wl_seat_add_listener(s->wl_seat, &seat_l, s);
            wl_clip_ensure_device(s);
        }
    } else if (strcmp(iface, wl_output_interface.name) == 0 && ver >= 2u) {
        uint32_t i = 0;
        while (i < s->out_n && s->wl_out[i]) i++;
        struct wl_output *out = i < MAX_OUTPUTS ? wl_registry_bind(reg, name, &wl_output_interface, ver < 3u ? ver : 3u) : NULL;
        if (out) {
            if (i == s->out_n) s->out_n++;
            s->out_scale[i] = 1;
            s->out_transform[i] = (int32_t)WL_OUTPUT_TRANSFORM_NORMAL;
            s->out_name[i] = name;
            s->wl_out[i] = out;
            wl_output_add_listener(out, &out_l, s);
        }
    }
}
static void drop_output(LinuxShell *s, uint32_t i) {
    struct wl_output *out = s->wl_out[i];
    if (out && wl_output_get_version(out) >= WL_OUTPUT_RELEASE_SINCE_VERSION) wl_output_release(out);
    else if (out) wl_output_destroy(out);
    s->wl_out[i] = NULL;
    s->out_x[i] = 0;
    s->out_y[i] = 0;
    s->out_w_px[i] = 0;
    s->out_h_px[i] = 0;
    s->out_scale[i] = 0;
    s->out_transform[i] = (int32_t)WL_OUTPUT_TRANSFORM_NORMAL;
    s->out_name[i] = 0u;
    s->out_shows[i] = false;
}
// An unplugged output may be gone before the surface leaves it.
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {
    (void)r;
    LinuxShell *s = ((WaylandRegistry *)d)->shell;
    for (uint32_t i = 0; i < s->out_n; i++) {
        if (s->wl_out[i] && s->out_name[i] == name) {
            output_left(s, i);
            drop_output(s, i);
            break;
        }
    }
}
static const struct wl_registry_listener reg_l = { .global = reg_global, .global_remove = reg_remove };

// The app id is the name of the program, which its .desktop file has too: that is where the icon comes from.
static void app_id_of(const char *title, char *out, size_t cap) {
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1u);
    if (n > 0) path[n] = 0;
    const char *slash = n > 0 ? strrchr(path, '/') : NULL;
    snprintf(out, cap, "%s", slash && slash[1] ? slash + 1 : title);
}

// The name a desktop portal knows the window by, so its dialogs open over it.
static void exported_handle(void *d, struct zxdg_exported_v2 *e, const char *handle) {
    (void)e;
    LinuxShell *s = d;
    pthread_mutex_lock(&s->mu);
    snprintf(s->foreign, sizeof(s->foreign), "%s", handle);
    pthread_mutex_unlock(&s->mu);
}
static const struct zxdg_exported_v2_listener exported_l = { .handle = exported_handle };

static void destroy_toplevel(LinuxShell *s) {
    if (s->exported) { zxdg_exported_v2_destroy(s->exported); s->exported = NULL; }
    pthread_mutex_lock(&s->mu);
    s->foreign[0] = 0;
    pthread_mutex_unlock(&s->mu);
    s->maximized = s->active = s->pending_max = s->pending_active = false;
    s->tiled = s->pending_tiled = 0u;
    if (s->deco) { zxdg_toplevel_decoration_v1_destroy(s->deco); s->deco = NULL; }
    if (s->xdg_top) { xdg_toplevel_destroy(s->xdg_top); s->xdg_top = NULL; }
    if (s->xdg_surf) { xdg_surface_destroy(s->xdg_surf); s->xdg_surf = NULL; }
    s->pending_w = 0;
    s->pending_h = 0;
    s->pending_full = false;
    s->acked_full = false;
}

// Gives the surface its xdg-shell window; the caller commits. On false, destroy_toplevel cleans up.
static bool create_toplevel(LinuxShell *s, const char *app_id) {
    s->xdg_surf = xdg_wm_base_get_xdg_surface(s->xdg_base, s->wl_surf);
    if (!s->xdg_surf) return false;
    xdg_surface_add_listener(s->xdg_surf, &surf_l, s);
    s->xdg_top = xdg_surface_get_toplevel(s->xdg_surf);
    if (!s->xdg_top) return false;
    xdg_toplevel_add_listener(s->xdg_top, &top_l, s);
    xdg_toplevel_set_title(s->xdg_top, s->title);
    xdg_toplevel_set_app_id(s->xdg_top, app_id);
    toplevel_min_size(s);
    if (s->fullscreen) xdg_toplevel_set_fullscreen(s->xdg_top, NULL);
    if (s->deco_mgr) {
        s->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(s->deco_mgr, s->xdg_top);
        if (s->deco) {
            zxdg_toplevel_decoration_v1_add_listener(s->deco, &deco_l, s);
            uint32_t mode = s->is_panel || s->borderless
                ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
            zxdg_toplevel_decoration_v1_set_mode(s->deco, mode);
        }
    }
    if (s->exporter) s->exported = zxdg_exporter_v2_export_toplevel(s->exporter, s->wl_surf);
    if (s->exported) zxdg_exported_v2_add_listener(s->exported, &exported_l, s);
    return true;
}

UI_LINUX_INTERNAL void teardown_wayland(LinuxShell *s) {
    wl_clip_release(s);
    if (s->ti) { zwp_text_input_v3_destroy(s->ti); s->ti = NULL; }
    if (s->ti_mgr) { zwp_text_input_manager_v3_destroy(s->ti_mgr); s->ti_mgr = NULL; }
    WaylandRegistry *reg = wayland_registry(s);
    if (reg && reg->surface) zwlr_layer_surface_v1_destroy(reg->surface);
    if (reg && reg->manager) {
        if (zwlr_layer_shell_v1_get_version(reg->manager) >= ZWLR_LAYER_SHELL_V1_DESTROY_SINCE_VERSION)
            zwlr_layer_shell_v1_destroy(reg->manager);
        else
            wl_proxy_destroy((struct wl_proxy *)reg->manager);
    }
    destroy_toplevel(s);
    wayland_drop_frame(s);
    if (s->picture_buf) { wl_buffer_destroy(s->picture_buf); s->picture_buf = NULL; }
    if (s->frac) { wp_fractional_scale_v1_destroy(s->frac); s->frac = NULL; }
    if (s->viewport) { wp_viewport_destroy(s->viewport); s->viewport = NULL; }
    if (s->wl_surf) { wl_surface_destroy(s->wl_surf); s->wl_surf = NULL; }
    release_wl_keyboard(s);
    release_wl_pointer(s);
    if (s->cur_surf) { wl_surface_destroy(s->cur_surf); s->cur_surf = NULL; }
    if (s->cur_theme) { wl_cursor_theme_destroy(s->cur_theme); s->cur_theme = NULL; }
    if (s->wl_shm) { wl_shm_destroy(s->wl_shm); s->wl_shm = NULL; }
    if (s->frac_mgr) { wp_fractional_scale_manager_v1_destroy(s->frac_mgr); s->frac_mgr = NULL; }
    if (s->viewporter) { wp_viewporter_destroy(s->viewporter); s->viewporter = NULL; }
    if (s->activation) { xdg_activation_v1_destroy(s->activation); s->activation = NULL; }
    if (s->exporter) { zxdg_exporter_v2_destroy(s->exporter); s->exporter = NULL; }
    if (s->cur_mgr) { wp_cursor_shape_manager_v1_destroy(s->cur_mgr); s->cur_mgr = NULL; }
    s->cur_kind = s->cur_shown = UI_CURSOR_DEFAULT;
    s->ptr_serial = 0u;
    if (s->wl_seat) {
        if (s->wl_seat_ver >= 5u) wl_seat_release(s->wl_seat);
        else wl_seat_destroy(s->wl_seat);
        s->wl_seat = NULL;
    }
    s->wl_seat_ver = 0u;
    for (uint32_t i = 0; i < s->out_n; i++) drop_output(s, i);
    s->out_n = 0;
    s->active_out = 0;
    s->has_active_out = false;
    if (s->deco_mgr) { zxdg_decoration_manager_v1_destroy(s->deco_mgr); s->deco_mgr = NULL; }
    if (s->xdg_base) { xdg_wm_base_destroy(s->xdg_base); s->xdg_base = NULL; }
    if (s->wl_comp) { wl_compositor_destroy(s->wl_comp); s->wl_comp = NULL; }
    s->wl_comp_ver = 0u;
    s->wl_buffer_scale = 0;
    s->wl_scale_pending = false;
    if (s->wl_reg) { wl_registry_destroy(s->wl_reg); s->wl_reg = NULL; }
    free(reg);
    if (s->wl_dpy) { wl_display_disconnect(s->wl_dpy); s->wl_dpy = NULL; }
    if (s->xkb_st) { xkb_state_unref(s->xkb_st); s->xkb_st = NULL; }
    if (s->xkb_map) { xkb_keymap_unref(s->xkb_map); s->xkb_map = NULL; }
    s->configured = false;
    s->rep_active = false;
}

UI_LINUX_INTERNAL bool wayland_attach_renderer(LinuxShell *s) {
    UiSurface sd = { .kind = UI_SURFACE_WAYLAND, .display = s->wl_dpy, .wl_surface = s->wl_surf };
    s->gpu = ui_gpu_create(&sd, s->w_pt, s->h_pt, effective_scale(s));
    if (!s->gpu) return false;
    resize_gpu_for_shell(s);
    return true;
}

// The compositor has read the picture for the last time.
static void picture_released(void *d, struct wl_buffer *buffer) {
    LinuxShell *s = d;
    if (s->picture_buf == buffer) s->picture_buf = NULL;
    wl_buffer_destroy(buffer);
}
static const struct wl_buffer_listener picture_l = { .release = picture_released };

// The first picture (bloody-teams patch, see ui_first_picture.h) goes to the compositor in shared memory. The renderer's first frame replaces it.
UI_LINUX_INTERNAL bool wayland_show_picture(LinuxShell *s, const UiPicture *p) {
    uint32_t w = p->head.px_w, h = p->head.px_h;
    if (!s->wl_shm || !s->configured || (uint32_t)lroundf(s->scale * 1000.0f) != p->head.scale_milli
        || (uint32_t)floor((double)s->surf_w * (double)s->scale + 0.5) != w || (uint32_t)floor((double)s->surf_h * (double)s->scale + 0.5) != h) return false;
    size_t size = (size_t)w * h * 4u;
    if (size > (size_t)INT32_MAX) return false;
    // Nobody else can open it: only the user may, and the name is gone at once.
    char name[64];
    snprintf(name, sizeof(name), "/blood-ui-%ld-%llu", (long)getpid(), (unsigned long long)mono_ns());
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    (void)shm_unlink(name);
    struct wl_buffer *buffer = NULL;
    void *to = ftruncate(fd, (off_t)size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (to != MAP_FAILED) {
        memcpy(to, p->pixels, size);
        munmap(to, size);
        struct wl_shm_pool *pool = wl_shm_create_pool(s->wl_shm, fd, (int32_t)size);
        if (pool) {
            buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)w, (int32_t)h, (int32_t)(w * 4u), WL_SHM_FORMAT_XRGB8888);
            wl_shm_pool_destroy(pool);
        }
    }
    close(fd);
    if (!buffer) return false;
    s->picture_buf = buffer;
    wl_buffer_add_listener(buffer, &picture_l, s);
    wayland_apply_size(s);
    s->wl_scale_pending = false;
    wl_surface_attach(s->wl_surf, buffer, 0, 0);
    wl_surface_damage(s->wl_surf, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(s->wl_surf);
    // Some compositors, sway among them, tell a window its state once more when it appears, and show it only when it has answered. The program
    // is about to do other work, so this happens here. The answer to the second round trip comes after what the first one has set off.
    for (int i = 0; i < 2; i++) {
        if (wl_display_roundtrip(s->wl_dpy) < 0) return false;
        // The picture may not fit a new scale, and to commit that would end the connection. The first frame brings both.
        if (s->wl_scale_pending) break;
        wl_surface_commit(s->wl_surf);
    }
    return wl_display_flush(s->wl_dpy) >= 0 || errno == EAGAIN;
}

UI_LINUX_INTERNAL bool open_wayland(LinuxShell *s) {
    uint32_t init_w = s->w_pt, init_h = s->h_pt;
    s->kind = UI_SURFACE_WAYLAND;
    int32_t init_rate = s->rep_rate, init_delay = s->rep_delay_ms;
    s->wl_dpy = wl_display_connect(NULL);
    if (!s->wl_dpy) return false;
    wl_clip_acquire(s);
    s->wl_reg = wl_display_get_registry(s->wl_dpy);
    if (!s->wl_reg) goto fail;
    WaylandRegistry *reg = calloc(1, sizeof(*reg));
    if (!reg) goto fail;
    reg->shell = s;
    if (wl_registry_add_listener(s->wl_reg, &reg_l, reg) < 0) { free(reg); goto fail; }
    if (wl_display_roundtrip(s->wl_dpy) < 0 || wl_display_roundtrip(s->wl_dpy) < 0) goto fail;
    if (!s->wl_comp || (!reg->manager && !s->xdg_base)) goto fail;
    int32_t sc = 1;
    if (s->wl_comp_ver >= 3u) {
        for (uint32_t i = 0; i < s->out_n; i++) if (s->out_scale[i] > sc) sc = s->out_scale[i];
        if (sc > 4) sc = 4;
    }
    s->scale = (float)sc;
    s->wl_buffer_scale = 1;

    s->wl_surf = wl_compositor_create_surface(s->wl_comp);
    if (!s->wl_surf) goto fail;
    wl_surface_add_listener(s->wl_surf, &wl_surf_l, s);
    // A fraction needs both: the one names the scale, the other shows a buffer of any size at the size of the window.
    if (s->frac_mgr && s->viewporter) {
        s->viewport = wp_viewporter_get_viewport(s->viewporter, s->wl_surf);
        s->frac = wp_fractional_scale_manager_v1_get_fractional_scale(s->frac_mgr, s->wl_surf);
        wp_fractional_scale_v1_add_listener(s->frac, &frac_l, s);
    }
    surface_from_points(s);
    app_id_of(s->title, reg->app_id, sizeof(reg->app_id));
    if (reg->manager) {
        reg->request = has_staged_layer ? staged_layer : (LayerRequest){
            .layer = s->is_overlay ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY : ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND,
            .output = UINT32_MAX,
        };
        uint32_t index = reg->request.output;
        struct wl_output *output = index < s->out_n ? s->wl_out[index] : NULL;
        reg->surface = zwlr_layer_shell_v1_get_layer_surface(reg->manager, s->wl_surf,
            output, reg->request.layer, reg->app_id);
        if (!reg->surface || zwlr_layer_surface_v1_add_listener(reg->surface, &layer_l, s) < 0) goto fail;
        layer_apply(s, reg);
    } else if (!create_toplevel(s, reg->app_id)) {
        goto fail;
    }
    if (!s->no_key && s->ti_mgr && s->wl_seat) {
        s->ti = zwp_text_input_manager_v3_get_text_input(s->ti_mgr, s->wl_seat);
        if (s->ti) zwp_text_input_v3_add_listener(s->ti, &ti_l, s);
    }
    if (s->ignores_mouse) {
        struct wl_region *empty = wl_compositor_create_region(s->wl_comp);
        if (empty) {
            wl_surface_set_input_region(s->wl_surf, empty);
            wl_region_destroy(empty);
        }
    }
    if (g_opening_picture && g_opening_picture->head.place[4] != 0 && s->xdg_top) xdg_toplevel_set_maximized(s->xdg_top);
    wl_surface_commit(s->wl_surf);
    for (int i = 0; i < 50 && !s->configured; i++) {
        if (wl_display_roundtrip(s->wl_dpy) < 0 || reg->closed) goto fail;
    }
    if (!s->configured) goto fail;
    // With a first picture the device may still open: take_early_window attaches the renderer then.
    if (g_opening_picture) return true;
    if (!wayland_attach_renderer(s)) goto fail;
    return true;
fail:
    teardown_wayland(s);
    s->w_pt = s->surf_w = init_w;
    s->h_pt = s->surf_h = init_h;
    s->kind = UI_SURFACE_HEADLESS;
    s->fullscreen = false;
    s->focused = false;
    s->rep_rate = init_rate;
    s->rep_delay_ms = init_delay;
    pthread_mutex_lock(&s->mu);
    s->head = 0u;
    s->tail = 0u;
    pthread_mutex_unlock(&s->mu);
    return false;
}

// Waits for compositor input; false when the connection is gone and will never answer again.
UI_LINUX_INTERNAL bool wayland_wait(LinuxShell *s, uint64_t host, int timeout) {
    // Read through prepare_read so no other reader of this display can lose an event.
    int spins = 0;
    while (wl_display_prepare_read(s->wl_dpy) != 0) {
        if (wl_display_dispatch_pending(s->wl_dpy) < 0) return false;
        if (++spins > 32) return true;
    }
    short wl_events = POLLIN;
    if (wl_display_flush(s->wl_dpy) < 0) {
        if (errno != EAGAIN) {
            wl_display_cancel_read(s->wl_dpy);
            return false;
        }
        wl_events |= POLLOUT;
    }
    struct pollfd display = { .fd = wl_display_get_fd(s->wl_dpy), .events = wl_events };
    int n = ui_linux_poll_fds(s, host, &display, timeout);
    if (n < 0) {
        wl_display_cancel_read(s->wl_dpy);
        return errno == EINTR;
    }
    if (n > 0 && (display.revents & POLLIN)) return wl_display_read_events(s->wl_dpy) >= 0;
    wl_display_cancel_read(s->wl_dpy);
    // A hung-up display reports readable forever: the caller quits instead of polling it again.
    return n == 0 || !(display.revents & (POLLHUP | POLLERR | POLLNVAL));
}

UI_LINUX_INTERNAL void wayland_dispatch_pending(LinuxShell *s) {
    if (wl_display_dispatch_pending(s->wl_dpy) < 0 || wl_display_get_error(s->wl_dpy) != 0) shell_die(s);
    else if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t t) {
    (void)t;
    LinuxShell *s = d;
    wl_callback_destroy(cb);
    if (s->frame_cb == cb) s->frame_cb = NULL;
    if (!s->frame_skipped) return;
    s->frame_skipped = false;
    // The host counts a skipped frame as shown; only a resize makes it paint again.
    ui_linux_request_repaint(s);
}
static const struct wl_callback_listener frame_l = { .done = frame_done };

// Asks to be told when the compositor has shown the next commit.
UI_LINUX_INTERNAL void wayland_request_frame(LinuxShell *s) {
    if (s->is_panel && !s->xdg_top) {
        WaylandRegistry *reg = wayland_registry(s);
        if (reg && reg->surface) layer_size(s, reg, false);
    }
    s->frame_cb = wl_surface_frame(s->wl_surf);
    if (s->frame_cb) wl_callback_add_listener(s->frame_cb, &frame_l, s);
}

UI_LINUX_INTERNAL void wayland_drop_frame(LinuxShell *s) {
    if (s->frame_cb) wl_callback_destroy(s->frame_cb);
    s->frame_cb = NULL;
    s->frame_skipped = false;
}

// True once the compositor has shown the last frame. A visible window waits here for its next
// refresh. A hidden one is never shown, and acquiring a buffer for it would block without
// answering pings, so its frames are skipped until frame_done.
UI_LINUX_INTERNAL bool wayland_frame_ready(LinuxShell *s) {
    if (atomic_load_explicit(&s->dead, memory_order_acquire) || ui_shell_core_is_closing(&s->core)) return false;
    uint64_t deadline = mono_ns() + WL_FRAME_WAIT_NS;
    while (s->frame_cb && !s->frame_skipped) {
        uint64_t now = mono_ns();
        if (now >= deadline) {
            s->frame_skipped = true;
        } else if (!wayland_wait(s, 0, (int)((deadline - now) / 1000000uLL) + 1)) {
            shell_die(s);
            return false;
        } else if (atomic_load_explicit(&s->dead, memory_order_acquire) || ui_shell_core_is_closing(&s->core)) {
            return false;
        } else {
            wayland_dispatch_pending(s);
            if (atomic_load_explicit(&s->dead, memory_order_acquire) || ui_shell_core_is_closing(&s->core)) return false;
        }
    }
    return !s->frame_cb && !atomic_load_explicit(&s->dead, memory_order_acquire) && !ui_shell_core_is_closing(&s->core);
}

UI_LINUX_INTERNAL uint64_t wayland_set_visible(LinuxShell *s) {
    WaylandRegistry *reg = wayland_registry(s);
    if (!ui_shell_core_is_visible(&s->core)) {
        // Let the last presentation finish before unmapping. Otherwise the
        // Vulkan FIFO can wait forever for its frame callback on remap.
        // A window no output shows gets no callback: its swapchain cannot be used again.
        if (!wayland_frame_ready(s)) ui_gpu_retire_swapchain(s->gpu);
        if (s->dead) return 0;
        wayland_drop_frame(s);
        if (s->ptr_inside) pointer_left(s);
        // Unmapping resets the toplevel and voids any configure still on its way: acking one would
        // be a fatal error, so drop the object it is addressed to. Showing makes a new one.
        destroy_toplevel(s);
        wl_surface_attach(s->wl_surf, NULL, 0, 0);
        wl_surface_commit(s->wl_surf);
        if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) { shell_die(s); return 0; }
        s->configured = false;
    } else if (!s->configured) {
        // Unmapping resets all layer state and hiding destroyed the toplevel. Replay the one or
        // recreate the other before the empty remap commit.
        if (!reg) goto fail;
        if (reg->surface) layer_apply(s, reg);
        else if (!create_toplevel(s, reg->app_id)) goto fail;
        wl_surface_commit(s->wl_surf);
        for (int i = 0; i < 50 && !s->configured; i++) {
            if (wl_display_roundtrip(s->wl_dpy) < 0 || s->dead) { shell_die(s); goto fail; }
        }
        if (!s->configured) goto fail;
    }
    return 1;
fail:
    ui_shell_core_set_visible(&s->core, false);
    destroy_toplevel(s);
    if (!s->dead && s->wl_dpy && wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
    return 0;
}

UI_LINUX_INTERNAL void wayland_set_title(LinuxShell *s) {
    if (!s || !s->xdg_top) return;
    xdg_toplevel_set_title(s->xdg_top, s->title);
    if (s->wl_dpy && wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
}

UI_LINUX_INTERNAL uint64_t wayland_toggle_fullscreen(LinuxShell *s) {
    // A shown window leaves the state it is in, so a refused request can be made again.
    return wayland_set_fullscreen(s, s->xdg_top ? !s->acked_full : !s->fullscreen);
}

UI_LINUX_INTERNAL uint64_t wayland_set_fullscreen(LinuxShell *s, bool full) {
    if (s->dead || !s->xdg_base) return 0;
    // A hidden window has no toplevel: showing it asks for the state kept here.
    s->fullscreen = full;
    if (!s->xdg_top) return 1;
    if (s->fullscreen) xdg_toplevel_set_fullscreen(s->xdg_top, NULL);
    else xdg_toplevel_unset_fullscreen(s->xdg_top);
    wl_display_flush(s->wl_dpy);
    return 1;
}

// --- What a window asks of the compositor (bloody-teams patch) ---------------------------------

static pthread_mutex_t g_token_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_token[256];

void blood_linux_activation_token(const char *token) {
    pthread_mutex_lock(&g_token_mu);
    snprintf(g_token, sizeof(g_token), "%s", token ? token : "");
    pthread_mutex_unlock(&g_token_mu);
}

typedef struct { char text[256]; bool done; } TokenWait;
static void token_done(void *d, struct xdg_activation_token_v1 *t, const char *token) {
    (void)t;
    TokenWait *w = d;
    snprintf(w->text, sizeof(w->text), "%s", token);
    w->done = true;
}
static const struct xdg_activation_token_v1_listener token_l = { .done = token_done };

// A token of the window `s`. With a serial it says that the user just did something there, which lets another window
// come to the front; without one compositors only mark the window that uses it.
static bool new_token(LinuxShell *s, bool with_serial, char out[256]) {
    if (!s->activation) return false;
    TokenWait wait = { .done = false };
    struct xdg_activation_token_v1 *t = xdg_activation_v1_get_activation_token(s->activation);
    if (!t) return false;
    xdg_activation_token_v1_add_listener(t, &token_l, &wait);
    uint32_t serial = 0u;
    if (with_serial && s->wl_seat && wl_last_serial(s, &serial)) {
        xdg_activation_token_v1_set_serial(t, serial, s->wl_seat);
        xdg_activation_token_v1_set_surface(t, s->wl_surf);
    }
    xdg_activation_token_v1_commit(t);
    for (int i = 0; i < 3 && !wait.done; i++) if (wl_display_roundtrip(s->wl_dpy) < 0) { shell_die(s); break; }
    xdg_activation_token_v1_destroy(t);
    if (wait.done) memcpy(out, wait.text, sizeof(wait.text));
    return wait.done;
}

static uint64_t raise_toplevel(LinuxShell *s) {
    if (!s->activation || !s->xdg_top) return 0uLL;
    char token[256] = "";
    // The desktop's own token, from a click on a notification or the tray, counts most; then one of the window in use.
    pthread_mutex_lock(&g_token_mu);
    memcpy(token, g_token, sizeof(token));
    g_token[0] = 0;
    pthread_mutex_unlock(&g_token_mu);
    if (!token[0]) {
        uint64_t front = clip_window();
        BORROW_SHELL(f, front);
        bool ok = f && f != s && f->focused && f->kind == UI_SURFACE_WAYLAND && new_token(f, true, token);
        if (!ok && !new_token(s, true, token)) return 0uLL;
    }
    xdg_activation_v1_activate(s->activation, token, s->wl_surf);
    return 1uLL;
}

UI_LINUX_INTERNAL uint64_t wayland_window_op(LinuxShell *s, uint64_t op) {
    uint64_t done = 1uLL;
    switch (op) {
        case UI_OP_MINIMIZE:
            if (!s->xdg_top) return 0uLL;
            xdg_toplevel_set_minimized(s->xdg_top);
            break;
        case UI_OP_TOGGLE_MAXIMIZE:
            if (!s->xdg_top) return 0uLL;
            if (s->maximized) xdg_toplevel_unset_maximized(s->xdg_top);
            else xdg_toplevel_set_maximized(s->xdg_top);
            break;
        case UI_OP_ACTIVATE:
            done = raise_toplevel(s);
            break;
        case UI_OP_FLASH: {
            // Raising with a token that proves no click makes the compositor mark the window as urgent instead.
            char token[256];
            if (s->focused || !s->xdg_top || !new_token(s, false, token)) return 0uLL;
            xdg_activation_v1_activate(s->activation, token, s->wl_surf);
            break;
        }
        // The compositor takes the mark away when the window comes to the front, and no request does.
        default: return 0uLL;
    }
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
    return done;
}

// Where a panel lies: from the edges it is anchored to, or centered as it opens.
UI_LINUX_INTERNAL bool wayland_layer_origin(LinuxShell *s, float *xy) {
    WaylandRegistry *reg = wayland_registry(s);
    UiDisplayMetrics m;
    if (!reg || !reg->surface || fill_wayland_display(s, &m) == 0uLL) return false;
    const LayerRequest *r = &reg->request;
    float w = (float)s->surf_w, h = (float)s->surf_h;
    xy[0] = m.frame[0] + ((r->anchors & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) ? (float)r->left
        : (r->anchors & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) ? m.frame[2] - (float)r->right - w : (m.frame[2] - w) * 0.5f);
    xy[1] = m.frame[1] + ((r->anchors & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) ? (float)r->top
        : (r->anchors & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) ? m.frame[3] - (float)r->bottom - h : (m.frame[3] - h) * 0.5f);
    return true;
}

// Only a layer surface has a place of its own. It hangs on the edges it is closest to, so that the compositor keeps it
// clear of the bars there: a program does not learn how large those are.
UI_LINUX_INTERNAL bool wayland_place_layer(LinuxShell *s, int32_t x, int32_t y) {
    WaylandRegistry *reg = wayland_registry(s);
    UiDisplayMetrics m;
    if (!reg || !reg->surface || fill_wayland_display(s, &m) == 0uLL) return false;
    int32_t left = x - (int32_t)lroundf(m.frame[0]), top = y - (int32_t)lroundf(m.frame[1]);
    int32_t right = (int32_t)lroundf(m.frame[2]) - left - (int32_t)s->surf_w, bottom = (int32_t)lroundf(m.frame[3]) - top - (int32_t)s->surf_h;
    LayerRequest *r = &reg->request;
    r->anchors = (left <= right ? ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT : ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)
        | (top <= bottom ? ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP : ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
    r->left = left;
    r->right = right;
    r->top = top;
    r->bottom = bottom;
    layer_apply(s, reg);
    // With the buffer shown now: a pending scale has to wait for the next one.
    if (s->configured && !s->wl_scale_pending) wl_surface_commit(s->wl_surf);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
    return true;
}

// A panel the user drags. The compositor moves no layer surface, so its margins follow the pointer.
UI_LINUX_INTERNAL void wayland_begin_move(LinuxShell *s) {
    if (s->xdg_top && s->wl_seat) {
        xdg_toplevel_move(s->xdg_top, s->wl_seat, s->press_serial);
        if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
        return;
    }
    float at[2];
    double k = (double)ui_scale_of(s);
    if (!wayland_layer_origin(s, at)) return;
    (void)wayland_place_layer(s, (int32_t)lround((double)at[0] + (s->ptr_x - s->nc_x) * k), (int32_t)lround((double)at[1] + (s->ptr_y - s->nc_y) * k));
}

UI_LINUX_INTERNAL void wayland_begin_resize(LinuxShell *s, uint32_t edges) {
    if (!s->xdg_top || !s->wl_seat) return;
    xdg_toplevel_resize(s->xdg_top, s->wl_seat, s->press_serial, edges);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
}

UI_LINUX_INTERNAL void wayland_window_menu(LinuxShell *s) {
    if (!s->xdg_top || !s->wl_seat) return;
    double k = (double)ui_scale_of(s);
    xdg_toplevel_show_window_menu(s->xdg_top, s->wl_seat, s->press_serial, (int32_t)(s->ptr_x * k), (int32_t)(s->ptr_y * k));
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
}

// s->no_key changed. A panel for a moment the user writes in it takes the keyboard for itself: with less, the compositor
// would wait for one more click.
UI_LINUX_INTERNAL void wayland_set_keyboard(LinuxShell *s) {
    WaylandRegistry *reg = wayland_registry(s);
    if (s->wl_seat) seat_caps(s, s->wl_seat, s->wl_seat_caps);
    if (!s->no_key && !s->ti && s->ti_mgr && s->wl_seat) {
        s->ti = zwp_text_input_manager_v3_get_text_input(s->ti_mgr, s->wl_seat);
        if (s->ti) zwp_text_input_v3_add_listener(s->ti, &ti_l, s);
    }
    if (!reg || !reg->surface) return;
    reg->request.keyboard = s->no_key ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
    layer_apply(s, reg);
    if (s->configured && !s->wl_scale_pending) wl_surface_commit(s->wl_surf);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) shell_die(s);
}

static bool wayland_transform_swaps_axes(int32_t tr) {
    switch (tr) {
        case WL_OUTPUT_TRANSFORM_90:
        case WL_OUTPUT_TRANSFORM_270:
        case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        case WL_OUTPUT_TRANSFORM_FLIPPED_270:
            return true;
        default:
            return false;
    }
}

UI_LINUX_INTERNAL uint64_t fill_wayland_display(const LinuxShell *s, UiDisplayMetrics *out) {
    if (s->out_n == 0) return 0u;
    uint32_t idx = (s->has_active_out && s->active_out < s->out_n) ? s->active_out : 0u;
    if (s->out_w_px[idx] <= 0 || s->out_h_px[idx] <= 0) {
        bool found = false;
        for (uint32_t i = 0; i < s->out_n; i++) {
            if (s->out_w_px[i] > 0 && s->out_h_px[i] > 0) { idx = i; found = true; break; }
        }
        if (!found) return 0u;
    }
    int32_t w_px = s->out_w_px[idx];
    int32_t h_px = s->out_h_px[idx];
    if (wayland_transform_swaps_axes(s->out_transform[idx])) {
        int32_t tmp = w_px;
        w_px = h_px;
        h_px = tmp;
    }
    // wl_output rounds a fraction up; the window knows the scale of the screen it is on.
    float sc = s->frac && s->scale > 0.0f ? s->scale : (s->out_scale[idx] > 0 ? (float)s->out_scale[idx] : 1.0f);
    float w_pt = (float)w_px / sc;
    float h_pt = (float)h_px / sc;
    memset(out, 0, sizeof(*out));
    blood_f32x4 fr = { (float)s->out_x[idx], (float)s->out_y[idx], w_pt, h_pt };
    out->frame = fr;
    out->visible = fr;
    out->safe_insets = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    out->scale = sc;
    out->flags = UI_DISPLAY_TOP_LEFT_ORIGIN | (idx == 0u ? UI_DISPLAY_IS_PRIMARY : 0u);
    return 1u;
}

UI_LINUX_INTERNAL uint64_t wayland_sync_ime_cursor(LinuxShell *s, UiImeCursor next) {
    if (!s->ti) return 0u;
    s->ti_cursor = next;
    if (!s->ti_inside) return 1u;
    ti_send_cursor(s);
    if (s->wl_dpy) wl_display_flush(s->wl_dpy);
    return 1u;
}

