// Opens a link in the program Windows has for it. Only `open_url` in system.blood calls this, after it checked the link.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdint.h>
#include <intrin.h>

// 1 when a program took it.
uint64_t rt_app_open_url(const uint8_t *url, uint64_t len) {
    WCHAR wide[8192];
    if (len == 0uLL || len > 8000uLL) return 0uLL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)url, (int)len, wide, 8191);
    if (n <= 0) return 0uLL;
    wide[n] = 0;
    return (intptr_t)ShellExecuteW(NULL, L"open", wide, NULL, NULL, SW_SHOWNORMAL) > 32 ? 1uLL : 0uLL;
}

// The same for a file or folder of this computer. Only `open_with_system` in system.blood calls this, after it checked the path.
uint64_t rt_app_open_path(const uint8_t *path, uint64_t len) { return rt_app_open_url(path, len); }


static int to_wide(const uint8_t *text, uint64_t len, WCHAR *out, int cap) {
    int n = len == 0uLL ? 0 : MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)(len > 2000uLL ? 2000uLL : len), out, cap - 1);
    out[n] = 0;
    return n;
}

// Shows why the program does not start, but only without a console or a file that takes the error output.
void rt_app_show_problem(const uint8_t *title, uint64_t title_len, const uint8_t *text, uint64_t len) {
    HANDLE errors = GetStdHandle(STD_ERROR_HANDLE);
    if (errors && errors != INVALID_HANDLE_VALUE && GetFileType(errors) != FILE_TYPE_UNKNOWN) return;
    WCHAR wide_title[2048], wide_text[2048];
    to_wide(title, title_len, wide_title, 2048);
    to_wide(text, len, wide_text, 2048);
    MessageBoxW(NULL, wide_text, wide_title, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

// Takes a variable out of the environment that programs started from here inherit.
void rt_app_forget_variable(const uint8_t *name, uint64_t len) {
    WCHAR wide[2048];
    if (to_wide(name, len, wide, 2048) > 0) SetEnvironmentVariableW(wide, NULL);
}

// The time this thread has worked, in nanoseconds: without the time it waited or other programs had the processor. For measuring only.
uint64_t rt_app_thread_work_ns(void) {
    static double per_ns = 0.0;
    if (per_ns == 0.0) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        uint64_t c0 = __rdtsc();
        do QueryPerformanceCounter(&b); while (b.QuadPart - a.QuadPart < f.QuadPart / 50);
        per_ns = (double)(__rdtsc() - c0) / ((double)(b.QuadPart - a.QuadPart) * 1e9 / (double)f.QuadPart);
    }
    ULONG64 cycles = 0uLL;
    if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) return 0uLL;
    return (uint64_t)((double)cycles / per_ns);
}
