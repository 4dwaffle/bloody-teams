// HTTP and WebSocket client over WinHTTP, for `teams.net`.
//
// Windows does TLS, certificate checks, the proxy, HTTP/2 and connection reuse. Nothing here ever
// relaxes a certificate check: no security flag is set anywhere in this file.
//
// Every request and socket is one `Conn`. WinHTTP calls back on its own threads; Blood only polls
// (`rt_net_poll`, `rt_net_ws_pop`), so no Blood code runs on a foreign thread.
//
// Lifetime: one reference belongs to the id table, one to each open WinHTTP handle that carries the
// `Conn` as its context. WinHTTP's last callback for a handle is HANDLE_CLOSING, which drops the
// handle's reference. `enter`/`leave` keep a handle open while an API call on it runs.
#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum Phase { P_START, P_RESOLVING, P_CONNECTING, P_CONNECTED, P_SENDING, P_ANSWERED };

enum { READ_IDLE, READ_ISSUING, READ_PENDING, READ_INLINE };

#define CHUNK (64u * 1024u)
#define MAX_STREAMED (1024u * 1024u)
#define MAX_WS_MESSAGE (128ull * 1024 * 1024)
#define MAX_WS_QUEUED (192ull * 1024 * 1024)

typedef struct Msg {
    struct Msg *next;
    uint32_t kind;  // 1 text, 2 binary
    size_t len;
    uint8_t data[];
} Msg;

typedef struct Buf {
    uint8_t *data;
    size_t len, cap;
} Buf;

typedef struct Conn {
    struct Conn *next;
    uint64_t id;
    volatile LONG refs;
    CRITICAL_SECTION lock;
    HINTERNET session_connect, request, socket;
    int closing, busy, closed;

    volatile LONG phase;
    volatile LONG done;   // 0 running, 1 answered (or socket open), 2 failed
    volatile LONG error;  // win32 error of a failure
    volatile LONG secure_failure;  // WINHTTP_CALLBACK_STATUS_FLAG_*: what was wrong with the certificate
    DWORD protocol;       // WINHTTP_PROTOCOL_FLAG_* of the answer, 0 for HTTP/1.1
    int new_connection;
    ULONGLONG t_resolve, t_connect;
    uint64_t dns_ms, connect_ms;
    int dns_known, connect_known;

    uint8_t *body;
    DWORD body_len;
    uint64_t max_bytes, too_large;
    uint64_t received, announced;
    int length_known;     // the answer has to bring `announced` bytes
    int no_body;          // a HEAD request
    int streamed;         // the body is taken in pieces with `rt_net_take`
    volatile LONG headed; // the head of a streamed answer is there
    DWORD status;
    wchar_t *head;
    Buf in;
    uint8_t *chunk;
    volatile LONG read_state;
    DWORD read_len;
    int asked;            // the step under way asks how much there is, instead of reading it
    WINHTTP_WEB_SOCKET_BUFFER_TYPE read_type;

    int is_ws;
    Msg *in_first, *in_last;
    uint64_t in_bytes;
    int paused, reading_ended;
    int got_close;
    USHORT close_code;
    Msg *out_first, *out_last;
    uint64_t out_bytes;
    int sending, shutting;
} Conn;

static SRWLOCK g_lock = SRWLOCK_INIT;
static Conn *g_conns;
static uint64_t g_next_id = 1;
// One with the proxy of Windows and one without. Each opens by itself: a request to this computer need not wait for the other.
static INIT_ONCE g_system_once = INIT_ONCE_STATIC_INIT, g_direct_once = INIT_ONCE_STATIC_INIT;
static HINTERNET g_system, g_direct;

static void CALLBACK on_status(HINTERNET handle, DWORD_PTR context, DWORD status, void *info, DWORD len);

// ---- sessions ----

static HINTERNET open_session(DWORD access) {
    HINTERNET s = WinHttpOpen(NULL, access, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!s) return NULL;
    DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls)) {
        // Windows without TLS 1.3 refuses the pair.
        tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls);
    }
    DWORD h2 = WINHTTP_PROTOCOL_FLAG_HTTP2;
    WinHttpSetOption(s, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &h2, sizeof h2);
    BOOL on = TRUE;
    WinHttpSetOption(s, WINHTTP_OPTION_IPV6_FAST_FALLBACK, &on, sizeof on);
    // The caller owns every timeout: 0 is "no limit" here.
    WinHttpSetTimeouts(s, 0, 0, 0, 0);
    DWORD never = INFINITE;
    WinHttpSetOption(s, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &never, sizeof never);
    WinHttpSetStatusCallback(s, on_status, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES |
        WINHTTP_CALLBACK_FLAG_RESOLVE_NAME | WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER | WINHTTP_CALLBACK_FLAG_SEND_REQUEST | WINHTTP_CALLBACK_FLAG_SECURE_FAILURE |
        WINHTTP_CALLBACK_FLAG_GETPROXYFORURL_COMPLETE |
        WINHTTP_CALLBACK_STATUS_CLOSE_COMPLETE | WINHTTP_CALLBACK_STATUS_SHUTDOWN_COMPLETE, 0);
    return s;
}

static BOOL CALLBACK init_system(INIT_ONCE *once, void *param, void **out) {
    (void)once; (void)param; (void)out;
    g_system = open_session(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
    return TRUE;
}

static BOOL CALLBACK init_direct(INIT_ONCE *once, void *param, void **out) {
    (void)once; (void)param; (void)out;
    g_direct = open_session(WINHTTP_ACCESS_TYPE_NO_PROXY);
    return TRUE;
}

static HINTERNET session_for(bool direct) {
    if (direct) InitOnceExecuteOnce(&g_direct_once, init_direct, NULL, NULL);
    else InitOnceExecuteOnce(&g_system_once, init_system, NULL, NULL);
    return direct ? g_direct : g_system;
}

static void CALLBACK open_one(PTP_CALLBACK_INSTANCE instance, void *direct) {
    (void)instance;
    (void)session_for(direct != NULL);
}

static void CALLBACK find_proxy(PTP_CALLBACK_INSTANCE instance, void *context) {
    (void)instance; (void)context;
    HINTERNET resolver = NULL;
    if (!session_for(false) || WinHttpCreateProxyResolver(g_system, &resolver)) return;
    WINHTTP_AUTOPROXY_OPTIONS how = {
        .dwFlags = WINHTTP_AUTOPROXY_AUTO_DETECT | WINHTTP_AUTOPROXY_ALLOW_AUTOCONFIG | WINHTTP_AUTOPROXY_ALLOW_STATIC | WINHTTP_AUTOPROXY_ALLOW_CM,
        .dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A,
    };
    // `on_status` closes the resolver. The name is only what a proxy script is asked about.
    if (WinHttpGetProxyForUrlEx(resolver, L"https://teams.microsoft.com/", &how, 0) != ERROR_IO_PENDING) WinHttpCloseHandle(resolver);
}

// Opens the session for this computer, and for `outside` the other one, and lets Windows look for a proxy now, on threads of their own. Windows keeps what it
// finds, so the first request need not wait for it: in a network that answers no such question it takes seconds.
void rt_net_warm_up(int32_t outside) {
    static volatile LONG begun, looked;
    if (!InterlockedExchange(&begun, 1)) TrySubmitThreadpoolCallback(open_one, &begun, NULL);
    if (outside && !InterlockedExchange(&looked, 1)) TrySubmitThreadpoolCallback(find_proxy, NULL, NULL);
}

// ---- lifetime ----

static void free_msgs(Msg *m) {
    while (m) { Msg *n = m->next; free(m); m = n; }
}

static void unref(Conn *c) {
    if (InterlockedDecrement(&c->refs) != 0) return;
    if (c->session_connect) WinHttpCloseHandle(c->session_connect);
    DeleteCriticalSection(&c->lock);
    free_msgs(c->in_first);
    free_msgs(c->out_first);
    if (c->body) SecureZeroMemory(c->body, c->body_len);
    free(c->body);
    free(c->head);
    free(c->in.data);
    free(c->chunk);
    free(c);
}

static Conn *find(uint64_t id) {
    AcquireSRWLockShared(&g_lock);
    Conn *c = g_conns;
    while (c && c->id != id) c = c->next;
    if (c) InterlockedIncrement(&c->refs);
    ReleaseSRWLockShared(&g_lock);
    return c;
}

static int enter(Conn *c) {
    EnterCriticalSection(&c->lock);
    int ok = !c->closing;
    if (ok) c->busy++;
    LeaveCriticalSection(&c->lock);
    return ok;
}

static void close_if_idle(Conn *c) {  // with the lock held; releases it
    HINTERNET request = NULL, socket = NULL;
    if (c->closing && c->busy == 0 && !c->closed) {
        c->closed = 1;
        request = c->request;
        socket = c->socket;
        c->request = c->socket = NULL;
    }
    LeaveCriticalSection(&c->lock);
    if (socket) WinHttpCloseHandle(socket);
    if (request) WinHttpCloseHandle(request);
}

static void leave(Conn *c) {
    EnterCriticalSection(&c->lock);
    c->busy--;
    close_if_idle(c);
}

static void shut(Conn *c) {
    EnterCriticalSection(&c->lock);
    c->closing = 1;
    close_if_idle(c);
}

static void finish(Conn *c, LONG state, DWORD error) {
    if (state == 2) InterlockedCompareExchange(&c->error, (LONG)error, 0);
    InterlockedCompareExchange(&c->done, state, 0);
}

// ---- reading ----

static int buf_push(Buf *b, const uint8_t *data, size_t len) {
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + len) cap *= 2;
        uint8_t *grown = realloc(b->data, cap);
        if (!grown) return 0;
        b->data = grown;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 1;
}

// Nothing more arrives. A socket we already said goodbye on is over with that.
static void ws_over(Conn *c, DWORD error, int close, USHORT code) {
    EnterCriticalSection(&c->lock);
    c->reading_ended = 1;
    if (close) { c->got_close = 1; c->close_code = code; }
    if (error) InterlockedCompareExchange(&c->error, (LONG)error, 0);
    int over = c->shutting;
    LeaveCriticalSection(&c->lock);
    if (over) shut(c);
}

static void ws_ended(Conn *c, DWORD error) {
    ws_over(c, error, 0, 0);
}

// Takes what the last read brought. Returns 1 when another read should follow.
static int took_read(Conn *c) {
    if (!c->is_ws) {
        if (c->read_len == 0) {
            // WinHTTP calls a body that broke off complete.
            int cut = c->length_known && c->received < c->announced;
            finish(c, cut ? 2 : 1, cut ? ERROR_WINHTTP_CONNECTION_ERROR : 0);
            return 0;
        }
        if (c->asked) return 1;
        c->received += c->read_len;
        if (c->max_bytes && c->received > c->max_bytes) {
            c->too_large = c->received;
            finish(c, 1, 0);
            return 0;
        }
        EnterCriticalSection(&c->lock);
        int kept = buf_push(&c->in, c->chunk, c->read_len);
        // Nobody takes the pieces: stop reading, so the server slows down through TCP.
        int full = c->streamed && c->in.len >= MAX_STREAMED;
        if (full) c->paused = 1;
        LeaveCriticalSection(&c->lock);
        if (!kept) { finish(c, 2, ERROR_OUTOFMEMORY); return 0; }
        return !full;
    }
    if (c->read_type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
        USHORT code = 0;
        DWORD used = 0;
        uint8_t reason[WINHTTP_WEB_SOCKET_MAX_CLOSE_REASON_LENGTH];
        if (enter(c)) {
            WinHttpWebSocketQueryCloseStatus(c->socket, &code, reason, sizeof reason, &used);
            leave(c);
        }
        ws_over(c, 0, 1, code);
        return 0;
    }
    if (c->in.len + (uint64_t)c->read_len > MAX_WS_MESSAGE) { ws_ended(c, ERROR_WINHTTP_RESPONSE_DRAIN_OVERFLOW); return 0; }
    if (!buf_push(&c->in, c->chunk, c->read_len)) { ws_ended(c, ERROR_OUTOFMEMORY); return 0; }
    int whole = c->read_type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || c->read_type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
    if (!whole) return 1;
    Msg *m = malloc(sizeof *m + c->in.len);
    if (!m) { ws_ended(c, ERROR_OUTOFMEMORY); return 0; }
    m->next = NULL;
    m->kind = c->read_type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ? 1 : 2;
    m->len = c->in.len;
    if (m->len) memcpy(m->data, c->in.data, m->len);
    c->in.len = 0;
    if (c->in.cap > 1024 * 1024) { free(c->in.data); c->in = (Buf){0}; }
    EnterCriticalSection(&c->lock);
    if (c->in_last) c->in_last->next = m; else c->in_first = m;
    c->in_last = m;
    c->in_bytes += m->len;
    // Nobody takes the messages: stop reading, so the peer notices through TCP.
    int go = c->in_bytes < MAX_WS_QUEUED;
    if (!go) c->paused = 1;
    LeaveCriticalSection(&c->lock);
    return go;
}

static void read_failed(Conn *c, DWORD error) {
    if (c->is_ws) ws_ended(c, error); else finish(c, 2, error);
}

// Reads until a read stays pending. A read can complete inside the API call, so the call and its
// callback agree through `read_state` on who goes on: no recursion for a long body.
//
// An HTTP body goes in two steps, ask and read: a read alone waits until its buffer is full.
static void read_more(Conn *c) {
    for (;;) {
        c->asked = !c->is_ws && !c->asked;
        DWORD size = c->read_len < CHUNK ? c->read_len : CHUNK;
        InterlockedExchange(&c->read_state, READ_ISSUING);
        DWORD error = ERROR_WINHTTP_OPERATION_CANCELLED;
        if (enter(c)) {
            if (c->is_ws) error = WinHttpWebSocketReceive(c->socket, c->chunk, CHUNK, NULL, NULL);
            else if (c->asked) error = WinHttpQueryDataAvailable(c->request, NULL) ? 0 : GetLastError();
            else error = WinHttpReadData(c->request, c->chunk, size, NULL) ? 0 : GetLastError();
            leave(c);
        }
        if (error) { read_failed(c, error); return; }
        if (InterlockedCompareExchange(&c->read_state, READ_PENDING, READ_ISSUING) == READ_ISSUING) return;
        InterlockedExchange(&c->read_state, READ_IDLE);
        if (!took_read(c)) return;
    }
}

static void read_completed(Conn *c, DWORD len, WINHTTP_WEB_SOCKET_BUFFER_TYPE type) {
    c->read_len = len;
    c->read_type = type;
    if (InterlockedCompareExchange(&c->read_state, READ_INLINE, READ_ISSUING) == READ_ISSUING) return;
    if (took_read(c)) read_more(c);
}

// ---- the answer's head ----

static void got_headers(Conn *c) {
    if (!enter(c)) return;
    DWORD size = sizeof c->protocol;
    WinHttpQueryOption(c->request, WINHTTP_OPTION_HTTP_PROTOCOL_USED, &c->protocol, &size);
    size = sizeof c->status;
    WinHttpQueryHeaders(c->request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &c->status, &size, WINHTTP_NO_HEADER_INDEX);
    size = 0;
    WinHttpQueryHeaders(c->request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &size, WINHTTP_NO_HEADER_INDEX);
    if (size && (c->head = calloc(1, size + sizeof(wchar_t))))
        WinHttpQueryHeaders(c->request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, c->head, &size, WINHTTP_NO_HEADER_INDEX);

    if (c->is_ws && c->status == 101) {
        InterlockedIncrement(&c->refs);  // the socket handle's reference
        HINTERNET socket = WinHttpWebSocketCompleteUpgrade(c->request, (DWORD_PTR)c);
        DWORD error = socket ? 0 : GetLastError();
        if (!socket) unref(c);
        HINTERNET request = NULL;
        EnterCriticalSection(&c->lock);
        c->socket = socket;
        if (socket) { request = c->request; c->request = NULL; }
        LeaveCriticalSection(&c->lock);
        if (request) WinHttpCloseHandle(request);
        leave(c);
        if (error) { finish(c, 2, error); return; }
        finish(c, 1, 0);
        read_more(c);
        return;
    }
    if (c->is_ws) { leave(c); finish(c, 1, 0); return; }  // the caller sees a status other than 101

    uint64_t length = 0;
    size = sizeof length;
    BOOL known = WinHttpQueryHeaders(c->request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64, WINHTTP_HEADER_NAME_BY_INDEX, &length, &size, WINHTTP_NO_HEADER_INDEX);
    leave(c);
    if (known && c->max_bytes && length > c->max_bytes) {
        c->too_large = length;
        InterlockedExchange(&c->headed, 1);
        finish(c, 1, 0);
        return;
    }
    c->announced = length;
    c->length_known = known && !c->no_body && c->status != 204 && c->status != 304;
    InterlockedExchange(&c->headed, 1);
    read_more(c);
}

// ---- sending on a socket ----

static void CALLBACK waited_enough(PTP_CALLBACK_INSTANCE instance, void *context, PTP_TIMER timer) {
    (void)instance;
    CloseThreadpoolTimer(timer);
    shut(context);
    unref(context);
}

// The goodbye went out. Closing the handle at once could still drop it, so the connection stays until
// the peer answers (`ws_over`), for a second at most.
static void linger(Conn *c) {
    InterlockedIncrement(&c->refs);
    PTP_TIMER timer = CreateThreadpoolTimer(waited_enough, c, NULL);
    if (!timer) { unref(c); shut(c); return; }
    ULARGE_INTEGER due = {.QuadPart = (ULONGLONG)-(LONGLONG)10000000};
    FILETIME at = {due.LowPart, due.HighPart};
    SetThreadpoolTimer(timer, &at, 0, 0);
}

static void end_socket(Conn *c) {
    DWORD error = ERROR_WINHTTP_OPERATION_CANCELLED;
    if (enter(c)) {
        error = c->socket ? WinHttpWebSocketShutdown(c->socket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0) : error;
        leave(c);
    }
    if (error) shut(c);
}

static void send_next(Conn *c) {
    EnterCriticalSection(&c->lock);
    Msg *m = c->out_first;
    c->sending = m != NULL;
    int bye = !m && c->shutting;
    LeaveCriticalSection(&c->lock);
    if (bye) { end_socket(c); return; }
    if (!m) return;
    DWORD error = ERROR_WINHTTP_OPERATION_CANCELLED;
    if (enter(c)) {
        error = WinHttpWebSocketSend(c->socket, m->kind == 1 ? WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE : WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, m->len ? m->data : NULL, (DWORD)m->len);
        leave(c);
    }
    if (error) ws_ended(c, error);
}

static void sent(Conn *c) {
    EnterCriticalSection(&c->lock);
    Msg *m = c->out_first;
    if (m) {
        c->out_first = m->next;
        if (!c->out_first) c->out_last = NULL;
        c->out_bytes -= m->len;
    }
    LeaveCriticalSection(&c->lock);
    free(m);
    send_next(c);
}

// ---- callbacks ----

static void to_phase(Conn *c, LONG phase) {
    if (c->phase < phase) InterlockedExchange(&c->phase, phase);
}

static void CALLBACK on_status(HINTERNET handle, DWORD_PTR context, DWORD status, void *info, DWORD len) {
    Conn *c = (Conn *)context;
    if (!c) {
        if (status == WINHTTP_CALLBACK_STATUS_GETPROXYFORURL_COMPLETE || status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) WinHttpCloseHandle(handle);
        return;
    }
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_RESOLVING_NAME:
        c->t_resolve = GetTickCount64();
        if (!c->t_connect) c->t_connect = c->t_resolve;
        c->new_connection = 1;
        to_phase(c, P_RESOLVING);
        break;
    case WINHTTP_CALLBACK_STATUS_NAME_RESOLVED:
        c->dns_ms = GetTickCount64() - c->t_resolve;
        c->dns_known = 1;
        break;
    case WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER:
        if (!c->t_connect) c->t_connect = GetTickCount64();
        c->new_connection = 1;
        to_phase(c, P_CONNECTING);
        break;
    case WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER:
        to_phase(c, P_CONNECTED);
        break;
    case WINHTTP_CALLBACK_STATUS_SENDING_REQUEST:
        // TLS is done by now, so this is the whole time to a usable connection.
        if (c->new_connection && !c->connect_known) {
            c->connect_ms = GetTickCount64() - c->t_connect;
            c->connect_known = 1;
        }
        to_phase(c, P_SENDING);
        break;
    case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE:
        InterlockedOr(&c->secure_failure, (LONG) * (DWORD *)info);
        break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE: {
        DWORD error = ERROR_WINHTTP_OPERATION_CANCELLED;
        if (enter(c)) {
            error = WinHttpReceiveResponse(c->request, NULL) ? 0 : GetLastError();
            leave(c);
        }
        if (error) finish(c, 2, error);
        break;
    }
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        to_phase(c, P_ANSWERED);
        got_headers(c);
        break;
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
        read_completed(c, *(DWORD *)info, 0);
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        if (c->is_ws) {
            WINHTTP_WEB_SOCKET_STATUS *s = info;
            read_completed(c, s->dwBytesTransferred, s->eBufferType);
        } else {
            read_completed(c, len, 0);
        }
        break;
    case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE:
        if (c->is_ws) sent(c);
        break;
    case WINHTTP_CALLBACK_STATUS_SHUTDOWN_COMPLETE:
        linger(c);
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        // A socket's result starts with the same struct.
        DWORD error = ((WINHTTP_ASYNC_RESULT *)info)->dwError;
        if (c->is_ws && c->done == 1) {
            ws_ended(c, error);
        } else {
            finish(c, 2, error);
        }
        break;
    }
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        unref(c);
        break;
    }
}

// ---- entry points ----

// UTF-8 to UTF-16, NUL-terminated. WinHTTP sends headers as UTF-8 again.
static wchar_t *widen(const uint8_t *text, size_t len) {
    wchar_t *out = calloc(len + 1, sizeof *out);
    if (!out) return NULL;
    if (len && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, out, (int)len)) { free(out); return NULL; }
    return out;
}

// `flags`: 1 TLS, 2 without a proxy, 4 WebSocket, 8 the body is taken in pieces, 16 the answer may come
// compressed and is unpacked here.
int32_t rt_net_start(uint32_t flags, const uint8_t *method, size_t method_len, const uint8_t *host, size_t host_len, uint32_t port,
    const uint8_t *path, size_t path_len, const uint8_t *headers, size_t headers_len, const uint8_t *body, size_t body_len,
    uint64_t max_bytes, uint64_t *out_id) {
    *out_id = 0;
    if (body_len > 0x7FFFFFFF) return ERROR_INVALID_PARAMETER;
    HINTERNET session = session_for((flags & 2) != 0);
    if (!session) return ERROR_WINHTTP_CANNOT_CONNECT;
    Conn *c = calloc(1, sizeof *c);
    if (!c) return ERROR_OUTOFMEMORY;
    InitializeCriticalSection(&c->lock);
    c->refs = 1;
    c->is_ws = (flags & 4) != 0;
    c->streamed = (flags & 8) != 0;
    c->no_body = method_len == 4 && !memcmp(method, "HEAD", 4);
    c->max_bytes = max_bytes;
    c->chunk = malloc(CHUNK);
    c->body_len = (DWORD)body_len;
    if (body_len && (c->body = malloc(body_len))) memcpy(c->body, body, body_len);
    wchar_t *wmethod = widen(method, method_len), *whost = widen(host, host_len);
    wchar_t *wpath = widen(path, path_len), *wheaders = widen(headers, headers_len);
    DWORD error = 0;
    if (!c->chunk || (body_len && !c->body) || !wmethod || !whost || !wpath || !wheaders) { error = ERROR_OUTOFMEMORY; goto out; }

    c->session_connect = WinHttpConnect(session, whost, (INTERNET_PORT)port, 0);
    if (!c->session_connect) { error = GetLastError(); goto out; }
    static const wchar_t *no_accept[] = {NULL};
    DWORD open = WINHTTP_FLAG_ESCAPE_DISABLE | WINHTTP_FLAG_NULL_CODEPAGE | ((flags & 1) ? WINHTTP_FLAG_SECURE : 0);
    c->request = WinHttpOpenRequest(c->session_connect, wmethod, wpath, NULL, WINHTTP_NO_REFERER, no_accept, open);
    if (!c->request) { error = GetLastError(); goto out; }

    // `teams.net` follows redirects itself, keeps no cookies and never answers a login challenge
    // with the Windows account.
    DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(c->request, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off)) { error = GetLastError(); goto out; }
    // A server that only offers to take a client certificate gets none, instead of an error.
    if (flags & 1) WinHttpSetOption(c->request, WINHTTP_OPTION_CLIENT_CERT_CONTEXT, WINHTTP_NO_CLIENT_CERT_CONTEXT, 0);
    // Windows writes `Accept-Encoding` and unpacks. An old one that can not gets the plain answer.
    DWORD packed = WINHTTP_DECOMPRESSION_FLAG_ALL;
    if (flags & 16) WinHttpSetOption(c->request, WINHTTP_OPTION_DECOMPRESSION, &packed, sizeof packed);
    if (c->is_ws && !WinHttpSetOption(c->request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0)) { error = GetLastError(); goto out; }
    if (headers_len && !WinHttpAddRequestHeaders(c->request, wheaders, (DWORD)-1, 0)) { error = GetLastError(); goto out; }

    DWORD_PTR context = (DWORD_PTR)c;
    InterlockedIncrement(&c->refs);  // the request handle's reference, dropped in HANDLE_CLOSING
    if (!WinHttpSetOption(c->request, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof context)) { InterlockedDecrement(&c->refs); error = GetLastError(); goto out; }

    AcquireSRWLockExclusive(&g_lock);
    c->id = g_next_id++;
    c->next = g_conns;
    g_conns = c;
    ReleaseSRWLockExclusive(&g_lock);
    *out_id = c->id;

    if (enter(c)) {
        if (!WinHttpSendRequest(c->request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, c->body ? c->body : WINHTTP_NO_REQUEST_DATA, c->body_len, c->body_len, context))
            finish(c, 2, GetLastError());
        leave(c);
    }
    c = NULL;
out:
    if (c) {
        if (c->request) WinHttpCloseHandle(c->request);
        unref(c);
    }
    if (wheaders) SecureZeroMemory(wheaders, headers_len * sizeof *wheaders);
    free(wmethod); free(whost); free(wpath); free(wheaders);
    return (int32_t)error;
}

static size_t head_bytes(const wchar_t *head) {
    int n = head ? WideCharToMultiByte(CP_UTF8, 0, head, -1, NULL, 0, NULL, NULL) : 0;
    return n > 1 ? (size_t)(n - 1) : 0;
}

// Fills `info` with { phase, error, status, body bytes, head bytes, too-large size, new connection,
// dns ms or MAX, connect ms or MAX, streamed head there, what was
// wrong with the certificate, protocol }. Returns 0 while running, 1 answered, 2 failed, -1 unknown id.
int32_t rt_net_poll(uint64_t id, uint64_t *info, size_t info_len) {
    Conn *c = find(id);
    if (!c) return -1;
    LONG done = InterlockedCompareExchange(&c->done, 0, 0);
    uint64_t all[12] = {
        (uint64_t)c->phase, (uint64_t)(uint32_t)c->error, 0, 0, 0, 0,
        (uint64_t)c->new_connection, c->dns_known ? c->dns_ms : UINT64_MAX, c->connect_known ? c->connect_ms : UINT64_MAX, 0,
        (uint64_t)(uint32_t)c->secure_failure, (uint64_t)c->protocol,
    };
    all[9] = c->streamed && InterlockedCompareExchange(&c->headed, 0, 0);
    if (done == 1 || all[9]) {
        EnterCriticalSection(&c->lock);
        all[2] = c->status;
        all[3] = c->is_ws ? 0 : c->in.len;
        all[4] = head_bytes(c->head);
        all[5] = c->too_large;
        LeaveCriticalSection(&c->lock);
    }
    for (size_t i = 0; i < info_len && i < 12; i++) info[i] = all[i];
    unref(c);
    return (int32_t)done;
}

// Copies the head (as UTF-8) and the body of an answered request.
void rt_net_read(uint64_t id, uint8_t *head, size_t head_len, uint8_t *body, size_t body_len) {
    Conn *c = find(id);
    if (!c) return;
    if (InterlockedCompareExchange(&c->done, 0, 0) == 1 || InterlockedCompareExchange(&c->headed, 0, 0)) {
        if (c->head && head_len) WideCharToMultiByte(CP_UTF8, 0, c->head, (int)wcslen(c->head), (char *)head, (int)head_len, NULL, NULL);
        if (!c->is_ws && body_len && body_len <= c->in.len) memcpy(body, c->in.data, body_len);
    }
    unref(c);
}

// Moves what a streamed answer brought so far to `out` and goes on reading. Returns the byte count.
size_t rt_net_take(uint64_t id, uint8_t *out, size_t out_len) {
    Conn *c = find(id);
    if (!c) return 0;
    EnterCriticalSection(&c->lock);
    size_t n = c->in.len < out_len ? c->in.len : out_len;
    if (n) memcpy(out, c->in.data, n);
    c->in.len -= n;
    if (n && c->in.len) memmove(c->in.data, c->in.data + n, c->in.len);
    int resume = c->paused && c->in.len < MAX_STREAMED;
    if (resume) c->paused = 0;
    LeaveCriticalSection(&c->lock);
    if (resume) read_more(c);
    unref(c);
    return n;
}

// Forgets a request or socket. What still runs is cancelled; an open socket says goodbye first.
void rt_net_drop(uint64_t id) {
    AcquireSRWLockExclusive(&g_lock);
    Conn **at = &g_conns;
    while (*at && (*at)->id != id) at = &(*at)->next;
    Conn *c = *at;
    if (c) *at = c->next;
    ReleaseSRWLockExclusive(&g_lock);
    if (!c) return;
    int polite = 0, now = 0;
    EnterCriticalSection(&c->lock);
    if (c->is_ws && c->socket && !c->reading_ended) {
        polite = 1;
        c->shutting = 1;
        now = !c->sending;
    }
    LeaveCriticalSection(&c->lock);
    if (!polite) shut(c);
    else if (now) end_socket(c);
    unref(c);
}

// Queues one message. 0 queued, 1 the queue is full for now, 2 the socket is over.
int32_t rt_net_ws_send(uint64_t id, uint32_t kind, const uint8_t *data, size_t len) {
    Conn *c = find(id);
    if (!c) return 2;
    int32_t answer = 2;
    int start = 0;
    Msg *m = NULL;
    if (len <= 0x7FFFFFFF && (m = malloc(sizeof *m + len))) {
        m->next = NULL;
        m->kind = kind;
        m->len = len;
        if (len) memcpy(m->data, data, len);
        EnterCriticalSection(&c->lock);
        if (!c->reading_ended && !c->shutting && !c->closing && c->socket) {
            if (c->out_bytes && c->out_bytes + len > 8u * 1024 * 1024) {
                answer = 1;
            } else {
                if (c->out_last) c->out_last->next = m; else c->out_first = m;
                c->out_last = m;
                c->out_bytes += len;
                start = !c->sending;
                if (start) c->sending = 1;
                m = NULL;
                answer = 0;
            }
        }
        LeaveCriticalSection(&c->lock);
        free(m);
    }
    if (start) send_next(c);
    unref(c);
    return answer;
}

// Takes the next message: 1 text or 2 binary with `*token` and `*len`, 3 closed by the peer with the
// code in `*len`, 0 nothing yet, -1 the connection is over.
int32_t rt_net_ws_pop(uint64_t id, uint64_t *token, uint64_t *len) {
    *token = 0;
    *len = 0;
    Conn *c = find(id);
    if (!c) return -1;
    int32_t answer = 0;
    int resume = 0;
    EnterCriticalSection(&c->lock);
    Msg *m = c->in_first;
    if (m) {
        c->in_first = m->next;
        if (!c->in_first) c->in_last = NULL;
        c->in_bytes -= m->len;
        *token = (uint64_t)(uintptr_t)m;
        *len = m->len;
        answer = (int32_t)m->kind;
        if (c->paused && c->in_bytes < MAX_WS_QUEUED / 2) { c->paused = 0; resume = 1; }
    } else if (c->got_close) {
        *len = c->close_code;
        answer = 3;
    } else if (c->reading_ended) {
        answer = -1;
    }
    LeaveCriticalSection(&c->lock);
    if (resume) read_more(c);
    unref(c);
    return answer;
}

// Copies a message taken with `rt_net_ws_pop` and frees it.
void rt_net_ws_take(uint64_t token, uint8_t *out, size_t len) {
    Msg *m = (Msg *)(uintptr_t)token;
    if (!m) return;
    if (len && len <= m->len) memcpy(out, m->data, len);
    free(m);
}
