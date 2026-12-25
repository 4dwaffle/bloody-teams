// The web views of the sign-in host on Linux: WebKitGTK on a thread of its own that runs GTK's loop.
//
// The contract is that of `../host.cpp`, which `host.blood` drives: commands go in through `rt_webview_post`, events come
// out through `rt_webview_next`. The session speaks the DevTools protocol of Chromium, which WebKit does not have, so the
// few methods it uses are carried out here with WebKit's own means (`call`).
#include "webkit.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define WINDOW_WIDTH 1100
#define WINDOW_HEIGHT 800
#define MAX_VIEWS 8
#define MAX_SIDE 16384
#define HANDLER "bloodyHost"

// Teams on the web supports Safari, which is this engine, but not on Linux.
static const char USER_AGENT[] =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.6 Safari/605.1.15";
static const char PAGE_POLICY[] =
    "<meta http-equiv=\"Content-Security-Policy\" content=\"frame-src https:; object-src 'none'; base-uri 'none'\">";
static const char *const MEDIA_ORIGINS[] = { "https://teams.microsoft.com/", "https://teams.cloud.microsoft/", "https://teams.live.com/" };

enum { NO_LIBRARY = 1, NO_DISPLAY = 2, BAD_ARGUMENT = 3 };

enum {
    EV_READY = 1, EV_FAILED, EV_SOURCE, EV_LOADED, EV_PROCESS_GONE, EV_ANSWER, EV_PROTOCOL, EV_DIALOG_MESSAGE, EV_DIALOG_CLOSED, EV_NEW_WINDOW,
};

enum {
    OP_CREATE = 1, OP_CLOSE_VIEWS, OP_NAVIGATE, OP_RELOAD, OP_MEMORY_LEVEL, OP_RELEASE_MEMORY, OP_CALL, OP_SHOW, OP_HIDE,
    OP_DIALOG_OPEN, OP_DIALOG_POST, OP_DIALOG_RESIZE, OP_DIALOG_CLOSE, OP_QUIT,
};

typedef struct {
    uint32_t op;
    uint64_t target;
    int64_t numbers[6];
    char *texts[4];
} Command;

typedef struct Event {
    uint32_t kind;
    uint64_t target, number;
    char *a, *b;
} Event;

// A script of the session that runs in every new page.
typedef struct Script {
    struct Script *next;
    unsigned id;
    WebKitUserScript *script;
} Script;

typedef struct {
    GtkWidget *window;
    WebKitWebView *web;
    WebKitUserContentManager *content;
    char *secret;
    Script *scripts;
    unsigned next_script;
} View;

typedef struct Dialog {
    struct Dialog *next;
    uint64_t id;
    int mode; // 0 hosted page, 1 Teams on the web
    GtkWidget *window;
    WebKitWebView *web;
    char *url, *secret;
} Dialog;

static pthread_mutex_t g_events_mu = PTHREAD_MUTEX_INITIALIZER;
static GQueue g_events = G_QUEUE_INIT;
static atomic_bool g_visible[MAX_VIEWS];
static atomic_bool g_running;

// Only the thread of the web views touches these.
static View g_views[MAX_VIEWS];
static int g_view_count;
static Dialog *g_dialogs;
static WebKitWebContext *g_context;
static JSCContext *g_json;
static char *g_title;
// Counts creations and closings: a callback of older views finds another number and does nothing.
static uint64_t g_generation;

static void push(uint32_t kind, uint64_t target, uint64_t number, const char *a, const char *b) {
    Event *e = g_new0(Event, 1);
    *e = (Event){ kind, target, number, g_strdup(a ? a : ""), g_strdup(b ? b : "") };
    pthread_mutex_lock(&g_events_mu);
    g_queue_push_tail(&g_events, e);
    pthread_mutex_unlock(&g_events_mu);
}

// ---- JSON ----

static void add_json(GString *out, const char *text) {
    g_string_append_c(out, '"');
    for (const unsigned char *c = (const unsigned char *)(text ? text : ""); *c; c++) {
        if (*c == '"' || *c == '\\') g_string_append_printf(out, "\\%c", *c);
        // U+2028 and U+2029 end a line in older scripts, and `<` may end one in a page.
        else if (*c < 32 || *c == '<') g_string_append_printf(out, "\\u%04x", *c);
        else g_string_append_c(out, (char)*c);
    }
    g_string_append_c(out, '"');
}

static char *json_of(const char *text) {
    GString *out = g_string_new(NULL);
    add_json(out, text);
    return g_string_free(out, FALSE);
}

static JSCValue *member(JSCValue *object, const char *name) {
    return object && jsc_value_is_object(object) ? jsc_value_object_get_property(object, name) : NULL;
}

static char *text_member(JSCValue *object, const char *name) {
    JSCValue *value = member(object, name);
    char *text = value && jsc_value_is_string(value) ? jsc_value_to_string(value) : NULL;
    g_clear_object(&value);
    return text;
}

static bool bool_member(JSCValue *object, const char *name) {
    JSCValue *value = member(object, name);
    bool yes = value && jsc_value_to_boolean(value);
    g_clear_object(&value);
    return yes;
}

static double number_member(JSCValue *object, const char *name, double fallback) {
    JSCValue *value = member(object, name);
    double number = value && jsc_value_is_number(value) ? jsc_value_to_double(value) : fallback;
    g_clear_object(&value);
    return number;
}

// ---- messages of a page ----

// Pages reach the app through one handler of WebKit, which every frame sees and which does not say who speaks. So a page's
// own scripts get closures that add a secret, and only the top frame gets those.
static char *new_secret(void) { return g_uuid_string_random(); }

static WebKitUserContentManager *new_content(GCallback on_message, gpointer data) {
    WebKitUserContentManager *content = webkit_user_content_manager_new();
    g_signal_connect(content, "script-message-received::" HANDLER, on_message, data);
    webkit_user_content_manager_register_script_message_handler(content, HANDLER);
    return content;
}

static WebKitUserScript *add_script(WebKitUserContentManager *content, const char *source, int frames) {
    WebKitUserScript *script = webkit_user_script_new(source, frames, INJECT_AT_START, NULL, NULL);
    webkit_user_content_manager_add_script(content, script);
    return script;
}

// The message as { secret, name, text } when the secret is right.
static JSCValue *trusted_message(void *result, const char *secret) {
    JSCValue *value = webkit_javascript_result_get_js_value(result);
    char *said = text_member(value, "secret");
    bool ok = said && strcmp(said, secret) == 0;
    g_free(said);
    return ok ? value : NULL;
}

// ---- views ----

static int index_of(gpointer data) { return GPOINTER_TO_INT(data); }

static void on_view_message(WebKitUserContentManager *content, void *result, gpointer data) {
    int index = index_of(data);
    if (content != g_views[index].content) return;
    JSCValue *message = trusted_message(result, g_views[index].secret);
    char *name = message ? text_member(message, "name") : NULL, *text = message ? text_member(message, "text") : NULL;
    if (name && text) {
        GString *params = g_string_new("{\"name\":");
        add_json(params, name);
        g_string_append(params, ",\"payload\":");
        add_json(params, text);
        g_string_append(params, ",\"executionContextId\":1}");
        push(EV_PROTOCOL, (uint64_t)index, 0, "Runtime.bindingCalled", params->str);
        g_string_free(params, TRUE);
    }
    g_free(name);
    g_free(text);
}

static void on_uri(WebKitWebView *web, GParamSpec *spec, gpointer data) {
    (void)spec;
    int index = index_of(data);
    if (web == g_views[index].web) push(EV_SOURCE, (uint64_t)index, 0, webkit_web_view_get_uri(web), NULL);
}

static void on_load(WebKitWebView *web, int event, gpointer data) {
    int index = index_of(data);
    if (web != g_views[index].web) return;
    if (event == LOAD_COMMITTED) {
        GString *params = g_string_new("{\"frame\":{\"id\":\"main\",\"loaderId\":\"\",\"url\":");
        add_json(params, webkit_web_view_get_uri(web));
        g_string_append(params, "}}");
        push(EV_PROTOCOL, (uint64_t)index, 0, "Page.frameNavigated", params->str);
        g_string_free(params, TRUE);
    }
    if (event == LOAD_FINISHED) push(EV_LOADED, (uint64_t)index, 0, NULL, NULL);
}

static void on_process_gone(WebKitWebView *web, int reason, gpointer data) {
    (void)data;
    if (reason != ENDED_BY_API) webkit_web_view_reload(web);
}

// A page must not start the installed Teams (`msteams:`) or any other program.
static gboolean on_policy(WebKitWebView *web, void *decision, int type, gpointer data) {
    (void)web; (void)data;
    if (type == POLICY_RESPONSE) return FALSE;
    void *action = webkit_navigation_policy_decision_get_navigation_action(decision);
    const char *uri = action ? webkit_uri_request_get_uri(webkit_navigation_action_get_request(action)) : NULL;
    char *scheme = uri ? g_uri_parse_scheme(uri) : NULL;
    static const char *const allowed[] = { "http", "https", "about", "data", "blob", "javascript" };
    bool ok = scheme == NULL;
    for (size_t i = 0; !ok && i < G_N_ELEMENTS(allowed); i++) ok = g_ascii_strcasecmp(scheme, allowed[i]) == 0;
    g_free(scheme);
    if (ok) return FALSE;
    webkit_policy_decision_ignore(decision);
    return TRUE;
}

static bool is_media_origin(const char *uri) {
    for (size_t i = 0; uri && i < G_N_ELEMENTS(MEDIA_ORIGINS); i++) if (g_str_has_prefix(uri, MEDIA_ORIGINS[i])) return true;
    return false;
}

static gboolean on_permission(WebKitWebView *web, void *request, gpointer data) {
    bool media = data != NULL && G_TYPE_CHECK_INSTANCE_TYPE(request, webkit_user_media_permission_request_get_type());
    if (media && is_media_origin(webkit_web_view_get_uri(web))) webkit_permission_request_allow(request);
    else webkit_permission_request_deny(request);
    return TRUE;
}

static gboolean on_popup_close(GtkWidget *web, gpointer window) {
    (void)web;
    gtk_widget_destroy(window);
    return TRUE;
}

static void on_popup_ready(GtkWidget *web, gpointer window) {
    gtk_widget_show(web);
    gtk_window_present(window);
}

// A window the sign-in opens, as some companies' pages do.
static GtkWidget *on_popup(WebKitWebView *web, void *action, gpointer data) {
    (void)action; (void)data;
    GtkWidget *popup = webkit_web_view_new_with_related_view(web);
    GtkWidget *window = gtk_window_new(WINDOW_TOPLEVEL);
    gtk_window_set_title(window, g_title);
    gtk_window_set_default_size(window, WINDOW_WIDTH / 2, WINDOW_HEIGHT * 3 / 4);
    gtk_container_add(window, popup);
    g_signal_connect(popup, "ready-to-show", G_CALLBACK(on_popup_ready), window);
    g_signal_connect(popup, "close", G_CALLBACK(on_popup_close), window);
    g_signal_connect(popup, "decide-policy", G_CALLBACK(on_policy), NULL);
    g_signal_connect(popup, "permission-request", G_CALLBACK(on_permission), NULL);
    return popup;
}

// A hidden page would lose its timers, and with them the connection for new messages.
static void keep_awake(WebKitSettings *settings) {
    static const char *const off[] = { "HiddenPageDOMTimerThrottling", "HiddenPageDOMTimerThrottlingAutoIncreases", "HiddenPageCSSAnimationSuspension", "PageVisibilityBasedProcessSuppression" };
    WebKitFeatureList *features = webkit_settings_get_all_features();
    for (gsize i = 0; i < webkit_feature_list_get_length(features); i++) {
        WebKitFeature *feature = webkit_feature_list_get(features, i);
        for (size_t k = 0; k < G_N_ELEMENTS(off); k++) {
            if (strcmp(webkit_feature_get_identifier(feature), off[k]) == 0) webkit_settings_set_feature_enabled(settings, feature, FALSE);
        }
    }
    webkit_feature_list_unref(features);
}

static WebKitWebView *new_web(WebKitUserContentManager *content) {
    WebKitWebView *web = g_object_new(webkit_web_view_get_type(), "web-context", g_context, "user-content-manager", content, NULL);
    WebKitSettings *settings = webkit_web_view_get_settings(web);
    webkit_settings_set_user_agent(settings, USER_AGENT);
    webkit_settings_set_hardware_acceleration_policy(settings, ACCELERATION_NEVER);
    keep_awake(settings);
    g_signal_connect(web, "decide-policy", G_CALLBACK(on_policy), NULL);
    return web;
}

static void close_view(View *view) {
    while (view->scripts) {
        Script *script = view->scripts;
        view->scripts = script->next;
        webkit_user_script_unref(script->script);
        g_free(script);
    }
    WebKitWebView *web = view->web;
    view->web = NULL;
    // Destroying the widget ends its web process.
    if (web) gtk_widget_destroy((GtkWidget *)web);
    g_clear_object(&view->content);
    g_free(view->secret);
    view->secret = NULL;
}

static void close_dialog(uint64_t id);

static void close_views(void) {
    g_generation++;
    for (int i = 0; i < g_view_count; i++) close_view(&g_views[i]);
    // Without the context the network process ends too.
    if (!g_dialogs) g_clear_object(&g_context);
}

static void open_context(const char *folder) {
    char *cache = g_build_filename(folder, "cache", NULL), *cookies = g_build_filename(folder, "cookies.sqlite", NULL);
    g_mkdir_with_parents(folder, 0700);
    void *manager = webkit_website_data_manager_new("base-data-directory", folder, "base-cache-directory", cache, NULL);
    g_context = webkit_web_context_new_with_website_data_manager(manager);
    g_object_unref(manager);
    WebKitCookieManager *jar = webkit_web_context_get_cookie_manager(g_context);
    webkit_cookie_manager_set_persistent_storage(jar, cookies, COOKIES_IN_SQLITE);
    // The silent sign-in runs in a hidden frame of another site.
    webkit_cookie_manager_set_accept_policy(jar, COOKIES_ACCEPT_ALWAYS);
    g_free(cookies);
    g_free(cache);
}

static void create_all(const char *folder, const char *urls) {
    while (g_dialogs) close_dialog(g_dialogs->id);
    close_views();
    open_context(folder);
    char **each = g_strsplit(urls, "\n", -1);
    for (int i = 0; i < g_view_count; i++) {
        View *view = &g_views[i];
        gpointer index = GINT_TO_POINTER(i);
        view->secret = new_secret();
        view->content = new_content(G_CALLBACK(on_view_message), index);
        view->web = new_web(view->content);
        g_signal_connect(view->web, "notify::uri", G_CALLBACK(on_uri), index);
        g_signal_connect(view->web, "load-changed", G_CALLBACK(on_load), index);
        g_signal_connect(view->web, "web-process-terminated", G_CALLBACK(on_process_gone), NULL);
        g_signal_connect(view->web, "create", G_CALLBACK(on_popup), NULL);
        g_signal_connect(view->web, "permission-request", G_CALLBACK(on_permission), NULL);
        gtk_container_add(view->window, (GtkWidget *)view->web);
        gtk_widget_show((GtkWidget *)view->web);
        if (i < (int)g_strv_length(each)) webkit_web_view_load_uri(view->web, each[i]);
    }
    g_strfreev(each);
    push(EV_READY, 0, 0, NULL, NULL);
}

// ---- the methods of the protocol ----

typedef struct {
    uint64_t id, generation;
    char *expression;
    int left; // cookies that are still written
} Call;

static void answer(uint64_t id, const char *json) { push(EV_ANSWER, 1, id, json, NULL); }

static void refuse(uint64_t id, int code, const char *message) {
    char *text = json_of(message), *json = g_strdup_printf("{\"code\":%d,\"message\":%s}", code, text);
    push(EV_ANSWER, 0, id, json, message);
    g_free(json);
    g_free(text);
}

static void free_call(Call *call) {
    g_free(call->expression);
    g_free(call);
}

// What a script that is no expression left as its value, read back.
static void on_evaluated(GObject *web, GAsyncResult *result, gpointer data) {
    Call *call = data;
    GError *error = NULL;
    JSCValue *value = webkit_web_view_evaluate_javascript_finish((WebKitWebView *)web, result, &error);
    if (value) {
        char *json = jsc_value_to_json(value, 0);
        char *out = json ? g_strdup_printf("{\"result\":{\"value\":%s}}", json) : g_strdup("{\"result\":{\"type\":\"undefined\"}}");
        answer(call->id, out);
        g_free(out);
        g_free(json);
        g_object_unref(value);
    } else if (g_strcmp0(g_quark_to_string(error->domain), "WebKitJavascriptError") == 0 && strstr(error->message, "nsupported result type")) {
        // It ran; only its value, a function or a promise for example, cannot leave the page.
        answer(call->id, "{\"result\":{\"type\":\"undefined\"}}");
    } else {
        char *text = json_of(error->message);
        char *out = g_strdup_printf("{\"result\":{\"type\":\"undefined\"},\"exceptionDetails\":{\"text\":\"Uncaught\",\"exception\":{\"description\":%s}}}", text);
        answer(call->id, out);
        g_free(out);
        g_free(text);
    }
    g_clear_error(&error);
    free_call(call);
}

static void on_called(GObject *web, GAsyncResult *result, gpointer data) {
    Call *call = data;
    GError *error = NULL;
    JSCValue *value = webkit_web_view_call_async_javascript_function_finish((WebKitWebView *)web, result, &error);
    if (value) {
        char *json = jsc_value_to_string(value);
        answer(call->id, json);
        g_free(json);
        g_object_unref(value);
    } else if (strstr(error->message, "SyntaxError") && call->generation == g_generation) {
        // Statements instead of an expression. They did not run yet.
        webkit_web_view_evaluate_javascript((WebKitWebView *)web, call->expression, -1, NULL, NULL, NULL, on_evaluated, call);
        g_error_free(error);
        return;
    } else {
        // The page went away meanwhile, for the most part.
        refuse(call->id, -32000, error->message);
    }
    g_clear_error(&error);
    free_call(call);
}

// `Runtime.evaluate` with `awaitPromise` and `returnByValue`. The answer has the shape of Chromium's, and so has the reason
// for a page that is not ready to give its storage yet: the session looks for it.
static void evaluate(WebKitWebView *web, uint64_t id, JSCValue *params) {
    char *expression = text_member(params, "expression");
    if (!expression) {
        refuse(id, -32602, "Invalid parameters");
        return;
    }
    g_strchomp(expression);
    size_t len = strlen(expression);
    while (len > 0 && (expression[len - 1] == ';' || g_ascii_isspace(expression[len - 1]))) expression[--len] = 0;
    // The line break ends a comment on the last line.
    char *body = g_strconcat(
        "let v; try { v = await (", expression, "\n); } catch (e) {"
        " const say = e instanceof Error || (e && e.name && e.message) ? (e.name === 'SecurityError' ? 'Error: Access is denied for this document. ' : '') + String(e) + (e.stack ? '\\n    at ' + e.stack : '') : undefined;"
        " return JSON.stringify({ result: { type: typeof e }, exceptionDetails: { text: 'Uncaught' + (say === undefined ? ' ' + String(e) : ''), exception: { description: say } } }); }"
        " if (v === undefined || typeof v === 'function' || typeof v === 'symbol') return '{\"result\":{\"type\":\"undefined\"}}';"
        " return JSON.stringify({ result: { type: typeof v, value: v } });", NULL);
    Call *call = g_new0(Call, 1);
    *call = (Call){ .id = id, .generation = g_generation, .expression = expression };
    webkit_web_view_call_async_javascript_function(web, body, -1, NULL, NULL, NULL, NULL, on_called, call);
    g_free(body);
}

// Gives the page `window[name](text)`, now and in every page to come.
static void add_binding(View *view, uint64_t id, JSCValue *params) {
    char *name = text_member(params, "name");
    if (!name) {
        refuse(id, -32602, "Invalid parameters");
        return;
    }
    char *quoted = json_of(name);
    char *source = g_strdup_printf("(() => { const to = window.webkit.messageHandlers." HANDLER ", post = to.postMessage.bind(to);"
                                   " Object.defineProperty(window, %s, { configurable: true, writable: true, value: (text) => { post({ secret: '%s', name: %s, text: String(text) }); } }); })()",
                                   quoted, view->secret, quoted);
    webkit_user_script_unref(add_script(view->content, source, INJECT_TOP_FRAME));
    webkit_web_view_evaluate_javascript(view->web, source, -1, NULL, NULL, NULL, NULL, NULL);
    g_free(source);
    g_free(quoted);
    g_free(name);
    answer(id, "{}");
}

static void add_page_script(View *view, uint64_t id, JSCValue *params) {
    char *source = text_member(params, "source");
    if (!source) {
        refuse(id, -32602, "Invalid parameters");
        return;
    }
    Script *script = g_new0(Script, 1);
    *script = (Script){ view->scripts, ++view->next_script, add_script(view->content, source, INJECT_ALL_FRAMES) };
    view->scripts = script;
    char *json = g_strdup_printf("{\"identifier\":\"%u\"}", script->id);
    answer(id, json);
    g_free(json);
    g_free(source);
}

static void remove_page_script(View *view, uint64_t id, JSCValue *params) {
    char *wanted = text_member(params, "identifier");
    unsigned number = wanted ? (unsigned)strtoul(wanted, NULL, 10) : 0;
    g_free(wanted);
    for (Script **slot = &view->scripts; *slot; slot = &(*slot)->next) {
        Script *script = *slot;
        if (script->id != number) continue;
        *slot = script->next;
        webkit_user_content_manager_remove_script(view->content, script->script);
        webkit_user_script_unref(script->script);
        g_free(script);
        answer(id, "{}");
        return;
    }
    refuse(id, -32602, "Script not found");
}

static const char *const SAME_SITE[] = { "None", "Lax", "Strict" };

static void on_cookies(GObject *jar, GAsyncResult *result, gpointer data) {
    Call *call = data;
    GError *error = NULL;
    GList *cookies = webkit_cookie_manager_get_all_cookies_finish((WebKitCookieManager *)jar, result, &error);
    if (error) {
        refuse(call->id, -32000, error->message);
        g_error_free(error);
        free_call(call);
        return;
    }
    GString *out = g_string_new("{\"cookies\":[");
    for (GList *at = cookies; at; at = at->next) {
        SoupCookie *cookie = at->data;
        GDateTime *expires = soup_cookie_get_expires(cookie);
        const char *name = soup_cookie_get_name(cookie), *value = soup_cookie_get_value(cookie);
        int same_site = soup_cookie_get_same_site_policy(cookie);
        g_string_append(out, at == cookies ? "{\"name\":" : ",{\"name\":");
        add_json(out, name);
        g_string_append(out, ",\"value\":");
        add_json(out, value);
        g_string_append(out, ",\"domain\":");
        add_json(out, soup_cookie_get_domain(cookie));
        g_string_append(out, ",\"path\":");
        add_json(out, soup_cookie_get_path(cookie));
        g_string_append_printf(out, ",\"expires\":%" G_GINT64_FORMAT ",\"size\":%zu,\"httpOnly\":%s,\"secure\":%s,\"session\":%s,\"sameSite\":\"%s\"}",
                               expires ? g_date_time_to_unix(expires) : (gint64)-1, strlen(name) + strlen(value), soup_cookie_get_http_only(cookie) ? "true" : "false",
                               soup_cookie_get_secure(cookie) ? "true" : "false", expires ? "false" : "true", SAME_SITE[same_site >= 0 && same_site < 3 ? same_site : 0]);
    }
    g_string_append(out, "]}");
    answer(call->id, out->str);
    g_string_free(out, TRUE);
    g_list_free_full(cookies, (GDestroyNotify)soup_cookie_free);
    free_call(call);
}

static void cookie_done(Call *call) {
    if (--call->left > 0) return;
    if (call->expression) refuse(call->id, -32000, call->expression);
    else answer(call->id, "{}");
    free_call(call);
}

static void on_cookie_set(GObject *jar, GAsyncResult *result, gpointer data) {
    Call *call = data;
    GError *error = NULL;
    if (!webkit_cookie_manager_add_cookie_finish((WebKitCookieManager *)jar, result, &error) && !call->expression) {
        call->expression = g_strdup(error ? error->message : "the cookie was refused");
    }
    g_clear_error(&error);
    cookie_done(call);
}

static void set_cookies(uint64_t id, JSCValue *params) {
    WebKitCookieManager *jar = webkit_web_context_get_cookie_manager(g_context);
    JSCValue *list = member(params, "cookies");
    unsigned count = (unsigned)number_member(list, "length", 0);
    Call *call = g_new0(Call, 1);
    // One more than cookies, so that the answer comes once, also without any.
    *call = (Call){ .id = id, .left = 1 };
    for (unsigned i = 0; i < count; i++) {
        JSCValue *item = jsc_value_object_get_property_at_index(list, i);
        char *name = text_member(item, "name"), *value = text_member(item, "value"), *domain = text_member(item, "domain"), *path = text_member(item, "path");
        char *same_site = text_member(item, "sameSite");
        if (!domain) {
            // Chromium takes the host of the address instead.
            char *url = text_member(item, "url");
            GUri *uri = url ? g_uri_parse(url, G_URI_FLAGS_NONE, NULL) : NULL;
            domain = uri ? g_strdup(g_uri_get_host(uri)) : NULL;
            if (uri) g_uri_unref(uri);
            g_free(url);
        }
        if (name && value && domain) {
            SoupCookie *cookie = soup_cookie_new(name, value, domain, path ? path : "/", -1);
            double expires = number_member(item, "expires", -1);
            GDateTime *when = expires > 0 ? g_date_time_new_from_unix_utc((gint64)expires) : NULL;
            if (when) {
                soup_cookie_set_expires(cookie, when);
                g_date_time_unref(when);
            }
            soup_cookie_set_secure(cookie, bool_member(item, "secure"));
            soup_cookie_set_http_only(cookie, bool_member(item, "httpOnly"));
            for (int k = 0; same_site && k < 3; k++) if (strcmp(same_site, SAME_SITE[k]) == 0) soup_cookie_set_same_site_policy(cookie, k);
            call->left++;
            webkit_cookie_manager_add_cookie(jar, cookie, NULL, on_cookie_set, call);
            soup_cookie_free(cookie);
        }
        g_free(same_site);
        g_free(path);
        g_free(domain);
        g_free(value);
        g_free(name);
        g_object_unref(item);
    }
    g_clear_object(&list);
    cookie_done(call);
}

static void run_call(View *view, uint64_t id, const char *method, const char *params_json) {
    if (!view->web) {
        push(EV_ANSWER, 0, id, NULL, "Operation aborted");
        return;
    }
    // Not before the first web view: a context of its own that comes first leaves WebKit deaf to its processes.
    if (!g_json) g_json = jsc_context_new();
    JSCValue *params = jsc_value_new_from_json(g_json, params_json[0] ? params_json : "{}");
    if (strcmp(method, "Runtime.evaluate") == 0) {
        evaluate(view->web, id, params);
    } else if (strcmp(method, "Runtime.addBinding") == 0) {
        add_binding(view, id, params);
    } else if (strcmp(method, "Page.addScriptToEvaluateOnNewDocument") == 0) {
        add_page_script(view, id, params);
    } else if (strcmp(method, "Page.removeScriptToEvaluateOnNewDocument") == 0) {
        remove_page_script(view, id, params);
    } else if (strcmp(method, "Page.navigate") == 0) {
        char *url = text_member(params, "url");
        if (url) webkit_web_view_load_uri(view->web, url);
        g_free(url);
        answer(id, "{\"frameId\":\"main\"}");
    } else if (strcmp(method, "Page.reload") == 0) {
        webkit_web_view_reload(view->web);
        answer(id, "{}");
    } else if (strcmp(method, "Storage.getCookies") == 0) {
        Call *call = g_new0(Call, 1);
        call->id = id;
        webkit_cookie_manager_get_all_cookies(webkit_web_context_get_cookie_manager(g_context), NULL, on_cookies, call);
    } else if (strcmp(method, "Storage.setCookies") == 0) {
        set_cookies(id, params);
    } else if (g_str_has_suffix(method, ".enable") || g_str_has_suffix(method, ".disable")) {
        // The events of the shim always come.
        answer(id, "{}");
    } else {
        char *message = g_strdup_printf("'%s' wasn't found", method);
        refuse(id, -32601, message);
        g_free(message);
    }
    g_clear_object(&params);
}

// ---- dialogs ----

static Dialog *find_dialog(uint64_t id) {
    Dialog *d = g_dialogs;
    while (d && d->id != id) d = d->next;
    return d;
}

static void close_dialog(uint64_t id) {
    Dialog **at = &g_dialogs;
    while (*at && (*at)->id != id) at = &(*at)->next;
    Dialog *d = *at;
    if (!d) return;
    *at = d->next;
    gtk_widget_destroy(d->window);
    g_free(d->url);
    g_free(d->secret);
    g_free(d);
    push(EV_DIALOG_CLOSED, id, 0, NULL, NULL);
}

static uint64_t id_of(gpointer data) { return (uint64_t)GPOINTER_TO_SIZE(data); }

static gboolean close_later(gpointer data) {
    close_dialog(id_of(data));
    return G_SOURCE_REMOVE;
}

static gboolean on_dialog_delete(GtkWidget *window, void *event, gpointer data) {
    (void)window; (void)event;
    g_idle_add(close_later, data);
    return TRUE;
}

static gboolean on_dialog_key(GtkWidget *window, const void *event, gpointer data) {
    (void)window;
    unsigned key = 0;
    if (!gdk_event_get_keyval(event, &key) || key != 0xff1b) return FALSE; // Escape
    g_idle_add(close_later, data);
    return TRUE;
}

static void on_dialog_message(WebKitUserContentManager *content, void *result, gpointer data) {
    (void)content;
    Dialog *d = find_dialog(id_of(data));
    JSCValue *message = d ? trusted_message(result, d->secret) : NULL;
    if (!message) return;
    // Only the page that was asked for may talk to the app.
    const char *uri = webkit_web_view_get_uri(d->web);
    bool accepted = d->mode == 0 ? g_strcmp0(uri, d->url) == 0 : is_media_origin(uri);
    char *text = accepted ? text_member(message, "text") : NULL;
    if (text) push(EV_DIALOG_MESSAGE, d->id, 0, text, NULL);
    g_free(text);
}

static GtkWidget *on_dialog_popup(WebKitWebView *web, void *action, gpointer data) {
    (void)web;
    const char *uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
    if (uri) push(EV_NEW_WINDOW, id_of(data), 0, uri, NULL);
    return NULL;
}

static int side_of(int64_t points) { return (int)(points < 1 ? 1 : points > MAX_SIDE ? MAX_SIDE : points); }

// The interface WebView2 gives a page, which the app's pages speak.
static char *dialog_script(const char *secret) {
    return g_strdup_printf(
        "(() => { const to = window.webkit.messageHandlers." HANDLER ", post = to.postMessage.bind(to), listeners = [];"
        " const webview = { postMessage: (text) => { post({ secret: '%s', name: '', text: String(text) }); },"
        " addEventListener: (kind, listener) => { if (kind === 'message') listeners.push(listener); },"
        " removeEventListener: (kind, listener) => { const at = listeners.indexOf(listener); if (at >= 0) listeners.splice(at, 1); } };"
        " window.chrome = Object.assign(window.chrome || {}, { webview });"
        " Object.defineProperty(window, '__bloodyDeliver', { value: (secret, data) => { if (secret === '%s') for (const listener of [...listeners]) listener({ data }); } }); })()",
        secret, secret);
}

static void open_dialog(const Command *c) {
    if (!g_context) {
        push(EV_DIALOG_CLOSED, c->target, 0, NULL, NULL);
        return;
    }
    gpointer id = GSIZE_TO_POINTER((gsize)c->target);
    Dialog *d = g_new0(Dialog, 1);
    *d = (Dialog){ .next = g_dialogs, .id = c->target, .mode = (int)c->numbers[0], .url = g_strdup(c->texts[1]), .secret = new_secret() };
    g_dialogs = d;
    WebKitUserContentManager *content = new_content(G_CALLBACK(on_dialog_message), id);
    char *source = dialog_script(d->secret);
    webkit_user_script_unref(add_script(content, source, INJECT_TOP_FRAME));
    g_free(source);
    if (d->mode != 0 && c->texts[3][0]) webkit_user_script_unref(add_script(content, c->texts[3], INJECT_TOP_FRAME));
    d->web = new_web(content);
    g_object_unref(content);
    d->window = gtk_window_new(WINDOW_TOPLEVEL);
    gtk_window_set_title(d->window, c->texts[0]);
    gtk_window_set_default_size(d->window, side_of(c->numbers[1]), side_of(c->numbers[2]));
    g_signal_connect(d->window, "delete-event", G_CALLBACK(on_dialog_delete), id);
    if (d->mode == 0) g_signal_connect(d->window, "key-press-event", G_CALLBACK(on_dialog_key), id);
    g_signal_connect(d->web, "create", G_CALLBACK(on_dialog_popup), id);
    g_signal_connect(d->web, "permission-request", G_CALLBACK(on_permission), d->mode != 0 ? id : NULL);
    if (d->mode != 0) {
        webkit_settings_set_enable_media_stream(webkit_web_view_get_settings(d->web), TRUE);
        webkit_settings_set_enable_webrtc(webkit_web_view_get_settings(d->web), TRUE);
    }
    uint32_t rgb = (uint32_t)c->numbers[3];
    GdkRGBA color = { ((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, 1.0 };
    webkit_web_view_set_background_color(d->web, &color);
    gtk_container_add(d->window, (GtkWidget *)d->web);
    gtk_widget_show((GtkWidget *)d->web);
    gtk_window_present(d->window);
    if (d->mode != 0) {
        webkit_web_view_load_uri(d->web, d->url);
        return;
    }
    // The page gets its https address without a server. Its policy, a header elsewhere, stands at the top of the head.
    const char *head = strstr(c->texts[2], "<head>");
    size_t at = head ? (size_t)(head - c->texts[2]) + strlen("<head>") : 0;
    GString *html = g_string_new_len(c->texts[2], (gssize)at);
    g_string_append(html, PAGE_POLICY);
    g_string_append(html, c->texts[2] + at);
    webkit_web_view_load_html(d->web, html->str, d->url);
    g_string_free(html, TRUE);
}

static void post_dialog(const Dialog *d, const char *json) {
    char *source = g_strdup_printf("window.__bloodyDeliver && window.__bloodyDeliver('%s', %s)", d->secret, json);
    webkit_web_view_evaluate_javascript(d->web, source, -1, NULL, NULL, NULL, NULL, NULL);
    g_free(source);
}

// ---- the thread ----

static void show_view(int index, bool visible) {
    if (visible) gtk_window_present(g_views[index].window);
    else gtk_widget_hide(g_views[index].window);
    atomic_store(&g_visible[index], visible);
}

static gboolean on_view_delete(GtkWidget *window, void *event, gpointer data) {
    (void)window; (void)event;
    show_view(index_of(data), false);
    return TRUE;
}

static void close_everything(void) {
    while (g_dialogs) close_dialog(g_dialogs->id);
    close_views();
}

static void run(const Command *c) {
    View *view = c->target < (uint64_t)g_view_count ? &g_views[c->target] : NULL;
    Dialog *d = c->op >= OP_DIALOG_POST && c->op <= OP_DIALOG_RESIZE ? find_dialog(c->target) : NULL;
    switch (c->op) {
        case OP_CREATE: create_all(c->texts[0], c->texts[2]); break;
        case OP_CLOSE_VIEWS: close_everything(); break;
        case OP_NAVIGATE: if (view && view->web) webkit_web_view_load_uri(view->web, c->texts[0]); break;
        case OP_RELOAD: if (view && view->web) webkit_web_view_reload(view->web); break;
        // WebKit watches the memory of its processes itself and takes no orders.
        case OP_MEMORY_LEVEL: case OP_RELEASE_MEMORY: break;
        case OP_CALL: if (view) run_call(view, (uint64_t)c->numbers[0], c->texts[0], c->texts[1]); break;
        case OP_SHOW: if (view) show_view((int)c->target, true); break;
        case OP_HIDE: if (view) show_view((int)c->target, false); break;
        case OP_DIALOG_OPEN: open_dialog(c); break;
        case OP_DIALOG_POST: if (d) post_dialog(d, c->texts[0]); break;
        case OP_DIALOG_RESIZE:
            if (d) {
                int width = 0, height = 0;
                gtk_window_get_size(d->window, &width, &height);
                gtk_window_resize(d->window, c->numbers[0] < 0 ? width : side_of(c->numbers[0]), c->numbers[1] < 0 ? height : side_of(c->numbers[1]));
            }
            break;
        case OP_DIALOG_CLOSE: close_dialog(c->target); break;
        default: break;
    }
}

static gboolean run_command(gpointer data) {
    Command *c = data;
    run(c);
    for (int i = 0; i < 4; i++) g_free(c->texts[i]);
    g_free(c);
    return G_SOURCE_REMOVE;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    bool done;
    int32_t code;
    char *title;
    int views;
} Request;

static void finish(Request *r, int32_t code) {
    pthread_mutex_lock(&r->mu);
    r->code = code;
    r->done = true;
    pthread_cond_signal(&r->cond);
    pthread_mutex_unlock(&r->mu);
}

static int32_t wait_for(Request *r) {
    pthread_mutex_lock(&r->mu);
    while (!r->done) pthread_cond_wait(&r->cond, &r->mu);
    pthread_mutex_unlock(&r->mu);
    return r->code;
}

static gboolean begin(gpointer data) {
    Request *r = data;
    g_free(g_title);
    g_title = r->title;
    for (int i = 0; i < r->views; i++) {
        g_views[i].window = gtk_window_new(WINDOW_TOPLEVEL);
        gtk_window_set_title(g_views[i].window, g_title);
        gtk_window_set_default_size(g_views[i].window, WINDOW_WIDTH, WINDOW_HEIGHT);
        g_signal_connect(g_views[i].window, "delete-event", G_CALLBACK(on_view_delete), GINT_TO_POINTER(i));
    }
    g_view_count = r->views;
    finish(r, 0);
    return G_SOURCE_REMOVE;
}

static gboolean end(gpointer data) {
    close_everything();
    for (int i = 0; i < g_view_count; i++) {
        gtk_widget_destroy(g_views[i].window);
        g_views[i].window = NULL;
        atomic_store(&g_visible[i], false);
    }
    g_view_count = 0;
    finish(data, 0);
    return G_SOURCE_REMOVE;
}

// GTK and WebKit belong to the thread that starts them, for the life of the program. So it stays when the host stops.
static void *thread_main(void *raw) {
    Request *r = raw;
    if (!webkit_open()) {
        finish(r, NO_LIBRARY);
        return NULL;
    }
    if (!gtk_init_check(NULL, NULL)) {
        finish(r, NO_DISPLAY);
        return NULL;
    }
    finish(r, 0);
    gtk_main();
    return NULL;
}

// Starts the thread with `views` hidden windows. 0, or what stopped it.
int32_t rt_webview_start(const uint8_t *title, size_t title_len, const uint8_t *loader, size_t loader_len, uint32_t views) {
    (void)loader;
    (void)loader_len;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static bool started;
    if (views == 0 || views > MAX_VIEWS || atomic_load(&g_running)) return BAD_ARGUMENT;
    pthread_mutex_lock(&mu);
    int32_t code = 0;
    if (!started) {
        Request r = { .mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
        pthread_t thread;
        if (pthread_create(&thread, NULL, thread_main, &r) == 0) {
            pthread_detach(thread);
            code = wait_for(&r);
        } else {
            code = BAD_ARGUMENT;
        }
        started = code == 0;
    }
    if (code == 0) {
        Request r = { .mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .title = g_strndup((const char *)title, title_len), .views = (int)views };
        g_idle_add_full(G_PRIORITY_DEFAULT, begin, &r, NULL);
        code = wait_for(&r);
        atomic_store(&g_running, code == 0);
    }
    pthread_mutex_unlock(&mu);
    return code;
}

// Queues one command. `numbers` and the texts depend on `op`. 0 when the host does not run.
int32_t rt_webview_post(uint32_t op, uint64_t target, const int64_t *numbers, size_t numbers_len, const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                        const uint8_t *c, size_t c_len, const uint8_t *d, size_t d_len) {
    if (!atomic_load(&g_running)) return 0;
    Command *command = g_new0(Command, 1);
    command->op = op;
    command->target = target;
    for (size_t i = 0; i < 6 && i < numbers_len; i++) command->numbers[i] = numbers[i];
    command->texts[0] = g_strndup(a_len ? (const char *)a : "", a_len);
    command->texts[1] = g_strndup(b_len ? (const char *)b : "", b_len);
    command->texts[2] = g_strndup(c_len ? (const char *)c : "", c_len);
    command->texts[3] = g_strndup(d_len ? (const char *)d : "", d_len);
    // One source for each keeps their order.
    g_idle_add_full(G_PRIORITY_DEFAULT, run_command, command, NULL);
    return 1;
}

int32_t rt_webview_visible(uint32_t view) { return view < MAX_VIEWS && atomic_load(&g_visible[view]) ? 1 : 0; }

// Fills { kind, target, number, bytes of a, bytes of b, token }. The token goes to `rt_webview_take`.
int32_t rt_webview_next(uint64_t *info, size_t len) {
    pthread_mutex_lock(&g_events_mu);
    Event *e = g_queue_pop_head(&g_events);
    pthread_mutex_unlock(&g_events_mu);
    if (!e) return 0;
    uint64_t all[6] = { e->kind, e->target, e->number, strlen(e->a), strlen(e->b), (uint64_t)(uintptr_t)e };
    for (size_t i = 0; i < len && i < 6; i++) info[i] = all[i];
    return 1;
}

// Copies the texts of an event and frees it.
void rt_webview_take(uint64_t token, uint8_t *a, size_t a_len, uint8_t *b, size_t b_len) {
    Event *e = (Event *)(uintptr_t)token;
    if (!e) return;
    if (a_len > 0 && a_len <= strlen(e->a)) memcpy(a, e->a, a_len);
    if (b_len > 0 && b_len <= strlen(e->b)) memcpy(b, e->b, b_len);
    g_free(e->a);
    g_free(e->b);
    g_free(e);
}

// Closes everything and waits for it.
void rt_webview_stop(void) {
    if (!atomic_exchange(&g_running, false)) return;
    Request r = { .mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    g_idle_add_full(G_PRIORITY_DEFAULT, end, &r, NULL);
    (void)wait_for(&r);
}
