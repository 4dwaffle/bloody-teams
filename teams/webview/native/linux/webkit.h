// GTK 3, WebKitGTK (webkit2gtk-4.1), JavaScriptCore and libsoup, opened when the first web view is wanted. Without them the
// program still starts: it only cannot sign in, and says which library is missing. Only what the shims call is declared.
#pragma once
#include <dlfcn.h>
#include <gio/gio.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct GtkWidget GtkWidget;
typedef struct WebKitWebView WebKitWebView;
typedef struct WebKitWebContext WebKitWebContext;
typedef struct WebKitUserContentManager WebKitUserContentManager;
typedef struct WebKitUserScript WebKitUserScript;
typedef struct WebKitSettings WebKitSettings;
typedef struct WebKitCookieManager WebKitCookieManager;
typedef struct WebKitFeature WebKitFeature;
typedef struct WebKitFeatureList WebKitFeatureList;
typedef struct JSCContext JSCContext;
typedef struct JSCValue JSCValue;
typedef struct SoupCookie SoupCookie;
typedef struct { double red, green, blue, alpha; } GdkRGBA;

enum { LOAD_STARTED, LOAD_REDIRECTED, LOAD_COMMITTED, LOAD_FINISHED };
enum { INJECT_ALL_FRAMES, INJECT_TOP_FRAME };
enum { INJECT_AT_START };
enum { POLICY_NAVIGATION, POLICY_NEW_WINDOW, POLICY_RESPONSE };
enum { COOKIES_ACCEPT_ALWAYS };
enum { COOKIES_IN_SQLITE = 1 };
enum { ACCELERATION_NEVER = 2 };
enum { WINDOW_TOPLEVEL };
enum { ENDED_BY_API = 2 };

#define WEBKIT_FUNCTIONS(X) \
    X(int, gtk_init_check, (int *, char ***)) \
    X(void, gtk_main, (void)) \
    X(GtkWidget *, gtk_window_new, (int)) \
    X(void, gtk_window_set_title, (GtkWidget *, const char *)) \
    X(void, gtk_window_set_default_size, (GtkWidget *, int, int)) \
    X(void, gtk_window_set_resizable, (GtkWidget *, int)) \
    X(void, gtk_window_resize, (GtkWidget *, int, int)) \
    X(void, gtk_window_get_size, (GtkWidget *, int *, int *)) \
    X(void, gtk_window_present, (GtkWidget *)) \
    X(void, gtk_container_add, (GtkWidget *, GtkWidget *)) \
    X(void, gtk_widget_show, (GtkWidget *)) \
    X(void, gtk_widget_hide, (GtkWidget *)) \
    X(void, gtk_widget_destroy, (GtkWidget *)) \
    X(int, gdk_event_get_keyval, (const void *, unsigned *)) \
    X(void *, webkit_website_data_manager_new, (const char *, ...)) \
    X(WebKitWebContext *, webkit_web_context_new_with_website_data_manager, (void *)) \
    X(WebKitCookieManager *, webkit_web_context_get_cookie_manager, (WebKitWebContext *)) \
    X(void, webkit_cookie_manager_set_persistent_storage, (WebKitCookieManager *, const char *, int)) \
    X(void, webkit_cookie_manager_set_accept_policy, (WebKitCookieManager *, int)) \
    X(void, webkit_cookie_manager_get_all_cookies, (WebKitCookieManager *, GCancellable *, GAsyncReadyCallback, gpointer)) \
    X(GList *, webkit_cookie_manager_get_all_cookies_finish, (WebKitCookieManager *, GAsyncResult *, GError **)) \
    X(void, webkit_cookie_manager_add_cookie, (WebKitCookieManager *, SoupCookie *, GCancellable *, GAsyncReadyCallback, gpointer)) \
    X(int, webkit_cookie_manager_add_cookie_finish, (WebKitCookieManager *, GAsyncResult *, GError **)) \
    X(WebKitUserContentManager *, webkit_user_content_manager_new, (void)) \
    X(int, webkit_user_content_manager_register_script_message_handler, (WebKitUserContentManager *, const char *)) \
    X(void, webkit_user_content_manager_add_script, (WebKitUserContentManager *, WebKitUserScript *)) \
    X(void, webkit_user_content_manager_remove_script, (WebKitUserContentManager *, WebKitUserScript *)) \
    X(WebKitUserScript *, webkit_user_script_new, (const char *, int, int, const char *const *, const char *const *)) \
    X(void, webkit_user_script_unref, (WebKitUserScript *)) \
    X(GType, webkit_web_view_get_type, (void)) \
    X(GtkWidget *, webkit_web_view_new_with_related_view, (WebKitWebView *)) \
    X(WebKitSettings *, webkit_web_view_get_settings, (WebKitWebView *)) \
    X(void, webkit_settings_set_user_agent, (WebKitSettings *, const char *)) \
    X(void, webkit_settings_set_hardware_acceleration_policy, (WebKitSettings *, int)) \
    X(void, webkit_settings_set_enable_media_stream, (WebKitSettings *, int)) \
    X(void, webkit_settings_set_enable_webrtc, (WebKitSettings *, int)) \
    X(WebKitFeatureList *, webkit_settings_get_all_features, (void)) \
    X(gsize, webkit_feature_list_get_length, (WebKitFeatureList *)) \
    X(WebKitFeature *, webkit_feature_list_get, (WebKitFeatureList *, gsize)) \
    X(void, webkit_feature_list_unref, (WebKitFeatureList *)) \
    X(const char *, webkit_feature_get_identifier, (WebKitFeature *)) \
    X(void, webkit_settings_set_feature_enabled, (WebKitSettings *, WebKitFeature *, int)) \
    X(void, webkit_web_view_set_background_color, (WebKitWebView *, const GdkRGBA *)) \
    X(void, webkit_web_view_load_uri, (WebKitWebView *, const char *)) \
    X(void, webkit_web_view_load_html, (WebKitWebView *, const char *, const char *)) \
    X(void, webkit_web_view_reload, (WebKitWebView *)) \
    X(const char *, webkit_web_view_get_uri, (WebKitWebView *)) \
    X(void, webkit_web_view_call_async_javascript_function, (WebKitWebView *, const char *, gssize, GVariant *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer)) \
    X(JSCValue *, webkit_web_view_call_async_javascript_function_finish, (WebKitWebView *, GAsyncResult *, GError **)) \
    X(void, webkit_web_view_evaluate_javascript, (WebKitWebView *, const char *, gssize, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer)) \
    X(JSCValue *, webkit_web_view_evaluate_javascript_finish, (WebKitWebView *, GAsyncResult *, GError **)) \
    X(JSCValue *, webkit_javascript_result_get_js_value, (void *)) \
    X(void *, webkit_navigation_policy_decision_get_navigation_action, (void *)) \
    X(void *, webkit_navigation_action_get_request, (void *)) \
    X(const char *, webkit_uri_request_get_uri, (void *)) \
    X(void, webkit_policy_decision_ignore, (void *)) \
    X(GType, webkit_user_media_permission_request_get_type, (void)) \
    X(void, webkit_permission_request_allow, (void *)) \
    X(void, webkit_permission_request_deny, (void *)) \
    X(JSCContext *, jsc_context_new, (void)) \
    X(JSCValue *, jsc_value_new_from_json, (JSCContext *, const char *)) \
    X(JSCValue *, jsc_value_object_get_property, (JSCValue *, const char *)) \
    X(JSCValue *, jsc_value_object_get_property_at_index, (JSCValue *, unsigned)) \
    X(int, jsc_value_is_object, (JSCValue *)) \
    X(int, jsc_value_is_string, (JSCValue *)) \
    X(int, jsc_value_is_number, (JSCValue *)) \
    X(int, jsc_value_to_boolean, (JSCValue *)) \
    X(double, jsc_value_to_double, (JSCValue *)) \
    X(char *, jsc_value_to_string, (JSCValue *)) \
    X(char *, jsc_value_to_json, (JSCValue *, unsigned)) \
    X(SoupCookie *, soup_cookie_new, (const char *, const char *, const char *, const char *, int)) \
    X(void, soup_cookie_free, (SoupCookie *)) \
    X(const char *, soup_cookie_get_name, (SoupCookie *)) \
    X(const char *, soup_cookie_get_value, (SoupCookie *)) \
    X(const char *, soup_cookie_get_domain, (SoupCookie *)) \
    X(const char *, soup_cookie_get_path, (SoupCookie *)) \
    X(GDateTime *, soup_cookie_get_expires, (SoupCookie *)) \
    X(int, soup_cookie_get_secure, (SoupCookie *)) \
    X(int, soup_cookie_get_http_only, (SoupCookie *)) \
    X(int, soup_cookie_get_same_site_policy, (SoupCookie *)) \
    X(void, soup_cookie_set_expires, (SoupCookie *, GDateTime *)) \
    X(void, soup_cookie_set_secure, (SoupCookie *, int)) \
    X(void, soup_cookie_set_http_only, (SoupCookie *, int)) \
    X(void, soup_cookie_set_same_site_policy, (SoupCookie *, int))

#define X(result, name, arguments) static result (*name) arguments;
WEBKIT_FUNCTIONS(X)
#undef X

// Opens the libraries once. False when one of them, or a function of a newer version, is missing.
static bool webkit_open(void) {
    static bool open;
    if (open) return true;
    // The names of the others are found through it, since it is linked to them.
    void *lib = dlopen("libwebkit2gtk-4.1.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) return false;
#define X(result, name, arguments) \
    *(void **)&name = dlsym(lib, #name); \
    if (!name) { g_warning("webview: WebKitGTK has no %s", #name); return false; }
    WEBKIT_FUNCTIONS(X)
#undef X
    open = true;
    return true;
}
