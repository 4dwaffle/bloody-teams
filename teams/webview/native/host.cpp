// The WebView2 windows of the sign-in host, on a thread of their own that pumps messages.
//
// This file only carries out what `host.blood` decides. Commands go in through `rt_webview_post`, events
// come out through `rt_webview_next`; both are queues, so no Blood code runs on the window thread.
#include "common.h"
#include <shlwapi.h>

namespace {

const wchar_t WINDOW_CLASS[] = L"BloodyTeamsWebView";
const wchar_t DIALOG_CLASS[] = L"BloodyTeamsDialog";
const UINT WM_DRAIN = WM_APP;
const int WINDOW_WIDTH = 1100;
const int WINDOW_HEIGHT = 800;
const UINT BASE_DPI = 96;
const int MAX_VIEWS = 8;
const wchar_t PAGE_HEADERS[] =
    L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nContent-Security-Policy: frame-src https:; object-src 'none'; base-uri 'none'";
const wchar_t *const MEDIA_ORIGINS[] = {L"https://teams.microsoft.com/", L"https://teams.cloud.microsoft/", L"https://teams.live.com/"};
const wchar_t *const FORWARDED_EVENTS[] = {L"Runtime.bindingCalled", L"Page.frameNavigated"};

enum Op : uint32_t {
    OP_CREATE = 1, OP_CLOSE_VIEWS, OP_NAVIGATE, OP_RELOAD, OP_MEMORY_LEVEL, OP_RELEASE_MEMORY, OP_CALL, OP_SHOW, OP_HIDE,
    OP_DIALOG_OPEN, OP_DIALOG_POST, OP_DIALOG_RESIZE, OP_DIALOG_CLOSE, OP_QUIT,
};

struct Command {
    Command *next;
    uint32_t op;
    uint64_t target;
    int64_t numbers[6];
    Text texts[4];
};

struct View {
    HWND window = nullptr;
    Com<ICoreWebView2Controller> controller;
    Com<ICoreWebView2> webview;
    Text first_url;
};

struct Dialog {
    Dialog *next = nullptr;
    uint64_t id = 0;
    HWND window = nullptr;
    int mode = 0;  // 0 hosted page, 1 Teams on the web
    uint32_t background = 0;
    Text url, script;
    uint8_t *html = nullptr;
    size_t html_len = 0;
    Com<ICoreWebView2Controller> controller;
    Com<ICoreWebView2> webview;
    ~Dialog() { free(html); }
};

EventQueue g_events;
SRWLOCK g_commands_lock = SRWLOCK_INIT;
Command *g_first, *g_last;
HWND volatile g_windows[MAX_VIEWS];
HANDLE g_thread;

// Only the window thread touches these.
View g_views[MAX_VIEWS];
int g_view_count;
Dialog *g_dialogs;
Com<ICoreWebView2Environment> g_environment;
Text g_loader, g_folder, g_arguments;
bool g_os_sso;
// Counts creations and closings: a callback of older views finds another number and does nothing.
uint64_t g_generation;

void failed(HRESULT code, const wchar_t *where) {
    Text reason;
    describe(code, reason);
    g_events.push(EV_FAILED, 0, 0, where, reason.c());
}

void close_views() {
    g_generation++;
    for (int i = 0; i < g_view_count; i++) {
        if (g_views[i].controller) g_views[i].controller->Close();
        g_views[i].controller.reset();
        g_views[i].webview.reset();
    }
    g_environment.reset();
}

HRESULT watch(int index, uint64_t generation, ICoreWebView2 *webview) {
    INT64 token = 0;
    HRESULT hr = webview->add_SourceChanged(on_event([=](IUnknown *sender, IUnknown *) {
        if (generation != g_generation || !sender) return;
        Taken source;
        static_cast<ICoreWebView2 *>(sender)->Source(&source.p);
        g_events.push(EV_SOURCE, index, 0, source.c());
    }).p, &token);
    if (FAILED(hr)) return hr;
    hr = webview->add_NavigationCompleted(on_event([=](IUnknown *, IUnknown *) {
        if (generation == g_generation) g_events.push(EV_LOADED, index);
    }).p, &token);
    if (FAILED(hr)) return hr;
    hr = webview->add_ProcessFailed(on_event([=](IUnknown *sender, IUnknown *raw) {
        if (generation != g_generation || !sender || !raw) return;
        int kind = -1;
        static_cast<ICoreWebView2ProcessFailedEventArgs *>(raw)->ProcessFailedKind(&kind);
        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) g_events.push(EV_PROCESS_GONE, index);
        else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED || kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE)
            static_cast<ICoreWebView2 *>(sender)->Reload();
    }).p, &token);
    if (FAILED(hr)) return hr;
    for (const wchar_t *name : FORWARDED_EVENTS) {
        Com<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
        hr = webview->GetDevToolsProtocolEventReceiver(name, receiver.out());
        if (FAILED(hr)) return hr;
        hr = receiver->add_DevToolsProtocolEventReceived(on_event([=](IUnknown *, IUnknown *raw) {
            if (generation != g_generation || !raw) return;
            Taken parameters;
            if (SUCCEEDED(static_cast<ICoreWebView2DevToolsProtocolEventReceivedEventArgs *>(raw)->ParameterObjectAsJson(&parameters.p)))
                g_events.push(EV_PROTOCOL, index, 0, name, parameters.c());
        }).p, &token);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

void create_view(int index, uint64_t generation);

void view_created(int index, uint64_t generation, HRESULT code, IUnknown *raw) {
    Com<ICoreWebView2Controller> controller = Com<ICoreWebView2Controller>::borrow(raw);
    if (generation != g_generation) {
        if (controller) controller->Close();
        return;
    }
    if (SUCCEEDED(code) && !controller) code = E_FAIL;
    View &view = g_views[index];
    Com<ICoreWebView2> webview;
    if (SUCCEEDED(code)) code = controller->CoreWebView2(webview.out());
    if (SUCCEEDED(code)) {
        fit(view.window, controller.p);
        code = controller->SetIsVisible(TRUE);
    }
    if (SUCCEEDED(code)) code = hide_status_bar(webview.p);
    if (SUCCEEDED(code)) code = watch(index, generation, webview.p);
    if (SUCCEEDED(code)) code = webview->Navigate(view.first_url.c());
    if (FAILED(code)) {
        if (controller) controller->Close();
        failed(code, L"webview");
        return;
    }
    view.controller = controller;
    view.webview = webview;
    if (index + 1 < g_view_count) create_view(index + 1, generation);
    else g_events.push(EV_READY);
}

void create_view(int index, uint64_t generation) {
    HRESULT hr = g_environment->CreateCoreWebView2Controller(g_views[index].window, on_done([=](HRESULT code, IUnknown *controller) {
        view_created(index, generation, code, controller);
    }).p);
    if (FAILED(hr)) failed(hr, L"webview");
}

void create_all() {
    close_views();
    uint64_t generation = g_generation;
    HRESULT hr = create_environment(g_loader, g_folder, g_arguments, g_os_sso, on_done([=](HRESULT code, IUnknown *environment) {
        if (generation != g_generation) return;
        if (FAILED(code) || !environment) { failed(FAILED(code) ? code : E_FAIL, L"WebView2 runtime"); return; }
        g_environment = Com<ICoreWebView2Environment>::borrow(environment);
        create_view(0, generation);
    }).p);
    if (FAILED(hr)) failed(hr, L"WebView2 runtime");
}

void call(int index, uint64_t id, const Text &method, const Text &parameters) {
    View &view = g_views[index];
    HRESULT hr = E_ABORT;
    if (view.webview) {
        hr = view.webview->CallDevToolsProtocolMethod(method.c(), parameters.c(), on_text([=](HRESULT code, LPCWSTR json) {
            Text reason;
            if (FAILED(code)) describe(code, reason);
            g_events.push(EV_ANSWER, SUCCEEDED(code), id, json, reason.c());
        }).p);
    }
    if (FAILED(hr)) {
        Text reason;
        describe(hr, reason);
        g_events.push(EV_ANSWER, 0, id, nullptr, reason.c());
    }
}

void show(HWND window) {
    ShowWindow(window, SW_SHOW);
    SetForegroundWindow(window);
}

// ---- dialogs ----

Dialog *find_dialog(uint64_t id) {
    Dialog *d = g_dialogs;
    while (d && d->id != id) d = d->next;
    return d;
}

void close_dialog(uint64_t id) {
    Dialog **at = &g_dialogs;
    while (*at && (*at)->id != id) at = &(*at)->next;
    Dialog *d = *at;
    if (!d) return;
    *at = d->next;
    if (d->controller) d->controller->Close();
    DestroyWindow(d->window);
    delete d;
    g_events.push(EV_DIALOG_CLOSED, id);
}

RECT work_area(HWND window, DWORD flags) {
    MONITORINFO info = {};
    info.cbSize = sizeof info;
    GetMonitorInfoW(MonitorFromWindow(window, flags), &info);
    return info.rcWork;
}

SIZE outer_size(int width, int height, UINT dpi, RECT work) {
    RECT frame = {0, 0, width, height};
    AdjustWindowRectExForDpi(&frame, WS_CAPTION | WS_SYSMENU, FALSE, 0, dpi);
    return {min(frame.right - frame.left, work.right - work.left), min(frame.bottom - frame.top, work.bottom - work.top)};
}

// A page says how large it wants to be. No screen has more points.
int scaled(int64_t logical, UINT dpi) { return static_cast<int>((logical < 0 ? 0 : logical > 16384 ? 16384 : logical) * dpi / BASE_DPI); }

LONG clamp(LONG value, LONG low, LONG high) { return value < low ? low : value > high ? high : value; }

HWND create_dialog_window(const Command &c) {
    HWND owner = reinterpret_cast<HWND>(c.numbers[4]);
    UINT dpi = BASE_DPI;
    RECT work, anchor;
    if (owner) {
        dpi = max(GetDpiForWindow(owner), BASE_DPI);
        work = work_area(owner, MONITOR_DEFAULTTONEAREST);
        anchor = work;
        GetWindowRect(owner, &anchor);
    } else {
        work = work_area(nullptr, MONITOR_DEFAULTTOPRIMARY);
        anchor = work;
    }
    SIZE size = outer_size(scaled(c.numbers[1], dpi), scaled(c.numbers[2], dpi), dpi, work);
    LONG left = clamp(anchor.left + (anchor.right - anchor.left - size.cx) / 2, work.left, max(work.right - size.cx, work.left));
    LONG top = clamp(anchor.top + (anchor.bottom - anchor.top - size.cy) / 2, work.top, max(work.bottom - size.cy, work.top));
    DWORD style = c.numbers[0] == 0 ? WS_CAPTION | WS_SYSMENU : WS_OVERLAPPEDWINDOW;
    return CreateWindowExW(0, DIALOG_CLASS, c.texts[0].c(), style, left, top, size.cx, size.cy, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
}

bool is_media_origin(const wchar_t *origin) {
    for (const wchar_t *allowed : MEDIA_ORIGINS) if (!wcsncmp(origin, allowed, wcslen(allowed))) return true;
    return false;
}

// Answers the page's own address with its HTML, so the page has a https origin without a server.
HRESULT serve_host_page(uint64_t id, ICoreWebView2 *webview, const Text &url) {
    HRESULT hr;
    Com<ICoreWebView2_22> newer;
    webview->QueryInterface(ICoreWebView2_22::iid, newer.out());
    if (newer) hr = newer->AddWebResourceRequestedFilterWithRequestSourceKinds(url.c(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT, COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL);
    else hr = webview->AddWebResourceRequestedFilter(url.c(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT);
    if (FAILED(hr)) return hr;
    INT64 token = 0;
    return webview->add_WebResourceRequested(on_event([=](IUnknown *, IUnknown *raw) {
        Dialog *d = find_dialog(id);
        if (!raw || !d || !g_environment) return;
        auto *arguments = static_cast<ICoreWebView2WebResourceRequestedEventArgs *>(raw);
        Com<ICoreWebView2WebResourceRequest> request;
        Taken requested;
        if (FAILED(arguments->Request(request.out())) || FAILED(request->Uri(&requested.p)) || wcscmp(requested.c(), d->url.c())) return;
        Com<IStream> stream;
        stream.p = SHCreateMemStream(d->html, static_cast<UINT>(d->html_len));
        Com<ICoreWebView2WebResourceResponse> response;
        if (stream && SUCCEEDED(g_environment->CreateWebResourceResponse(stream.p, 200, L"OK", PAGE_HEADERS, response.out()))) arguments->SetResponse(response.p);
    }).p, &token);
}

HRESULT forward_messages(uint64_t id, ICoreWebView2 *webview) {
    INT64 token = 0;
    return webview->add_WebMessageReceived(on_event([=](IUnknown *, IUnknown *raw) {
        Dialog *d = find_dialog(id);
        if (!raw || !d) return;
        auto *arguments = static_cast<ICoreWebView2WebMessageReceivedEventArgs *>(raw);
        Taken source, message;
        if (FAILED(arguments->Source(&source.p))) return;
        // Only the page that was asked for may talk to the app.
        bool accepted = d->mode == 0 ? !wcscmp(source.c(), d->url.c()) : is_media_origin(source.c());
        if (accepted && SUCCEEDED(arguments->TryGetWebMessageAsString(&message.p))) g_events.push(EV_DIALOG_MESSAGE, id, 0, message.c());
    }).p, &token);
}

HRESULT forward_new_windows(uint64_t id, ICoreWebView2 *webview) {
    INT64 token = 0;
    return webview->add_NewWindowRequested(on_event([=](IUnknown *, IUnknown *raw) {
        if (!raw) return;
        auto *arguments = static_cast<ICoreWebView2NewWindowRequestedEventArgs *>(raw);
        Taken target;
        HRESULT read = arguments->Uri(&target.p);
        arguments->SetHandled(TRUE);
        if (SUCCEEDED(read)) g_events.push(EV_NEW_WINDOW, id, 0, target.c());
    }).p, &token);
}

HRESULT allow_teams_media(ICoreWebView2 *webview) {
    INT64 token = 0;
    return webview->add_PermissionRequested(on_event([](IUnknown *, IUnknown *raw) {
        if (!raw) return;
        auto *arguments = static_cast<ICoreWebView2PermissionRequestedEventArgs *>(raw);
        Taken origin;
        int kind = -1;
        if (FAILED(arguments->Uri(&origin.p)) || FAILED(arguments->PermissionKind(&kind))) return;
        bool media = kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE || kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA;
        if (media && is_media_origin(origin.c())) arguments->SetState(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
    }).p, &token);
}

HRESULT close_on_escape(ICoreWebView2Controller *controller, HWND window) {
    INT64 token = 0;
    return controller->add_AcceleratorKeyPressed(on_event([=](IUnknown *, IUnknown *raw) {
        if (!raw) return;
        auto *arguments = static_cast<ICoreWebView2AcceleratorKeyPressedEventArgs *>(raw);
        int kind = -1;
        UINT32 key = 0;
        arguments->KeyEventKind(&kind);
        arguments->VirtualKey(&key);
        if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && key == VK_ESCAPE) {
            arguments->SetHandled(TRUE);
            PostMessageW(window, WM_CLOSE, 0, 0);
        }
    }).p, &token);
}

HRESULT attach_dialog(uint64_t id, ICoreWebView2Controller *controller) {
    Dialog *d = find_dialog(id);
    if (!d) return controller->Close();  // closed while it was created
    Com<ICoreWebView2> webview;
    HRESULT hr = controller->CoreWebView2(webview.out());
    if (FAILED(hr)) return hr;
    fit(d->window, controller);
    if (FAILED(hr = set_background(controller, d->background))) return hr;
    if (FAILED(hr = hide_status_bar(webview.p))) return hr;
    if (d->mode == 0) {
        if (FAILED(hr = serve_host_page(id, webview.p, d->url))) return hr;
        if (FAILED(hr = close_on_escape(controller, d->window))) return hr;
    } else {
        if (FAILED(hr = allow_teams_media(webview.p))) return hr;
        if (FAILED(hr = webview->AddScriptToExecuteOnDocumentCreated(d->script.c(), on_text([](HRESULT, LPCWSTR) {}).p))) return hr;
    }
    if (FAILED(hr = forward_messages(id, webview.p))) return hr;
    if (FAILED(hr = block_app_launch(webview.p))) return hr;
    if (FAILED(hr = forward_new_windows(id, webview.p))) return hr;
    if (FAILED(hr = controller->SetIsVisible(TRUE))) return hr;
    if (FAILED(hr = webview->Navigate(d->url.c()))) return hr;
    d->controller = Com<ICoreWebView2Controller>::borrow(controller);
    d->webview = webview;
    return S_OK;
}

void open_dialog(Command &c) {
    HWND window = g_environment ? create_dialog_window(c) : nullptr;
    if (!window) { g_events.push(EV_DIALOG_CLOSED, c.target); return; }
    Dialog *d = new Dialog();
    d->id = c.target;
    d->window = window;
    d->mode = static_cast<int>(c.numbers[0]);
    d->background = static_cast<uint32_t>(c.numbers[3]);
    d->url = c.texts[1];
    d->script = c.texts[3];
    Bytes html;
    html.take(c.texts[2].c());
    d->html = html.p;
    d->html_len = html.len;
    d->next = g_dialogs;
    g_dialogs = d;
    show(window);
    uint64_t id = d->id;
    HRESULT hr = g_environment->CreateCoreWebView2Controller(window, on_done([=](HRESULT code, IUnknown *raw) {
        Com<ICoreWebView2Controller> controller = Com<ICoreWebView2Controller>::borrow(raw);
        if (SUCCEEDED(code) && !controller) code = E_FAIL;
        if (SUCCEEDED(code)) code = attach_dialog(id, controller.p);
        if (FAILED(code)) {
            if (controller) controller->Close();
            close_dialog(id);
        }
    }).p);
    if (FAILED(hr)) close_dialog(id);
}

void resize_dialog(uint64_t id, int64_t width, int64_t height) {
    Dialog *d = find_dialog(id);
    if (!d) return;
    UINT dpi = max(GetDpiForWindow(d->window), BASE_DPI);
    RECT client = {};
    GetClientRect(d->window, &client);
    int w = width < 0 ? client.right - client.left : scaled(width, dpi);
    int h = height < 0 ? client.bottom - client.top : scaled(height, dpi);
    SIZE size = outer_size(w, h, dpi, work_area(d->window, MONITOR_DEFAULTTONEAREST));
    SetWindowPos(d->window, nullptr, 0, 0, size.cx, size.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

LRESULT CALLBACK dialog_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_SIZE || message == WM_CLOSE || message == WM_DESTROY) {
        Dialog *d = g_dialogs;
        while (d && d->window != window) d = d->next;
        if (d && message == WM_SIZE && d->controller) fit(window, d->controller.p);
        if (d && message != WM_SIZE) close_dialog(d->id);
        if (message != WM_DESTROY) return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

// ---- the thread ----

void run(Command &c) {
    int index = static_cast<int>(c.target);
    bool is_view = c.target < static_cast<uint64_t>(g_view_count);
    ICoreWebView2 *webview = is_view ? g_views[index].webview.p : nullptr;
    switch (c.op) {
    case OP_CREATE: {
        g_folder = c.texts[0];
        g_arguments = c.texts[1];
        g_os_sso = c.numbers[0] != 0;
        const wchar_t *from = c.texts[2].c();
        for (int i = 0; i < g_view_count; i++) {
            const wchar_t *end = wcschr(from, L'\n');
            size_t len = end ? static_cast<size_t>(end - from) : wcslen(from);
            g_views[i].first_url.set(from, len);
            from += end ? len + 1 : len;
        }
        create_all();
        break;
    }
    case OP_CLOSE_VIEWS:
        while (g_dialogs) close_dialog(g_dialogs->id);
        close_views();
        break;
    case OP_NAVIGATE: if (webview) webview->Navigate(c.texts[0].c()); break;
    case OP_RELOAD: if (webview) webview->Reload(); break;
    case OP_MEMORY_LEVEL:
        if (webview) {
            Com<ICoreWebView2_19> newer;
            webview->QueryInterface(ICoreWebView2_19::iid, newer.out());
            if (newer) newer->SetMemoryUsageTargetLevel(c.numbers[0] ? COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW : COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
        }
        break;
    case OP_RELEASE_MEMORY:
        if (webview) webview->CallDevToolsProtocolMethod(L"Memory.simulatePressureNotification", L"{\"level\":\"critical\"}", on_text([](HRESULT, LPCWSTR) {}).p);
        break;
    case OP_CALL: if (is_view) call(index, static_cast<uint64_t>(c.numbers[0]), c.texts[0], c.texts[1]); break;
    case OP_SHOW:
        if (is_view) {
            show(g_views[index].window);
            if (g_views[index].controller) fit(g_views[index].window, g_views[index].controller.p);
        }
        break;
    case OP_HIDE: if (is_view) ShowWindow(g_views[index].window, SW_HIDE); break;
    case OP_DIALOG_OPEN: open_dialog(c); break;
    case OP_DIALOG_POST: if (Dialog *d = find_dialog(c.target)) if (d->webview) d->webview->PostWebMessageAsJson(c.texts[0].c()); break;
    case OP_DIALOG_RESIZE: resize_dialog(c.target, c.numbers[0], c.numbers[1]); break;
    case OP_DIALOG_CLOSE: close_dialog(c.target); break;
    case OP_QUIT:
        while (g_dialogs) close_dialog(g_dialogs->id);
        close_views();
        for (int i = 0; i < g_view_count; i++) DestroyWindow(g_views[i].window);
        PostQuitMessage(0);
        break;
    }
}

void drain() {
    for (;;) {
        AcquireSRWLockExclusive(&g_commands_lock);
        Command *c = g_first;
        if (c) { g_first = c->next; if (!g_first) g_last = nullptr; }
        ReleaseSRWLockExclusive(&g_commands_lock);
        if (!c) return;
        run(*c);
        delete c;
    }
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_DRAIN: drain(); return 0;
    case WM_SIZE:
        for (int i = 0; i < g_view_count; i++)
            if (g_views[i].window == window && g_views[i].controller) fit(window, g_views[i].controller.p);
        return 0;
    case WM_CLOSE: ShowWindow(window, SW_HIDE); return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

struct Start { Text title; int views; HANDLE ready; DWORD error; };

DWORD WINAPI thread_main(void *raw) {
    Start *start = static_cast<Start *>(raw);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW view_class = {};
    view_class.lpfnWndProc = window_procedure;
    view_class.hInstance = instance;
    view_class.lpszClassName = WINDOW_CLASS;
    RegisterClassW(&view_class);
    WNDCLASSW dialog_class = {};
    dialog_class.lpfnWndProc = dialog_procedure;
    dialog_class.hInstance = instance;
    dialog_class.lpszClassName = DIALOG_CLASS;
    RegisterClassW(&dialog_class);
    start->error = FAILED(hr) ? static_cast<DWORD>(hr) : 0;
    g_view_count = 0;
    for (int i = 0; i < start->views && !start->error; i++) {
        HWND window = CreateWindowExW(0, WINDOW_CLASS, start->title.c(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, WINDOW_WIDTH, WINDOW_HEIGHT,
            nullptr, nullptr, instance, nullptr);
        if (!window) { start->error = GetLastError(); break; }
        g_views[i].window = window;
        g_windows[i] = window;
        g_view_count = i + 1;
    }
    bool ok = start->error == 0;
    SetEvent(start->ready);
    MSG message;
    while (ok && GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    for (int i = 0; i < MAX_VIEWS; i++) { g_windows[i] = nullptr; g_views[i].window = nullptr; }
    CoUninitialize();
    return 0;
}

}  // namespace

extern "C" {

// Starts the window thread with `views` hidden windows. 0, or the error that stopped it.
int32_t rt_webview_start(const uint8_t *title, size_t title_len, const uint8_t *loader, size_t loader_len, uint32_t views) {
    if (g_thread) return ERROR_ALREADY_INITIALIZED;
    if (views == 0 || views > MAX_VIEWS) return ERROR_INVALID_PARAMETER;
    g_loader.utf8(loader, loader_len);
    Start start;
    start.title.utf8(title, title_len);
    start.views = static_cast<int>(views);
    start.error = 0;
    start.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!start.ready) return static_cast<int32_t>(GetLastError());
    HANDLE thread = CreateThread(nullptr, 0, thread_main, &start, 0, nullptr);
    if (!thread) { CloseHandle(start.ready); return static_cast<int32_t>(GetLastError()); }
    WaitForSingleObject(start.ready, INFINITE);
    CloseHandle(start.ready);
    if (start.error) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        return static_cast<int32_t>(start.error);
    }
    g_thread = thread;
    return 0;
}

// Queues one command. `numbers` and the texts depend on `op`. 0 when the thread is gone.
int32_t rt_webview_post(uint32_t op, uint64_t target, const int64_t *numbers, size_t numbers_len, const uint8_t *a, size_t a_len,
    const uint8_t *b, size_t b_len, const uint8_t *c, size_t c_len, const uint8_t *d, size_t d_len) {
    HWND window = g_windows[0];
    if (!window) return 0;
    Command *command = new Command();
    command->next = nullptr;
    command->op = op;
    command->target = target;
    for (size_t i = 0; i < 6; i++) command->numbers[i] = i < numbers_len ? numbers[i] : 0;
    command->texts[0].utf8(a, a_len);
    command->texts[1].utf8(b, b_len);
    command->texts[2].utf8(c, c_len);
    command->texts[3].utf8(d, d_len);
    AcquireSRWLockExclusive(&g_commands_lock);
    if (g_last) g_last->next = command; else g_first = command;
    g_last = command;
    ReleaseSRWLockExclusive(&g_commands_lock);
    return PostMessageW(window, WM_DRAIN, 0, 0) ? 1 : 0;
}

int32_t rt_webview_visible(uint32_t view) {
    HWND window = view < MAX_VIEWS ? g_windows[view] : nullptr;
    return window && IsWindowVisible(window) ? 1 : 0;
}

int32_t rt_webview_next(uint64_t *info, size_t len) { return g_events.pop(info, len); }

// Copies the texts of an event and frees it.
void rt_webview_take(uint64_t token, uint8_t *a, size_t a_len, uint8_t *b, size_t b_len) {
    Event *e = reinterpret_cast<Event *>(token);
    if (!e) return;
    if (a_len && a_len <= e->a.len) memcpy(a, e->a.p, a_len);
    if (b_len && b_len <= e->b.len) memcpy(b, e->b.p, b_len);
    free(e->a.p);
    free(e->b.p);
    free(e);
}

// Closes everything and waits for the thread.
void rt_webview_stop() {
    HANDLE thread = g_thread;
    if (!thread) return;
    if (rt_webview_post(OP_QUIT, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0)) WaitForSingleObject(thread, 10000);
    CloseHandle(thread);
    g_thread = nullptr;
}

}
