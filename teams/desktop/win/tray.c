// The notification area icon with its menu, on a thread of its own.
//
// The menu arrives as one entry per line: `depth TAB kind TAB flags TAB id TAB label`.
// Kinds: i item, c check item, m submenu, s separator. Flags: 1 enabled, 2 checked.
#include "rt.h"
#include <shellapi.h>
#include <stdio.h>

#define TRAY_MESSAGE (WM_APP + 1)
#define TRAY_UPDATE (WM_APP + 2)
#define TRAY_ID 1
#define MAX_DEPTH 8

static rt_queue_t g_clicks = RT_QUEUE_INIT;

typedef struct {
    HWND window;
    HANDLE thread;
    HANDLE ready;
    UINT taskbar_created;
    bool added;
    volatile LONG64 waker;
    // What the icon shows, guarded by `lock`: any thread sets it, the tray's thread reads it.
    SRWLOCK lock;
    HICON icon;
    wchar_t tooltip[128];
    wchar_t *menu;
} tray_t;

// A process has one notification center, so one icon at a time.
static SRWLOCK g_tray_lock = SRWLOCK_INIT;
static tray_t *g_tray;

static void click(tray_t *tray, const uint8_t *id, size_t len) {
    rt_queue_push(&g_clicks, NULL, id, len);
    rt_desktop_wake_signal((uint64_t)InterlockedCompareExchange64(&tray->waker, 0, 0));
}

static void notify_icon(tray_t *tray, bool again) {
    NOTIFYICONDATAW data = { .cbSize = sizeof(data) };
    data.hWnd = tray->window;
    data.uID = TRAY_ID;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = TRAY_MESSAGE;
    AcquireSRWLockExclusive(&tray->lock);
    data.hIcon = tray->icon;
    memcpy(data.szTip, tray->tooltip, sizeof(data.szTip));
    if (again || !tray->added) {
        tray->added = Shell_NotifyIconW(NIM_ADD, &data);
    } else {
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }
    ReleaseSRWLockExclusive(&tray->lock);
}

static wchar_t *field(wchar_t **rest, wchar_t end) {
    wchar_t *start = *rest;
    wchar_t *stop = wcschr(start, end);
    if (stop == NULL) {
        *rest = start + wcslen(start);
    } else {
        *stop = 0;
        *rest = stop + 1;
    }
    return start;
}

// `ids` keeps the id text of the command with the same index + 1.
static HMENU build_menu(wchar_t *text, wchar_t **ids, UINT max_ids) {
    HMENU levels[MAX_DEPTH] = { CreatePopupMenu() };
    UINT count = 0;
    while (*text != 0 && count < max_ids) {
        wchar_t *line = field(&text, L'\n');
        int depth = _wtoi(field(&line, L'\t'));
        wchar_t kind = field(&line, L'\t')[0];
        int flags = _wtoi(field(&line, L'\t'));
        wchar_t *id = field(&line, L'\t');
        if (depth < 0 || depth >= MAX_DEPTH || levels[depth] == NULL) continue;
        if (kind == L's') {
            AppendMenuW(levels[depth], MF_SEPARATOR, 0, NULL);
            continue;
        }
        UINT style = MF_STRING | (flags & 1 ? 0u : MF_GRAYED) | (flags & 2 ? MF_CHECKED : 0u);
        if (kind == L'm') {
            if (depth + 1 >= MAX_DEPTH) continue;
            HMENU submenu = CreatePopupMenu();
            levels[depth + 1] = submenu;
            AppendMenuW(levels[depth], style | MF_POPUP, (UINT_PTR)submenu, line);
        } else {
            ids[count++] = id;
            AppendMenuW(levels[depth], style, count, line);
        }
    }
    return levels[0];
}

static void show_menu(tray_t *tray) {
    AcquireSRWLockShared(&tray->lock);
    wchar_t *text = tray->menu != NULL ? _wcsdup(tray->menu) : NULL;
    ReleaseSRWLockShared(&tray->lock);
    if (text == NULL) return;
    wchar_t *ids[64];
    HMENU menu = build_menu(text, ids, 64);
    POINT at;
    GetCursorPos(&at);
    // Without the foreground the menu would stay open after a click elsewhere.
    SetForegroundWindow(tray->window);
    UINT chosen = (UINT)TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, at.x, at.y, 0, tray->window, NULL);
    PostMessageW(tray->window, WM_NULL, 0, 0);
    if (chosen > 0) {
        size_t len;
        uint8_t *id = rt_utf8(ids[chosen - 1], &len);
        if (id != NULL) click(tray, id, len);
        free(id);
    }
    DestroyMenu(menu);
    free(text);
}

static LRESULT CALLBACK tray_proc(HWND window, UINT message, WPARAM wide, LPARAM low) {
    tray_t *tray = (tray_t *)GetWindowLongPtrW(window, GWLP_USERDATA);
    if (tray != NULL) {
        if (message == TRAY_MESSAGE) {
            if (LOWORD(low) == WM_LBUTTONUP) click(tray, NULL, 0);
            if (LOWORD(low) == WM_RBUTTONUP) show_menu(tray);
            return 0;
        }
        if (message == TRAY_UPDATE) {
            notify_icon(tray, false);
            return 0;
        }
        // Explorer restarted and lost every icon.
        if (message == tray->taskbar_created) {
            notify_icon(tray, true);
            return 0;
        }
        if (message == WM_CLOSE) {
            NOTIFYICONDATAW data = { .cbSize = sizeof(data), .hWnd = window, .uID = TRAY_ID };
            Shell_NotifyIconW(NIM_DELETE, &data);
            DestroyWindow(window);
            return 0;
        }
        if (message == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(window, message, wide, low);
}

static DWORD WINAPI tray_thread(void *parameter) {
    tray_t *tray = parameter;
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSW class = { .lpfnWndProc = tray_proc, .hInstance = instance,
                        .lpszClassName = L"RtDesktopTray" };
    RegisterClassW(&class);
    tray->taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    // A hidden top-level window: a message-only one does not hear TaskbarCreated.
    tray->window = CreateWindowExW(WS_EX_TOOLWINDOW, class.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0,
                                   NULL, NULL, instance, NULL);
    if (tray->window != NULL) {
        SetWindowLongPtrW(tray->window, GWLP_USERDATA, (LONG_PTR)tray);
        notify_icon(tray, true);
    }
    SetEvent(tray->ready);
    if (tray->window == NULL) return 0;
    MSG message;
    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}

static bool fill(tray_t *tray, const uint8_t *bgra, size_t len, uint32_t size,
                 const uint8_t *tooltip, size_t tooltip_len, const uint8_t *menu, size_t menu_len) {
    HICON icon = NULL;
    if (size > 0) {
        if (len != (size_t)size * size * 4) return false;
        icon = rt_icon_from_bgra(bgra, size);
        if (icon == NULL) return false;
    }
    wchar_t *tip = rt_wide(tooltip, tooltip_len);
    wchar_t *entries = rt_wide(menu, menu_len);
    AcquireSRWLockExclusive(&tray->lock);
    HICON old = NULL;
    if (icon != NULL) {
        old = tray->icon;
        tray->icon = icon;
    }
    if (tip != NULL) wcsncpy_s(tray->tooltip, 128, tip, _TRUNCATE);
    free(tray->menu);
    tray->menu = entries;
    ReleaseSRWLockExclusive(&tray->lock);
    if (old != NULL) DestroyIcon(old);
    free(tip);
    return true;
}

static void close_tray(tray_t *tray) {
    if (tray == NULL) return;
    if (tray->window != NULL) PostMessageW(tray->window, WM_CLOSE, 0, 0);
    if (tray->thread != NULL) {
        WaitForSingleObject(tray->thread, INFINITE);
        CloseHandle(tray->thread);
    }
    if (tray->ready != NULL) CloseHandle(tray->ready);
    if (tray->icon != NULL) DestroyIcon(tray->icon);
    free(tray->menu);
    free(tray);
}

int32_t rt_desktop_tray_open(uint64_t waker, const uint8_t *bgra, size_t len, uint32_t size,
                             const uint8_t *tooltip, size_t tooltip_len, const uint8_t *menu,
                             size_t menu_len) {
    tray_t *tray = calloc(1, sizeof(*tray));
    if (tray == NULL) return 0;
    InitializeSRWLock(&tray->lock);
    tray->waker = (LONG64)waker;
    tray->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (tray->ready != NULL && size > 0 &&
        fill(tray, bgra, len, size, tooltip, tooltip_len, menu, menu_len)) {
        tray->thread = CreateThread(NULL, 0, tray_thread, tray, 0, NULL);
        if (tray->thread != NULL) WaitForSingleObject(tray->ready, INFINITE);
    }
    if (tray->window == NULL || !tray->added) {
        close_tray(tray);
        return 0;
    }
    AcquireSRWLockExclusive(&g_tray_lock);
    tray_t *previous = g_tray;
    g_tray = tray;
    ReleaseSRWLockExclusive(&g_tray_lock);
    close_tray(previous);
    return 1;
}

// Size 0 keeps the icon.
int32_t rt_desktop_tray_update(const uint8_t *bgra, size_t len, uint32_t size,
                               const uint8_t *tooltip, size_t tooltip_len, const uint8_t *menu,
                               size_t menu_len) {
    AcquireSRWLockShared(&g_tray_lock);
    bool done = g_tray != NULL && fill(g_tray, bgra, len, size, tooltip, tooltip_len, menu, menu_len);
    if (done) PostMessageW(g_tray->window, TRAY_UPDATE, 0, 0);
    ReleaseSRWLockShared(&g_tray_lock);
    return done ? 1 : 0;
}

void rt_desktop_tray_close(void) {
    AcquireSRWLockExclusive(&g_tray_lock);
    tray_t *tray = g_tray;
    g_tray = NULL;
    ReleaseSRWLockExclusive(&g_tray_lock);
    close_tray(tray);
}

// The id of the next chosen menu item. An empty id is a left click on the icon.
int64_t rt_desktop_tray_next(uint8_t *buf, size_t cap) {
    return rt_queue_take(&g_clicks, NULL, buf, cap);
}

// The menu a description builds, one line per entry again, so tests can read it without an icon.
static void describe(HMENU menu, int depth, wchar_t *const *ids, wchar_t *out, size_t cap) {
    int count = GetMenuItemCount(menu);
    for (int at = 0; at < count; at++) {
        wchar_t label[256] = L"";
        MENUITEMINFOW info = { .cbSize = sizeof(info) };
        info.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_STRING;
        info.dwTypeData = label;
        info.cch = 256;
        GetMenuItemInfoW(menu, (UINT)at, TRUE, &info);
        size_t used = wcslen(out);
        bool separator = (info.fType & MFT_SEPARATOR) != 0;
        const wchar_t *id = separator || info.hSubMenu != NULL ? L"" : ids[info.wID - 1];
        _snwprintf_s(out + used, cap - used, _TRUNCATE, L"%d %ls%ls%ls %ls %ls\n", depth,
                     separator ? L"-" : info.hSubMenu != NULL ? L">" : L"*",
                     info.fState & MFS_GRAYED ? L"off" : L"on",
                     info.fState & MFS_CHECKED ? L"+" : L"", id, label);
        if (info.hSubMenu != NULL) describe(info.hSubMenu, depth + 1, ids, out, cap);
    }
}

int64_t rt_desktop_tray_describe(const uint8_t *menu, size_t len, uint8_t *buf, size_t cap) {
    wchar_t *text = rt_wide(menu, len);
    wchar_t *out = calloc(8192, sizeof(wchar_t));
    int64_t size = -1;
    if (text != NULL && out != NULL) {
        wchar_t *ids[64];
        HMENU built = build_menu(text, ids, 64);
        describe(built, 0, ids, out, 8192);
        DestroyMenu(built);
        size_t bytes_len;
        uint8_t *bytes = rt_utf8(out, &bytes_len);
        if (bytes != NULL && bytes_len <= cap) memcpy(buf, bytes, bytes_len);
        if (bytes != NULL) size = (int64_t)bytes_len;
        free(bytes);
    }
    free(out);
    free(text);
    return size;
}
