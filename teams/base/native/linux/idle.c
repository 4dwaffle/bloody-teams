// How long ago the user touched the keyboard or the mouse. A Wayland compositor tells when a second without input has passed and when
// the input goes on (ext-idle-notify-v1), on a connection and a thread of their own. GNOME, which has no such protocol, and KDE on X11
// are asked over D-Bus.
#include <dbus/dbus.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#include "protocols/ext-idle-notify-v1-client-protocol.h"
#include "protocols/ext-idle-notify-v1-protocol.c"

#define QUIET_MS 1000

static atomic_bool g_told;           // the compositor tells
static atomic_llong g_quiet_since;   // 0 while there is input

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void on_idled(void *data, struct ext_idle_notification_v1 *notification) {
    (void)data, (void)notification;
    atomic_store(&g_quiet_since, now_ms() - QUIET_MS);
}

static void on_resumed(void *data, struct ext_idle_notification_v1 *notification) {
    (void)data, (void)notification;
    atomic_store(&g_quiet_since, 0);
}

static const struct ext_idle_notification_v1_listener g_listener = {.idled = on_idled, .resumed = on_resumed};

typedef struct {
    struct wl_seat *seat;
    struct ext_idle_notifier_v1 *notifier;
    uint32_t version;
} Globals;

static void on_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    Globals *g = data;
    if (!g->seat && strcmp(interface, wl_seat_interface.name) == 0) g->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
    if (!g->notifier && strcmp(interface, ext_idle_notifier_v1_interface.name) == 0) {
        g->version = version < 2 ? version : 2;
        g->notifier = wl_registry_bind(registry, name, &ext_idle_notifier_v1_interface, g->version);
    }
}

static void on_global_remove(void *data, struct wl_registry *registry, uint32_t name) { (void)data, (void)registry, (void)name; }

static const struct wl_registry_listener g_registry_listener = {.global = on_global, .global_remove = on_global_remove};

static void *listen(void *with) {
    struct wl_display *display = with;
    while (wl_display_dispatch(display) >= 0) {}
    atomic_store(&g_told, false);
    wl_display_disconnect(display);
    return NULL;
}

static void start(void) {
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) return;
    Globals g = {0};
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &g_registry_listener, &g);
    pthread_t thread;
    if (wl_display_roundtrip(display) >= 0 && g.seat && g.notifier) {
        // The first kind waits as long as a video plays, which says nothing about the user.
        struct ext_idle_notification_v1 *notification = g.version >= 2 ? ext_idle_notifier_v1_get_input_idle_notification(g.notifier, QUIET_MS, g.seat)
                                                                       : ext_idle_notifier_v1_get_idle_notification(g.notifier, QUIET_MS, g.seat);
        ext_idle_notification_v1_add_listener(notification, &g_listener, NULL);
        if (wl_display_roundtrip(display) >= 0) {
            atomic_store(&g_told, true);
            if (pthread_create(&thread, NULL, listen, display) == 0) {
                pthread_detach(thread);
                return;
            }
            atomic_store(&g_told, false);
        }
    }
    wl_display_disconnect(display);
}

// Milliseconds, -1 when nobody of that name answers.
static int64_t ask(const char *service, const char *path, const char *interface, const char *method) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static DBusConnection *bus;
    int64_t answer = -1;
    pthread_mutex_lock(&lock);
    if (!bus) {
        bus = dbus_bus_get_private(DBUS_BUS_SESSION, NULL);
        if (bus) dbus_connection_set_exit_on_disconnect(bus, FALSE);
    }
    DBusMessage *call = bus ? dbus_message_new_method_call(service, path, interface, method) : NULL;
    if (call) {
        dbus_message_set_auto_start(call, FALSE);
        DBusMessage *reply = dbus_connection_send_with_reply_and_block(bus, call, 500, NULL);
        DBusMessageIter at;
        if (reply && dbus_message_iter_init(reply, &at)) {
            dbus_uint64_t large = 0;
            dbus_uint32_t small = 0;
            int type = dbus_message_iter_get_arg_type(&at);
            if (type == DBUS_TYPE_UINT64) dbus_message_iter_get_basic(&at, &large);
            if (type == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&at, &small);
            if (type == DBUS_TYPE_UINT64 || type == DBUS_TYPE_UINT32) answer = (int64_t)(large + small);
        }
        if (reply) dbus_message_unref(reply);
        dbus_message_unref(call);
    }
    pthread_mutex_unlock(&lock);
    return answer;
}

// Milliseconds since the last input of the session, -1 when unknown.
int64_t rt_base_idle_ms(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start);
    if (atomic_load(&g_told)) {
        int64_t since = atomic_load(&g_quiet_since);
        return since ? now_ms() - since : 0;
    }
    int64_t ms = ask("org.gnome.Mutter.IdleMonitor", "/org/gnome/Mutter/IdleMonitor/Core", "org.gnome.Mutter.IdleMonitor", "GetIdletime");
    return ms >= 0 ? ms : ask("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "GetSessionIdleTime");
}
