// Internal shared types and backend contracts for pkg/ui/linux/{shell,wayland,x11}_linux.c.
#pragma once
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "ui_linux.h"
#include "../ui_ime.h"
#include "../ui_inbox.h"

#include "third_party/xdg-shell-client-protocol.h"
#include "third_party/xdg-decoration-unstable-v1-client-protocol.h"
#include "third_party/cursor-shape-v1-client-protocol.h"
#include "third_party/fractional-scale-v1-client-protocol.h"
#include "third_party/viewporter-client-protocol.h"
#include "third_party/xdg-activation-v1-client-protocol.h"
#include "third_party/xdg-foreign-unstable-v2-client-protocol.h"
#include "third_party/text-input-unstable-v3-client-protocol.h"
#include "../ui_host_table.h"
#include "../ui_first_picture.h"
#include "../ui_shell_core.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#if !defined(UI_LINUX_HAS_XRANDR) && defined(__has_include)
#  if __has_include(<xcb/randr.h>)
#    define UI_LINUX_HAS_XRANDR 1
#    include <xcb/randr.h>
#  endif
#endif
#ifndef UI_LINUX_HAS_XRANDR
#  define UI_LINUX_HAS_XRANDR 0
#endif
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#ifndef UI_LINUX_A11Y_ENABLED
#define UI_LINUX_A11Y_ENABLED 0
#endif

// When shell_linux.c unity-includes wayland_linux.c and x11_linux.c (default so package.blood
// requires no extra c_sources), internal helpers stay translation-unit static. Compiling each .c
// standalone (or with -DUI_LINUX_SHELL_SEPARATE_TU) gives them external linkage with zero warnings.
#ifdef UI_LINUX_SHELL_UNITY
#  define UI_LINUX_INTERNAL static
#else
#  define UI_LINUX_INTERNAL
#endif

#define INBOX_CAP   256u
#define BENCH_MAX   512u
#define MAX_OUTPUTS 8u
#define TICK_NS     8333333uLL
#define WL_FRAME_WAIT_NS 100000000uLL

#define EV_TICK   1u
#define EV_RESIZE 2u
#define EV_MOVE   3u
#define EV_DOWN   4u
#define EV_UP     5u
#define EV_SCROLL 6u
#define EV_KEY    7u
#define EV_TEXT   8u
#define EV_QUIT   10u
#define EV_BLUR   12u
#define EV_FOCUS  13u
#define EV_MODS   14u

// HostEvent.mods, as the Mac host sends them.
#define MOD_PRIMARY 1u
#define MOD_SHIFT   2u
#define MOD_ALT     4u
#define MOD_SUPER   8u
#define MOD_REPEAT  16u
_Static_assert(MOD_REPEAT == UI_MOD_REPEAT, "MOD_REPEAT must match UI_MOD_REPEAT");

// Events from blood_ui_post_event, apart from the shell's own inbox so that a producer on any
// thread can never use up the room compositor events need. Guarded by LinuxShell.mu.
typedef struct LinuxPosts {
    HostEvent ring[INBOX_CAP];
    uint32_t  head, tail;
    uint32_t  lead; // posts to deliver before the shell's next event
    bool      quit_pending;
    uint32_t  quit_pending_mods;
    uint64_t  quit_pending_ns;
} LinuxPosts;

typedef struct LinuxShell {
    UiSurfaceKind kind;
    UiGpu        *gpu;
    uint32_t      w_pt, h_pt;
    // The window's size in the units of its surface: points of the screen on Wayland, pixels on X11. With a zoom or a
    // fractional scale it is not a whole number of points, so the last point may reach over the edge.
    uint32_t      surf_w, surf_h;
    float         scale;
    float         ui_scale;
    float         min_w_pt;
    float         min_h_pt;
    bool          fullscreen; // as last asked for; a hidden Wayland window comes back this way
    bool          animating;
    atomic_bool   dead;
    bool          focused;
    bool          is_panel;
    bool          is_overlay;
    // Own title bar: what a press at a place means, back to front, and the press being held on it.
    bool          borderless;
    ClipRect     *areas;
    uint32_t     *area_kinds;
    uint32_t      area_n;
    size_t        areas_cap, area_kinds_cap;
    uint32_t      nc_pressed;  // the UI_AREA_* pressed, 0 for none
    uint32_t      nc_buttons;  // buttons whose release belongs to the frame, not to the app
    double        nc_x, nc_y;
    uint64_t      nc_click_ns; // the last click on a drag area, for a double click
    uint32_t      held;        // buttons the app holds, one bit each
    bool          maximized;
    bool          active;      // the compositor draws it as the window in front
    uint32_t      tiled;       // UI_EDGE_* that touch another window or the screen's end
    uint32_t      rest_w, rest_h; // surf_w, surf_h when neither maximized nor full screen
    // Files dragged in: paths, each ended by NUL. Guarded by mu.
    char         *drop_paths;
    uint32_t      drop_len;
    // Goes on scrolling after two fingers left the touchpad, as browsers do: points for each millisecond.
    double        fling_x, fling_y;
    uint64_t      fling_ns, axis_ns;
    bool          no_key;
    bool          ignores_mouse;
    bool          activating;
    uint64_t      next_tick_ns;
    char          title[256];

    // Headless: the PNG close writes, and how many events the input script runs before it quits.
    bool          custom_headless;
    bool          headless_daemon;
    const char   *png_path;
    char          png_buf[1024];
    int           script_step;
    int           script_len;
    // Live windowed --frames N limit (0 = unlimited).
    int           live_frame_limit;
    uint32_t      live_frames_presented;
    bool          live_quit_sent;

    // Wayland
    struct wl_display    *wl_dpy;
    struct wl_registry   *wl_reg;
    struct wl_compositor *wl_comp;
    uint32_t              wl_comp_ver;
    int32_t               wl_buffer_scale;
    struct wl_buffer     *picture_buf;      // the first picture, until the compositor has read it for the last time
    bool                  wl_scale_pending; // a new buffer scale waits for a buffer that fits it
    struct xdg_wm_base   *xdg_base;
    struct zxdg_decoration_manager_v1 *deco_mgr;
    struct zxdg_toplevel_decoration_v1 *deco;
    struct wl_seat       *wl_seat;
    uint32_t              wl_seat_ver;
    uint32_t              wl_seat_caps;
    struct wl_keyboard   *wl_kbd;
    struct wl_pointer    *wl_ptr;
    struct wp_cursor_shape_manager_v1 *cur_mgr;
    struct wp_cursor_shape_device_v1 *cur_dev;
    uint32_t              cur_kind;
    uint32_t              cur_shown; // cur_kind, or that of the edge under the pointer
    struct wl_shm        *wl_shm;
    struct wl_cursor_theme *cur_theme; // without cur_mgr
    int32_t               cur_theme_scale;
    struct wl_surface    *cur_surf;
    struct wp_viewporter *viewporter;
    struct wp_viewport   *viewport;
    struct wp_fractional_scale_manager_v1 *frac_mgr;
    struct wp_fractional_scale_v1 *frac;
    struct xdg_activation_v1 *activation;
    struct zxdg_exporter_v2 *exporter;
    struct zxdg_exported_v2 *exported;
    char                  foreign[128]; // the window's name for other programs, guarded by mu
    uint32_t              press_serial;
    double                axis_x, axis_y; // of the current pointer frame
    double                notch_x, notch_y;
    bool                  axis_stopped;
    uint32_t              ptr_serial;
    bool                  ptr_inside;
    struct wl_output     *wl_out[MAX_OUTPUTS];
    int32_t               out_x[MAX_OUTPUTS];
    int32_t               out_y[MAX_OUTPUTS];
    int32_t               out_w_px[MAX_OUTPUTS];
    int32_t               out_h_px[MAX_OUTPUTS];
    int32_t               out_scale[MAX_OUTPUTS];
    int32_t               out_transform[MAX_OUTPUTS];
    uint32_t              out_name[MAX_OUTPUTS];
    bool                  out_shows[MAX_OUTPUTS]; // the window is on this output
    uint32_t              out_n;
    uint32_t              active_out;
    bool                  has_active_out;
    struct wl_surface    *wl_surf;
    struct xdg_surface   *xdg_surf;
    struct xdg_toplevel  *xdg_top;
    struct zwp_text_input_manager_v3 *ti_mgr;
    struct zwp_text_input_v3         *ti;
    UiImeCursor                       ti_cursor; // asked for by the app, told again when the focus comes back
    bool                              ti_inside;
    bool                              ti_pending_preedit;
    bool                              ti_pending_commit;
    char                              ti_preedit_pend[UI_IME_BUF_CAP];
    uint32_t                          ti_preedit_pend_len;
    int32_t                           ti_preedit_pend_begin;
    int32_t                           ti_preedit_pend_end;
    char                              ti_commit_pend[UI_IME_BUF_CAP];
    uint32_t                          ti_commit_pend_len;
    struct wl_callback   *frame_cb;
    bool                  frame_skipped;
    bool                  configured;
    int32_t               pending_w, pending_h;
    bool                  pending_full, pending_max, pending_active;
    uint32_t              pending_tiled;
    bool                  acked_full; // the last acked configure was fullscreen
    double                ptr_x, ptr_y;
    bool                  axis_fine;

    // Keyboard: xkbcommon state, and key repeat on Wayland (X11 repeats on its own).
    struct xkb_context   *xkb_ctx;
    struct xkb_keymap    *xkb_map;
    struct xkb_state     *xkb_st;
    struct xkb_compose_state *compose; // NULL without a Compose table: keys then type as they are
    bool                  compose_held; // the last key went into a sequence, so its repeats type nothing
    int32_t               rep_rate;
    int32_t               rep_delay_ms;
    bool                  rep_active;
    uint32_t              rep_key;
    uint64_t              rep_next_ns;

    // X11
    xcb_colormap_t    x11_argb_colormap;
    xcb_connection_t *xcb;
    xcb_window_t      xwin;
    xcb_window_t      xroot;
    bool              x11_positioned;
    uint16_t          xscr_w, xscr_h;
    xcb_atom_t        wm_protocols, wm_delete, net_state, net_full, net_above, net_workarea;
    xcb_atom_t        net_max_v, net_max_h, net_hidden, net_attention, net_active;
    uint32_t          x11_last_rel_time;
    xcb_generic_event_t *x11_next; // read ahead
    uint8_t           x11_last_rel_detail;
    bool              x11_has_rel;
    // Latched by X11 expose/map and Wayland frame_done on skipped frames; drained as EV_RESIZE
    // with the current dimensions.
    bool              repaint_pending;
    // Zero until a full poll leaves the repaint behind, then one more than the inbox events ahead of it.
    uint32_t          repaint_turn; // guarded by mu
    bool              x11_has_xkb;
    bool              x11_mods_valid;
    bool              x11_mods_dirty;
    bool              x11_lock_map_empty;
    bool              x11_xkb_shifted_caps_only;
    uint8_t           x11_xkb_ev;
    uint8_t           x11_xkb_core_dev;
    xcb_atom_t        xkb_rules_names;
    xcb_keysym_t     *x11_syms;
    uint8_t           x11_min_kc;
    uint8_t           x11_max_kc;
    uint8_t           x11_syms_per_kc;
    uint8_t           x11_mod_num_lock;
    uint8_t           x11_mod_mode_switch;
    uint8_t           x11_mod_level3;
    uint8_t           x11_mod_level5;
    uint8_t           x11_mod_preserve;
    uint8_t           x11_lock_mode;
    uint8_t           x11_xkb_mod_num;
    uint8_t           x11_xkb_mod_level3;
    uint8_t           x11_xkb_mod_level5;
    uint64_t          x11_mod_kc_bits[4];
    char             *x11_xkb_names;
    uint16_t          x11_xkb_names_len;
    xcb_font_t        x11_cursor_font;
    bool              x11_cursor_font_failed;
    xcb_cursor_t      x11_cursors[8];

    pthread_mutex_t mu;
    bool            mu_init;
    int             wake_fds[2];
    bool            fd_waiting; // guarded by g_fd_mu
    bool            fd_first;
    uint32_t        fd_next;
    UiShellCore     core;
    HostEvent inbox[INBOX_CAP];
    uint32_t  head, tail;
    bool      quit_pending;
    uint32_t  quit_pending_mods;
    uint64_t  quit_pending_ns;
    LinuxPosts posts;
#if UI_LINUX_HAS_ATSPI && UI_LINUX_A11Y_ENABLED
    UiLinuxA11y *a11y;
#endif
    char         ime_preedit[UI_IME_BUF_CAP];
    uint32_t     ime_preedit_len;
    UiImeCommitQueue ime_commits;

    bool      theme_light;

    // Reusable per-shell scratch buffers for lowering IconRun entries into TextRuns.
    TextRun  *icon_runs;
    size_t    icon_runs_cap;
    uint8_t  *icon_text;
    size_t    icon_text_cap;
    ClipRect *icon_clips;
    size_t    icon_clips_cap;

    // Headless telemetry: frames by kind, and GPU submit samples (microseconds).
    uint32_t  paint_n, relayout_n, rebuild_n;
    uint64_t  gpu_us[BENCH_MAX];
    uint32_t  gpu_n;
    uint32_t  last_quads, last_runs, last_strokes, last_images;
} LinuxShell;

static inline void ui_linux_scrub(uint8_t *buf, size_t len) {
    if (!buf || len == 0u) return;
    volatile uint8_t *p = (volatile uint8_t *)buf;
    for (size_t i = 0u; i < len; i++) p[i] = 0u;
}

// Edges of a window, in the values xdg_toplevel has for them; two make a corner.
#define UI_EDGE_TOP    1u
#define UI_EDGE_BOTTOM 2u
#define UI_EDGE_LEFT   4u
#define UI_EDGE_RIGHT  8u
// Pointer shapes for edges and corners, after the ones the app may ask for.
#define UI_CURSOR_NWSE (UI_CURSOR_RESIZE_NS + 1u)
#define UI_CURSOR_NESW (UI_CURSOR_RESIZE_NS + 2u)
#define UI_CURSOR_COUNT (UI_CURSOR_NESW + 1u)

// Core dispatcher helpers (shell_linux.c).
UI_LINUX_INTERNAL uint64_t mono_ns(void);
UI_LINUX_INTERNAL bool     ui_linux_push_locked(LinuxShell *s, HostEvent ev);
UI_LINUX_INTERNAL void     ui_linux_push(LinuxShell *s, HostEvent ev);
UI_LINUX_INTERNAL void     ui_linux_request_repaint(LinuxShell *s);
UI_LINUX_INTERNAL int      ui_linux_poll_fds(LinuxShell *s, uint64_t host, struct pollfd *display, int timeout);
UI_LINUX_INTERNAL void     drain_wake(LinuxShell *s);
UI_LINUX_INTERNAL void     set_focus(LinuxShell *s, bool on);
UI_LINUX_INTERNAL int32_t  clamp_fp16(double v);
UI_LINUX_INTERNAL void     push_point(LinuxShell *s, uint32_t kind, uint32_t mods, double x_pt, double y_pt);
UI_LINUX_INTERNAL float    ui_scale_of(const LinuxShell *s);
UI_LINUX_INTERNAL float    effective_scale(const LinuxShell *s);
UI_LINUX_INTERNAL void     resize_gpu_for_shell(LinuxShell *s);
UI_LINUX_INTERNAL void     take_surface_size(LinuxShell *s, uint32_t w, uint32_t h);
UI_LINUX_INTERNAL void     surface_from_points(LinuxShell *s);
UI_LINUX_INTERNAL void     shell_die(LinuxShell *s);
UI_LINUX_INTERNAL uint32_t xkb_mods(struct xkb_state *st);
UI_LINUX_INTERNAL void     compose_reset(LinuxShell *s);
UI_LINUX_INTERNAL void     key_down(LinuxShell *s, uint32_t key);
UI_LINUX_INTERNAL void     key_down_sym_repeat(LinuxShell *s, uint32_t key, xkb_keysym_t sym, uint32_t text_ch, bool is_repeat);
UI_LINUX_INTERNAL void     key_up(LinuxShell *s, uint32_t key, xkb_keysym_t sym);
UI_LINUX_INTERNAL void     key_down_repeat(LinuxShell *s, uint32_t key, bool is_repeat);
UI_LINUX_INTERNAL void     ui_linux_ime_queue_commit_locked(LinuxShell *s, const uint8_t *bytes, uint32_t len, bool composed, uint64_t ts);

// Wayland backend (wayland_linux.c).
UI_LINUX_INTERNAL void     sync_wayland_min_size(LinuxShell *s);
UI_LINUX_INTERNAL void     teardown_wayland(LinuxShell *s);
UI_LINUX_INTERNAL bool     open_wayland(LinuxShell *s);
UI_LINUX_INTERNAL bool     wayland_attach_renderer(LinuxShell *s);
UI_LINUX_INTERNAL bool     wayland_show_picture(LinuxShell *s, const UiPicture *p);
// Set while a window opens for the first picture: it has no renderer then.
extern const UiPicture    *g_opening_picture;
UI_LINUX_INTERNAL bool     wayland_wait(LinuxShell *s, uint64_t host, int timeout);
UI_LINUX_INTERNAL void     wayland_dispatch_pending(LinuxShell *s);
UI_LINUX_INTERNAL void     wayland_request_frame(LinuxShell *s);
UI_LINUX_INTERNAL void     wayland_drop_frame(LinuxShell *s);
UI_LINUX_INTERNAL bool     wayland_frame_ready(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t wayland_set_visible(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t wayland_toggle_fullscreen(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t wayland_set_fullscreen(LinuxShell *s, bool full);
UI_LINUX_INTERNAL uint64_t wayland_window_op(LinuxShell *s, uint64_t op);
UI_LINUX_INTERNAL void     wayland_begin_move(LinuxShell *s);
UI_LINUX_INTERNAL void     wayland_begin_resize(LinuxShell *s, uint32_t edges);
UI_LINUX_INTERNAL void     wayland_window_menu(LinuxShell *s);
UI_LINUX_INTERNAL void     wayland_apply_size(LinuxShell *s);
UI_LINUX_INTERNAL void     wayland_set_title(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t wayland_set_cursor(LinuxShell *s, uint32_t kind);
UI_LINUX_INTERNAL bool     wayland_place_layer(LinuxShell *s, int32_t x, int32_t y);
UI_LINUX_INTERNAL void     wayland_set_keyboard(LinuxShell *s);
UI_LINUX_INTERNAL bool     wayland_layer_origin(LinuxShell *s, float *xy);
UI_LINUX_INTERNAL uint64_t fill_wayland_display(const LinuxShell *s, UiDisplayMetrics *out);
UI_LINUX_INTERNAL uint64_t wayland_sync_ime_cursor(LinuxShell *s, UiImeCursor next);

// X11/XCB backend (x11_linux.c).
UI_LINUX_INTERNAL void     configure_x11_window_size(LinuxShell *s);
UI_LINUX_INTERNAL bool     x11_panel_origin(LinuxShell *s, float *xy);
UI_LINUX_INTERNAL bool     x11_set_panel_origin(LinuxShell *s, float x, float y);
UI_LINUX_INTERNAL void     sync_x11_min_size(LinuxShell *s);
UI_LINUX_INTERNAL bool     open_x11(LinuxShell *s);
UI_LINUX_INTERNAL void     teardown_x11(LinuxShell *s);
UI_LINUX_INTERNAL void     pump_x11(LinuxShell *s);
UI_LINUX_INTERNAL void     x11_wait(LinuxShell *s, uint64_t host, int timeout);
UI_LINUX_INTERNAL void     x11_set_visible(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t x11_set_window_level(LinuxShell *s, uint64_t level);
UI_LINUX_INTERNAL uint64_t x11_toggle_fullscreen(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t x11_window_op(LinuxShell *s, uint64_t op);
UI_LINUX_INTERNAL void     x11_begin_move_resize(LinuxShell *s, uint32_t edges);
UI_LINUX_INTERNAL void     x11_set_keyboard(LinuxShell *s);
UI_LINUX_INTERNAL void     x11_set_icon(LinuxShell *s, const uint8_t *bgra, uint32_t size);
UI_LINUX_INTERNAL void     x11_read_state(LinuxShell *s, bool *minimized);
UI_LINUX_INTERNAL void     x11_set_title(LinuxShell *s);
UI_LINUX_INTERNAL uint64_t x11_set_cursor(LinuxShell *s, uint32_t kind);
UI_LINUX_INTERNAL uint64_t fill_x11_display(LinuxShell *s, bool at_pointer, UiDisplayMetrics *out);

