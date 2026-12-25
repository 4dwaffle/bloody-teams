// Name lookup with a time limit for the relay probe, for macOS and Linux. `getaddrinfo` can block for many seconds without a
// network and cannot be cancelled, so it runs on a thread that is left behind when the time is over.
#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int owners;
    bool done;
    int status;
    char name[256];
    struct addrinfo *found;
} Lookup;

static void leave(Lookup *l) {  // with the lock held
    bool last = --l->owners == 0;
    pthread_mutex_unlock(&l->lock);
    if (!last) return;
    if (l->found) freeaddrinfo(l->found);
    pthread_cond_destroy(&l->changed);
    pthread_mutex_destroy(&l->lock);
    free(l);
}

static void *look_up(void *with) {
    Lookup *l = with;
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_protocol = IPPROTO_TCP}, *found = NULL;
    int status = getaddrinfo(l->name, NULL, &hints, &found);
    pthread_mutex_lock(&l->lock);
    l->status = status;
    l->found = status == 0 ? found : NULL;
    l->done = true;
    pthread_cond_broadcast(&l->changed);
    leave(l);
    return NULL;
}

// Writes the TCP addresses of `host` (UTF-8, not terminated) into `out`, one per line. Gives the length, 0 when the
// name has none, and -1 after an error or when `limit_ms` ran out. Safe to call from several threads at once.
int32_t rt_calling_resolve(const uint8_t *host, size_t host_len, uint32_t limit_ms, uint8_t *out, size_t out_len) {
    if (host_len == 0 || host_len > 253 || memchr(host, 0, host_len)) return -1;
    Lookup *l = calloc(1, sizeof *l);
    if (!l) return -1;
    memcpy(l->name, host, host_len);
    pthread_mutex_init(&l->lock, NULL);
    pthread_cond_init(&l->changed, NULL);
    l->owners = 2;
    pthread_t thread;
    pthread_mutex_lock(&l->lock);
    if (pthread_create(&thread, NULL, look_up, l) != 0) {
        l->owners = 1;
        leave(l);
        return -1;
    }
    pthread_detach(thread);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += limit_ms / 1000;
    until.tv_nsec += (long)(limit_ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
    while (!l->done && pthread_cond_timedwait(&l->changed, &l->lock, &until) == 0) {}
    int32_t written = -1;
    if (l->done && l->status == 0) {
        size_t used = 0;
        for (struct addrinfo *at = l->found; at; at = at->ai_next) {
            char text[INET6_ADDRSTRLEN];
            const void *address;
            if (at->ai_family == AF_INET) address = &((struct sockaddr_in *)at->ai_addr)->sin_addr;
            else if (at->ai_family == AF_INET6) address = &((struct sockaddr_in6 *)at->ai_addr)->sin6_addr;
            else continue;
            if (!inet_ntop(at->ai_family, address, text, sizeof text)) continue;
            size_t len = strlen(text);
            if (used + len + 1 > out_len) break;
            memcpy(out + used, text, len);
            out[used + len] = 10;
            used += len + 1;
        }
        written = (int32_t)used;
    }
    leave(l);
    return written;
}
