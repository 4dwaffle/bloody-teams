// Says when something in a set of folders changed. Folders are watched, not files, because editors and desktops
// replace a file (or the folder holding it) instead of writing into it.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

#define MAX_DIRS 62u

typedef struct Watch { HANDLE stop; HANDLE dirs[MAX_DIRS]; DWORD count; } Watch;

// `dirs` are paths split by newlines. One that cannot be watched is left out.
uint64_t rt_ui_kit_watch_open(const uint8_t *dirs, uint64_t len) {
    Watch *w = calloc(1u, sizeof(Watch));
    int n = len > 0uLL && len < 0x100000uLL ? MultiByteToWideChar(CP_UTF8, 0, (const char *)dirs, (int)len, NULL, 0) : 0;
    WCHAR *all = calloc((size_t)n + 1u, sizeof(WCHAR));
    if (!w || !all) { free(w); free(all); return 0uLL; }
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, (const char *)dirs, (int)len, all, n);
    w->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    for (WCHAR *at = all; w->stop && *at && w->count < MAX_DIRS;) {
        WCHAR *end = at;
        while (*end && *end != L'\n') end++;
        bool more = *end != 0;
        *end = 0;
        HANDLE h = FindFirstChangeNotificationW(at, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
        if (h != INVALID_HANDLE_VALUE) w->dirs[w->count++] = h;
        at = more ? end + 1 : end;
    }
    free(all);
    if (!w->stop) { free(w); return 0uLL; }
    return (uint64_t)(uintptr_t)w;
}

// 1 when something changed, 0 when `ms` passed, 2 after `stop`.
uint64_t rt_ui_kit_watch_wait(uint64_t watch, uint64_t ms) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return 2uLL;
    HANDLE all[MAX_DIRS + 1u];
    all[0] = w->stop;
    for (DWORD i = 0u; i < w->count; i++) all[i + 1u] = w->dirs[i];
    DWORD got = WaitForMultipleObjects(w->count + 1u, all, FALSE, ms > 0xFFFFFFFEuLL ? INFINITE : (DWORD)ms);
    if (got == WAIT_TIMEOUT) return 0uLL;
    if (got == WAIT_OBJECT_0 || got > WAIT_OBJECT_0 + w->count) return 2uLL;
    (void)FindNextChangeNotification(all[got - WAIT_OBJECT_0]);
    return 1uLL;
}

// Ends a `wait` on another thread.
void rt_ui_kit_watch_stop(uint64_t watch) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (w) SetEvent(w->stop);
}

// Only after the last `wait` has returned.
void rt_ui_kit_watch_close(uint64_t watch) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return;
    for (DWORD i = 0u; i < w->count; i++) FindCloseChangeNotification(w->dirs[i]);
    CloseHandle(w->stop);
    free(w);
}

// 1 when Windows runs a high contrast theme, 2 when apps should be dark, 4 when animations are off.
uint64_t rt_ui_kit_system_look(void) {
    uint64_t out = 0uLL;
    HIGHCONTRASTW hc = { .cbSize = sizeof(hc) };
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0u) out |= 1uLL;
    DWORD light = 1u, size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &size) == ERROR_SUCCESS && light == 0u) out |= 2uLL;
    BOOL animate = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0) && !animate) out |= 4uLL;
    return out;
}
