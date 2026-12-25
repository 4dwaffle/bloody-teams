// Keeps the computer and its display awake during a call. Desktops listen on the session bus for this; without one that
// does, logind is asked, which the smaller compositors heed.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The part of libdbus used here, as its headers declare it: they are split over folders that differ from one
// distribution to the next. This interface has not changed since version 1.0.
typedef struct DBusConnection DBusConnection;
typedef struct DBusMessage DBusMessage;
typedef enum { DBUS_BUS_SESSION, DBUS_BUS_SYSTEM } DBusBusType;
#define DBUS_TYPE_INVALID 0
#define DBUS_TYPE_STRING 's'
#define DBUS_TYPE_UINT32 'u'
#define DBUS_TYPE_UNIX_FD 'h'
uint32_t dbus_threads_init_default(void);
uint32_t dbus_validate_utf8(const char *text, void *error);
DBusConnection *dbus_bus_get_private(DBusBusType type, void *error);
void dbus_connection_set_exit_on_disconnect(DBusConnection *bus, uint32_t on);
void dbus_connection_close(DBusConnection *bus);
void dbus_connection_unref(DBusConnection *bus);
DBusMessage *dbus_connection_send_with_reply_and_block(DBusConnection *bus, DBusMessage *call, int timeout_ms, void *error);
DBusMessage *dbus_message_new_method_call(const char *name, const char *path, const char *interface, const char *method);
uint32_t dbus_message_append_args(DBusMessage *message, int first, ...);
uint32_t dbus_message_get_args(DBusMessage *message, void *error, int first, ...);
void dbus_message_unref(DBusMessage *message);

#define ANSWER_MS 2000
#define PROGRAM "Bloody Teams"

// Both kinds of request end with what they hold: the connection or the file.
typedef struct {
    DBusConnection *bus;
    int file;
} request;

static DBusConnection *connect_to(DBusBusType type) {
    DBusConnection *bus = dbus_bus_get_private(type, NULL);
    if (bus) dbus_connection_set_exit_on_disconnect(bus, 0);
    return bus;
}
static void disconnect(DBusConnection *bus) {
    dbus_connection_close(bus);
    dbus_connection_unref(bus);
}

// Sends `call` and gives its first argument.
static int ask(DBusConnection *bus, DBusMessage *call, int type, void *out) {
    DBusMessage *answer = dbus_connection_send_with_reply_and_block(bus, call, ANSWER_MS, NULL);
    dbus_message_unref(call);
    if (!answer) return 0;
    const int got = (int)dbus_message_get_args(answer, NULL, type, out, DBUS_TYPE_INVALID);
    dbus_message_unref(answer);
    return got;
}

static int ask_desktop(const char *reason, request *r) {
    DBusConnection *bus = connect_to(DBUS_BUS_SESSION);
    if (!bus) return 0;
    const char *program = PROGRAM;
    uint32_t cookie;
    DBusMessage *call = dbus_message_new_method_call("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "Inhibit");
    if (call && dbus_message_append_args(call, DBUS_TYPE_STRING, &program, DBUS_TYPE_STRING, &reason, DBUS_TYPE_INVALID) && ask(bus, call, DBUS_TYPE_UINT32, &cookie)) {
        r->bus = bus;
        return 1;
    }
    disconnect(bus);
    return 0;
}

static int ask_logind(const char *reason, request *r) {
    DBusConnection *bus = connect_to(DBUS_BUS_SYSTEM);
    if (!bus) return 0;
    const char *what = "idle:sleep", *program = PROGRAM, *mode = "block";
    DBusMessage *call = dbus_message_new_method_call("org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Inhibit");
    const int held = call && dbus_message_append_args(call, DBUS_TYPE_STRING, &what, DBUS_TYPE_STRING, &program, DBUS_TYPE_STRING, &reason, DBUS_TYPE_STRING, &mode, DBUS_TYPE_INVALID) &&
                     ask(bus, call, DBUS_TYPE_UNIX_FD, &r->file);
    disconnect(bus);
    return held;
}

// 0 when nobody takes the request.
uint64_t rt_media_awake_acquire(const uint8_t *reason, uint64_t reason_len) {
    char text[128];
    const size_t n = reason_len < sizeof text - 1 ? (size_t)reason_len : sizeof text - 1;
    memcpy(text, reason, n);
    text[n] = 0;
    request *r = calloc(1, sizeof *r);
    if (!r) return 0;
    r->file = -1;
    dbus_threads_init_default();
    // libdbus ends the program for a string that is no UTF-8.
    if (dbus_validate_utf8(text, NULL) && (ask_desktop(text, r) || ask_logind(text, r))) return (uint64_t)(uintptr_t)r;
    free(r);
    return 0;
}
void rt_media_awake_release(uint64_t handle) {
    request *r = (request *)(uintptr_t)handle;
    if (!r) return;
    if (r->bus) disconnect(r->bus);
    if (r->file >= 0) close(r->file);
    free(r);
}

int32_t rt_media_shareable_window(uint64_t id) {
    (void)id;
    return 1;
}
// Wayland shows the screen to nobody without its dialog. The rule is the one libwebrtc chooses its capturer by.
int32_t rt_media_screen_picks(void) {
    const char *session = getenv("XDG_SESSION_TYPE"), *display = getenv("WAYLAND_DISPLAY");
    return session && !strncmp(session, "wayland", 7) && display && display[0];
}
// Nothing waits for a thread here.
void rt_media_screen_turn(void) {}
