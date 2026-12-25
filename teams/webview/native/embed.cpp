// Web views inside the main window. Everything here runs on the thread that calls it, which must be the
// owner window's and pump its messages. Events wait in one queue, as in `host.cpp`.
//
// A view sits in a borderless popup owned by the main window and follows it. Cutouts let the app's own
// menus and toasts show through.
#include "common.h"
#include <commctrl.h>

namespace {

const wchar_t CONTAINER_CLASS[] = L"BloodyTeamsEmbedContainer";
const UINT_PTR OWNER_SUBCLASS_ID = 0x52544542;

struct Embed {
    Embed *next = nullptr;
    uint64_t id = 0;
    HWND owner = nullptr, container = nullptr;
    uint32_t background = 0;
    Text url;
    Com<ICoreWebView2Controller> controller;
    Com<ICoreWebView2> webview;
    bool placed = false, visible = false;
    RECT bounds = {};  // x, y, width, height
    RECT *cutouts = nullptr;
    size_t cutout_count = 0;
    ~Embed() { free(cutouts); }
};

enum { ENV_IDLE, ENV_CREATING, ENV_READY };

EventQueue g_events;
Embed *g_embeds;
uint64_t g_next_id = 1;
int g_environment_state = ENV_IDLE;
Com<ICoreWebView2Environment> g_environment;
Text g_loader, g_folder, g_arguments, g_hosts;
bool g_os_sso;

Embed *find(uint64_t id) {
    Embed *e = g_embeds;
    while (e && e->id != id) e = e->next;
    return e;
}

bool teardown(uint64_t id) {
    Embed **at = &g_embeds;
    while (*at && (*at)->id != id) at = &(*at)->next;
    Embed *e = *at;
    if (!e) return false;
    *at = e->next;
    if (e->controller) e->controller->Close();
    DestroyWindow(e->container);
    delete e;
    return true;
}

void fail(uint64_t id) { if (teardown(id)) g_events.push(EV_DIALOG_CLOSED, id); }

void layout(Embed *e) {
    if (!e->placed) return;
    int width = e->bounds.right, height = e->bounds.bottom;
    bool shown = e->visible && width > 0 && height > 0;
    POINT origin = {e->bounds.left, e->bounds.top};
    ClientToScreen(e->owner, &origin);
    SetWindowPos(e->container, nullptr, origin.x, origin.y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    HRGN region = nullptr;
    if (e->cutout_count) {
        region = CreateRectRgn(0, 0, width, height);
        for (size_t i = 0; i < e->cutout_count; i++) {
            const RECT &c = e->cutouts[i];
            HRGN hole = CreateRectRgn(c.left, c.top, c.left + c.right, c.top + c.bottom);
            CombineRgn(region, region, hole, RGN_DIFF);
            DeleteObject(hole);
        }
    }
    SetWindowRgn(e->container, region, TRUE);  // the window owns the region now
    ShowWindow(e->container, shown ? SW_SHOWNA : SW_HIDE);
    if (e->controller) {
        e->controller->SetBounds({0, 0, width, height});
        e->controller->SetIsVisible(shown);
    }
}

LRESULT CALLBACK owner_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
    if (message == WM_WINDOWPOSCHANGED) {
        for (Embed *e = g_embeds; e; e = e->next) if (e->owner == window) layout(e);
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

HWND create_container(HWND owner) {
    static bool registered;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!registered) {
        registered = true;
        WNDCLASSW c = {};
        c.lpfnWndProc = DefWindowProcW;
        c.hInstance = instance;
        c.lpszClassName = CONTAINER_CLASS;
        RegisterClassW(&c);
    }
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, CONTAINER_CLASS, L"", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 0, 0, owner, nullptr, instance, nullptr);
}

// True for plain https to one of `g_hosts` or below it: no user info, no port, no odd characters.
// The same rule as `teams.session.trusted_url.is_trusted_https_url`; WebView2 hands out addresses in
// their normal form, so a host is lower case here.
bool is_trusted(const wchar_t *url) {
    static const wchar_t scheme[] = L"https://";
    const size_t scheme_len = 8;
    if (wcsncmp(url, scheme, scheme_len)) return false;
    const wchar_t *host = url + scheme_len;
    size_t len = 0;
    for (; host[len] && host[len] != L'/' && host[len] != L'?' && host[len] != L'#'; len++) {
        wchar_t c = host[len];
        if (!((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'.')) return false;
    }
    for (const wchar_t *rule = g_hosts.c(); *rule;) {
        const wchar_t *end = wcschr(rule, L'\n');
        size_t n = end ? static_cast<size_t>(end - rule) : wcslen(rule);
        if (n && len >= n && !wcsncmp(host + len - n, rule, n) && (len == n || (len > n + 1 && host[len - n - 1] == L'.'))) return true;
        rule += end ? n + 1 : n;
    }
    return false;
}

HRESULT watch(uint64_t id, ICoreWebView2 *webview) {
    INT64 token = 0;
    // The embed shares the Teams profile and its single sign-on, so it may only show Microsoft pages.
    HRESULT hr = webview->add_NavigationStarting(on_event([](IUnknown *, IUnknown *raw) {
        if (!raw) return;
        auto *arguments = static_cast<ICoreWebView2NavigationStartingEventArgs *>(raw);
        Taken target;
        if (FAILED(arguments->Uri(&target.p)) || !is_trusted(target.c())) arguments->SetCancel(TRUE);
    }).p, &token);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = block_app_launch(webview))) return hr;
    hr = webview->add_SourceChanged(on_event([=](IUnknown *sender, IUnknown *) {
        Taken source;
        if (sender && find(id) && SUCCEEDED(static_cast<ICoreWebView2 *>(sender)->Source(&source.p))) g_events.push(EV_SOURCE, id, 0, source.c());
    }).p, &token);
    if (FAILED(hr)) return hr;
    hr = webview->add_NavigationCompleted(on_event([=](IUnknown *, IUnknown *) { if (find(id)) g_events.push(EV_LOADED, id); }).p, &token);
    if (FAILED(hr)) return hr;
    return webview->add_NewWindowRequested(on_event([=](IUnknown *, IUnknown *raw) {
        if (!raw) return;
        auto *arguments = static_cast<ICoreWebView2NewWindowRequestedEventArgs *>(raw);
        Taken target;
        BOOL by_user = FALSE;
        arguments->Uri(&target.p);
        arguments->IsUserInitiated(&by_user);
        arguments->SetHandled(TRUE);
        if (by_user && find(id)) g_events.push(EV_NEW_WINDOW, id, 0, target.c());
    }).p, &token);
}

HRESULT attach(uint64_t id, ICoreWebView2Controller *controller) {
    Embed *e = find(id);
    if (!e) return controller->Close();  // closed while it was created
    Com<ICoreWebView2> webview;
    HRESULT hr = controller->CoreWebView2(webview.out());
    if (FAILED(hr)) return hr;
    if (FAILED(hr = set_background(controller, e->background))) return hr;
    if (FAILED(hr = hide_status_bar(webview.p))) return hr;
    if (FAILED(hr = watch(id, webview.p))) return hr;
    e->controller = Com<ICoreWebView2Controller>::borrow(controller);
    e->webview = webview;
    layout(e);
    return webview->Navigate(e->url.c());
}

void create_controller(Embed *e) {
    uint64_t id = e->id;
    HRESULT hr = g_environment->CreateCoreWebView2Controller(e->container, on_done([=](HRESULT code, IUnknown *raw) {
        Com<ICoreWebView2Controller> controller = Com<ICoreWebView2Controller>::borrow(raw);
        if (SUCCEEDED(code) && !controller) code = E_FAIL;
        if (SUCCEEDED(code)) code = attach(id, controller.p);
        if (FAILED(code)) {
            if (controller) controller->Close();
            fail(id);
        }
    }).p);
    if (FAILED(hr)) fail(id);
}

// Serves everyone who waited for the environment.
void environment_ready(ICoreWebView2Environment *environment) {
    g_environment_state = environment ? ENV_READY : ENV_IDLE;
    if (environment) g_environment = Com<ICoreWebView2Environment>::borrow(environment);
    Embed *e = g_embeds;
    while (e) {
        Embed *next = e->next;  // a failure takes `e` out of the list
        if (!e->controller) { if (environment) create_controller(e); else fail(e->id); }
        e = next;
    }
}

}  // namespace

extern "C" {

// Must equal the sign-in host's options: WebView2 allows one environment per folder. `hosts` holds one
// domain per line.
void rt_webview_embed_init(const uint8_t *loader, size_t loader_len, const uint8_t *folder, size_t folder_len, const uint8_t *arguments, size_t arguments_len,
    const uint8_t *hosts, size_t hosts_len, uint32_t os_sso) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_loader.utf8(loader, loader_len);
    g_folder.utf8(folder, folder_len);
    g_arguments.utf8(arguments, arguments_len);
    g_hosts.utf8(hosts, hosts_len);
    g_os_sso = os_sso != 0;
}

// 0 when the container window could not be made.
uint64_t rt_webview_embed_open(int64_t parent, const uint8_t *url, size_t url_len, uint32_t background) {
    HWND owner = reinterpret_cast<HWND>(parent);
    HWND container = create_container(owner);
    if (!container) return 0;
    SetWindowSubclass(owner, owner_procedure, OWNER_SUBCLASS_ID, 0);
    Embed *e = new Embed();
    e->id = g_next_id++;
    e->owner = owner;
    e->container = container;
    e->background = background;
    e->url.utf8(url, url_len);
    e->next = g_embeds;
    g_embeds = e;
    uint64_t id = e->id;
    if (g_environment_state == ENV_READY) {
        create_controller(e);
    } else if (g_environment_state == ENV_IDLE) {
        g_environment_state = ENV_CREATING;
        HRESULT hr = create_environment(g_loader, g_folder, g_arguments, g_os_sso, on_done([](HRESULT code, IUnknown *environment) {
            environment_ready(SUCCEEDED(code) ? static_cast<ICoreWebView2Environment *>(environment) : nullptr);
        }).p);
        if (FAILED(hr)) environment_ready(nullptr);
    }
    return id;
}

void rt_webview_embed_place(uint64_t id, int32_t x, int32_t y, int32_t width, int32_t height, uint32_t visible) {
    Embed *e = find(id);
    if (!e) return;
    e->bounds = {x, y, width, height};
    e->visible = visible != 0;
    e->placed = true;
    layout(e);
}

// Four numbers per cutout: x, y, width, height, relative to the view and inside it.
void rt_webview_embed_cutouts(uint64_t id, const int32_t *numbers, size_t len) {
    Embed *e = find(id);
    if (!e) return;
    free(e->cutouts);
    e->cutout_count = len / 4;
    e->cutouts = static_cast<RECT *>(calloc(e->cutout_count ? e->cutout_count : 1, sizeof(RECT)));
    if (!e->cutouts) e->cutout_count = 0;
    for (size_t i = 0; i < e->cutout_count; i++) e->cutouts[i] = {numbers[4 * i], numbers[4 * i + 1], numbers[4 * i + 2], numbers[4 * i + 3]};
    layout(e);
}

void rt_webview_embed_navigate(uint64_t id, const uint8_t *url, size_t url_len) {
    Embed *e = find(id);
    if (!e) return;
    Text target;
    target.utf8(url, url_len);
    if (e->webview) e->webview->Navigate(target.c()); else e->url = target;
}

void rt_webview_embed_close(uint64_t id) { teardown(id); }

int32_t rt_webview_embed_next(uint64_t *info, size_t len) { return g_events.pop(info, len); }

// For tests: a window far outside every screen, one turn of the message loop, and a view's container as
// { shape (0 whole, 3 with holes), visible, width, height }.
int64_t rt_webview_test_window() {
    return reinterpret_cast<int64_t>(CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_OVERLAPPEDWINDOW, -32000, -32000, 1000, 800,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr));
}

void rt_webview_test_pump() {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
}

int32_t rt_webview_test_container(uint64_t id, int32_t *out, size_t len) {
    Embed *e = find(id);
    if (!e || len < 4) return 0;
    HRGN region = CreateRectRgn(0, 0, 0, 0);
    RECT r = {};
    GetWindowRect(e->container, &r);
    out[0] = GetWindowRgn(e->container, region);
    out[1] = (GetWindowLongPtrW(e->container, GWL_STYLE) & WS_VISIBLE) != 0;
    out[2] = r.right - r.left;
    out[3] = r.bottom - r.top;
    DeleteObject(region);
    return 1;
}

int32_t rt_webview_test_trusted(const uint8_t *url, size_t url_len, const uint8_t *hosts, size_t hosts_len) {
    Text target;
    target.utf8(url, url_len);
    g_hosts.utf8(hosts, hosts_len);
    return is_trusted(target.c()) ? 1 : 0;
}

}
