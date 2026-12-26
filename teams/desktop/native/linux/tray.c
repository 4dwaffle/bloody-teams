// The notification area icon with its menu: a StatusNotifierItem and a com.canonical.dbusmenu on the session bus.
//
// The menu arrives as one entry per line: `depth TAB kind TAB flags TAB id TAB label`.
// Kinds: i item, c check item, m submenu, s separator. Flags: 1 enabled, 2 checked.
#include "rt.h"
#include <stdio.h>
#include <unistd.h>

#define MAX_DEPTH 8
#define MAX_ENTRIES 128
#define WATCHER "org.kde.StatusNotifierWatcher"
#define ITEM_PATH "/StatusNotifierItem"
#define MENU_PATH "/StatusNotifierMenu"

static rt_queue_t g_clicks = RT_QUEUE_INIT;

// One entry of the menu. Its number is its place in the list plus one; 0 is the menu itself.
typedef struct {
    int parent;
    char kind;
    int flags;
    char *id, *label;
} entry_t;

typedef struct {
    entry_t entries[MAX_ENTRIES];
    int count;
} menu_t;

// Everything here belongs to the thread of the bus.
static struct {
    bool open;
    uint64_t waker;
    char *name;
    guint own, watch, item, menu_object;
    char *tooltip;
    GVariant *pixmap;
    menu_t menu;
    uint32_t revision;
} g_tray;

static void free_menu(menu_t *menu) {
    for (int i = 0; i < menu->count; i++) {
        g_free(menu->entries[i].id);
        g_free(menu->entries[i].label);
    }
    memset(menu, 0, sizeof(*menu));
}

static void parse_menu(const uint8_t *text, size_t len, menu_t *out) {
    memset(out, 0, sizeof(*out));
    char *copy = g_strndup((const char *)text, len);
    char **lines = g_strsplit(copy, "\n", -1);
    int parents[MAX_DEPTH + 1] = { 0 };
    for (int i = 0; lines[i] != NULL && out->count < MAX_ENTRIES; i++) {
        char **field = g_strsplit(lines[i], "\t", 5);
        int depth = g_strv_length(field) == 5 ? atoi(field[0]) : -1;
        if (depth >= 0 && depth < MAX_DEPTH) {
            out->entries[out->count++] = (entry_t){ parents[depth], field[1][0], atoi(field[2]), g_strdup(field[3]), g_strdup(field[4]) };
            parents[depth + 1] = out->count;
        }
        g_strfreev(field);
    }
    g_strfreev(lines);
    g_free(copy);
}

static void click(const char *id) {
    rt_queue_push(&g_clicks, NULL, (const uint8_t *)id, strlen(id));
    rt_desktop_wake_signal(g_tray.waker);
}

// ---- The menu ----

// `&&` is one `&` in the labels of `teams.desktop`; here `_` marks a shortcut and is doubled instead.
static char *menu_label(const char *label) {
    GString *out = g_string_new(NULL);
    for (const char *c = label; *c != 0; c++) {
        if (*c == '&' && c[1] == '&') c++;
        g_string_append_c(out, *c);
        if (*c == '_') g_string_append_c(out, '_');
    }
    return g_string_free(out, FALSE);
}

static GVariant *entry_props(int number) {
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    const entry_t *entry = number > 0 ? &g_tray.menu.entries[number - 1] : NULL;
    if (entry == NULL || entry->kind == 'm') g_variant_builder_add(&props, "{sv}", "children-display", g_variant_new_string("submenu"));
    if (entry != NULL && entry->kind == 's') g_variant_builder_add(&props, "{sv}", "type", g_variant_new_string("separator"));
    if (entry != NULL && entry->kind != 's') {
        char *label = menu_label(entry->label);
        g_variant_builder_add(&props, "{sv}", "label", g_variant_new_string(label));
        g_free(label);
        g_variant_builder_add(&props, "{sv}", "enabled", g_variant_new_boolean((entry->flags & 1) != 0));
    }
    if (entry != NULL && entry->kind == 'c') {
        g_variant_builder_add(&props, "{sv}", "toggle-type", g_variant_new_string("checkmark"));
        g_variant_builder_add(&props, "{sv}", "toggle-state", g_variant_new_int32((entry->flags & 2) != 0 ? 1 : 0));
    }
    return g_variant_builder_end(&props);
}

static GVariant *layout_of(int number, int depth) {
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    for (int i = 0; depth != 0 && i < g_tray.menu.count; i++) {
        if (g_tray.menu.entries[i].parent == number) g_variant_builder_add(&children, "v", layout_of(i + 1, depth < 0 ? -1 : depth - 1));
    }
    return g_variant_new("(i@a{sv}av)", number, entry_props(number), &children);
}

static bool known(int number) { return number >= 0 && number <= g_tray.menu.count; }

static void menu_event(int number, const char *type) {
    if (number <= 0 || !known(number) || strcmp(type, "clicked") != 0) return;
    const entry_t *entry = &g_tray.menu.entries[number - 1];
    if ((entry->kind == 'i' || entry->kind == 'c') && (entry->flags & 1) != 0) click(entry->id);
}

static void menu_call(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *method, GVariant *args,
                      GDBusMethodInvocation *call, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    if (strcmp(method, "GetLayout") == 0) {
        int parent, depth;
        g_variant_get(args, "(iias)", &parent, &depth, NULL);
        if (known(parent)) g_dbus_method_invocation_return_value(call, g_variant_new("(u@(ia{sv}av))", g_tray.revision, layout_of(parent, depth)));
        else g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "no such entry");
    } else if (strcmp(method, "GetGroupProperties") == 0) {
        GVariantIter *ids = NULL;
        g_variant_get(args, "(aias)", &ids, NULL);
        GVariantBuilder out;
        g_variant_builder_init(&out, G_VARIANT_TYPE("a(ia{sv})"));
        int id;
        // No ids means all of them.
        bool all = g_variant_iter_n_children(ids) == 0;
        for (id = 0; all && id <= g_tray.menu.count; id++) g_variant_builder_add(&out, "(i@a{sv})", id, entry_props(id));
        while (g_variant_iter_next(ids, "i", &id)) if (known(id)) g_variant_builder_add(&out, "(i@a{sv})", id, entry_props(id));
        g_variant_iter_free(ids);
        g_dbus_method_invocation_return_value(call, g_variant_new("(a(ia{sv}))", &out));
    } else if (strcmp(method, "GetProperty") == 0) {
        int id;
        const char *name;
        g_variant_get(args, "(i&s)", &id, &name);
        GVariant *props = known(id) ? g_variant_ref_sink(entry_props(id)) : NULL;
        GVariant *value = props != NULL ? g_variant_lookup_value(props, name, NULL) : NULL;
        g_dbus_method_invocation_return_value(call, g_variant_new("(v)", value != NULL ? value : g_variant_new_string("")));
        if (value != NULL) g_variant_unref(value);
        if (props != NULL) g_variant_unref(props);
    } else if (strcmp(method, "Event") == 0) {
        int id;
        const char *type;
        g_variant_get(args, "(i&svu)", &id, &type, NULL, NULL);
        menu_event(id, type);
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (strcmp(method, "EventGroup") == 0) {
        GVariantIter *events = NULL;
        g_variant_get(args, "(a(isvu))", &events);
        int id;
        const char *type;
        while (g_variant_iter_next(events, "(i&svu)", &id, &type, NULL, NULL)) menu_event(id, type);
        g_variant_iter_free(events);
        g_dbus_method_invocation_return_value(call, g_variant_new("(ai)", NULL));
    } else if (strcmp(method, "AboutToShow") == 0) {
        g_dbus_method_invocation_return_value(call, g_variant_new("(b)", FALSE));
    } else {
        g_dbus_method_invocation_return_value(call, g_variant_new("(aiai)", NULL, NULL));
    }
}

static GVariant *menu_get(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GError **error, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)error; (void)data;
    if (strcmp(name, "Version") == 0) return g_variant_new_uint32(3);
    if (strcmp(name, "TextDirection") == 0) return g_variant_new_string("ltr");
    if (strcmp(name, "Status") == 0) return g_variant_new_string("normal");
    return g_variant_new_strv(NULL, 0);
}

static const char MENU_XML[] =
    "<node><interface name='com.canonical.dbusmenu'>"
    "<property name='Version' type='u' access='read'/><property name='TextDirection' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/><property name='IconThemePath' type='as' access='read'/>"
    "<method name='GetLayout'><arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='as' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/></method>"
    "<method name='GetGroupProperties'><arg type='ai' direction='in'/><arg type='as' direction='in'/><arg type='a(ia{sv})' direction='out'/></method>"
    "<method name='GetProperty'><arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='out'/></method>"
    "<method name='Event'><arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='EventGroup'><arg type='a(isvu)' direction='in'/><arg type='ai' direction='out'/></method>"
    "<method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>"
    "<method name='AboutToShowGroup'><arg type='ai' direction='in'/><arg type='ai' direction='out'/><arg type='ai' direction='out'/></method>"
    "<signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>"
    "<signal name='ItemsPropertiesUpdated'><arg type='a(ia{sv})'/><arg type='a(ias)'/></signal>"
    "</interface></node>";

// ---- The icon ----

static void item_call(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *method, GVariant *args,
                      GDBusMethodInvocation *call, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    if (strcmp(method, "Activate") == 0) click("");
    if (strcmp(method, "ProvideXdgActivationToken") == 0) {
        const char *token = NULL;
        g_variant_get(args, "(&s)", &token);
        rt_activation_token(token);
    }
    g_dbus_method_invocation_return_value(call, NULL);
}

static GVariant *item_get(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GError **error, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)error; (void)data;
    if (strcmp(name, "Category") == 0) return g_variant_new_string("Communications");
    if (strcmp(name, "Id") == 0) return g_variant_new_string("bloody-teams");
    if (strcmp(name, "Title") == 0) return g_variant_new_string(g_tray.tooltip);
    if (strcmp(name, "Status") == 0) return g_variant_new_string("Active");
    if (strcmp(name, "WindowId") == 0) return g_variant_new_int32(0);
    if (strcmp(name, "ItemIsMenu") == 0) return g_variant_new_boolean(FALSE);
    if (strcmp(name, "Menu") == 0) return g_variant_new_object_path(MENU_PATH);
    if (strcmp(name, "IconPixmap") == 0) return g_variant_ref(g_tray.pixmap);
    if (strcmp(name, "ToolTip") == 0) return g_variant_new("(sa(iiay)ss)", "", NULL, g_tray.tooltip, "");
    if (g_str_has_suffix(name, "Pixmap")) return g_variant_new("a(iiay)", NULL);
    return g_variant_new_string("");
}

static const char ITEM_XML[] =
    "<node><interface name='org.kde.StatusNotifierItem'>"
    "<property name='Category' type='s' access='read'/><property name='Id' type='s' access='read'/><property name='Title' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/><property name='WindowId' type='i' access='read'/><property name='ItemIsMenu' type='b' access='read'/>"
    "<property name='Menu' type='o' access='read'/><property name='IconName' type='s' access='read'/><property name='IconThemePath' type='s' access='read'/>"
    "<property name='IconPixmap' type='a(iiay)' access='read'/><property name='OverlayIconName' type='s' access='read'/>"
    "<property name='OverlayIconPixmap' type='a(iiay)' access='read'/><property name='AttentionIconName' type='s' access='read'/>"
    "<property name='AttentionIconPixmap' type='a(iiay)' access='read'/><property name='AttentionMovieName' type='s' access='read'/>"
    "<property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "<method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='Scroll'><arg type='i' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='ProvideXdgActivationToken'><arg type='s' direction='in'/></method>"
    "<signal name='NewTitle'/><signal name='NewIcon'/><signal name='NewToolTip'/><signal name='NewStatus'><arg type='s'/></signal>"
    "</interface></node>";

static const GDBusInterfaceVTable ITEM_TABLE = { item_call, item_get, NULL, { 0 } };
static const GDBusInterfaceVTable MENU_TABLE = { menu_call, menu_get, NULL, { 0 } };

static guint export(GDBusConnection *bus, const char *path, const char *xml, const GDBusInterfaceVTable *table) {
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(xml, NULL);
    guint id = g_dbus_connection_register_object(bus, path, node->interfaces[0], table, NULL, NULL, NULL);
    g_dbus_node_info_unref(node);
    return id;
}

// The panel started, or started again and forgot every icon.
static void watcher_came(GDBusConnection *bus, const char *name, const char *owner, gpointer data) {
    (void)name; (void)owner; (void)data;
    g_dbus_connection_call(bus, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem", g_variant_new("(s)", g_tray.name),
                           NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, NULL, NULL);
}

typedef struct {
    uint64_t waker;
    const uint8_t *bgra, *tooltip, *menu;
    size_t len, tooltip_len, menu_len;
    uint32_t size;
    bool ok;
} change_t;

// Straight BGRA becomes ARGB in network order.
static GVariant *pixmap_of(const uint8_t *bgra, uint32_t size) {
    size_t len = (size_t)size * size * 4;
    uint8_t *argb = g_malloc(len);
    for (size_t i = 0; i < len; i++) argb[i] = bgra[(i & ~(size_t)3) + 3 - (i & 3)];
    GVariant *bytes = g_variant_new_from_data(G_VARIANT_TYPE("ay"), argb, len, TRUE, g_free, argb);
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(iiay)"));
    g_variant_builder_add(&list, "(ii@ay)", (int)size, (int)size, bytes);
    return g_variant_ref_sink(g_variant_builder_end(&list));
}

static bool fill(const change_t *change) {
    if (change->size > 0) {
        if (change->len != (size_t)change->size * change->size * 4) return false;
        if (g_tray.pixmap != NULL) g_variant_unref(g_tray.pixmap);
        g_tray.pixmap = pixmap_of(change->bgra, change->size);
    }
    g_free(g_tray.tooltip);
    g_tray.tooltip = g_strndup((const char *)change->tooltip, change->tooltip_len);
    free_menu(&g_tray.menu);
    parse_menu(change->menu, change->menu_len, &g_tray.menu);
    g_tray.revision++;
    return g_tray.pixmap != NULL;
}

static void close_tray(void *unused) {
    (void)unused;
    GDBusConnection *bus = rt_bus();
    if (g_tray.watch != 0) g_bus_unwatch_name(g_tray.watch);
    if (g_tray.item != 0) g_dbus_connection_unregister_object(bus, g_tray.item);
    if (g_tray.menu_object != 0) g_dbus_connection_unregister_object(bus, g_tray.menu_object);
    // The panel takes the icon away when the name is gone.
    if (g_tray.own != 0) g_bus_unown_name(g_tray.own);
    g_free(g_tray.name);
    g_free(g_tray.tooltip);
    if (g_tray.pixmap != NULL) g_variant_unref(g_tray.pixmap);
    free_menu(&g_tray.menu);
    memset(&g_tray, 0, sizeof(g_tray));
}

static bool has_watcher(GDBusConnection *bus) {
    GVariant *answer = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                                                   g_variant_new("(s)", WATCHER), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    gboolean there = FALSE;
    if (answer != NULL) {
        g_variant_get(answer, "(b)", &there);
        g_variant_unref(answer);
    }
    return there;
}

static void open_tray(void *arg) {
    static int count;
    change_t *change = arg;
    if (g_tray.open) close_tray(NULL);
    GDBusConnection *bus = rt_bus();
    // Without a panel for it the icon would be nowhere, and a window hidden into it lost.
    if (bus == NULL || !has_watcher(bus) || !fill(change)) {
        close_tray(NULL);
        return;
    }
    g_tray.waker = change->waker;
    g_tray.name = g_strdup_printf("org.kde.StatusNotifierItem-%d-%d", (int)getpid(), ++count);
    g_tray.item = export(bus, ITEM_PATH, ITEM_XML, &ITEM_TABLE);
    g_tray.menu_object = export(bus, MENU_PATH, MENU_XML, &MENU_TABLE);
    if (g_tray.item == 0 || g_tray.menu_object == 0) {
        close_tray(NULL);
        return;
    }
    g_tray.own = g_bus_own_name_on_connection(bus, g_tray.name, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
    g_tray.watch = g_bus_watch_name_on_connection(bus, WATCHER, G_BUS_NAME_WATCHER_FLAGS_NONE, watcher_came, NULL, NULL, NULL);
    g_tray.open = change->ok = true;
}

static void update_tray(void *arg) {
    change_t *change = arg;
    if (!g_tray.open || !fill(change)) return;
    GDBusConnection *bus = rt_bus();
    static const char *const signals[] = { "NewIcon", "NewToolTip", "NewTitle" };
    for (int i = 0; i < 3; i++) g_dbus_connection_emit_signal(bus, NULL, ITEM_PATH, "org.kde.StatusNotifierItem", signals[i], NULL, NULL);
    g_dbus_connection_emit_signal(bus, NULL, MENU_PATH, "com.canonical.dbusmenu", "LayoutUpdated", g_variant_new("(ui)", g_tray.revision, 0), NULL);
    change->ok = true;
}

int32_t rt_desktop_tray_open(uint64_t waker, const uint8_t *bgra, size_t len, uint32_t size, const uint8_t *tooltip, size_t tooltip_len,
                             const uint8_t *menu, size_t menu_len) {
    change_t change = { .waker = waker, .bgra = bgra, .len = len, .size = size, .tooltip = tooltip, .tooltip_len = tooltip_len, .menu = menu, .menu_len = menu_len };
    rt_on_bus_thread(open_tray, &change);
    return change.ok ? 1 : 0;
}

// Size 0 keeps the icon.
int32_t rt_desktop_tray_update(const uint8_t *bgra, size_t len, uint32_t size, const uint8_t *tooltip, size_t tooltip_len, const uint8_t *menu, size_t menu_len) {
    change_t change = { .bgra = bgra, .len = len, .size = size, .tooltip = tooltip, .tooltip_len = tooltip_len, .menu = menu, .menu_len = menu_len };
    rt_on_bus_thread(update_tray, &change);
    return change.ok ? 1 : 0;
}

void rt_desktop_tray_close(void) { rt_on_bus_thread(close_tray, NULL); }

// The id of the next chosen menu item. An empty id is a left click on the icon.
int64_t rt_desktop_tray_next(uint8_t *buf, size_t cap) { return rt_queue_take(&g_clicks, NULL, buf, cap); }

static void describe(const menu_t *menu, int parent, int depth, GString *out) {
    for (int i = 0; i < menu->count; i++) {
        const entry_t *entry = &menu->entries[i];
        if (entry->parent != parent) continue;
        bool line = entry->kind == 's', below = entry->kind == 'm';
        g_string_append_printf(out, "%d %s%s%s %s %s\n", depth, line ? "-" : below ? ">" : "*", entry->flags & 1 ? "on" : "off",
                               entry->flags & 2 ? "+" : "", line || below ? "" : entry->id, line ? "" : entry->label);
        if (below) describe(menu, i + 1, depth + 1, out);
    }
}

// The menu a description builds, one line per entry again, so tests can read it without an icon.
int64_t rt_desktop_tray_describe(const uint8_t *text, size_t len, uint8_t *buf, size_t cap) {
    menu_t menu;
    parse_menu(text, len, &menu);
    GString *out = g_string_new(NULL);
    describe(&menu, 0, 0, out);
    free_menu(&menu);
    int64_t size = rt_give(out->str, buf, cap);
    g_string_free(out, TRUE);
    return size;
}
