// The clipboard, the watch on theme folders and the look of the system, on Linux. Kinds of the clipboard: 1 UTF-8 text, 2 HTML,
// 3 file paths split by newlines, 4 a picture as PNG.
#include <dbus/dbus.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>

// ---- Clipboard ----
// On Wayland only the connection of the window may touch it, so the host of the window does the work.

typedef struct {
    const char *mime;
    const uint8_t *data;
    uint64_t len;
} ClipItem;
uint64_t blood_linux_clip_set(const ClipItem *items, uint32_t n);
uint64_t blood_linux_clip_get(const char *mime, uint8_t *out, uint64_t cap);

static int hex(uint8_t c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

// The paths in a list of `file:` addresses, split by newlines. Works in place and gives the new length.
static size_t paths_of(uint8_t *text, size_t len) {
    size_t out = 0;
    for (size_t at = 0; at < len;) {
        size_t end = at;
        while (end < len && text[end] != '\r' && text[end] != '\n') end++;
        size_t from = at + 7;
        if (end > from && memcmp(text + at, "file://", 7) == 0) {
            while (from < end && text[from] != '/') from++;  // the name of the computer
            if (out) text[out++] = '\n';
            while (from < end) {
                int high = from + 2 < end && text[from] == '%' ? hex(text[from + 1]) : -1, low = high >= 0 ? hex(text[from + 2]) : -1;
                if (low >= 0) from += 2;
                text[out++] = low >= 0 ? (uint8_t)(high << 4 | low) : text[from];
                from++;
            }
        }
        at = end + 1;
    }
    return out;
}

static uint64_t first_of(const char *const *names, uint8_t *out, uint64_t cap) {
    for (; *names; names++) {
        uint64_t len = blood_linux_clip_get(*names, out, cap);
        if (len) return len;
    }
    return 0;
}

// The length of `kind` on the clipboard, 0 when it is not there; copied when it fits `cap`.
uint64_t rt_ui_kit_clip_get(uint64_t kind, uint8_t *out, uint64_t cap) {
    static const char *const text[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", NULL};
    if (kind == 1) return first_of(text, out, cap);
    if (kind == 2) return blood_linux_clip_get("text/html", out, cap);
    if (kind == 4) return blood_linux_clip_get("image/png", out, cap);
    if (kind != 3) return 0;
    uint64_t len = blood_linux_clip_get("text/uri-list", NULL, 0);
    uint8_t *list = len ? malloc(len) : NULL;
    if (!list || blood_linux_clip_get("text/uri-list", list, len) != len) {
        free(list);
        return 0;
    }
    len = paths_of(list, len);
    if (len <= cap) memcpy(out, list, len);
    free(list);
    return len;
}

// The paths as `file:` addresses, one per line, behind `head`. The caller frees it.
static uint8_t *addresses_of(const char *head, const char *line_end, const uint8_t *paths, uint64_t len, uint64_t *out_len) {
    uint8_t *out = malloc(strlen(head) + (len + 1) * 10);
    if (!out) return NULL;
    size_t at = strlen(head);
    memcpy(out, head, at);
    for (uint64_t i = 0; i < len;) {
        uint64_t end = i;
        while (end < len && paths[end] != '\n') end++;
        if (end > i) {
            memcpy(out + at, "file://", 7);
            at += 7;
            for (; i < end; i++) {
                uint8_t c = paths[i];
                bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("/-_.~", c);
                if (plain && c) {
                    out[at++] = c;
                } else {
                    out[at++] = '%';
                    out[at++] = (uint8_t) "0123456789ABCDEF"[c >> 4];
                    out[at++] = (uint8_t) "0123456789ABCDEF"[c & 15];
                }
            }
            memcpy(out + at, line_end, strlen(line_end));
            at += strlen(line_end);
        }
        i = end + 1;
    }
    *out_len = at;
    return out;
}

// Replaces the clipboard with what is not empty: text, HTML, files and a PNG.
uint64_t rt_ui_kit_clip_set(const uint8_t *text, uint64_t text_len, const uint8_t *html, uint64_t html_len, const uint8_t *files, uint64_t files_len,
                            const uint8_t *png, uint64_t png_len) {
    ClipItem items[8];
    uint32_t n = 0;
    uint8_t *list = NULL, *copied = NULL;
    if (text_len) {
        items[n++] = (ClipItem){"text/plain;charset=utf-8", text, text_len};
        items[n++] = (ClipItem){"UTF8_STRING", text, text_len};
        items[n++] = (ClipItem){"text/plain", text, text_len};
    }
    if (html_len) items[n++] = (ClipItem){"text/html", html, html_len};
    if (files_len) {
        uint64_t len = 0;
        if ((list = addresses_of("", "\r\n", files, files_len, &len))) items[n++] = (ClipItem){"text/uri-list", list, len};
        // What the file managers of GNOME and its relatives look at.
        if ((copied = addresses_of("copy\n", "\n", files, files_len, &len))) items[n++] = (ClipItem){"x-special/gnome-copied-files", copied, len ? len - 1 : 0};
    }
    if (png_len) items[n++] = (ClipItem){"image/png", png, png_len};
    uint64_t done = blood_linux_clip_set(items, n);
    free(list);
    free(copied);
    return done;
}

// ---- Watch ----
// Says when something in a set of folders changed. Folders are watched, not files, because editors and desktops
// replace a file (or the folder holding it) instead of writing into it.

typedef struct {
    int changes, stop;
} Watch;

// `dirs` are paths split by newlines. One that cannot be watched is left out.
uint64_t rt_ui_kit_watch_open(const uint8_t *dirs, uint64_t len) {
    Watch *w = malloc(sizeof *w);
    if (!w) return 0;
    w->changes = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    w->stop = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (w->stop < 0) {
        if (w->changes >= 0) close(w->changes);
        free(w);
        return 0;
    }
    for (uint64_t at = 0; w->changes >= 0 && at < len;) {
        const uint8_t *end = memchr(dirs + at, '\n', len - at);
        size_t n = end ? (size_t)(end - dirs - at) : len - at;
        char path[PATH_MAX];
        if (n && n < sizeof path) {
            memcpy(path, dirs + at, n);
            path[n] = 0;
            inotify_add_watch(w->changes, path, IN_CREATE | IN_DELETE | IN_MOVE | IN_CLOSE_WRITE | IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR);
        }
        at += n + 1;
    }
    return (uint64_t)(uintptr_t)w;
}

// 1 when something changed, 0 when `ms` passed, 2 after `stop`.
uint64_t rt_ui_kit_watch_wait(uint64_t watch, uint64_t ms) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return 2;
    struct pollfd waits[2] = {{.fd = w->stop, .events = POLLIN}, {.fd = w->changes, .events = POLLIN}};
    if (poll(waits, 2, ms > INT_MAX ? -1 : (int)ms) <= 0) return 0;
    if (waits[0].revents) return 2;
    uint8_t events[4096];
    while (read(w->changes, events, sizeof events) > 0) {}
    return 1;
}

// Ends a `wait` on another thread.
void rt_ui_kit_watch_stop(uint64_t watch) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (w) eventfd_write(w->stop, 1);
}

// Only after the last `wait` has returned.
void rt_ui_kit_watch_close(uint64_t watch) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return;
    if (w->changes >= 0) close(w->changes);
    close(w->stop);
    free(w);
}

// ---- The look of the system ----

// A setting of the desktop through its portal, or `other` without one.
static int64_t setting(DBusConnection *bus, const char *group, const char *key, int64_t other) {
    DBusMessage *call = dbus_message_new_method_call("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings", "Read");
    if (!call) return other;
    dbus_message_append_args(call, DBUS_TYPE_STRING, &group, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(bus, call, 700, NULL);
    dbus_message_unref(call);
    if (!reply) return other;
    DBusMessageIter at, inner;
    if (dbus_message_iter_init(reply, &at)) {
        // `Read` wraps the value twice.
        while (dbus_message_iter_get_arg_type(&at) == DBUS_TYPE_VARIANT) {
            dbus_message_iter_recurse(&at, &inner);
            at = inner;
        }
        int type = dbus_message_iter_get_arg_type(&at);
        dbus_uint32_t number = 0;
        if (type == DBUS_TYPE_UINT32 || type == DBUS_TYPE_BOOLEAN || type == DBUS_TYPE_INT32) {
            dbus_message_iter_get_basic(&at, &number);
            other = number;
        }
    }
    dbus_message_unref(reply);
    return other;
}

// 1 when the user wants high contrast, 2 when apps should be dark, 4 when animations are off.
uint64_t rt_ui_kit_system_look(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static DBusConnection *bus;
    uint64_t out = 0;
    pthread_mutex_lock(&lock);
    if (bus && !dbus_connection_get_is_connected(bus)) {
        dbus_connection_close(bus);
        dbus_connection_unref(bus);
        bus = NULL;
    }
    if (!bus && (bus = dbus_bus_get_private(DBUS_BUS_SESSION, NULL))) dbus_connection_set_exit_on_disconnect(bus, FALSE);
    if (bus) {
        if (setting(bus, "org.freedesktop.appearance", "contrast", 0) == 1) out |= 1;
        if (setting(bus, "org.freedesktop.appearance", "color-scheme", 0) == 1) out |= 2;
        if (setting(bus, "org.gnome.desktop.interface", "enable-animations", 1) == 0) out |= 4;
    }
    pthread_mutex_unlock(&lock);
    return out;
}
