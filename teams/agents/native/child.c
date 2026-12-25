// A child process whose pipes one thread can wait on together: std runs a program to its end
// only, and a run needs its output line by line, a stop button and the process id at once.
// Exported names start with `rt_agents_`. All text is UTF-8 with its length.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHUNK 65536

typedef struct {
    HANDLE pipe;
    OVERLAPPED io;
    uint8_t *data;
    DWORD length;   // bytes ready in data
    BOOL pending;   // an overlapped call runs
    BOOL done;      // end of the stream
} Stream;

typedef struct {
    HANDLE process;
    DWORD id;
    Stream in, out, err;
} Child;

static wchar_t *wide(const uint8_t *text, size_t length) {
    if (length > INT_MAX / 2) return NULL;
    int count = length ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)length, NULL, 0) : 0;
    if (length && count <= 0) return NULL;
    wchar_t *out = calloc((size_t)count + 1, sizeof(wchar_t));
    if (out && count) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)length, out, count);
    return out;
}

static void close_handle(HANDLE *handle) {
    if (*handle && *handle != INVALID_HANDLE_VALUE) CloseHandle(*handle);
    *handle = NULL;
}

static void close_stream(Stream *stream) {
    if (stream->pending) {
        DWORD ignored;
        CancelIoEx(stream->pipe, &stream->io);
        GetOverlappedResult(stream->pipe, &stream->io, &ignored, TRUE);
        stream->pending = FALSE;
    }
    close_handle(&stream->pipe);
    close_handle(&stream->io.hEvent);
    free(stream->data);
    stream->data = NULL;
    stream->done = TRUE;
}

// This side of a pipe is overlapped, the child's side is a plain inheritable handle.
static DWORD open_pipe(Stream *stream, BOOL child_reads, HANDLE *child_end) {
    static volatile LONG counter;
    wchar_t name[96];
    swprintf(name, 96, L"\\\\.\\pipe\\bloody-teams-agent-%lu-%lu-%lu", GetCurrentProcessId(), GetTickCount(), (unsigned long)InterlockedIncrement(&counter));
    stream->pipe = CreateNamedPipeW(name,
        (child_reads ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, CHUNK, CHUNK, 0, NULL);
    if (stream->pipe == INVALID_HANDLE_VALUE) return GetLastError();
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    *child_end = CreateFileW(name, child_reads ? GENERIC_READ : GENERIC_WRITE, 0, &inherit, OPEN_EXISTING, 0, NULL);
    if (*child_end == INVALID_HANDLE_VALUE) return GetLastError();
    stream->io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    return stream->io.hEvent ? 0 : GetLastError();
}

static DWORD open_null(Stream *stream, BOOL child_reads, HANDLE *child_end) {
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    stream->done = TRUE;
    *child_end = CreateFileW(L"NUL", child_reads ? GENERIC_READ : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    return *child_end == INVALID_HANDLE_VALUE ? GetLastError() : 0;
}

// The parent's environment with `changes` ("NAME=value" entries, each ended by a NUL) on top.
static wchar_t *environment_with(const wchar_t *changes, size_t changes_length) {
    wchar_t *parent = GetEnvironmentStringsW();
    if (!parent) return NULL;
    size_t total = 0;
    while (parent[total]) total += wcslen(parent + total) + 1;
    wchar_t *block = calloc(total + changes_length + 2, sizeof(wchar_t));
    size_t at = 0;
    for (const wchar_t *entry = parent; block && *entry; entry += wcslen(entry) + 1) {
        const wchar_t *equals = wcschr(entry + 1, L'=');
        size_t name = equals ? (size_t)(equals - entry) + 1 : 0;
        BOOL replaced = FALSE;
        for (const wchar_t *change = changes; name && change < changes + changes_length; change += wcslen(change) + 1)
            if (_wcsnicmp(change, entry, name) == 0) replaced = TRUE;
        if (replaced) continue;
        size_t length = wcslen(entry) + 1;
        memcpy(block + at, entry, length * sizeof(wchar_t));
        at += length;
    }
    if (block) memcpy(block + at, changes, changes_length * sizeof(wchar_t));
    FreeEnvironmentStringsW(parent);
    return block;
}

static void close_child(Child *child) {
    close_stream(&child->in);
    close_stream(&child->out);
    close_stream(&child->err);
    close_handle(&child->process);
    free(child);
}

static DWORD start(Child *child, const wchar_t *program, wchar_t *command_line, const wchar_t *cwd, wchar_t *environment, HANDLE ends[3]) {
    // Only these three handles reach the child, whatever else in this process is inheritable.
    STARTUPINFOEXW startup = {0};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = ends[0];
    startup.StartupInfo.hStdOutput = ends[1];
    startup.StartupInfo.hStdError = ends[2];
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    startup.lpAttributeList = malloc(size);
    if (!startup.lpAttributeList) return ERROR_NOT_ENOUGH_MEMORY;
    DWORD error = 0;
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
        error = GetLastError();
        free(startup.lpAttributeList);
        return error;
    }
    PROCESS_INFORMATION info = {0};
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, ends, 3 * sizeof(HANDLE), NULL, NULL) ||
        !CreateProcessW(program, command_line, NULL, NULL, TRUE,
            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, environment, cwd, &startup.StartupInfo, &info))
        error = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    if (error) return error;
    CloseHandle(info.hThread);
    child->process = info.hProcess;
    child->id = info.dwProcessId;
    return 0;
}

// Starts `program` with its whole command line. `piped` has bit 0 for stdin, 1 for stdout and
// 2 for stderr; the others are NUL. Gives the child, or minus the Windows error.
int64_t rt_agents_spawn(const uint8_t *program, size_t program_length, const uint8_t *command_line, size_t command_line_length,
                        const uint8_t *cwd, size_t cwd_length, const uint8_t *changes, size_t changes_length, uint32_t piped) {
    Child *child = calloc(1, sizeof(Child));
    wchar_t *program_w = wide(program, program_length);
    wchar_t *command_line_w = wide(command_line, command_line_length);
    wchar_t *cwd_w = wide(cwd, cwd_length);
    wchar_t *changes_w = wide(changes, changes_length);
    int changes_count = changes_length ? MultiByteToWideChar(CP_UTF8, 0, (const char *)changes, (int)changes_length, NULL, 0) : 0;
    wchar_t *environment = changes_w ? environment_with(changes_w, (size_t)changes_count) : NULL;
    HANDLE ends[3] = {0};
    DWORD error = 0;
    if (!child || !program_w || !command_line_w || !cwd_w || !environment) error = ERROR_INVALID_PARAMETER;
    Stream *streams[3] = {&child->in, &child->out, &child->err};
    for (int i = 0; i < 3 && !error; i++)
        error = (piped >> i) & 1 ? open_pipe(streams[i], i == 0, &ends[i]) : open_null(streams[i], i == 0, &ends[i]);
    if (!error) error = start(child, program_w, command_line_w, cwd_length ? cwd_w : NULL, environment, ends);
    for (int i = 0; i < 3; i++) close_handle(&ends[i]);
    free(program_w);
    free(command_line_w);
    free(cwd_w);
    free(changes_w);
    free(environment);
    if (error) {
        if (child) close_child(child);
        return -(int64_t)error;
    }
    return (int64_t)(intptr_t)child;
}

// Starts a program that lives on by itself, such as a terminal, with a window of its own. 0, or the Windows error.
uint32_t rt_agents_start_detached(const uint8_t *program, size_t program_length, const uint8_t *command_line, size_t command_line_length,
                                  const uint8_t *cwd, size_t cwd_length, const uint8_t *changes, size_t changes_length) {
    wchar_t *program_w = wide(program, program_length);
    wchar_t *command_line_w = wide(command_line, command_line_length);
    wchar_t *cwd_w = wide(cwd, cwd_length);
    wchar_t *changes_w = wide(changes, changes_length);
    int changes_count = changes_length ? MultiByteToWideChar(CP_UTF8, 0, (const char *)changes, (int)changes_length, NULL, 0) : 0;
    wchar_t *environment = changes_w ? environment_with(changes_w, (size_t)changes_count) : NULL;
    STARTUPINFOW startup = {sizeof(startup)};
    PROCESS_INFORMATION info = {0};
    DWORD error = 0;
    if (!program_w || !command_line_w || !cwd_w || !environment) error = ERROR_INVALID_PARAMETER;
    else if (!CreateProcessW(program_w, command_line_w, NULL, NULL, FALSE, CREATE_UNICODE_ENVIRONMENT, environment, cwd_length ? cwd_w : NULL, &startup, &info))
        error = GetLastError();
    if (info.hThread) CloseHandle(info.hThread);
    if (info.hProcess) CloseHandle(info.hProcess);
    free(program_w);
    free(command_line_w);
    free(cwd_w);
    free(changes_w);
    free(environment);
    return error;
}

uint32_t rt_agents_pid(uint64_t handle) { return ((Child *)(uintptr_t)handle)->id; }

// Sends `bytes` to stdin in the background and closes it when they are written.
void rt_agents_write_stdin(uint64_t handle, const uint8_t *bytes, size_t length) {
    Stream *in = &((Child *)(uintptr_t)handle)->in;
    if (in->done || in->pending) return;
    if (length && length <= MAXDWORD) {
        in->data = malloc(length);
        if (in->data) {
            memcpy(in->data, bytes, length);
            if (WriteFile(in->pipe, in->data, (DWORD)length, NULL, &in->io) || GetLastError() == ERROR_IO_PENDING) {
                in->pending = TRUE;
                return;
            }
        }
    }
    close_stream(in);
}

static void finish_stdin(Stream *in) {
    DWORD written;
    if (!in->pending || (!GetOverlappedResult(in->pipe, &in->io, &written, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE)) return;
    in->pending = FALSE;
    close_stream(in);
}

static void begin_read(Stream *stream) {
    if (stream->done || stream->pending || stream->length) return;
    if (!stream->data) stream->data = malloc(CHUNK);
    if (!stream->data) {
        close_stream(stream);
        return;
    }
    if (ReadFile(stream->pipe, stream->data, CHUNK, NULL, &stream->io) || GetLastError() == ERROR_IO_PENDING) stream->pending = TRUE;
    else close_stream(stream);
}

static void finish_read(Stream *stream) {
    DWORD count = 0;
    if (!stream->pending) return;
    if (GetOverlappedResult(stream->pipe, &stream->io, &count, FALSE)) {
        stream->pending = FALSE;
        stream->length = count;
    } else if (GetLastError() != ERROR_IO_INCOMPLETE) {
        stream->pending = FALSE;
        close_stream(stream);
    }
}

// Copies what stream 1 (stdout) or 2 (stderr) has ready: the count, 0 when nothing came yet, -1 at its end.
// `out` must hold 65536 bytes.
int64_t rt_agents_read(uint64_t handle, uint32_t which, uint8_t *out, size_t capacity) {
    Child *child = (Child *)(uintptr_t)handle;
    Stream *stream = which == 1 ? &child->out : &child->err;
    begin_read(stream);
    finish_read(stream);
    if (stream->length && capacity >= stream->length) {
        DWORD count = stream->length;
        memcpy(out, stream->data, count);
        stream->length = 0;
        begin_read(stream);
        return count;
    }
    return stream->done ? -1 : 0;
}

// Waits until a pipe has something, the child ends, or `milliseconds` pass.
void rt_agents_wait(uint64_t handle, uint32_t milliseconds) {
    Child *child = (Child *)(uintptr_t)handle;
    HANDLE waits[4];
    DWORD count = 0;
    begin_read(&child->out);
    begin_read(&child->err);
    if (child->out.length || child->err.length) return;
    if (child->in.pending) waits[count++] = child->in.io.hEvent;
    if (child->out.pending) waits[count++] = child->out.io.hEvent;
    if (child->err.pending) waits[count++] = child->err.io.hEvent;
    // An ended process stays signaled, so it is only waited for when nothing else is left.
    if (!count || WaitForSingleObject(child->process, 0) == WAIT_TIMEOUT) waits[count++] = child->process;
    WaitForMultipleObjects(count, waits, FALSE, milliseconds);
    finish_stdin(&child->in);
}

// The exit code as Windows keeps it, or -1 while the child runs.
int64_t rt_agents_exit_code(uint64_t handle) {
    Child *child = (Child *)(uintptr_t)handle;
    DWORD code = 0;
    if (WaitForSingleObject(child->process, 0) != WAIT_OBJECT_0) return -1;
    return GetExitCodeProcess(child->process, &code) ? (int64_t)code : 0;
}

void rt_agents_kill(uint64_t handle) {
    Child *child = (Child *)(uintptr_t)handle;
    TerminateProcess(child->process, 1);
    WaitForSingleObject(child->process, 5000);
}

// Ends the child if it still runs, and frees everything.
void rt_agents_close(uint64_t handle) {
    Child *child = (Child *)(uintptr_t)handle;
    if (WaitForSingleObject(child->process, 0) == WAIT_TIMEOUT) TerminateProcess(child->process, 1);
    close_child(child);
}

// The system's text for a Windows error, as UTF-8 in `out`; gives its length.
uint64_t rt_agents_error_text(uint32_t code, uint8_t *out, size_t capacity) {
    wchar_t text[512];
    DWORD count = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, text, 512, NULL);
    while (count && (text[count - 1] == L'\r' || text[count - 1] == L'\n' || text[count - 1] == L' ')) count--;
    int length = count ? WideCharToMultiByte(CP_UTF8, 0, text, (int)count, (char *)out, (int)capacity, NULL, NULL) : 0;
    return length > 0 ? (uint64_t)length : 0;
}
