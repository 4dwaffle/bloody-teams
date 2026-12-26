// Notifications of the desktop with buttons and a reply box: org.freedesktop.Notifications on the session bus.
//
// The app describes a toast in the XML of Windows (`toast_xml` in notifications.blood) and names it by a number. What it
// says is read out of that and sent in the words of the desktop. Clicks and closes arrive on the thread of the bus, go
// into a queue and wake the notification center.
#include "rt.h"
#include <stdatomic.h>

#define SERVICE "org.freedesktop.Notifications"
#define OBJECT "/org/freedesktop/Notifications"
#define MAX_BUTTONS 8
#define REPLY_ACTION "inline-reply"

// Kinds of events, and the reasons Windows has for a toast that went away.
enum { ACTIVATED = 0, DISMISSED = 1, FAILED = 2 };
enum { BY_USER = 0, BY_APP = 1, TIMED_OUT = 2 };

static rt_queue_t g_events = RT_QUEUE_INIT;
static atomic_ullong g_event_waker;

typedef struct {
    char *id, *label;
} button_t;

typedef struct {
    char *summary, *body, *image, *reply_hint, *scenario;
    bool lasting;
    button_t buttons[MAX_BUTTONS];
    int button_count;
    int texts;
    bool in_text;
} toast_t;

// One toast on the desktop: the app's number, the desktop's, and the place it takes.
typedef struct shown {
    struct shown *next;
    uint32_t id, server_id;
    char *tag;
} shown_t;

// Everything here belongs to the thread of the bus.
static struct {
    bool started;
    guint signals;
    bool replies, markup;
    char *app_name;
    shown_t *shown;
} g_toasts;

static void push_event(uint32_t id, uint32_t kind, uint32_t value, const char *first, const char *second) {
    uint32_t meta[3] = { id, kind, value };
    size_t first_len = strlen(first), second_len = strlen(second);
    uint8_t *payload = g_malloc(first_len + second_len + 1);
    memcpy(payload, first, first_len + 1);
    memcpy(payload + first_len + 1, second, second_len);
    rt_queue_push(&g_events, meta, payload, kind == ACTIVATED ? first_len + second_len + 1 : 0);
    g_free(payload);
    rt_desktop_wake_signal(atomic_load(&g_event_waker));
}

// ---- Reading the description ----

static const char *attribute(const char **names, const char **values, const char *name) {
    for (int i = 0; names[i] != NULL; i++) if (strcmp(names[i], name) == 0) return values[i];
    return "";
}

static void start_element(GMarkupParseContext *context, const char *element, const char **names, const char **values, gpointer data, GError **error) {
    (void)context; (void)error;
    toast_t *toast = data;
    if (strcmp(element, "toast") == 0) {
        toast->scenario = g_strdup(attribute(names, values, "scenario"));
        toast->lasting = strcmp(attribute(names, values, "duration"), "long") == 0;
    } else if (strcmp(element, "text") == 0) {
        toast->in_text = true;
        toast->texts++;
    } else if (strcmp(element, "image") == 0 && toast->image == NULL) {
        // `file:///` and an absolute path give one slash more than the address needs.
        const char *src = attribute(names, values, "src");
        if (g_str_has_prefix(src, "file://")) {
            const char *path = src + strlen("file://");
            while (path[0] == '/' && path[1] == '/') path++;
            toast->image = g_uri_unescape_string(path, NULL);
        }
    } else if (strcmp(element, "input") == 0 && toast->reply_hint == NULL) {
        toast->reply_hint = g_strdup(attribute(names, values, "placeHolderContent"));
    } else if (strcmp(element, "action") == 0 && toast->button_count < MAX_BUTTONS) {
        toast->buttons[toast->button_count++] = (button_t){ g_strdup(attribute(names, values, "arguments")), g_strdup(attribute(names, values, "content")) };
    }
}

static void end_element(GMarkupParseContext *context, const char *element, gpointer data, GError **error) {
    (void)context; (void)element; (void)error;
    ((toast_t *)data)->in_text = false;
}

static void text_found(GMarkupParseContext *context, const char *text, gsize len, gpointer data, GError **error) {
    (void)context; (void)error;
    toast_t *toast = data;
    if (!toast->in_text) return;
    char **into = toast->texts == 1 ? &toast->summary : &toast->body;
    g_free(*into);
    *into = g_strndup(text, len);
}

static void free_toast(toast_t *toast) {
    for (int i = 0; i < toast->button_count; i++) {
        g_free(toast->buttons[i].id);
        g_free(toast->buttons[i].label);
    }
    g_free(toast->summary);
    g_free(toast->body);
    g_free(toast->image);
    g_free(toast->reply_hint);
    g_free(toast->scenario);
}

static bool read_toast(const uint8_t *xml, size_t len, toast_t *out) {
    static const GMarkupParser parser = { start_element, end_element, text_found, NULL, NULL };
    memset(out, 0, sizeof(*out));
    GMarkupParseContext *context = g_markup_parse_context_new(&parser, 0, out, NULL);
    bool ok = g_markup_parse_context_parse(context, (const char *)xml, (gssize)len, NULL) && g_markup_parse_context_end_parse(context, NULL);
    g_markup_parse_context_free(context);
    return ok && out->scenario != NULL;
}

// Whether the text can be read as a toast, without showing anything. Below 0 when not.
int32_t rt_desktop_toast_check(const uint8_t *xml, size_t len) {
    toast_t toast;
    bool ok = read_toast(xml, len, &toast);
    free_toast(&toast);
    return ok ? 0 : -1;
}

// ---- The desktop ----

static shown_t *find_shown(uint32_t server_id) {
    shown_t *shown = g_toasts.shown;
    while (shown != NULL && shown->server_id != server_id) shown = shown->next;
    return shown;
}

static void forget(uint32_t id) {
    for (shown_t **slot = &g_toasts.shown; *slot != NULL; slot = &(*slot)->next) {
        if ((*slot)->id != id) continue;
        shown_t *gone = *slot;
        *slot = gone->next;
        g_free(gone->tag);
        g_free(gone);
        return;
    }
}

static void on_signal(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GVariant *args, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    uint32_t server_id = 0, reason = 0;
    const char *text = "";
    bool closed = strcmp(name, "NotificationClosed") == 0;
    if (closed && g_variant_is_of_type(args, G_VARIANT_TYPE("(uu)"))) g_variant_get(args, "(uu)", &server_id, &reason);
    else if (!closed && g_variant_is_of_type(args, G_VARIANT_TYPE("(us)"))) g_variant_get(args, "(u&s)", &server_id, &text);
    else return;
    shown_t *shown = find_shown(server_id);
    if (shown == NULL) return;
    if (closed) {
        // 1 the time ran out, 2 the user, 3 the program; anything else means that it was not shown.
        if (reason == 1) push_event(shown->id, DISMISSED, TIMED_OUT, "", "");
        else if (reason == 2) push_event(shown->id, DISMISSED, BY_USER, "", "");
        else if (reason == 3) push_event(shown->id, DISMISSED, BY_APP, "", "");
        else push_event(shown->id, FAILED, 0, "", "");
    } else if (strcmp(name, "ActivationToken") == 0) {
        // Comes before the click it belongs to.
        rt_activation_token(text);
    } else if (strcmp(name, "ActionInvoked") == 0) {
        push_event(shown->id, ACTIVATED, 0, strcmp(text, "default") == 0 ? "" : text, "");
    } else if (strcmp(name, "NotificationReplied") == 0) {
        push_event(shown->id, ACTIVATED, 0, REPLY_ACTION, text);
    }
}

static GVariant *call(const char *method, GVariant *args, const char *reply) {
    return g_dbus_connection_call_sync(rt_bus(), SERVICE, OBJECT, SERVICE, method, args, G_VARIANT_TYPE(reply), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
}

typedef struct {
    const uint8_t *text;
    size_t len;
    const uint8_t *tag;
    size_t tag_len;
    uint32_t id;
    int32_t result;
} request_t;

static void start_toasts(void *arg) {
    request_t *request = arg;
    request->result = -1;
    if (g_toasts.started) {
        request->result = 0;
        return;
    }
    if (rt_bus() == NULL) return;
    GVariant *answer = call("GetCapabilities", NULL, "(as)");
    if (answer == NULL) return;
    GVariantIter *names = NULL;
    const char *name;
    bool actions = false;
    g_variant_get(answer, "(as)", &names);
    while (g_variant_iter_next(names, "&s", &name)) {
        actions = actions || strcmp(name, "actions") == 0;
        g_toasts.replies = g_toasts.replies || strcmp(name, REPLY_ACTION) == 0;
        g_toasts.markup = g_toasts.markup || strcmp(name, "body-markup") == 0;
    }
    g_variant_iter_free(names);
    g_variant_unref(answer);
    // Without buttons a call could not be answered: the app then shows toasts of its own.
    if (!actions) return;
    g_toasts.app_name = g_strdup("Bloody Teams");
    g_toasts.signals = g_dbus_connection_signal_subscribe(rt_bus(), SERVICE, SERVICE, NULL, OBJECT, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, NULL, NULL);
    g_toasts.started = true;
    request->result = 0;
}

int32_t rt_desktop_toast_start(const uint8_t *app_id, size_t len, uint64_t waker) {
    (void)app_id;
    (void)len;
    atomic_store(&g_event_waker, waker);
    request_t request = { 0 };
    rt_on_bus_thread(start_toasts, &request);
    return request.result;
}

static void stop_toasts(void *unused) {
    (void)unused;
    if (g_toasts.signals != 0) g_dbus_connection_signal_unsubscribe(rt_bus(), g_toasts.signals);
    while (g_toasts.shown != NULL) forget(g_toasts.shown->id);
    g_free(g_toasts.app_name);
    memset(&g_toasts, 0, sizeof(g_toasts));
}

void rt_desktop_toast_stop(void) { rt_on_bus_thread(stop_toasts, NULL); }

static void show_toast(void *arg) {
    request_t *request = arg;
    toast_t toast;
    request->result = -1;
    if (!g_toasts.started || !read_toast(request->text, request->len, &toast)) return;
    bool rings = strcmp(toast.scenario, "incomingCall") == 0, stays = rings || strcmp(toast.scenario, "reminder") == 0;
    GVariantBuilder actions, hints;
    g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    // A click on the toast itself.
    g_variant_builder_add(&actions, "s", "default");
    g_variant_builder_add(&actions, "s", "");
    for (int i = 0; i < toast.button_count; i++) {
        g_variant_builder_add(&actions, "s", toast.buttons[i].id);
        g_variant_builder_add(&actions, "s", toast.buttons[i].label);
    }
    uint8_t urgency = rings || strcmp(toast.scenario, "urgent") == 0 ? 2 : 1;
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(urgency));
    g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string(rings ? "call.incoming" : "im.received"));
    // The app plays its own sounds.
    g_variant_builder_add(&hints, "{sv}", "suppress-sound", g_variant_new_boolean(TRUE));
    if (toast.image != NULL) g_variant_builder_add(&hints, "{sv}", "image-path", g_variant_new_string(toast.image));
    if (g_toasts.replies && toast.reply_hint != NULL) g_variant_builder_add(&hints, "{sv}", "x-kde-reply-placeholder-text", g_variant_new_string(toast.reply_hint));
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    char *entry = g_path_get_basename(exe != NULL ? exe : "bloody-teams");
    g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(entry));
    char *tag = g_strndup((const char *)request->tag, request->tag_len);
    uint32_t replaces = 0;
    for (shown_t *shown = g_toasts.shown; shown != NULL; shown = shown->next) if (strcmp(shown->tag, tag) == 0) replaces = shown->server_id;
    const char *plain = toast.body != NULL ? toast.body : "";
    char *body = g_toasts.markup ? g_markup_escape_text(plain, -1) : g_strdup(plain);
    // As long as Windows shows one: 5 seconds, or 25.
    int32_t time = stays ? 0 : toast.lasting ? 25000 : 5000;
    GVariant *answer = call("Notify", g_variant_new("(susssasa{sv}i)", g_toasts.app_name, replaces, entry, toast.summary != NULL ? toast.summary : "", body, &actions, &hints, time), "(u)");
    if (answer != NULL) {
        shown_t *shown = g_new0(shown_t, 1);
        shown->id = request->id;
        shown->tag = g_strdup(tag);
        g_variant_get(answer, "(u)", &shown->server_id);
        g_variant_unref(answer);
        // The one it replaces has no more to say.
        for (shown_t *old = g_toasts.shown; old != NULL; old = old->next) if (strcmp(old->tag, tag) == 0) old->server_id = 0;
        shown->next = g_toasts.shown;
        g_toasts.shown = shown;
        request->result = 0;
    }
    g_free(body);
    g_free(tag);
    g_free(entry);
    g_free(exe);
    free_toast(&toast);
}

// Shows a toast. One with the same tag replaces the older one. Below 0 when it could not.
int32_t rt_desktop_toast_show(uint32_t id, const uint8_t *tag, size_t tag_len, const uint8_t *xml, size_t len) {
    request_t request = { .text = xml, .len = len, .tag = tag, .tag_len = tag_len, .id = id };
    rt_on_bus_thread(show_toast, &request);
    return request.result;
}

static void remove_toast(void *arg) {
    request_t *request = arg;
    request->result = -1;
    for (shown_t *shown = g_toasts.shown; shown != NULL; shown = shown->next) {
        if (shown->id != request->id) continue;
        if (shown->server_id != 0) {
            GVariant *answer = call("CloseNotification", g_variant_new("(u)", shown->server_id), "()");
            if (answer != NULL) {
                g_variant_unref(answer);
                request->result = 0;
            }
        }
        break;
    }
    forget(request->id);
}

// Takes a toast off the screen and out of the notification list. Below 0 when it was gone already.
int32_t rt_desktop_toast_remove(uint32_t id, const uint8_t *tag, size_t tag_len) {
    (void)tag;
    (void)tag_len;
    request_t request = { .id = id };
    rt_on_bus_thread(remove_toast, &request);
    return request.result;
}

static void release_toast(void *arg) { forget(((request_t *)arg)->id); }

void rt_desktop_toast_release(uint32_t id) {
    request_t request = { .id = id };
    rt_on_bus_thread(release_toast, &request);
}

// Reads the next event into `meta` (toast, kind, value) and `buf`.
int64_t rt_desktop_toast_next(uint32_t *meta, size_t meta_len, uint8_t *buf, size_t cap) {
    return meta_len < 3 ? -1 : rt_queue_take(&g_events, meta, buf, cap);
}

// The desktops here show the toasts of every program, with the name it gives; there is nothing to register.
int32_t rt_desktop_app_id_register(const uint8_t *app_id, size_t len, const uint8_t *name, size_t name_len, const uint8_t *icon, size_t icon_len) {
    (void)app_id;
    (void)len;
    (void)name;
    (void)name_len;
    (void)icon;
    (void)icon_len;
    return 1;
}

int32_t rt_desktop_app_id_unregister(const uint8_t *app_id, size_t len) {
    (void)app_id;
    (void)len;
    return 1;
}
