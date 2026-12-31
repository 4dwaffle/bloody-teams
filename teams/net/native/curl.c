// HTTP and WebSocket client over libcurl, for `teams.net` on macOS and Linux.
//
// The library of the system does TLS, certificate checks, HTTP/2 and connection reuse. Nothing here ever relaxes
// a certificate check.
//
// All requests run on one thread that owns the curl multi handle. A WebSocket has a thread of its own: curl opens the
// connection, and the frames are written here, because the libcurl of macOS knows no WebSockets. Blood only polls, as
// with `winhttp.c`, and gets the same phases and error numbers.
//
// Lifetime: one reference belongs to the id table, one to the thread that works on the `Conn`.
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CFNetwork/CFNetwork.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

enum Phase { P_START, P_RESOLVING, P_CONNECTING, P_CONNECTED, P_SENDING, P_ANSWERED };

// The numbers `error_of` in live.blood reads: those of WinHTTP. Others are curl's own, moved out of the way.
enum { E_TIMEOUT = 12002, E_BAD_URL = 12005, E_DNS = 12007, E_CANCELLED = 12017, E_CONNECT = 12029, E_CLOSED = 12030, E_TLS = 12175, E_CURL = 20000 };
enum { CERT_UNKNOWN_CA = 0x08 };

#define MAX_STREAMED (1024u * 1024u)
#define MAX_WS_MESSAGE (128ull * 1024 * 1024)
#define MAX_WS_QUEUED (192ull * 1024 * 1024)
#define MAX_WS_WAITING (8u * 1024 * 1024)
#define MAX_HEAD (512u * 1024u)
#define UNKNOWN UINT64_MAX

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
    struct Conn *next;       // of the id table
    struct Conn *work_next;  // of what the thread has to look at
    bool in_work;
    uint64_t id;
    atomic_int refs;
    pthread_mutex_t lock;
    CURL *easy;
    struct curl_slist *lines;
    char *url;
    uint8_t *body;
    size_t body_len;
    bool repeatable, no_body, streamed, is_ws;
    int sent_times;
    char wrong[CURL_ERROR_SIZE];

    atomic_int phase, done, error, certificate;
    atomic_bool new_connection, dropped, headed;
    atomic_ullong dns_ms, connect_ms;
    uint64_t t_begin;
    long protocol;

    // With the lock held.
    uint64_t max_bytes, too_large, received, announced;
    int status;
    Buf head, in;
    bool paused;

    // A socket.
    int wake[2];
    Buf raw;
    Msg *in_first, *in_last, *out_first, *out_last;
    uint64_t in_bytes, out_bytes;
    bool open, reading_ended, got_close;
    uint16_t close_code;
} Conn;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Conn *g_conns, *g_work;
static uint64_t g_next_id = 1;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static CURLM *g_multi;

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

// ---- lifetime ----

static void free_msgs(Msg *m) {
    while (m) {
        Msg *n = m->next;
        free(m);
        m = n;
    }
}

static void wipe(void *bytes, size_t len) {
    volatile uint8_t *at = bytes;
    while (len--) *at++ = 0;
}

static void unref(Conn *c) {
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    if (c->easy) curl_easy_cleanup(c->easy);
    for (struct curl_slist *l = c->lines; l; l = l->next) wipe(l->data, strlen(l->data));
    curl_slist_free_all(c->lines);
    if (c->body) wipe(c->body, c->body_len);
    if (c->wake[0] >= 0) close(c->wake[0]);
    if (c->wake[1] >= 0) close(c->wake[1]);
    pthread_mutex_destroy(&c->lock);
    free_msgs(c->in_first);
    free_msgs(c->out_first);
    free(c->body);
    free(c->url);
    free(c->head.data);
    free(c->in.data);
    free(c->raw.data);
    free(c);
}

static Conn *find(uint64_t id) {
    pthread_mutex_lock(&g_lock);
    Conn *c = g_conns;
    while (c && c->id != id) c = c->next;
    if (c) atomic_fetch_add(&c->refs, 1);
    pthread_mutex_unlock(&g_lock);
    return c;
}

static void finish(Conn *c, int state, int error) {
    int none = 0;
    if (state == 2) atomic_compare_exchange_strong(&c->error, &none, error);
    none = 0;
    atomic_compare_exchange_strong(&c->done, &none, state);
}

static void to_phase(Conn *c, int phase) {
    if (atomic_load(&c->phase) < phase) atomic_store(&c->phase, phase);
}

static bool buf_push(Buf *b, const void *data, size_t len) {
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + len) cap *= 2;
        uint8_t *grown = realloc(b->data, cap);
        if (!grown) return false;
        b->data = grown;
        b->cap = cap;
    }
    if (len) memcpy(b->data + b->len, data, len);
    b->len += len;
    return true;
}

static void buf_drop(Buf *b, size_t len) {
    b->len -= len;
    if (b->len) memmove(b->data, b->data + len, b->len);
    else if (b->cap > 1024 * 1024) {
        free(b->data);
        *b = (Buf){0};
    }
}

static int error_number(CURLcode code) {
    switch (code) {
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL: return E_BAD_URL;
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY: return E_DNS;
    case CURLE_COULDNT_CONNECT: return E_CONNECT;
    case CURLE_OPERATION_TIMEDOUT: return E_TIMEOUT;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_ENGINE_NOTFOUND:
    case CURLE_SSL_ENGINE_SETFAILED:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_ENGINE_INITFAILED:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CRL_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
    case CURLE_SSL_INVALIDCERTSTATUS: return E_TLS;
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_PARTIAL_FILE:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_SEND_FAIL_REWIND:
    // `is_repeat` stopped it.
    case CURLE_ABORTED_BY_CALLBACK: return E_CLOSED;
    default: return E_CURL + (int)code;
    }
}

// ---- what curl calls while it connects ----

// After the loss of a reused connection curl would send again by itself, which only a request that changes nothing may do.
static bool is_repeat(Conn *c) { return c->sent_times > 0 && !c->repeatable; }

static int on_resolving(void *state, void *unused, void *context) {
    (void)state, (void)unused;
    Conn *c = context;
    if (is_repeat(c)) return 1;
    atomic_store(&c->new_connection, true);
    to_phase(c, P_RESOLVING);
    return 0;
}

static curl_socket_t on_socket(void *context, curlsocktype purpose, struct curl_sockaddr *address) {
    (void)purpose;
    Conn *c = context;
    if (is_repeat(c)) return CURL_SOCKET_BAD;
    unsigned long long none = UNKNOWN;
    atomic_compare_exchange_strong(&c->dns_ms, &none, now_ms() - c->t_begin);
    atomic_store(&c->new_connection, true);
    to_phase(c, P_CONNECTING);
    int fd = socket(address->family, address->socktype, address->protocol);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

// The connection is usable and the request goes out next.
static int on_ready(void *context, char *remote, char *local, int remote_port, int local_port) {
    (void)remote, (void)local, (void)remote_port, (void)local_port;
    Conn *c = context;
    if (is_repeat(c)) return CURL_PREREQFUNC_ABORT;
    c->sent_times++;
    unsigned long long none = UNKNOWN;
    if (atomic_load(&c->new_connection)) atomic_compare_exchange_strong(&c->connect_ms, &none, now_ms() - c->t_begin);
    to_phase(c, P_SENDING);
    return CURL_PREREQFUNC_OK;
}

// ---- the answer ----

static bool is_line(const char *line, size_t len, const char *name) {
    size_t n = strlen(name);
    return len > n && strncasecmp(line, name, n) == 0;
}

static size_t on_header(char *line, size_t one, size_t len, void *context) {
    (void)one;
    Conn *c = context;
    if (atomic_load(&c->headed)) return len;  // trailers
    pthread_mutex_lock(&c->lock);
    bool ok = c->head.len + len <= MAX_HEAD;
    if (ok && is_line(line, len, "HTTP/")) {  // a new head: the last one was a 100, or that of a proxy
        c->head.len = 0;
        c->status = 0;
        c->announced = 0;
        const char *space = memchr(line, ' ', len);
        for (const char *at = space ? space + 1 : line + len; at < line + len && *at >= '0' && *at <= '9' && c->status < 1000; at++)
            c->status = c->status * 10 + (*at - '0');
    }
    // Read here: curl tells it only after the last header, which is too late in the version of macOS.
    static const char length[] = "Content-Length:";
    if (ok && is_line(line, len, length)) {
        const char *at = line + sizeof length - 1;
        while (at < line + len && *at == ' ') at++;
        for (c->announced = 0; at < line + len && *at >= '0' && *at <= '9' && c->announced < UINT64_MAX / 16; at++)
            c->announced = c->announced * 10 + (uint64_t)(*at - '0');
    }
    ok = ok && buf_push(&c->head, line, len);
    bool over = false;
    if (ok && len <= 2 && c->status >= 200) {
        over = c->max_bytes && c->announced > c->max_bytes;
        if (over) c->too_large = c->announced;
        curl_easy_getinfo(c->easy, CURLINFO_HTTP_VERSION, &c->protocol);
    }
    bool whole = ok && len <= 2 && c->status >= 200;
    pthread_mutex_unlock(&c->lock);
    to_phase(c, P_ANSWERED);
    if (whole) atomic_store(&c->headed, true);
    if (over) finish(c, 1, 0);
    return ok && !over ? len : 0;
}

static size_t on_body(char *data, size_t one, size_t len, void *context) {
    (void)one;
    Conn *c = context;
    pthread_mutex_lock(&c->lock);
    // Nobody takes the pieces: stop reading, so the server slows down.
    if (c->streamed && c->in.len >= MAX_STREAMED) {
        c->paused = true;
        pthread_mutex_unlock(&c->lock);
        return CURL_WRITEFUNC_PAUSE;
    }
    c->received += len;
    bool over = c->max_bytes && c->received > c->max_bytes;
    if (over) c->too_large = c->received;
    bool kept = !over && buf_push(&c->in, data, len);
    pthread_mutex_unlock(&c->lock);
    if (over) finish(c, 1, 0);
    return kept ? len : 0;
}

// ---- the thread of the requests ----

static void note_certificate(Conn *c, CURLcode code) {
    if (code == CURLE_PEER_FAILED_VERIFICATION) atomic_store(&c->certificate, CERT_UNKNOWN_CA);
}

static void end_request(Conn *c, CURLcode code) {
    note_certificate(c, code);
    if (code == CURLE_OK) finish(c, 1, 0);
    else {
        // Once a request was sent, no later failure may read as "nothing went out".
        int error = error_number(code);
        finish(c, 2, c->sent_times && (error == E_CONNECT || error == E_DNS || error == E_TLS) ? E_CLOSED : error);
    }
}

// Starts, resumes or cancels what was put on the list. A request is in the multi handle as long as `private` says so.
static void do_work(void) {
    pthread_mutex_lock(&g_lock);
    Conn *work = g_work;
    g_work = NULL;
    for (Conn *c = work; c; c = c->work_next) c->in_work = false;
    // The links are only stable with the lock: another thread may put a request on the new list.
    Conn *list[256];
    while (work) {
        size_t n = 0;
        while (work && n < 256) {
            list[n++] = work;
            work = work->work_next;
        }
        for (size_t i = 0; i < n; i++) list[i]->work_next = NULL;
        pthread_mutex_unlock(&g_lock);
        for (size_t i = 0; i < n; i++) {
            Conn *c = list[i];
            char *running = NULL;
            if (c->easy) curl_easy_getinfo(c->easy, CURLINFO_PRIVATE, &running);
            if (atomic_load(&c->dropped)) {
                if (running) {
                    curl_multi_remove_handle(g_multi, c->easy);
                    curl_easy_setopt(c->easy, CURLOPT_PRIVATE, NULL);
                    unref(c);
                }
            } else if (running) {
                pthread_mutex_lock(&c->lock);
                bool resume = c->paused && c->in.len < MAX_STREAMED;
                if (resume) c->paused = false;
                pthread_mutex_unlock(&c->lock);
                if (resume) curl_easy_pause(c->easy, CURLPAUSE_CONT);
            } else if (atomic_load(&c->done) == 0) {
                atomic_fetch_add(&c->refs, 1);
                curl_easy_setopt(c->easy, CURLOPT_PRIVATE, c);
                if (curl_multi_add_handle(g_multi, c->easy) != CURLM_OK) {
                    curl_easy_setopt(c->easy, CURLOPT_PRIVATE, NULL);
                    finish(c, 2, E_CONNECT);
                    unref(c);
                }
            }
            unref(c);  // the reference of the list
        }
        pthread_mutex_lock(&g_lock);
    }
    pthread_mutex_unlock(&g_lock);
}

static void *run_requests(void *unused) {
    (void)unused;
    for (;;) {
        do_work();
        int running = 0, left = 0;
        curl_multi_perform(g_multi, &running);
        CURLMsg *m;
        while ((m = curl_multi_info_read(g_multi, &left))) {
            if (m->msg != CURLMSG_DONE) continue;
            CURL *easy = m->easy_handle;
            CURLcode code = m->data.result;
            Conn *c = NULL;
            curl_easy_getinfo(easy, CURLINFO_PRIVATE, &c);
            curl_multi_remove_handle(g_multi, easy);
            curl_easy_setopt(easy, CURLOPT_PRIVATE, NULL);
            end_request(c, code);
            unref(c);
        }
        curl_multi_poll(g_multi, NULL, 0, 60000, NULL);
    }
    return NULL;
}

static void put_to_work(Conn *c) {
    pthread_mutex_lock(&g_lock);
    if (!c->in_work) {
        atomic_fetch_add(&c->refs, 1);
        c->in_work = true;
        // At the end: requests start in the order they were asked for.
        Conn **at = &g_work;
        while (*at) at = &(*at)->work_next;
        c->work_next = NULL;
        *at = c;
    }
    pthread_mutex_unlock(&g_lock);
    curl_multi_wakeup(g_multi);
}

static bool start_thread(void *(*run)(void *), void *with) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, run, with) != 0) return false;
    pthread_detach(thread);
    return true;
}

static void init(void) {
    // A peer that hangs up is an error of the write, not the end of the program.
    struct sigaction old;
    if (sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return;
    g_multi = curl_multi_init();
    if (!g_multi) return;
    curl_multi_setopt(g_multi, CURLMOPT_PIPELINING, (long)CURLPIPE_MULTIPLEX);
    if (start_thread(run_requests, NULL)) return;
    curl_multi_cleanup(g_multi);
    g_multi = NULL;
}

static void *run_init(void *with) {
    pthread_once(&g_once, init);
    return with;
}

// The proxy is in the settings of the computer, so there is nothing to ask the network for.
void rt_net_warm_up(int32_t outside) {
    (void)outside;
    static atomic_int begun;
    if (!atomic_exchange(&begun, 1)) start_thread(run_init, NULL);
}

// ---- the proxy ----

#ifdef __APPLE__
// macOS keeps the proxy in its settings, which libcurl does not read. On Linux it is in the environment, which it does.
static pthread_mutex_t g_proxy_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char origin[300], proxy[300];
    uint64_t at;
} g_proxies[32];

static void on_script(void *client, CFArrayRef proxies, CFErrorRef error) {
    CFArrayRef *out = client;
    if (!error && proxies) *out = CFRetain(proxies);
    CFRunLoopStop(CFRunLoopGetCurrent());
}

static CFArrayRef ask_script(CFURLRef script, CFURLRef url) {
    CFArrayRef found = NULL;
    CFStreamClientContext context = {0, &found, NULL, NULL, NULL};
    CFRunLoopSourceRef source = CFNetworkExecuteProxyAutoConfigurationURL(script, url, on_script, &context);
    if (!source) return NULL;
    CFStringRef mode = CFSTR("bloody-teams.proxy");
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, mode);
    CFRunLoopRunInMode(mode, 5.0, false);
    CFRunLoopSourceInvalidate(source);
    CFRelease(source);
    return found;
}

static void first_proxy(CFArrayRef list, CFURLRef url, int depth, char *out, size_t cap) {
    for (CFIndex i = 0; list && i < CFArrayGetCount(list); i++) {
        CFDictionaryRef proxy = CFArrayGetValueAtIndex(list, i);
        CFStringRef type = CFDictionaryGetValue(proxy, kCFProxyTypeKey);
        if (!type || CFEqual(type, kCFProxyTypeNone)) return;
        if (CFEqual(type, kCFProxyTypeAutoConfigurationURL) && depth == 0) {
            CFURLRef script = CFDictionaryGetValue(proxy, kCFProxyAutoConfigurationURLKey);
            CFArrayRef more = script ? ask_script(script, url) : NULL;
            first_proxy(more, url, 1, out, cap);
            if (more) CFRelease(more);
            return;
        }
        bool socks = CFEqual(type, kCFProxyTypeSOCKS);
        if (!socks && !CFEqual(type, kCFProxyTypeHTTP) && !CFEqual(type, kCFProxyTypeHTTPS)) continue;
        char host[256];
        int port = 0;
        CFStringRef name = CFDictionaryGetValue(proxy, kCFProxyHostNameKey);
        CFNumberRef number = CFDictionaryGetValue(proxy, kCFProxyPortNumberKey);
        if (!name || !CFStringGetCString(name, host, sizeof host, kCFStringEncodingUTF8)) continue;
        if (number) CFNumberGetValue(number, kCFNumberIntType, &port);
        snprintf(out, cap, "%s://%s:%d", socks ? "socks5h" : "http", host, port ? port : socks ? 1080 : 80);
        return;
    }
}

static void find_proxy(const char *origin, char *out, size_t cap) {
    *out = 0;
    uint64_t now = now_ms();
    pthread_mutex_lock(&g_proxy_lock);
    size_t oldest = 0;
    for (size_t i = 0; i < sizeof g_proxies / sizeof *g_proxies; i++) {
        if (g_proxies[i].at && now - g_proxies[i].at < 60000 && strcmp(g_proxies[i].origin, origin) == 0) {
            snprintf(out, cap, "%s", g_proxies[i].proxy);
            pthread_mutex_unlock(&g_proxy_lock);
            return;
        }
        if (g_proxies[i].at < g_proxies[oldest].at) oldest = i;
    }
    pthread_mutex_unlock(&g_proxy_lock);
    CFURLRef url = CFURLCreateWithBytes(NULL, (const UInt8 *)origin, (CFIndex)strlen(origin), kCFStringEncodingUTF8, NULL);
    CFDictionaryRef settings = CFNetworkCopySystemProxySettings();
    CFArrayRef list = url && settings ? CFNetworkCopyProxiesForURL(url, settings) : NULL;
    if (list) first_proxy(list, url, 0, out, cap);
    if (list) CFRelease(list);
    if (settings) CFRelease(settings);
    if (url) CFRelease(url);
    pthread_mutex_lock(&g_proxy_lock);
    snprintf(g_proxies[oldest].origin, sizeof g_proxies[oldest].origin, "%s", origin);
    snprintf(g_proxies[oldest].proxy, sizeof g_proxies[oldest].proxy, "%s", out);
    g_proxies[oldest].at = now;
    pthread_mutex_unlock(&g_proxy_lock);
}
#endif

// ---- frames of a WebSocket ----

static void sha1(const char *text, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    uint8_t block[128] = {0};
    size_t total = len < 56 ? 64 : 128;
    memcpy(block, text, len);  // the handshake has 60 bytes
    block[len] = 0x80;
    for (int i = 0; i < 8; i++) block[total - 1 - (size_t)i] = (uint8_t)((uint64_t)len * 8 >> (8 * i));
    for (size_t at = 0; at < total; at += 64) {
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (size_t i = 0; i < 16; i++)
            w[i] = (uint32_t)block[at + i * 4] << 24 | (uint32_t)block[at + i * 4 + 1] << 16 | (uint32_t)block[at + i * 4 + 2] << 8 | block[at + i * 4 + 3];
        for (int i = 16; i < 80; i++) {
            uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = x << 1 | x >> 31;
        }
        for (int i = 0; i < 80; i++) {
            uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 || i >= 60 ? b ^ c ^ d : (b & c) | (b & d) | (c & d);
            uint32_t k = i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6;
            uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = d, d = c, c = b << 30 | b >> 2, b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

static void base64(const uint8_t *in, size_t len, char *out) {
    static const char letters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        *out++ = letters[v >> 18];
        *out++ = letters[v >> 12 & 63];
        *out++ = i + 1 < len ? letters[v >> 6 & 63] : '=';
        *out++ = i + 2 < len ? letters[v & 63] : '=';
    }
    *out = 0;
}

typedef struct Socket {
    Conn *c;
    curl_socket_t fd;
    Buf out;      // bytes on their way
    size_t out_at;
    Buf message;  // the parts of a message so far
    uint32_t kind;
    bool said_bye;
    uint64_t bye_at;
} Socket;

static bool push_text(Buf *b, const char *text) { return buf_push(b, text, strlen(text)); }

static bool push_frame(Buf *out, uint8_t opcode, const uint8_t *data, size_t len) {
    uint8_t head[14] = {(uint8_t)(0x80 | opcode)};
    size_t n = 2;
    if (len < 126) head[1] = (uint8_t)(0x80 | len);
    else if (len <= 0xFFFF) {
        head[1] = 0x80 | 126;
        head[2] = (uint8_t)(len >> 8), head[3] = (uint8_t)len;
        n = 4;
    } else {
        head[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) head[2 + i] = (uint8_t)((uint64_t)len >> (56 - 8 * i));
        n = 10;
    }
    uint8_t *mask = head + n;
    if (getentropy(mask, 4) != 0) return false;
    if (!buf_push(out, head, n + 4) || !buf_push(out, data, len)) return false;
    uint8_t *at = out->data + out->len - len;
    for (size_t i = 0; i < len; i++) at[i] ^= mask[i & 3];
    return true;
}

static bool say_bye(Socket *s, uint16_t code) {
    if (s->said_bye) return true;
    s->said_bye = true;
    s->bye_at = now_ms();
    uint8_t payload[2] = {(uint8_t)(code >> 8), (uint8_t)code};
    return push_frame(&s->out, 8, payload, code ? 2 : 0);
}

static bool deliver(Socket *s) {
    Conn *c = s->c;
    Msg *m = malloc(sizeof *m + s->message.len);
    if (!m) return false;
    *m = (Msg){.kind = s->kind, .len = s->message.len};
    if (m->len) memcpy(m->data, s->message.data, m->len);
    buf_drop(&s->message, s->message.len);
    s->kind = 0;
    pthread_mutex_lock(&c->lock);
    if (c->in_last) c->in_last->next = m;
    else c->in_first = m;
    c->in_last = m;
    c->in_bytes += m->len;
    pthread_mutex_unlock(&c->lock);
    return true;
}

// Takes the whole frames out of what arrived. 1 go on, 0 the peer said goodbye, -1 it breaks the protocol.
static int take_frames(Socket *s) {
    Buf *raw = &s->c->raw;
    size_t at = 0;
    int answer = 1;
    while (answer == 1 && raw->len - at >= 2) {
        const uint8_t *f = raw->data + at;
        uint8_t opcode = f[0] & 15;
        bool last = f[0] & 0x80;
        uint64_t len = f[1] & 127;
        size_t head = 2;
        // A server sends no masked frames, and nothing here agreed to an extension.
        if ((f[0] & 0x70) || (f[1] & 0x80) || (opcode >= 8 && (!last || len > 125))) return -1;
        if (len == 126) head = 4;
        if (len == 127) head = 10;
        if (raw->len - at < head) break;
        if (head > 2) {
            len = 0;
            for (size_t i = 2; i < head; i++) len = len << 8 | f[i];
        }
        if (len > MAX_WS_MESSAGE || s->message.len + len > MAX_WS_MESSAGE) return -1;
        if (raw->len - at - head < len) break;
        const uint8_t *data = f + head;
        at += head + (size_t)len;
        switch (opcode) {
        case 0:
        case 1:
        case 2:
            if ((opcode == 0) != (s->kind != 0)) return -1;
            if (opcode) s->kind = opcode;
            if (!buf_push(&s->message, data, (size_t)len) || (last && !deliver(s))) return -1;
            break;
        case 8: {
            uint16_t code = len >= 2 ? (uint16_t)(data[0] << 8 | data[1]) : 1005;
            Conn *c = s->c;
            pthread_mutex_lock(&c->lock);
            c->got_close = true;
            c->close_code = code;
            c->reading_ended = true;
            pthread_mutex_unlock(&c->lock);
            say_bye(s, len >= 2 ? code : 0);
            answer = 0;
            break;
        }
        case 9:
            if (!s->said_bye && !push_frame(&s->out, 10, data, (size_t)len)) return -1;
            break;
        case 10: break;
        default: return -1;
        }
    }
    if (at) buf_drop(raw, at);
    return answer;
}

// Puts the queued messages into frames, and the goodbye after them once Blood dropped the socket.
static bool fill_out(Socket *s) {
    Conn *c = s->c;
    while (s->out.len - s->out_at < MAX_STREAMED) {
        pthread_mutex_lock(&c->lock);
        Msg *m = c->out_first;
        if (m) {
            c->out_first = m->next;
            if (!c->out_first) c->out_last = NULL;
            c->out_bytes -= m->len;
        }
        pthread_mutex_unlock(&c->lock);
        if (!m) break;
        bool ok = s->said_bye || push_frame(&s->out, m->kind == 1 ? 1 : 2, m->data, m->len);
        free(m);
        if (!ok) return false;
    }
    pthread_mutex_lock(&c->lock);
    bool empty = !c->out_first;
    pthread_mutex_unlock(&c->lock);
    return !(empty && atomic_load(&c->dropped)) || say_bye(s, 1000);
}

static bool send_out(Socket *s) {
    while (s->out_at < s->out.len) {
        size_t n = 0;
        CURLcode code = curl_easy_send(s->c->easy, s->out.data + s->out_at, s->out.len - s->out_at, &n);
        if (code == CURLE_AGAIN) return true;
        if (code != CURLE_OK) return false;
        s->out_at += n;
    }
    buf_drop(&s->out, s->out.len);
    s->out_at = 0;
    return true;
}

// 1 more may come, 0 the peer said goodbye, -1 the connection is over.
static int receive(Socket *s) {
    Conn *c = s->c;
    static _Thread_local uint8_t chunk[64 * 1024];
    for (;;) {
        pthread_mutex_lock(&c->lock);
        // Nobody takes the messages: stop reading, so the peer notices.
        bool full = c->in_bytes >= MAX_WS_QUEUED;
        c->paused = full;
        pthread_mutex_unlock(&c->lock);
        if (full) return 1;
        size_t n = 0;
        CURLcode code = curl_easy_recv(c->easy, chunk, sizeof chunk, &n);
        if (code == CURLE_AGAIN) return 1;
        if (code != CURLE_OK || n == 0 || !buf_push(&c->raw, chunk, n)) return -1;
        int more = take_frames(s);
        if (more != 1) return more;
    }
}

static void run_socket(Conn *c) {
    Socket s = {.c = c};
    if (curl_easy_getinfo(c->easy, CURLINFO_ACTIVESOCKET, &s.fd) != CURLE_OK || s.fd == CURL_SOCKET_BAD) return;
    // What came right behind the head of the answer.
    int more = take_frames(&s);
    while (more == 1) {
        if (!fill_out(&s) || !send_out(&s)) break;
        more = receive(&s);
        if (more != 1) break;
        // After our goodbye the peer gets a second to answer it.
        if (s.said_bye && now_ms() - s.bye_at > 1000) break;
        struct pollfd waits[2] = {{.fd = c->wake[0], .events = POLLIN}, {.fd = s.fd}};
        pthread_mutex_lock(&c->lock);
        if (!c->paused) waits[1].events |= POLLIN;
        pthread_mutex_unlock(&c->lock);
        if (s.out_at < s.out.len) waits[1].events |= POLLOUT;
        poll(waits, waits[1].events ? 2 : 1, s.said_bye ? 100 : 60000);
        uint8_t drained[64];
        while (read(c->wake[0], drained, sizeof drained) > 0) {}
    }
    // The answer to a goodbye still goes out.
    for (int i = 0; more == 0 && i < 20 && send_out(&s) && s.out_at < s.out.len; i++) poll(&(struct pollfd){.fd = s.fd, .events = POLLOUT}, 1, 50);
    free(s.out.data);
    free(s.message.data);
}

// Sends the upgrade and reads the head of the answer. A WinHTTP number, 0 when there is one.
static int upgrade(Conn *c, const char *request, size_t len) {
    curl_socket_t fd = CURL_SOCKET_BAD;
    if (curl_easy_getinfo(c->easy, CURLINFO_ACTIVESOCKET, &fd) != CURLE_OK || fd == CURL_SOCKET_BAD) return E_CLOSED;
    size_t sent = 0;
    char byte[4096];
    for (;;) {
        if (atomic_load(&c->dropped)) return E_CANCELLED;
        size_t n = 0;
        CURLcode code;
        if (sent < len) {
            code = curl_easy_send(c->easy, request + sent, len - sent, &n);
            sent += n;
        } else {
            code = curl_easy_recv(c->easy, byte, sizeof byte, &n);
            if (code == CURLE_OK && n == 0) return E_CLOSED;
            if (code == CURLE_OK && !buf_push(&c->raw, byte, n)) return E_CLOSED;
        }
        if (code == CURLE_AGAIN) {
            struct pollfd waits[2] = {{.fd = c->wake[0], .events = POLLIN}, {.fd = fd, .events = sent < len ? POLLOUT : POLLIN}};
            poll(waits, 2, 1000);
            continue;
        }
        if (code != CURLE_OK) return E_CLOSED;
        uint8_t *end = c->raw.len ? memmem(c->raw.data, c->raw.len, "\r\n\r\n", 4) : NULL;
        if (!end) {
            if (c->raw.len > MAX_HEAD) return E_CLOSED;
            continue;
        }
        size_t head = (size_t)(end - c->raw.data) + 4;
        int status = 0;
        if (sscanf((const char *)c->raw.data, "HTTP/1.%*d %3d", &status) != 1) return E_CLOSED;
        if (status >= 100 && status < 200 && status != 101) {
            buf_drop(&c->raw, head);
            continue;
        }
        pthread_mutex_lock(&c->lock);
        c->status = status;
        bool ok = buf_push(&c->head, c->raw.data, head);
        pthread_mutex_unlock(&c->lock);
        buf_drop(&c->raw, head);
        return ok ? 0 : E_CLOSED;
    }
}

static bool accepts(Conn *c, const char *key) {
    char text[80], wanted[32];
    uint8_t digest[20];
    int len = snprintf(text, sizeof text, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1(text, (size_t)len, digest);
    base64(digest, sizeof digest, wanted);
    const char *at = (const char *)c->head.data, *end = at + c->head.len;
    while (at < end) {
        const char *stop = memchr(at, '\n', (size_t)(end - at));
        if (!stop) break;
        static const char name[] = "Sec-WebSocket-Accept:";
        if (is_line(at, (size_t)(stop - at), name)) {
            const char *value = at + sizeof name - 1;
            while (value < stop && *value == ' ') value++;
            size_t n = (size_t)(stop - value);
            while (n && (value[n - 1] == '\r' || value[n - 1] == ' ')) n--;
            return n == strlen(wanted) && memcmp(value, wanted, n) == 0;
        }
        at = stop + 1;
    }
    return false;
}

static int on_progress(void *context, curl_off_t a, curl_off_t b, curl_off_t d, curl_off_t e) {
    (void)a, (void)b, (void)d, (void)e;
    return atomic_load(&((Conn *)context)->dropped);
}

typedef struct Upgrade {
    Conn *c;
    Buf request;
    char key[32];
} Upgrade;

static void *run_upgrade(void *with) {
    Upgrade *u = with;
    Conn *c = u->c;
    CURLcode code = curl_easy_perform(c->easy);
    if (code != CURLE_OK) {
        note_certificate(c, code);
        finish(c, 2, error_number(code));
    } else {
        on_ready(c, NULL, NULL, 0, 0);
        int error = upgrade(c, (const char *)u->request.data, u->request.len);
        if (!error && c->status == 101 && !accepts(c, u->key)) error = E_CLOSED;
        if (!error) to_phase(c, P_ANSWERED);
        pthread_mutex_lock(&c->lock);
        c->open = !error && c->status == 101;
        pthread_mutex_unlock(&c->lock);
        finish(c, error ? 2 : 1, error);
        if (c->open) run_socket(c);
    }
    pthread_mutex_lock(&c->lock);
    c->reading_ended = true;
    c->open = false;
    pthread_mutex_unlock(&c->lock);
    wipe(u->request.data, u->request.len);
    free(u->request.data);
    free(u);
    // The handle goes here: Blood may keep the id for as long as it likes, the peer should see the end now.
    curl_easy_cleanup(c->easy);
    c->easy = NULL;
    unref(c);
    return NULL;
}

// ---- entry points ----

static bool add_line(Conn *c, const char *line, size_t len) {
    char *copy = malloc(len + 2);
    if (!copy) return false;
    memcpy(copy, line, len);
    copy[len] = 0;
    char *colon = strchr(copy, ':');
    // `Name:` tells curl to leave a header out; one without a value ends with a semicolon.
    if (colon && colon[1 + strspn(colon + 1, " ")] == 0) strcpy(colon, ";");
    struct curl_slist *grown = curl_slist_append(c->lines, copy);
    wipe(copy, len);
    free(copy);
    if (grown) c->lines = grown;
    return grown != NULL;
}

static bool set_headers(Conn *c, const char *headers, size_t len) {
    bool typed = false;
    for (const char *at = headers, *end = headers + len; at < end;) {
        const char *stop = memmem(at, (size_t)(end - at), "\r\n", 2);
        size_t n = stop ? (size_t)(stop - at) : (size_t)(end - at);
        typed |= is_line(at, n, "Content-Type:");
        if (n && !add_line(c, at, n)) return false;
        at += n + 2;
    }
    static const char *const own[] = {"Expect:", "Content-Type:"};
    for (int i = 0; i < (typed ? 1 : 2); i++) {
        struct curl_slist *grown = curl_slist_append(c->lines, own[i]);
        if (!grown) return false;
        c->lines = grown;
    }
    return true;
}

static void set_common(Conn *c, uint32_t flags, const char *origin) {
    CURL *e = c->easy;
    curl_easy_setopt(e, CURLOPT_URL, c->url);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(e, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(e, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    // The caller owns every time limit; curl's own for connecting is five minutes.
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 86400L);
    curl_easy_setopt(e, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, c->wrong);
    curl_easy_setopt(e, CURLOPT_RESOLVER_START_FUNCTION, on_resolving);
    curl_easy_setopt(e, CURLOPT_RESOLVER_START_DATA, c);
    curl_easy_setopt(e, CURLOPT_OPENSOCKETFUNCTION, on_socket);
    curl_easy_setopt(e, CURLOPT_OPENSOCKETDATA, c);
    if (flags & 2) curl_easy_setopt(e, CURLOPT_NOPROXY, "*");
#ifdef __APPLE__
    else {
        char proxy[300];
        find_proxy(origin, proxy, sizeof proxy);
        // Empty means none, and keeps curl from looking into the environment.
        curl_easy_setopt(e, CURLOPT_PROXY, proxy);
    }
#else
    (void)origin;
#endif
    curl_easy_setopt(e, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
}

static void set_request(Conn *c, uint32_t flags, const char *method) {
    CURL *e = c->easy;
    bool secure = flags & 1;
    curl_easy_setopt(e, CURLOPT_HTTP_VERSION, (long)(secure ? CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_1_1));
    // Several requests share one connection of HTTP/2 instead of opening one each. Without TLS there is no HTTP/2, and the libcurl of
    // macOS would still let them wait for the end of the first.
    if (secure) curl_easy_setopt(e, CURLOPT_PIPEWAIT, 1L);
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, c->lines);
    curl_easy_setopt(e, CURLOPT_PREREQFUNCTION, on_ready);
    curl_easy_setopt(e, CURLOPT_PREREQDATA, c);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, c);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, c);
    if (flags & 16) curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
    if (c->no_body) curl_easy_setopt(e, CURLOPT_NOBODY, 1L);
    else if (c->body_len || strcmp(method, "POST") == 0) {
        curl_easy_setopt(e, CURLOPT_POST, 1L);
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)c->body_len);
        curl_easy_setopt(e, CURLOPT_POSTFIELDS, c->body ? (const char *)c->body : "");
    }
    curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method);
}

static bool start_socket(Conn *c, const char *host, bool plain_port, uint32_t port, const char *path, const uint8_t *headers, size_t headers_len) {
    Upgrade *u = calloc(1, sizeof *u);
    if (!u) return false;
    uint8_t random[16];
    char line[400];
    bool ok = pipe(c->wake) == 0 && getentropy(random, sizeof random) == 0;
    for (int i = 0; ok && i < 2; i++) {
        fcntl(c->wake[i], F_SETFD, FD_CLOEXEC);
        fcntl(c->wake[i], F_SETFL, O_NONBLOCK);
    }
    if (ok) {
        base64(random, sizeof random, u->key);
        int n = plain_port ? snprintf(line, sizeof line, "%s", host) : snprintf(line, sizeof line, "%s:%u", host, port);
        ok = n > 0 && (size_t)n < sizeof line && push_text(&u->request, "GET ") && push_text(&u->request, path) &&
             push_text(&u->request, " HTTP/1.1\r\nHost: ") && push_text(&u->request, line) &&
             push_text(&u->request, "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ") &&
             push_text(&u->request, u->key) && push_text(&u->request, "\r\n") && buf_push(&u->request, headers, headers_len) &&
             push_text(&u->request, "\r\n");
    }
    if (ok) {
        curl_easy_setopt(c->easy, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(c->easy, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(c->easy, CURLOPT_HTTPPROXYTUNNEL, 1L);
        curl_easy_setopt(c->easy, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c->easy, CURLOPT_XFERINFOFUNCTION, on_progress);
        curl_easy_setopt(c->easy, CURLOPT_XFERINFODATA, c);
        u->c = c;
        atomic_fetch_add(&c->refs, 1);
        ok = start_thread(run_upgrade, u);
        if (!ok) atomic_fetch_sub(&c->refs, 1);
    }
    if (!ok) {
        free(u->request.data);
        free(u);
    }
    return ok;
}

// `flags`: 1 TLS, 2 without a proxy, 4 WebSocket, 8 the body is taken in pieces, 16 the answer may come
// compressed and is unpacked here.
int32_t rt_net_start(uint32_t flags, const uint8_t *method, size_t method_len, const uint8_t *host, size_t host_len, uint32_t port,
                     const uint8_t *path, size_t path_len, const uint8_t *headers, size_t headers_len, const uint8_t *body, size_t body_len,
                     uint64_t max_bytes, uint64_t *out_id) {
    *out_id = 0;
    pthread_once(&g_once, init);
    if (!g_multi) return E_CONNECT;
    char name[256], verb[32], origin[300];
    if (host_len == 0 || host_len >= sizeof name || method_len == 0 || method_len >= sizeof verb || memchr(host, 0, host_len) ||
        (path_len && memchr(path, 0, path_len)))
        return E_BAD_URL;
    memcpy(name, host, host_len);
    name[host_len] = 0;
    memcpy(verb, method, method_len);
    verb[method_len] = 0;
    bool secure = flags & 1;
    bool plain_port = port == (secure ? 443 : 80);
    int n = snprintf(origin, sizeof origin, "%s://%s:%u", secure ? "https" : "http", name, port);
    if (n <= 0 || (size_t)n >= sizeof origin) return E_BAD_URL;
    Conn *c = calloc(1, sizeof *c);
    if (!c) return E_CURL + CURLE_OUT_OF_MEMORY;
    pthread_mutex_init(&c->lock, NULL);
    atomic_init(&c->refs, 1);
    atomic_init(&c->dns_ms, UNKNOWN);
    atomic_init(&c->connect_ms, UNKNOWN);
    c->wake[0] = c->wake[1] = -1;
    c->is_ws = flags & 4;
    c->streamed = flags & 8;
    c->no_body = strcmp(verb, "HEAD") == 0;
    c->repeatable = c->no_body || strcmp(verb, "GET") == 0 || strcmp(verb, "OPTIONS") == 0;
    c->max_bytes = max_bytes;
    c->t_begin = now_ms();
    c->easy = curl_easy_init();
    c->url = malloc((size_t)n + path_len + 1);
    c->body = body_len ? malloc(body_len) : NULL;
    c->body_len = c->body ? body_len : 0;
    bool ok = c->easy && c->url && (!body_len || c->body);
    if (ok) {
        memcpy(c->url, origin, (size_t)n);
        memcpy(c->url + n, path, path_len);
        c->url[(size_t)n + path_len] = 0;
        if (body_len) memcpy(c->body, body, body_len);
        set_common(c, flags, origin);
    }
    if (ok && !c->is_ws) ok = set_headers(c, (const char *)headers, headers_len);
    if (ok) {
        pthread_mutex_lock(&g_lock);
        c->id = g_next_id++;
        pthread_mutex_unlock(&g_lock);
        if (c->is_ws) ok = start_socket(c, name, plain_port, port, c->url + n, headers, headers_len);
        else set_request(c, flags, verb);
    }
    if (!ok) {
        unref(c);
        return E_CURL + CURLE_OUT_OF_MEMORY;
    }
    pthread_mutex_lock(&g_lock);
    c->next = g_conns;
    g_conns = c;
    *out_id = c->id;
    pthread_mutex_unlock(&g_lock);
    if (!c->is_ws) put_to_work(c);
    return 0;
}

// Fills `info` with { phase, error, status, body bytes, head bytes, too-large size, new connection,
// dns ms or MAX, connect ms or MAX, streamed head there, what was wrong with the certificate, protocol (1 is HTTP/2) }.
// Returns 0 while running, 1 answered, 2 failed, -1 unknown id.
int32_t rt_net_poll(uint64_t id, uint64_t *info, size_t info_len) {
    Conn *c = find(id);
    if (!c) return -1;
    int done = atomic_load(&c->done);
    uint64_t all[12] = {
        (uint64_t)atomic_load(&c->phase), (uint64_t)atomic_load(&c->error), 0, 0, 0, 0,
        atomic_load(&c->new_connection), atomic_load(&c->dns_ms), atomic_load(&c->connect_ms), 0,
        (uint64_t)atomic_load(&c->certificate), 0,
    };
    all[9] = c->streamed && atomic_load(&c->headed);
    if (done == 1 || all[9]) {
        pthread_mutex_lock(&c->lock);
        all[2] = (uint64_t)c->status;
        all[3] = c->is_ws ? 0 : c->in.len;
        all[4] = c->head.len;
        all[5] = c->too_large;
        all[11] = c->protocol == CURL_HTTP_VERSION_2_0;
        pthread_mutex_unlock(&c->lock);
    }
    for (size_t i = 0; i < info_len && i < 12; i++) info[i] = all[i];
    unref(c);
    return done;
}

// Copies the head and the body of an answered request.
void rt_net_read(uint64_t id, uint8_t *head, size_t head_len, uint8_t *body, size_t body_len) {
    Conn *c = find(id);
    if (!c) return;
    if (atomic_load(&c->done) == 1 || atomic_load(&c->headed)) {
        pthread_mutex_lock(&c->lock);
        if (head_len && head_len <= c->head.len) memcpy(head, c->head.data, head_len);
        if (!c->is_ws && body_len && body_len <= c->in.len) memcpy(body, c->in.data, body_len);
        pthread_mutex_unlock(&c->lock);
    }
    unref(c);
}

// Moves what a streamed answer brought so far to `out` and goes on reading. Returns the byte count.
size_t rt_net_take(uint64_t id, uint8_t *out, size_t out_len) {
    Conn *c = find(id);
    if (!c) return 0;
    pthread_mutex_lock(&c->lock);
    size_t n = c->in.len < out_len ? c->in.len : out_len;
    if (n) {
        memcpy(out, c->in.data, n);
        buf_drop(&c->in, n);
    }
    bool resume = c->paused && c->in.len < MAX_STREAMED;
    pthread_mutex_unlock(&c->lock);
    if (resume) put_to_work(c);
    unref(c);
    return n;
}

static void wake_socket(Conn *c) {
    uint8_t one = 1;
    if (write(c->wake[1], &one, 1) < 0) {}  // full: it wakes anyway
}

// Forgets a request or socket. What still runs is cancelled; an open socket says goodbye first.
void rt_net_drop(uint64_t id) {
    pthread_mutex_lock(&g_lock);
    Conn **at = &g_conns;
    while (*at && (*at)->id != id) at = &(*at)->next;
    Conn *c = *at;
    if (c) *at = c->next;
    pthread_mutex_unlock(&g_lock);
    if (!c) return;
    atomic_store(&c->dropped, true);
    if (c->is_ws) wake_socket(c);
    else if (atomic_load(&c->done) == 0 || c->streamed) put_to_work(c);
    unref(c);
}

// Queues one message. 0 queued, 1 the queue is full for now, 2 the socket is over.
int32_t rt_net_ws_send(uint64_t id, uint32_t kind, const uint8_t *data, size_t len) {
    Conn *c = find(id);
    if (!c) return 2;
    int32_t answer = 2;
    Msg *m = len <= 0x7FFFFFFF ? malloc(sizeof *m + len) : NULL;
    if (m) {
        *m = (Msg){.kind = kind, .len = len};
        if (len) memcpy(m->data, data, len);
        pthread_mutex_lock(&c->lock);
        if (c->open && !c->reading_ended) {
            if (c->out_bytes && c->out_bytes + len > MAX_WS_WAITING) {
                answer = 1;
            } else {
                if (c->out_last) c->out_last->next = m;
                else c->out_first = m;
                c->out_last = m;
                c->out_bytes += len;
                m = NULL;
                answer = 0;
            }
        }
        pthread_mutex_unlock(&c->lock);
        free(m);
    }
    if (answer == 0) wake_socket(c);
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
    bool resume = false;
    pthread_mutex_lock(&c->lock);
    Msg *m = c->in_first;
    if (m) {
        c->in_first = m->next;
        if (!c->in_first) c->in_last = NULL;
        c->in_bytes -= m->len;
        *token = (uint64_t)(uintptr_t)m;
        *len = m->len;
        answer = (int32_t)m->kind;
        resume = c->paused && c->in_bytes < MAX_WS_QUEUED / 2;
    } else if (c->got_close) {
        *len = c->close_code;
        answer = 3;
    } else if (c->reading_ended) {
        answer = -1;
    }
    pthread_mutex_unlock(&c->lock);
    if (resume) wake_socket(c);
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
