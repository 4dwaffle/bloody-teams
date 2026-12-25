// The timeline of a start. Only `start_trace.blood` calls this.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

// Writes how long this program runs already, and `label`, into the file that BLOODY_TEAMS_START_TRACE names. Without the variable it does nothing.
void rt_base_start_mark(const uint8_t *label, uint64_t len) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static HANDLE file = NULL;
    static ULONGLONG born = 0;
    BOOL first = FALSE;
    if (InitOnceBeginInitialize(&once, 0, &first, NULL) && first) {
        WCHAR path[2048];
        DWORD n = GetEnvironmentVariableW(L"BLOODY_TEAMS_START_TRACE", path, 2048);
        if (n > 0 && n < 2048) {
            FILETIME created, a, b, c;
            HANDLE opened = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (opened != INVALID_HANDLE_VALUE && GetProcessTimes(GetCurrentProcess(), &created, &a, &b, &c)) {
                born = ((ULONGLONG)created.dwHighDateTime << 32) | created.dwLowDateTime;
                file = opened;
            }
        }
        InitOnceComplete(&once, 0, NULL);
    }
    if (!file) return;
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    ULONGLONG spent = (((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime) - born;
    char line[300];
    int head = wsprintfA(line, "%u.%u ms ", (unsigned)(spent / 10000), (unsigned)(spent / 1000 % 10));
    int tail = (int)(len > 200uLL ? 200uLL : len);
    for (int i = 0; i < tail; i++) line[head + i] = (char)label[i];
    line[head + tail] = '\n';
    DWORD written;
    WriteFile(file, line, (DWORD)(head + tail + 1), &written, NULL);
}
