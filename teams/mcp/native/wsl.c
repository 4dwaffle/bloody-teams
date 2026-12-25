// Runs `wsl.exe` hidden and reads its output. Exported names start with `rt_mcp_`.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

static DWORD start(const wchar_t *program, wchar_t *command_line, HANDLE output, HANDLE *process) {
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    if (nothing == INVALID_HANDLE_VALUE) return GetLastError();
    STARTUPINFOW startup = {0};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nothing;
    startup.hStdOutput = output;
    startup.hStdError = nothing;
    PROCESS_INFORMATION info = {0};
    DWORD error = CreateProcessW(program, command_line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &startup, &info) ? 0 : GetLastError();
    CloseHandle(nothing);
    if (error) return error;
    CloseHandle(info.hThread);
    *process = info.hProcess;
    return 0;
}

// Runs the UTF-8 `command_line`. Gives the size of its output, at most `capacity`, or -1 when it failed.
int64_t rt_mcp_wsl(const uint8_t *command_line, size_t length, uint8_t *out, size_t capacity) {
    wchar_t program[MAX_PATH + 16];
    UINT folder = GetSystemDirectoryW(program, MAX_PATH);
    if (!folder || folder >= MAX_PATH || length > 32000) return -1;
    lstrcpyW(program + folder, L"\wsl.exe");
    wchar_t *wide = calloc(length + 1, sizeof(wchar_t));
    if (!wide) return -1;
    HANDLE reader = NULL, writer = NULL, process = NULL;
    int64_t size = -1;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)command_line, (int)length, wide, (int)length) > 0 &&
        CreatePipe(&reader, &writer, NULL, 0) && SetHandleInformation(writer, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
        start(program, wide, writer, &process) == 0) {
        CloseHandle(writer);
        writer = NULL;
        size_t total = 0;
        uint8_t chunk[4096];
        DWORD count = 0;
        // Read to the end even when `out` is full, so the program is not stuck on a full pipe.
        while (ReadFile(reader, chunk, sizeof(chunk), &count, NULL) && count) {
            size_t kept = count < capacity - total ? count : capacity - total;
            CopyMemory(out + total, chunk, kept);
            total += kept;
        }
        DWORD code = 1;
        WaitForSingleObject(process, INFINITE);
        if (GetExitCodeProcess(process, &code) && code == 0) size = (int64_t)total;
    }
    if (process) CloseHandle(process);
    if (writer) CloseHandle(writer);
    if (reader) CloseHandle(reader);
    free(wide);
    return size;
}
