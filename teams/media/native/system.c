// Small Windows services of a call: a sleep finer than the timer tick, a power request that
// keeps the computer and its display awake, and what the capture of a screen asks of Windows.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

void rt_media_sleep_precise(uint64_t nanoseconds) {
    if (nanoseconds == 0) return;
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    if (timer) {
        // Negative relative due time in 100-nanosecond intervals.
        uint64_t ticks = nanoseconds / 100;
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(ticks ? ticks : 1);
        BOOL armed = SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        if (armed) WaitForSingleObject(timer, INFINITE);
        CloseHandle(timer);
        if (armed) return;
    }
    Sleep((DWORD)((nanoseconds + 999999) / 1000000));
}

// How long the processor has worked on this thread. It counts in steps of about 16 ms.
uint64_t rt_media_thread_cpu_ns(void) {
    FILETIME created, ended, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user)) return 0;
    uint64_t in_kernel = (uint64_t)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime;
    uint64_t in_user = (uint64_t)user.dwHighDateTime << 32 | user.dwLowDateTime;
    return (in_kernel + in_user) * 100;
}

// 0 when Windows does not give a request.
uint64_t rt_media_awake_acquire(const uint8_t *reason, uint64_t reason_len) {
    WCHAR wide[128];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)reason, (int)(reason_len > 127 ? 127 : reason_len), wide, 127);
    wide[n > 0 ? n : 0] = 0;
    REASON_CONTEXT context = {0};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = wide;
    HANDLE request = PowerCreateRequest(&context);
    if (request == INVALID_HANDLE_VALUE || !request) return 0;
    PowerSetRequest(request, PowerRequestSystemRequired);
    PowerSetRequest(request, PowerRequestDisplayRequired);
    return (uint64_t)(uintptr_t)request;
}

void rt_media_awake_release(uint64_t handle) {
    HANDLE request = (HANDLE)(uintptr_t)handle;
    if (!request) return;
    PowerClearRequest(request, PowerRequestSystemRequired);
    PowerClearRequest(request, PowerRequestDisplayRequired);
    CloseHandle(request);
}

int32_t rt_media_shareable_style(uint32_t style);
int32_t rt_media_shareable_window(uint64_t id) { return rt_media_shareable_style((uint32_t)GetWindowLongPtrW((HWND)(uintptr_t)id, GWL_EXSTYLE)); }

// Windows has no dialog of its own for a share.
int32_t rt_media_screen_picks(void) { return 0; }

void rt_media_screen_turn(void) {
    MSG message;
    while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}
