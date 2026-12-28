// Window placement, taskbar and system state. Windows are named by their HWND as an integer.
#include "rt.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shobjidl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFE
#endif

static HWND hwnd(int64_t handle) { return (HWND)(intptr_t)handle; }

static void add_ex_style(HWND window, LONG_PTR added, LONG_PTR removed) {
    LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    SetWindowLongPtrW(window, GWL_EXSTYLE, (style & ~removed) | added);
}

void rt_desktop_window_prepare_toast(int64_t handle) {
    // A popup created with style 0 gets a caption frame from Windows on its own.
    LONG_PTR style = GetWindowLongPtrW(hwnd(handle), GWL_STYLE);
    SetWindowLongPtrW(hwnd(handle), GWL_STYLE,
                      (style & ~(LONG_PTR)(WS_CAPTION | WS_THICKFRAME)) | (LONG_PTR)WS_POPUP);
    SetWindowPos(hwnd(handle), NULL, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    add_ex_style(hwnd(handle), WS_EX_NOACTIVATE, 0);
    COLORREF no_border = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(hwnd(handle), DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(hwnd(handle), DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
}

void rt_desktop_window_set_activatable(int64_t handle, int32_t activatable) {
    if (activatable) {
        add_ex_style(hwnd(handle), 0, WS_EX_NOACTIVATE);
        SetForegroundWindow(hwnd(handle));
    } else {
        add_ex_style(hwnd(handle), WS_EX_NOACTIVATE, 0);
    }
}

// Fills left, top, right, bottom and the dpi.
static int32_t monitor_area(HMONITOR monitor, UINT dpi, int32_t *out) {
    MONITORINFO info = { .cbSize = sizeof(info) };
    if (!GetMonitorInfoW(monitor, &info)) return 0;
    out[0] = info.rcWork.left;
    out[1] = info.rcWork.top;
    out[2] = info.rcWork.right;
    out[3] = info.rcWork.bottom;
    out[4] = dpi == 0 ? 96 : (int32_t)dpi;
    return 1;
}

static UINT monitor_dpi(HMONITOR monitor) {
    UINT x = 0, y = 0;
    return SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) ? x : 0;
}

int32_t rt_desktop_window_work_area(int64_t handle, int32_t *out, size_t len) {
    if (len < 5) return 0;
    return monitor_area(MonitorFromWindow(hwnd(handle), MONITOR_DEFAULTTONEAREST),
                        GetDpiForWindow(hwnd(handle)), out);
}

int32_t rt_desktop_work_area_at(int32_t x, int32_t y, int32_t *out, size_t len) {
    if (len < 5) return 0;
    HMONITOR monitor = MonitorFromPoint((POINT){ x, y }, MONITOR_DEFAULTTONEAREST);
    return monitor_area(monitor, monitor_dpi(monitor), out);
}

int32_t rt_desktop_work_area_around(int32_t left, int32_t top, int32_t right, int32_t bottom,
                                    int32_t *out, size_t len) {
    if (len < 5) return 0;
    RECT rect = { left, top, right, bottom };
    HMONITOR monitor = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
    return monitor_area(monitor, monitor_dpi(monitor), out);
}

void rt_desktop_window_place(int64_t handle, int32_t x, int32_t y, int32_t width, int32_t height,
                             int32_t topmost) {
    SetWindowPos(hwnd(handle), topmost ? HWND_TOPMOST : NULL, x, y, width, height,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | (topmost ? 0u : SWP_NOZORDER));
}

int32_t rt_desktop_window_is_topmost(int64_t handle) {
    return (GetWindowLongPtrW(hwnd(handle), GWL_EXSTYLE) & WS_EX_TOPMOST) != 0 ? 1 : 0;
}

int64_t rt_desktop_window_above(int64_t handle) {
    return (int64_t)(intptr_t)GetWindow(hwnd(handle), GW_HWNDPREV);
}

void rt_desktop_window_insert_after(int64_t handle, int64_t after) {
    SetWindowPos(hwnd(handle), hwnd(after), 0, 0, 0, 0,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE);
}

void rt_desktop_window_show_inactive(int64_t handle) { ShowWindow(hwnd(handle), SW_SHOWNOACTIVATE); }

void rt_desktop_window_hide(int64_t handle) { ShowWindow(hwnd(handle), SW_HIDE); }

void rt_desktop_window_restore_and_raise(int64_t handle) {
    ShowWindow(hwnd(handle), IsIconic(hwnd(handle)) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd(handle));
}

void rt_desktop_window_exclude_from_capture(int64_t handle) {
    SetWindowDisplayAffinity(hwnd(handle), WDA_EXCLUDEFROMCAPTURE);
}

void rt_desktop_window_click_through(int64_t handle) {
    add_ex_style(hwnd(handle), WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE, 0);
    // A layered window stays invisible until its alpha is set.
    SetLayeredWindowAttributes(hwnd(handle), 0, 255, LWA_ALPHA);
}

int32_t rt_desktop_window_pointer_over(int64_t handle) {
    POINT at;
    if (!GetCursorPos(&at)) return 0;
    return GetAncestor(WindowFromPoint(at), GA_ROOT) == hwnd(handle);
}

typedef struct {
    wchar_t *text;
    size_t len, cap;
    bool failed;
} own_windows_t;

static BOOL CALLBACK add_own_window(HWND window, LPARAM into) {
    own_windows_t *list = (own_windows_t *)into;
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    if (process != GetCurrentProcessId() || !IsWindowVisible(window)) return TRUE;
    wchar_t title[256] = L"";
    GetWindowTextW(window, title, 256);
    for (wchar_t *at = title; *at != 0; at++) {
        if (*at == L'\n' || *at == L'\t') *at = L' ';
    }
    RECT rect = { 0 };
    GetWindowRect(window, &rect);
    if (list->cap - list->len < 400) {
        wchar_t *more = realloc(list->text, (list->cap * 2 + 800) * sizeof(wchar_t));
        if (more == NULL) {
            list->failed = true;
            return FALSE;
        }
        list->text = more;
        list->cap = list->cap * 2 + 800;
    }
    int written = swprintf(list->text + list->len, list->cap - list->len, L"%lld\t%ld\t%ls\n",
                           (long long)(intptr_t)window, (long)rect.top, title);
    if (written > 0) list->len += (size_t)written;
    return TRUE;
}

// The visible windows of this process, one per line: `handle TAB top TAB title`.
int64_t rt_desktop_own_windows(uint8_t *buf, size_t cap) {
    own_windows_t list = { 0 };
    EnumWindows(add_own_window, (LPARAM)&list);
    int64_t size = -1;
    if (!list.failed && list.text != NULL) {
        size_t len = 0;
        uint8_t *bytes = rt_utf8(list.text, &len);
        if (bytes != NULL) {
            if (len <= cap) memcpy(buf, bytes, len);
            size = (int64_t)len;
        }
        free(bytes);
    }
    free(list.text);
    return size;
}

int32_t rt_desktop_window_minimized(int64_t handle) { return IsIconic(hwnd(handle)) ? 1 : 0; }

static int32_t copy_rect(const RECT *rect, int32_t *out) {
    out[0] = rect->left;
    out[1] = rect->top;
    out[2] = rect->right;
    out[3] = rect->bottom;
    return 1;
}

int32_t rt_desktop_window_rect(int64_t handle, int32_t *out, size_t len) {
    RECT rect;
    if (len < 4 || !GetWindowRect(hwnd(handle), &rect)) return 0;
    return copy_rect(&rect, out);
}

int32_t rt_desktop_window_visible_frame(int64_t handle, int32_t *out, size_t len) {
    HWND window = hwnd(handle);
    if (len < 4 || IsIconic(window) || !IsWindowVisible(window)) return 0;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) {
        return 0;
    }
    RECT rect;
    // Excludes the invisible resize margin that GetWindowRect includes.
    if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect))) &&
        !GetWindowRect(window, &rect)) {
        return 0;
    }
    return copy_rect(&rect, out);
}

int32_t rt_desktop_screen_frame(uint32_t index, int32_t *out, size_t len) {
    DISPLAY_DEVICEW device = { .cb = sizeof(device) };
    if (len < 4 || !EnumDisplayDevicesW(NULL, index, &device, 0) ||
        (device.StateFlags & DISPLAY_DEVICE_ACTIVE) == 0) {
        return 0;
    }
    DEVMODEW mode = { .dmSize = sizeof(mode) };
    if (!EnumDisplaySettingsW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode)) return 0;
    out[0] = mode.dmPosition.x;
    out[1] = mode.dmPosition.y;
    out[2] = mode.dmPosition.x + (int32_t)mode.dmPelsWidth;
    out[3] = mode.dmPosition.y + (int32_t)mode.dmPelsHeight;
    return 1;
}

int32_t rt_desktop_system_quiet(void) {
    QUERY_USER_NOTIFICATION_STATE state;
    if (FAILED(SHQueryUserNotificationState(&state))) return 0;
    return state == QUNS_BUSY || state == QUNS_RUNNING_D3D_FULL_SCREEN ||
                   state == QUNS_PRESENTATION_MODE || state == QUNS_QUIET_TIME
               ? 1
               : 0;
}

void rt_desktop_window_flash(int64_t handle, int32_t on) {
    FLASHWINFO info = {
        .cbSize = sizeof(info),
        .hwnd = hwnd(handle),
        .dwFlags = on ? FLASHW_TRAY | FLASHW_TIMERNOFG : FLASHW_STOP,
    };
    FlashWindowEx(&info);
}

uint32_t rt_desktop_window_small_icon_size(int64_t handle) {
    int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForWindow(hwnd(handle)));
    return size < 16 ? 16 : (uint32_t)size;
}

uint32_t rt_desktop_window_dpi(int64_t handle) {
    UINT dpi = GetDpiForWindow(hwnd(handle));
    return dpi == 0 ? 96 : dpi;
}

// The badge on the taskbar button. Size 0 removes it.
int32_t rt_desktop_window_set_overlay(int64_t handle, const uint8_t *bgra, size_t len,
                                      uint32_t size, const uint8_t *description,
                                      size_t description_len) {
    if (len != (size_t)size * size * 4) return 0;
    rt_com();
    ITaskbarList3 *taskbar = NULL;
    if (FAILED(CoCreateInstance(&CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER, &IID_ITaskbarList3,
                                (void **)&taskbar))) {
        return 0;
    }
    HRESULT hr = ITaskbarList3_HrInit(taskbar);
    if (SUCCEEDED(hr)) {
        HICON icon = size > 0 ? rt_icon_from_bgra(bgra, size) : NULL;
        wchar_t *text = rt_wide(description, description_len);
        if (size > 0 && icon == NULL) {
            hr = E_FAIL;
        } else {
            hr = ITaskbarList3_SetOverlayIcon(taskbar, hwnd(handle), icon, text);
        }
        free(text);
        if (icon != NULL) DestroyIcon(icon);
    }
    ITaskbarList3_Release(taskbar);
    return SUCCEEDED(hr) ? 1 : 0;
}

int32_t rt_desktop_window_set_icon(int64_t handle, const uint8_t *bgra, size_t len, uint32_t size,
                                   int32_t big) {
    if (size == 0 || len != (size_t)size * size * 4) return 0;
    HICON icon = rt_icon_from_bgra(bgra, size);
    if (icon == NULL) return 0;
    LRESULT previous =
        SendMessageW(hwnd(handle), WM_SETICON, big ? ICON_BIG : ICON_SMALL, (LPARAM)icon);
    if (previous != 0) DestroyIcon((HICON)previous);
    return 1;
}

// Nothing here waits for the main thread: the web views have one of their own.
int32_t rt_desktop_main_turn(uint32_t ms) {
    (void)ms;
    return 0;
}

int32_t rt_desktop_animations_enabled(void) {
    BOOL enabled = TRUE;
    BOOL read = SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
    return !read || enabled ? 1 : 0;
}
