// The capture of a screen or window. Windows Graphics Capture hands its frames to the message
// queue of the thread that asked for them, so the capturer stays on a thread of its own, which
// keeps the newest frame.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "rt_media_api.h"

// `loader.c` forwards these to the library.
#define X(ret, name, params, args) ret rt_media_##name params;
RT_MEDIA_FUNCTIONS(X)
#undef X

#define SOURCE_GONE_AFTER_MS 3000
#define KIND_WINDOW 1
#define KIND_SYNTHETIC 100

void rt_media_sleep_precise(uint64_t nanoseconds);

enum { SCREEN_RUNS = 0, SCREEN_GONE = -1, SCREEN_UNAVAILABLE = -2 };

typedef struct {
    volatile LONG refs;
    volatile LONG stop;
    volatile LONG fps;
    int32_t kind;
    uint64_t source;
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE ready;
    uint64_t frame; // 0 without one
    RtFrameInfo info;
    int32_t state;
} screen;

static volatile LONG g_running;

// Some shells set APPWINDOW on non-activating surfaces to expose a taskbar entry.
int32_t rt_media_shareable_style(uint32_t style) { return (style & WS_EX_NOACTIVATE) == 0; }
int32_t rt_media_shareable_window(uint64_t id) { return rt_media_shareable_style((uint32_t)GetWindowLongPtrW((HWND)(uintptr_t)id, GWL_EXSTYLE)); }

static void screen_unref(screen *s) {
    if (InterlockedDecrement(&s->refs)) return;
    if (s->frame) rt_media_release(s->frame);
    DeleteCriticalSection(&s->lock);
    free(s);
}
static void put_frame(screen *s, uint64_t frame, const RtFrameInfo *info) {
    EnterCriticalSection(&s->lock);
    uint64_t old = s->stop ? frame : s->frame;
    if (!s->stop) {
        s->frame = frame;
        s->info = *info;
        WakeAllConditionVariable(&s->ready);
    }
    LeaveCriticalSection(&s->lock);
    if (old) rt_media_release(old);
}
static void end_with(screen *s, int32_t state) {
    EnterCriticalSection(&s->lock);
    s->state = state;
    WakeAllConditionVariable(&s->ready);
    LeaveCriticalSection(&s->lock);
}
static void pump_messages(void) {
    MSG message;
    while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// A picture without a screen, for tests. Source 2 is one that went away.
static int32_t synthetic_frame(const screen *s, int n, uint64_t *frame, RtFrameInfo *info) {
    static uint8_t luma[64 * 36], chroma[32 * 18];
    if (s->source == 2) return RT_CAPTURE_PERMANENT;
    memset(luma, 40 + n % 100, sizeof luma);
    memset(chroma, 128, sizeof chroma);
    *frame = rt_media_frame_from_i420(64, 36, luma, sizeof luma, 64, chroma, sizeof chroma, 32, chroma, sizeof chroma, 32);
    return *frame ? rt_media_frame_info(*frame, info) : RT_CAPTURE_TEMPORARY;
}

static unsigned __stdcall screen_thread(void *argument) {
    screen *s = argument;
    int synthetic = s->kind == KIND_SYNTHETIC;
    uint64_t capturer = synthetic ? 0 : rt_media_desktop_new(s->kind == KIND_WINDOW, 1);
    int32_t state = SCREEN_RUNS;
    if (!synthetic) {
        if (!capturer) state = SCREEN_UNAVAILABLE;
        else if (rt_media_desktop_select(capturer, s->source) != RT_OK) state = SCREEN_GONE;
        else if (rt_media_desktop_start(capturer, (uint32_t)s->fps) != RT_OK) state = SCREEN_UNAVAILABLE;
    }
    LARGE_INTEGER frequency, started, now;
    QueryPerformanceFrequency(&frequency);
    ULONGLONG gone_since = 0;
    for (int n = 0; state == SCREEN_RUNS && !s->stop; n++) {
        QueryPerformanceCounter(&started);
        pump_messages();
        uint64_t frame = 0;
        RtFrameInfo info;
        int32_t result = synthetic ? synthetic_frame(s, n, &frame, &info) : rt_media_desktop_capture(capturer, &frame, &info);
        if (result == RT_OK) {
            gone_since = 0;
            put_frame(s, frame, &info);
        } else if (result == RT_CAPTURE_PERMANENT) {
            if (!gone_since) gone_since = GetTickCount64();
            if (GetTickCount64() - gone_since >= SOURCE_GONE_AFTER_MS) state = SCREEN_GONE;
        }
        QueryPerformanceCounter(&now);
        uint64_t spent = (uint64_t)((double)(now.QuadPart - started.QuadPart) * 1e9 / (double)frequency.QuadPart);
        uint64_t period = 1000000000ull / (uint64_t)(s->fps > 0 ? s->fps : 1);
        if (spent < period) rt_media_sleep_precise(period - spent);
    }
    if (state != SCREEN_RUNS) end_with(s, state);
    if (capturer) rt_media_release(capturer);
    pump_messages();
    InterlockedDecrement(&g_running);
    screen_unref(s);
    return 0;
}

uint64_t rt_media_screen_open(int32_t kind, uint64_t source, uint32_t fps) {
    screen *s = calloc(1, sizeof *s);
    if (!s) return 0;
    s->refs = 2;
    s->kind = kind;
    s->source = source;
    s->fps = (LONG)fps;
    InitializeCriticalSection(&s->lock);
    InitializeConditionVariable(&s->ready);
    InterlockedIncrement(&g_running);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, screen_thread, s, 0, NULL);
    if (!thread) {
        InterlockedDecrement(&g_running);
        s->refs = 1;
        screen_unref(s);
        return 0;
    }
    CloseHandle(thread);
    return (uint64_t)(uintptr_t)s;
}
void rt_media_screen_set_fps(uint64_t handle, uint32_t fps) {
    screen *s = (screen *)(uintptr_t)handle;
    if (s) InterlockedExchange(&s->fps, (LONG)fps);
}
// 1 with a frame the caller releases, 0 when none came in time, -1 when the source is gone, -2
// when there is no capture on this computer.
int32_t rt_media_screen_next(uint64_t handle, uint32_t wait_ms, uint64_t *frame, RtFrameInfo *info) {
    screen *s = (screen *)(uintptr_t)handle;
    *frame = 0;
    if (!s) return SCREEN_UNAVAILABLE;
    EnterCriticalSection(&s->lock);
    if (!s->frame && s->state == SCREEN_RUNS) SleepConditionVariableCS(&s->ready, &s->lock, wait_ms);
    int32_t result = s->frame ? 1 : s->state;
    if (s->frame) {
        *frame = s->frame;
        *info = s->info;
        s->frame = 0;
    }
    LeaveCriticalSection(&s->lock);
    return result;
}
void rt_media_screen_close(uint64_t handle) {
    screen *s = (screen *)(uintptr_t)handle;
    if (!s) return;
    EnterCriticalSection(&s->lock);
    InterlockedExchange(&s->stop, 1);
    LeaveCriticalSection(&s->lock);
    screen_unref(s);
}
// Capture threads that still run, for tests.
int32_t rt_media_screen_running(void) { return (int32_t)g_running; }
