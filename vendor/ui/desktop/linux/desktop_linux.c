// `ui.desktop` on Linux (bloody-teams patch, see vendor/PATCH.md): file dialogs through the desktop portal, notifications,
// badge and file manager over the session bus, and the clipboard through the window of `ui`.
#define _GNU_SOURCE
#include "desktop_abi.h"
#include <gio/gio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define NOTIFIER "org.freedesktop.Notifications"
#define NOTIFIER_PATH "/org/freedesktop/Notifications"
#define PROGRAM_NAME "Bloody Teams"

// The window side lives in `ui` (linux/clipboard_linux.h, linux/window_linux.h), which a program may do without.
typedef struct BloodClipItem { const char *mime; const uint8_t *data; uint64_t len; } BloodClipItem;
#define WEAK __attribute__((weak))
WEAK uint64_t blood_linux_clip_set(const BloodClipItem *items, uint32_t n);
WEAK uint64_t blood_linux_clip_get(const char *mime, uint8_t *out, uint64_t cap);
WEAK uint64_t blood_linux_front_window(void);
WEAK uint64_t blood_linux_window_parent(uint64_t host, char *out, uint64_t cap);

// ---- Results ----

typedef struct Result {
    struct Result *next;
    uint64_t token, len;
    uint8_t *bytes;
} Result;

static pthread_mutex_t g_results_mu = PTHREAD_MUTEX_INITIALIZER;
static Result *g_results;
static uint64_t g_next_token = 1;

// Takes `bytes` over. An empty result has the token 0.
static int32_t hold_result(uint8_t *bytes, uint64_t len, uint64_t *out_token, uint64_t *out_len) {
    if (len == 0) {
        free(bytes);
        return BLOOD_DESKTOP_OK;
    }
    Result *r = calloc(1, sizeof(*r));
    if (!r) {
        free(bytes);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    pthread_mutex_lock(&g_results_mu);
    *r = (Result){ g_results, g_next_token++, len, bytes };
    g_results = r;
    pthread_mutex_unlock(&g_results_mu);
    *out_token = r->token;
    *out_len = len;
    return BLOOD_DESKTOP_OK;
}

uint64_t blood_ui_desktop_result_copy(uint64_t token, uint8_t *out, uint64_t out_cap) {
    uint64_t copied = 0;
    pthread_mutex_lock(&g_results_mu);
    for (Result *r = g_results; r; r = r->next) {
        if (r->token != token || !out || out_cap < r->len) continue;
        memcpy(out, r->bytes, r->len);
        copied = r->len;
    }
    pthread_mutex_unlock(&g_results_mu);
    return copied;
}

void blood_ui_desktop_result_free(uint64_t token) {
    pthread_mutex_lock(&g_results_mu);
    for (Result **slot = &g_results; *slot; slot = &(*slot)->next) {
        if ((*slot)->token != token) continue;
        Result *r = *slot;
        *slot = r->next;
        free(r->bytes);
        free(r);
        break;
    }
    pthread_mutex_unlock(&g_results_mu);
}

static bool clear_out(uint64_t *out_token, uint64_t *out_len) {
    if (!out_token || !out_len || out_token == out_len) return false;
    *out_token = 0;
    *out_len = 0;
    return true;
}

static bool text_ok(const uint8_t *text, uint64_t len, uint64_t max) {
    return len <= max && (len == 0 || (text && !memchr(text, 0, len) && g_utf8_validate((const char *)text, (gssize)len, NULL)));
}

static char *text_of(const uint8_t *text, uint64_t len) { return g_strndup(len ? (const char *)text : "", len); }

static GDBusConnection *session_bus(void) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    // The program goes on without a session bus.
    if (bus) g_dbus_connection_set_exit_on_close(bus, FALSE);
    return bus;
}

// ---- File dialogs ----

typedef struct {
    GMainLoop *loop;
    bool gone;
    guint32 answer;
    GVariant *results;
} Dialog;

static void on_response(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GVariant *args, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)name;
    Dialog *d = data;
    if (!d->results && g_variant_is_of_type(args, G_VARIANT_TYPE("(ua{sv})"))) g_variant_get(args, "(u@a{sv})", &d->answer, &d->results);
    g_main_loop_quit(d->loop);
}

static void on_portal_gone(GDBusConnection *bus, const char *name, gpointer data) {
    (void)bus; (void)name;
    ((Dialog *)data)->gone = true;
    g_main_loop_quit(((Dialog *)data)->loop);
}

// Opens the dialog over the window in use and waits for the answer. It runs a loop of its own, so any thread may ask.
static int32_t run_dialog(const char *method, const char *title, GVariantBuilder *options, uint64_t *out_token, uint64_t *out_len) {
    static atomic_uint count;
    GDBusConnection *bus = session_bus();
    if (!bus) {
        g_variant_builder_clear(options);
        return BLOOD_DESKTOP_ERR_UNSUPPORTED;
    }
    char parent[192] = "";
    if (blood_linux_front_window && blood_linux_window_parent) (void)blood_linux_window_parent(blood_linux_front_window(), parent, sizeof(parent));
    GMainContext *context = g_main_context_new();
    g_main_context_push_thread_default(context);
    Dialog d = { .loop = g_main_loop_new(context, FALSE), .answer = 2 };
    char *handle = g_strdup_printf("blood%u", atomic_fetch_add(&count, 1));
    g_variant_builder_add(options, "{sv}", "handle_token", g_variant_new_string(handle));
    // The path of the request is known before, so the answer cannot come before anyone listens.
    char *sender = g_strdelimit(g_strdup(g_dbus_connection_get_unique_name(bus) + 1), ".", '_');
    char *request = g_strdup_printf(PORTAL_PATH "/request/%s/%s", sender, handle);
    guint signal = g_dbus_connection_signal_subscribe(bus, PORTAL, "org.freedesktop.portal.Request", "Response", request, NULL,
                                                      G_DBUS_SIGNAL_FLAGS_NONE, on_response, &d, NULL);
    GError *error = NULL;
    GVariant *opened = g_dbus_connection_call_sync(bus, PORTAL, PORTAL_PATH, "org.freedesktop.portal.FileChooser", method,
                                                   g_variant_new("(ssa{sv})", parent, title, options), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 30000, NULL, &error);
    int32_t rc = BLOOD_DESKTOP_ERR_FAILED;
    if (opened) {
        guint watch = g_bus_watch_name_on_connection(bus, PORTAL, G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, on_portal_gone, &d, NULL);
        while (!d.results && !d.gone) g_main_loop_run(d.loop);
        g_bus_unwatch_name(watch);
        g_variant_unref(opened);
    } else if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) || g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD)
               || g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE)) {
        rc = BLOOD_DESKTOP_ERR_UNSUPPORTED;
    }
    g_clear_error(&error);
    g_dbus_connection_signal_unsubscribe(bus, signal);
    if (d.results && d.answer == 1) rc = BLOOD_DESKTOP_CANCELLED;
    if (d.results && d.answer == 0) {
        GByteArray *paths = g_byte_array_new();
        char **uris = NULL;
        (void)g_variant_lookup(d.results, "uris", "^as", &uris);
        for (int i = 0; uris && uris[i]; i++) {
            char *path = g_filename_from_uri(uris[i], NULL, NULL);
            if (path && paths->len > 0) g_byte_array_append(paths, (const guint8 *)"", 1);
            if (path) g_byte_array_append(paths, (const guint8 *)path, (guint)strlen(path));
            g_free(path);
        }
        g_strfreev(uris);
        uint8_t *copy = paths->len > 0 && paths->len <= BLOOD_DESKTOP_MAX_RESULT_BYTES ? malloc(paths->len) : NULL;
        if (copy) {
            memcpy(copy, paths->data, paths->len);
            rc = hold_result(copy, paths->len, out_token, out_len);
        }
        g_byte_array_free(paths, TRUE);
    }
    if (d.results) g_variant_unref(d.results);
    g_free(request);
    g_free(sender);
    g_free(handle);
    g_main_loop_unref(d.loop);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    g_object_unref(bus);
    return rc;
}

static void add_folder(GVariantBuilder *options, const uint8_t *dir, uint64_t len) {
    if (len == 0) return;
    char *path = text_of(dir, len);
    // The portal wants the path as bytes with the NUL at its end.
    g_variant_builder_add(options, "{sv}", "current_folder", g_variant_new_bytestring(path));
    g_free(path);
}

static void add_accept(GVariantBuilder *options, const uint8_t *prompt, uint64_t len) {
    if (len == 0) return;
    char *label = text_of(prompt, len);
    g_variant_builder_add(options, "{sv}", "accept_label", g_variant_new_string(label));
    g_free(label);
}

// One filter that takes every extension in either case.
static void add_filter(GVariantBuilder *options, const uint8_t *exts_nl, uint64_t len) {
    if (len == 0) return;
    char *text = text_of(exts_nl, len);
    char **exts = g_strsplit(text, "\n", -1);
    GVariantBuilder patterns;
    g_variant_builder_init(&patterns, G_VARIANT_TYPE("a(us)"));
    GString *name = g_string_new(NULL);
    for (int i = 0; exts[i]; i++) {
        if (!exts[i][0]) continue;
        GString *glob = g_string_new("*.");
        for (const char *c = exts[i]; *c; c++) {
            if (g_ascii_isalpha(*c)) g_string_append_printf(glob, "[%c%c]", g_ascii_tolower(*c), g_ascii_toupper(*c));
            else g_string_append_c(glob, *c);
        }
        g_variant_builder_add(&patterns, "(us)", 0u, glob->str);
        g_string_append_printf(name, "%s*.%s", name->len ? ", " : "", exts[i]);
        g_string_free(glob, TRUE);
    }
    GVariant *filter = g_variant_ref_sink(g_variant_new("(sa(us))", name->str, &patterns));
    if (name->len > 0) {
        g_variant_builder_add(options, "{sv}", "filters", g_variant_new_array(G_VARIANT_TYPE("(sa(us))"), &filter, 1));
        g_variant_builder_add(options, "{sv}", "current_filter", filter);
    }
    g_variant_unref(filter);
    g_string_free(name, TRUE);
    g_strfreev(exts);
    g_free(text);
}

int32_t blood_ui_desktop_open_files(const uint8_t *title, uint64_t title_len, const uint8_t *prompt, uint64_t prompt_len, const uint8_t *dir, uint64_t dir_len,
                                    const uint8_t *exts_nl, uint64_t exts_nl_len, uint32_t flags, uint64_t *out_token, uint64_t *out_len) {
    const uint64_t max = BLOOD_DESKTOP_MAX_INPUT_BYTES;
    if (!clear_out(out_token, out_len) || !text_ok(title, title_len, max) || !text_ok(prompt, prompt_len, max) || !text_ok(dir, dir_len, max)
        || !text_ok(exts_nl, exts_nl_len, max) || (flags & (BLOOD_DESKTOP_OPEN_FILES | BLOOD_DESKTOP_OPEN_DIRS)) == 0) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    // A dialog of the portal chooses files or folders, never both.
    if ((flags & BLOOD_DESKTOP_OPEN_FILES) != 0 && (flags & BLOOD_DESKTOP_OPEN_DIRS) != 0) return BLOOD_DESKTOP_ERR_UNSUPPORTED;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean((flags & BLOOD_DESKTOP_OPEN_MULTI) != 0));
    g_variant_builder_add(&options, "{sv}", "directory", g_variant_new_boolean((flags & BLOOD_DESKTOP_OPEN_FILES) == 0));
    add_accept(&options, prompt, prompt_len);
    add_folder(&options, dir, dir_len);
    if ((flags & BLOOD_DESKTOP_OPEN_FILES) != 0) add_filter(&options, exts_nl, exts_nl_len);
    char *name = text_of(title, title_len);
    int32_t rc = run_dialog("OpenFile", name, &options, out_token, out_len);
    g_free(name);
    return rc;
}

int32_t blood_ui_desktop_save_file(const uint8_t *title, uint64_t title_len, const uint8_t *prompt, uint64_t prompt_len, const uint8_t *dir, uint64_t dir_len,
                                   const uint8_t *default_name, uint64_t default_name_len, const uint8_t *exts_nl, uint64_t exts_nl_len,
                                   uint64_t *out_token, uint64_t *out_len) {
    const uint64_t max = BLOOD_DESKTOP_MAX_INPUT_BYTES;
    if (!clear_out(out_token, out_len) || !text_ok(title, title_len, max) || !text_ok(prompt, prompt_len, max) || !text_ok(dir, dir_len, max)
        || !text_ok(default_name, default_name_len, max) || !text_ok(exts_nl, exts_nl_len, max)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    if (default_name_len > 0) {
        char *file = text_of(default_name, default_name_len);
        g_variant_builder_add(&options, "{sv}", "current_name", g_variant_new_string(file));
        g_free(file);
    }
    add_accept(&options, prompt, prompt_len);
    add_folder(&options, dir, dir_len);
    add_filter(&options, exts_nl, exts_nl_len);
    char *name = text_of(title, title_len);
    int32_t rc = run_dialog("SaveFile", name, &options, out_token, out_len);
    g_free(name);
    return rc;
}

// ---- Links and files ----

int32_t blood_ui_desktop_open_url(const uint8_t *url, uint64_t url_len) {
    if (url_len == 0 || !text_ok(url, url_len, BLOOD_DESKTOP_MAX_URL_BYTES)) return BLOOD_DESKTOP_ERR_INVALID_URL;
    char *uri = text_of(url, url_len);
    int32_t rc = BLOOD_DESKTOP_ERR_INVALID_URL;
    if (!g_ascii_strncasecmp(uri, "https://", 8) || !g_ascii_strncasecmp(uri, "http://", 7) || !g_ascii_strncasecmp(uri, "mailto:", 7)) {
        // Starts the user's program for the address directly, without a shell.
        rc = g_app_info_launch_default_for_uri(uri, NULL, NULL) ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_FAILED;
    }
    g_free(uri);
    return rc;
}

int32_t blood_ui_desktop_reveal_file(const uint8_t *path, uint64_t path_len) {
    if (path_len == 0 || !text_ok(path, path_len, BLOOD_DESKTOP_MAX_INPUT_BYTES) || path[0] != '/') return BLOOD_DESKTOP_ERR_INVALID_ARG;
    char *file = text_of(path, path_len);
    int32_t rc = BLOOD_DESKTOP_ERR_FAILED;
    if (g_file_test(file, G_FILE_TEST_EXISTS)) {
        char *uri = g_filename_to_uri(file, NULL, NULL);
        const char *uris[] = { uri, NULL };
        GDBusConnection *bus = session_bus();
        GVariant *shown = bus ? g_dbus_connection_call_sync(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems",
                                                            g_variant_new("(^ass)", uris, ""), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL) : NULL;
        if (shown) {
            g_variant_unref(shown);
            rc = BLOOD_DESKTOP_OK;
        } else {
            // Without a file manager that marks files, the folder around it.
            char *folder = g_path_get_dirname(file);
            char *folder_uri = g_filename_to_uri(folder, NULL, NULL);
            if (folder_uri && g_app_info_launch_default_for_uri(folder_uri, NULL, NULL)) rc = BLOOD_DESKTOP_OK;
            g_free(folder_uri);
            g_free(folder);
        }
        if (bus) g_object_unref(bus);
        g_free(uri);
    }
    g_free(file);
    return rc;
}

// The number on the icon in the dock, for the docks that listen to the signal Unity began with.
int32_t blood_ui_desktop_set_dock_badge(uint32_t has_label, const uint8_t *label, uint64_t label_len) {
    if (!text_ok(label, label_len, BLOOD_DESKTOP_MAX_INPUT_BYTES)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    char *text = text_of(label, has_label ? label_len : 0);
    gint64 count = g_ascii_strtoll(text, NULL, 10);
    bool number = text[0] == 0 || count > 0;
    g_free(text);
    // Those docks show numbers only.
    if (!number) return BLOOD_DESKTOP_ERR_UNSUPPORTED;
    GDBusConnection *bus = session_bus();
    if (!bus) return BLOOD_DESKTOP_ERR_UNSUPPORTED;
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    char *name = g_path_get_basename(exe ? exe : "bloody-teams");
    char *uri = g_strdup_printf("application://%s.desktop", name);
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&props, "{sv}", "count", g_variant_new_int64(count));
    g_variant_builder_add(&props, "{sv}", "count-visible", g_variant_new_boolean(count > 0));
    gboolean sent = g_dbus_connection_emit_signal(bus, NULL, "/com/canonical/unity/launcherentry/1", "com.canonical.Unity.LauncherEntry", "Update",
                                                  g_variant_new("(sa{sv})", uri, &props), NULL);
    g_free(uri);
    g_free(name);
    g_free(exe);
    g_object_unref(bus);
    return sent ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_FAILED;
}

// ---- Notifications ----

typedef struct Note {
    struct Note *next;
    guint32 id;
    char *identifier;
} Note;

// The shown notifications and the clicks nobody asked for yet, guarded by g_notes_mu.
static pthread_mutex_t g_notes_mu = PTHREAD_MUTEX_INITIALIZER;
static Note *g_notes;
static GQueue g_clicks = G_QUEUE_INIT;

static void on_note_signal(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GVariant *args, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    guint32 id = 0;
    bool clicked = strcmp(name, "ActionInvoked") == 0;
    if (!clicked && strcmp(name, "NotificationClosed") != 0) return;
    if (g_variant_n_children(args) < 1) return;
    g_variant_get_child(args, 0, "u", &id);
    pthread_mutex_lock(&g_notes_mu);
    for (Note **slot = &g_notes; *slot; slot = &(*slot)->next) {
        Note *note = *slot;
        if (note->id != id) continue;
        if (clicked) {
            if (g_queue_get_length(&g_clicks) >= BLOOD_DESKTOP_NOTIF_CLICK_CAP) g_free(g_queue_pop_head(&g_clicks));
            g_queue_push_tail(&g_clicks, g_strdup(note->identifier));
        } else {
            *slot = note->next;
            g_free(note->identifier);
            g_free(note);
        }
        break;
    }
    pthread_mutex_unlock(&g_notes_mu);
}

static gpointer note_thread(gpointer arg) {
    GMainContext *context = arg;
    g_main_context_push_thread_default(context);
    GDBusConnection *bus = session_bus();
    if (bus) g_dbus_connection_signal_subscribe(bus, NOTIFIER, NOTIFIER, NULL, NOTIFIER_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_note_signal, NULL, NULL);
    for (;;) g_main_context_iteration(context, TRUE);
    return NULL;
}

static void start_notes(void) { g_thread_unref(g_thread_new("desktop-notes", note_thread, g_main_context_new())); }

int32_t blood_ui_desktop_notify(const uint8_t *title, uint64_t title_len, const uint8_t *body, uint64_t body_len, uint32_t has_subtitle, const uint8_t *subtitle,
                                uint64_t subtitle_len, uint32_t has_identifier, const uint8_t *identifier, uint64_t identifier_len) {
    const uint64_t max = BLOOD_DESKTOP_MAX_INPUT_BYTES;
    if (!text_ok(title, title_len, max) || !text_ok(body, body_len, max) || !text_ok(subtitle, subtitle_len, max) || !text_ok(identifier, identifier_len, max)
        || (has_identifier && identifier_len == 0)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_notes);
    GDBusConnection *bus = session_bus();
    if (!bus) return BLOOD_DESKTOP_ERR_UNSUPPORTED;
    char *key = has_identifier ? text_of(identifier, identifier_len) : g_uuid_string_random();
    guint32 replaces = 0;
    pthread_mutex_lock(&g_notes_mu);
    for (Note *note = g_notes; note; note = note->next) if (strcmp(note->identifier, key) == 0) replaces = note->id;
    pthread_mutex_unlock(&g_notes_mu);
    char *summary = text_of(title, title_len), *text = text_of(body, body_len), *second = text_of(subtitle, has_subtitle ? subtitle_len : 0);
    char *joined = second[0] ? g_strdup_printf("%s\n%s", second, text) : g_strdup(text);
    char *escaped = g_markup_escape_text(joined, -1);
    const char *actions[] = { "default", "", NULL };
    GVariant *answer = g_dbus_connection_call_sync(bus, NOTIFIER, NOTIFIER_PATH, NOTIFIER, "Notify",
                                                   g_variant_new("(susss^asa{sv}i)", PROGRAM_NAME, replaces, "", summary, escaped, actions, NULL, -1),
                                                   G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    if (answer) {
        guint32 id = 0;
        g_variant_get(answer, "(u)", &id);
        g_variant_unref(answer);
        if (id != replaces) {
            Note *note = g_new0(Note, 1);
            note->id = id;
            note->identifier = g_strdup(key);
            pthread_mutex_lock(&g_notes_mu);
            note->next = g_notes;
            g_notes = note;
            pthread_mutex_unlock(&g_notes_mu);
        }
    }
    g_free(escaped);
    g_free(joined);
    g_free(second);
    g_free(text);
    g_free(summary);
    g_free(key);
    g_object_unref(bus);
    return answer ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_UNSUPPORTED;
}

int32_t blood_ui_desktop_dismiss_notification(const uint8_t *identifier, uint64_t identifier_len) {
    if (identifier_len == 0 || !text_ok(identifier, identifier_len, BLOOD_DESKTOP_MAX_INPUT_BYTES)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    char *key = text_of(identifier, identifier_len);
    guint32 id = 0;
    pthread_mutex_lock(&g_notes_mu);
    for (Note *note = g_notes; note; note = note->next) if (strcmp(note->identifier, key) == 0) id = note->id;
    pthread_mutex_unlock(&g_notes_mu);
    g_free(key);
    GDBusConnection *bus = id ? session_bus() : NULL;
    if (bus) {
        GVariant *answer = g_dbus_connection_call_sync(bus, NOTIFIER, NOTIFIER_PATH, NOTIFIER, "CloseNotification", g_variant_new("(u)", id), NULL,
                                                       G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
        if (answer) g_variant_unref(answer);
        g_object_unref(bus);
    }
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_poll_notification_click(uint64_t *out_token, uint64_t *out_len) {
    if (!clear_out(out_token, out_len)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    pthread_mutex_lock(&g_notes_mu);
    char *key = g_queue_pop_head(&g_clicks);
    pthread_mutex_unlock(&g_notes_mu);
    if (!key) return BLOOD_DESKTOP_OK;
    int32_t rc = hold_result((uint8_t *)strdup(key), strlen(key), out_token, out_len);
    g_free(key);
    return rc;
}

// ---- Clipboard ----

static int32_t clipboard_get(const char *mime, uint64_t max, uint8_t **out, uint64_t *out_len) {
    *out = NULL;
    *out_len = 0;
    if (!blood_linux_clip_get || !blood_linux_front_window || blood_linux_front_window() == 0) return BLOOD_DESKTOP_ERR_NO_APP;
    uint64_t len = blood_linux_clip_get(mime, NULL, 0);
    if (len == 0) return BLOOD_DESKTOP_OK;
    uint8_t *bytes = len <= max ? malloc(len) : NULL;
    if (!bytes || blood_linux_clip_get(mime, bytes, len) != len) {
        free(bytes);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    *out = bytes;
    *out_len = len;
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_clipboard_read_files(uint64_t *out_token, uint64_t *out_len) {
    if (!clear_out(out_token, out_len)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    uint8_t *list = NULL;
    uint64_t len = 0;
    int32_t rc = clipboard_get("text/uri-list", BLOOD_DESKTOP_MAX_RESULT_BYTES, &list, &len);
    if (rc != BLOOD_DESKTOP_OK || len == 0) return rc;
    char *text = g_strndup((const char *)list, len);
    char **uris = g_uri_list_extract_uris(text);
    // A path is never longer than its address.
    uint64_t n = 0;
    for (int i = 0; uris[i]; i++) {
        char *path = g_filename_from_uri(uris[i], NULL, NULL);
        size_t size = path && g_utf8_validate(path, -1, NULL) ? strlen(path) : 0;
        if (size > 0 && n + size + 1 <= len) {
            if (n > 0) list[n++] = 0;
            memcpy(list + n, path, size);
            n += size;
        }
        g_free(path);
    }
    g_strfreev(uris);
    g_free(text);
    return hold_result(list, n, out_token, out_len);
}

int32_t blood_ui_desktop_clipboard_write_files(const uint8_t *paths_nul, uint64_t paths_nul_len) {
    if (!paths_nul || paths_nul_len == 0 || paths_nul_len > BLOOD_DESKTOP_MAX_RESULT_BYTES) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    char *all = g_malloc(paths_nul_len + 1);
    memcpy(all, paths_nul, paths_nul_len);
    all[paths_nul_len] = 0;
    GString *uris = g_string_new(NULL), *gnome = g_string_new("copy"), *plain = g_string_new(NULL);
    bool ok = true;
    for (uint64_t at = 0; ok && at <= paths_nul_len; at += strlen(all + at) + 1) {
        GFile *file = all[at] ? g_file_new_for_path(all + at) : NULL;
        ok = file != NULL;
        if (!ok) break;
        char *uri = g_file_get_uri(file);
        g_string_append_printf(uris, "%s\r\n", uri);
        // GNOME's and others' file managers paste only what says whether it was copied or cut.
        g_string_append_printf(gnome, "\n%s", uri);
        g_string_append_printf(plain, "%s%s", plain->len ? "\n" : "", all + at);
        g_free(uri);
        g_object_unref(file);
    }
    int32_t rc = BLOOD_DESKTOP_ERR_INVALID_ARG;
    if (ok) {
        BloodClipItem items[] = {
            { "text/uri-list", (const uint8_t *)uris->str, uris->len },
            { "x-special/gnome-copied-files", (const uint8_t *)gnome->str, gnome->len },
            { "text/plain;charset=utf-8", (const uint8_t *)plain->str, plain->len },
        };
        rc = blood_linux_clip_set && blood_linux_clip_set(items, 3) == 1 ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_NO_APP;
    }
    g_string_free(plain, TRUE);
    g_string_free(gnome, TRUE);
    g_string_free(uris, TRUE);
    g_free(all);
    return rc;
}

int32_t blood_ui_desktop_clipboard_read_png(uint64_t *out_token, uint64_t *out_len) {
    if (!clear_out(out_token, out_len)) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    uint8_t *png = NULL;
    uint64_t len = 0;
    int32_t rc = clipboard_get("image/png", BLOOD_DESKTOP_MAX_CLIPBOARD_PNG_BYTES, &png, &len);
    return rc == BLOOD_DESKTOP_OK ? hold_result(png, len, out_token, out_len) : rc;
}

int32_t blood_ui_desktop_clipboard_write_png(const uint8_t *png, uint64_t png_len) {
    if (!png || png_len == 0 || png_len > BLOOD_DESKTOP_MAX_CLIPBOARD_PNG_BYTES) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    BloodClipItem item = { "image/png", png, png_len };
    return blood_linux_clip_set && blood_linux_clip_set(&item, 1) == 1 ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_NO_APP;
}
