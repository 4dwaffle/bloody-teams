// Web views inside the window of the app. Wayland lets no program put a window of one connection into that of another, and
// the views of WebKitGTK have a connection of their own. So none opens: `EmbedHost.open` answers nothing, and the app opens
// the page in the browser instead.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void rt_webview_embed_init(const uint8_t *loader, size_t loader_len, const uint8_t *folder, size_t folder_len, const uint8_t *arguments, size_t arguments_len,
                           const uint8_t *hosts, size_t hosts_len, uint32_t os_sso) {
    (void)loader; (void)loader_len; (void)folder; (void)folder_len; (void)arguments; (void)arguments_len; (void)hosts; (void)hosts_len; (void)os_sso;
}

uint64_t rt_webview_embed_open(int64_t parent, const uint8_t *url, size_t url_len, uint32_t background) {
    (void)parent; (void)url; (void)url_len; (void)background;
    return 0;
}

void rt_webview_embed_place(uint64_t id, int32_t x, int32_t y, int32_t width, int32_t height, uint32_t visible) {
    (void)id; (void)x; (void)y; (void)width; (void)height; (void)visible;
}

void rt_webview_embed_cutouts(uint64_t id, const int32_t *numbers, size_t len) { (void)id; (void)numbers; (void)len; }

void rt_webview_embed_navigate(uint64_t id, const uint8_t *url, size_t len) { (void)id; (void)url; (void)len; }

void rt_webview_embed_close(uint64_t id) { (void)id; }

int32_t rt_webview_embed_next(uint64_t *info, size_t len) {
    (void)info; (void)len;
    return 0;
}

int64_t rt_webview_test_window(void) { return 0; }

void rt_webview_test_pump(void) {}

int32_t rt_webview_test_container(uint64_t id, int32_t *out, size_t len) {
    (void)id; (void)out; (void)len;
    return 0;
}

// Whether `url` is an https address of one of `hosts` (one name for each line) or below it, without a port, a user or anything
// that browsers and this read differently.
int32_t rt_webview_test_trusted(const uint8_t *url, size_t url_len, const uint8_t *hosts, size_t hosts_len) {
    static const char scheme[] = "https://";
    const size_t skip = sizeof(scheme) - 1;
    if (url_len <= skip || memcmp(url, scheme, skip) != 0) return 0;
    const char *host = (const char *)url + skip;
    size_t len = 0;
    while (len < url_len - skip && !strchr("/?#", host[len])) len++;
    for (size_t i = 0; i < len; i++) {
        char c = host[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return 0;
    }
    if (len == 0 || host[0] == '.') return 0;
    for (size_t at = 0; at < hosts_len;) {
        size_t end = at;
        while (end < hosts_len && hosts[end] != '\n') end++;
        size_t name = end - at;
        if (name > 0 && name <= len && memcmp(host + len - name, hosts + at, name) == 0 && (name == len || host[len - name - 1] == '.')) return 1;
        at = end + 1;
    }
    return 0;
}
