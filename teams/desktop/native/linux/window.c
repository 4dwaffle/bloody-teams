// Window placement, taskbar and system state. A window is named by the number `ui` has for it, and the calls go to
// `ui`, which owns the connection to the compositor. What Wayland forbids answers like a window that is gone.
//
// `teams.desktop` counts in pixels, the desktops here in points: a place is the point times the scale of the screen.
#include "rt.h"
#include <math.h>

#define STATE_MINIMIZED 2u
#define OP_ACTIVATE 3u
#define OP_FLASH 4u
#define OP_STOP_FLASH 5u

static uint64_t host_of(int64_t handle) { return (uint64_t)handle; }

static bool screen_of(uint64_t host, int32_t out[5]) {
    if (host == 0 && blood_linux_front_window != NULL) host = blood_linux_front_window();
    return host != 0 && blood_linux_window_screen != NULL && blood_linux_window_screen(host, out) == 1 && out[4] > 0;
}

static int32_t to_px(int32_t points, int32_t milli) { return (int32_t)lround((double)points * milli / 1000.0); }
static int32_t to_pt(int32_t pixels, int32_t milli) { return (int32_t)lround((double)pixels * 1000.0 / milli); }

// Left, top, right, bottom and the dpi.
static int32_t area(uint64_t host, int32_t *out, size_t len) {
    int32_t screen[5];
    if (len < 5 || !screen_of(host, screen)) return 0;
    out[0] = to_px(screen[0], screen[4]);
    out[1] = to_px(screen[1], screen[4]);
    out[2] = to_px(screen[0] + screen[2], screen[4]);
    out[3] = to_px(screen[1] + screen[3], screen[4]);
    out[4] = (int32_t)lround(96.0 * screen[4] / 1000.0);
    return 1;
}

// `ui` opens a panel without a frame and without the keyboard already.
void rt_desktop_window_prepare_toast(int64_t handle) { (void)handle; }

void rt_desktop_window_set_activatable(int64_t handle, int32_t activatable) {
    if (blood_linux_window_keyboard != NULL) blood_linux_window_keyboard(host_of(handle), activatable != 0 ? 1 : 0);
}

int32_t rt_desktop_window_work_area(int64_t handle, int32_t *out, size_t len) { return area(host_of(handle), out, len); }

// A program knows the screen of its own windows only.
int32_t rt_desktop_work_area_at(int32_t x, int32_t y, int32_t *out, size_t len) {
    (void)x;
    (void)y;
    return area(0, out, len);
}

int32_t rt_desktop_work_area_around(int32_t left, int32_t top, int32_t right, int32_t bottom, int32_t *out, size_t len) {
    (void)left;
    (void)top;
    (void)right;
    (void)bottom;
    return area(0, out, len);
}

// Panels lie above all others already, so `topmost` changes nothing.
void rt_desktop_window_place(int64_t handle, int32_t x, int32_t y, int32_t width, int32_t height, int32_t topmost) {
    (void)topmost;
    int32_t screen[5];
    if (blood_linux_window_place == NULL || !screen_of(host_of(handle), screen)) return;
    blood_linux_window_place(host_of(handle), to_pt(x, screen[4]), to_pt(y, screen[4]), to_pt(width, screen[4]), to_pt(height, screen[4]));
}

int32_t rt_desktop_window_is_topmost(int64_t handle) {
    (void)handle;
    return 0;
}

// No program sees the order of the windows of others.
int64_t rt_desktop_window_above(int64_t handle) {
    (void)handle;
    return 0;
}

void rt_desktop_window_insert_after(int64_t handle, int64_t after) {
    (void)handle;
    (void)after;
}

void rt_desktop_window_show_inactive(int64_t handle) {
    if (blood_linux_window_show != NULL) blood_linux_window_show(host_of(handle), 1);
}

void rt_desktop_window_hide(int64_t handle) {
    if (blood_linux_window_show != NULL) blood_linux_window_show(host_of(handle), 0);
}

void rt_desktop_window_restore_and_raise(int64_t handle) {
    if (blood_ui_window_op != NULL) blood_ui_window_op(host_of(handle), OP_ACTIVATE);
}

// Which windows a recording shows is the choice of the desktop's own dialog.
void rt_desktop_window_exclude_from_capture(int64_t handle) { (void)handle; }

// `ui` opens such a window without an input region already.
void rt_desktop_window_click_through(int64_t handle) { (void)handle; }

int32_t rt_desktop_window_pointer_over(int64_t handle) {
    return blood_linux_window_pointer_over != NULL && blood_linux_window_pointer_over(host_of(handle)) == 1 ? 1 : 0;
}

// The visible windows of this process, one per line: `handle TAB top TAB title`.
int64_t rt_desktop_own_windows(uint8_t *buf, size_t cap) {
    return blood_linux_own_windows != NULL ? (int64_t)blood_linux_own_windows((char *)buf, cap) : 0;
}

int32_t rt_desktop_window_minimized(int64_t handle) {
    return blood_ui_window_state != NULL && (blood_ui_window_state(host_of(handle)) & STATE_MINIMIZED) != 0 ? 1 : 0;
}

int32_t rt_desktop_window_rect(int64_t handle, int32_t *out, size_t len) {
    int32_t rect[4], screen[5];
    if (len < 4 || blood_linux_window_rect == NULL || blood_linux_window_rect(host_of(handle), rect) != 1 || !screen_of(host_of(handle), screen)) return 0;
    out[0] = to_px(rect[0], screen[4]);
    out[1] = to_px(rect[1], screen[4]);
    out[2] = to_px(rect[0] + rect[2], screen[4]);
    out[3] = to_px(rect[1] + rect[3], screen[4]);
    return 1;
}

// What is shared belongs to the desktop, which tells nobody where it is: there is no frame around it.
int32_t rt_desktop_window_visible_frame(int64_t handle, int32_t *out, size_t len) {
    (void)handle;
    (void)out;
    (void)len;
    return 0;
}

int32_t rt_desktop_screen_frame(uint32_t index, int32_t *out, size_t len) {
    (void)index;
    (void)out;
    (void)len;
    return 0;
}

void rt_desktop_window_flash(int64_t handle, int32_t on) {
    if (blood_ui_window_op != NULL) blood_ui_window_op(host_of(handle), on ? OP_FLASH : OP_STOP_FLASH);
}

uint32_t rt_desktop_window_dpi(int64_t handle) {
    int32_t screen[5];
    return screen_of(host_of(handle), screen) ? (uint32_t)lround(96.0 * screen[4] / 1000.0) : 96;
}

uint32_t rt_desktop_window_small_icon_size(int64_t handle) {
    uint32_t size = (rt_desktop_window_dpi(handle) * 16 + 48) / 96;
    return size < 16 ? 16 : size;
}

// The number on the icon in the dock. The docks that show one draw it themselves, from the signal Unity began with. So
// there is no picture, and `size` is the number, 0 for none.
int32_t rt_desktop_window_set_overlay(int64_t handle, const uint8_t *bgra, size_t len, uint32_t size, const uint8_t *description, size_t description_len) {
    (void)handle;
    (void)bgra;
    (void)description;
    (void)description_len;
    GDBusConnection *bus = len == 0 ? rt_bus() : NULL;
    if (bus == NULL) return 0;
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    char *name = g_path_get_basename(exe != NULL ? exe : "bloody-teams");
    char *uri = g_strdup_printf("application://%s.desktop", name);
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&props, "{sv}", "count", g_variant_new_int64(size));
    g_variant_builder_add(&props, "{sv}", "count-visible", g_variant_new_boolean(size > 0));
    gboolean sent = g_dbus_connection_emit_signal(bus, NULL, "/com/canonical/unity/launcherentry/1", "com.canonical.Unity.LauncherEntry", "Update",
                                                  g_variant_new("(sa{sv})", uri, &props), NULL);
    g_free(uri);
    g_free(name);
    g_free(exe);
    return sent ? 1 : 0;
}

int32_t rt_desktop_window_set_icon(int64_t handle, const uint8_t *bgra, size_t len, uint32_t size, int32_t big) {
    if (size == 0 || len != (size_t)size * size * 4 || !big || blood_linux_window_icon == NULL) return 0;
    return blood_linux_window_icon(host_of(handle), bgra, size) == 1 ? 1 : 0;
}

// ---- Settings of the desktop ----

// A setting that is asked for often is read again after two seconds.
typedef struct {
    pthread_mutex_t lock;
    gint64 until;
    int32_t value;
} cached_t;

static int32_t cached(cached_t *slot, int32_t (*read)(void)) {
    pthread_mutex_lock(&slot->lock);
    gint64 now = g_get_monotonic_time();
    if (now >= slot->until) {
        slot->value = read();
        slot->until = now + 2 * G_USEC_PER_SEC;
    }
    int32_t value = slot->value;
    pthread_mutex_unlock(&slot->lock);
    return value;
}

// The boolean a call answers, under however many variants; `fallback` without an answer.
static bool ask(const char *name, const char *path, const char *interface, const char *method, const char *group, const char *key, bool fallback) {
    GDBusConnection *bus = rt_bus();
    if (bus == NULL) return fallback;
    GVariant *answer = g_dbus_connection_call_sync(bus, name, path, interface, method, g_variant_new("(ss)", group, key), G_VARIANT_TYPE("(v)"),
                                                   G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    while (answer != NULL && !g_variant_is_of_type(answer, G_VARIANT_TYPE_BOOLEAN)) {
        GVariant *inner = g_variant_is_container(answer) && g_variant_n_children(answer) > 0 ? g_variant_get_child_value(answer, 0) : NULL;
        g_variant_unref(answer);
        answer = inner;
    }
    if (answer == NULL) return fallback;
    bool value = g_variant_get_boolean(answer);
    g_variant_unref(answer);
    return value;
}

// GNOME's settings, which the desktop portal passes on on every desktop.
static bool desktop_setting(const char *group, const char *key, bool fallback) {
    return ask("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings", "Read", group, key, fallback);
}

// Whether notifications are held back: KDE says so on the notification service, GNOME in its settings.
static int32_t read_quiet(void) {
    return ask("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.DBus.Properties", "Get",
               "org.freedesktop.Notifications", "Inhibited", false) || !desktop_setting("org.gnome.desktop.notifications", "show-banners", true)
        ? 1 : 0;
}

int32_t rt_desktop_system_quiet(void) {
    static cached_t slot = { .lock = PTHREAD_MUTEX_INITIALIZER };
    return cached(&slot, read_quiet);
}

static int32_t read_animations(void) { return desktop_setting("org.gnome.desktop.interface", "enable-animations", true) ? 1 : 0; }

// Nothing here waits for the main thread: the web views have one of their own.
int32_t rt_desktop_main_turn(uint32_t ms) {
    (void)ms;
    return 0;
}

int32_t rt_desktop_animations_enabled(void) {
    static cached_t slot = { .lock = PTHREAD_MUTEX_INITIALIZER };
    return cached(&slot, read_animations);
}
