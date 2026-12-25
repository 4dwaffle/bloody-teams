// One running instance: a named pipe that a second start sends its command through.
#include "rt.h"

#define CONNECT_ATTEMPTS 20
#define CONNECT_INTERVAL_MS 100

static rt_queue_t g_messages = RT_QUEUE_INIT;
static volatile LONG g_activation;
static volatile LONG64 g_command_waker;

void rt_desktop_instance_push(const uint8_t *message, size_t len) {
    if (len > 0) rt_queue_push(&g_messages, NULL, message, len);
}

int64_t rt_desktop_instance_next(uint8_t *buf, size_t cap) {
    return rt_queue_take(&g_messages, NULL, buf, cap);
}

int32_t rt_desktop_instance_take_activation(void) {
    return InterlockedExchange(&g_activation, 0) != 0 ? 1 : 0;
}

void rt_desktop_instance_set_waker(uint64_t id) {
    InterlockedExchange64(&g_command_waker, (LONG64)id);
}

static DWORD WINAPI serve(void *parameter) {
    HANDLE pipe = parameter;
    for (;;) {
        bool connected = ConnectNamedPipe(pipe, NULL) != 0;
        if (!connected) {
            DWORD error = GetLastError();
            connected = error == ERROR_PIPE_CONNECTED || error == ERROR_NO_DATA;
        }
        if (connected) {
            uint8_t *message = NULL;
            size_t len = 0, cap = 0;
            for (;;) {
                if (cap - len < 4096) {
                    uint8_t *grown = realloc(message, cap + 65536);
                    if (grown == NULL) break;
                    message = grown;
                    cap += 65536;
                }
                DWORD got = 0;
                if (!ReadFile(pipe, message + len, 4096, &got, NULL) || got == 0) break;
                len += got;
            }
            rt_desktop_instance_push(message, len);
            free(message);
            InterlockedExchange(&g_activation, 1);
            rt_desktop_wake_signal((uint64_t)InterlockedCompareExchange64(&g_command_waker, 0, 0));
        } else {
            Sleep(CONNECT_INTERVAL_MS);
        }
        DisconnectNamedPipe(pipe);
    }
}

int32_t rt_desktop_instance_try_primary(const uint8_t *path, size_t len) {
    wchar_t *wide = rt_wide(path, len);
    if (wide == NULL) return 1;
    HANDLE pipe = CreateNamedPipeW(
        wide, PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 0, 0, NULL);
    DWORD error = GetLastError();
    free(wide);
    if (pipe == INVALID_HANDLE_VALUE) {
        return error != ERROR_ACCESS_DENIED && error != ERROR_PIPE_BUSY ? 1 : 0;
    }
    HANDLE thread = CreateThread(NULL, 0, serve, pipe, 0, NULL);
    if (thread != NULL) CloseHandle(thread);
    return 1;
}

// Waits for a free pipe instance without connecting, so the running instance is not activated.
int32_t rt_desktop_instance_is_running(const uint8_t *path, size_t len) {
    wchar_t *wide = rt_wide(path, len);
    if (wide == NULL) return 0;
    bool running = WaitNamedPipeW(wide, 1) != 0 || GetLastError() == ERROR_SEM_TIMEOUT;
    free(wide);
    return running ? 1 : 0;
}

// The SID of the account `process` runs as. The caller frees the buffer.
static TOKEN_USER *token_user(HANDLE process) {
    HANDLE token = NULL;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return NULL;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, NULL, 0, &size);
    TOKEN_USER *user = size > 0 ? malloc(size) : NULL;
    if (user != NULL && !GetTokenInformation(token, TokenUser, user, size, &size)) {
        free(user);
        user = NULL;
    }
    CloseHandle(token);
    return user;
}

static bool server_is_this_user(HANDLE pipe) {
    ULONG process_id = 0;
    if (!GetNamedPipeServerProcessId(pipe, &process_id)) return false;
    HANDLE server = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (server == NULL) return false;
    TOKEN_USER *theirs = token_user(server);
    CloseHandle(server);
    TOKEN_USER *ours = token_user(GetCurrentProcess());
    bool same = theirs != NULL && ours != NULL && EqualSid(theirs->User.Sid, ours->User.Sid);
    free(theirs);
    free(ours);
    return same;
}

void rt_desktop_instance_notify(const uint8_t *path, size_t path_len, const uint8_t *message,
                                size_t message_len) {
    wchar_t *wide = rt_wide(path, path_len);
    if (wide == NULL) return;
    AllowSetForegroundWindow(ASFW_ANY);
    for (int attempt = 0; attempt < CONNECT_ATTEMPTS; attempt++) {
        HANDLE pipe = CreateFileW(wide, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                  OPEN_EXISTING, 0, NULL);
        if (pipe != INVALID_HANDLE_VALUE) {
            // Another account can create this pipe name first: it gets no command.
            if (server_is_this_user(pipe)) {
                size_t sent = 0;
                while (sent < message_len) {
                    DWORD wrote = 0;
                    DWORD chunk = message_len - sent > 65536 ? 65536 : (DWORD)(message_len - sent);
                    if (!WriteFile(pipe, message + sent, chunk, &wrote, NULL) || wrote == 0) break;
                    sent += wrote;
                }
                FlushFileBuffers(pipe);
            }
            CloseHandle(pipe);
            break;
        }
        Sleep(CONNECT_INTERVAL_MS);
    }
    free(wide);
}
