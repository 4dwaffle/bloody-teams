// One running instance: a socket that a second start sends its command through. A lock beside it says whether the
// instance still runs, since the socket stays behind when a program ends without closing it.
#define _GNU_SOURCE
#include "rt.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define CONNECT_ATTEMPTS 20
#define CONNECT_INTERVAL_US 100000
#define MESSAGE_MAX (16u * 1024u * 1024u)
// The form of `encode` in single_instance.blood.
#define TOKEN_LINE "activation-token "

static rt_queue_t g_messages = RT_QUEUE_INIT;
static atomic_int g_activation;
static atomic_ullong g_command_waker;

void rt_desktop_instance_push(const uint8_t *message, size_t len) {
    if (len > 0) rt_queue_push(&g_messages, NULL, message, len);
}

int64_t rt_desktop_instance_next(uint8_t *buf, size_t cap) { return rt_queue_take(&g_messages, NULL, buf, cap); }

int32_t rt_desktop_instance_take_activation(void) { return atomic_exchange(&g_activation, 0) != 0 ? 1 : 0; }

void rt_desktop_instance_set_waker(uint64_t id) { atomic_store(&g_command_waker, id); }

static bool address_of(const uint8_t *path, size_t len, struct sockaddr_un *out) {
    memset(out, 0, sizeof(*out));
    out->sun_family = AF_UNIX;
    if (len == 0 || len >= sizeof(out->sun_path) || memchr(path, 0, len) != NULL) return false;
    memcpy(out->sun_path, path, len);
    return true;
}

static int open_lock(const char *path) {
    char name[sizeof(((struct sockaddr_un *)0)->sun_path) + 8];
    snprintf(name, sizeof(name), "%s.lock", path);
    return open(name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
}

// Another account may not send commands, nor get them.
static bool peer_is_this_user(int fd) {
    struct ucred peer;
    socklen_t size = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid();
}

static void *serve(void *arg) {
    int server = (int)(intptr_t)arg;
    for (;;) {
        int peer = accept4(server, NULL, NULL, SOCK_CLOEXEC);
        if (peer < 0) {
            if (errno != EINTR) usleep(CONNECT_INTERVAL_US);
            continue;
        }
        // A program that connects and stays silent must not keep the next one waiting for ever.
        struct timeval patience = { .tv_sec = 5 };
        setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
        uint8_t *message = NULL;
        size_t len = 0, cap = 0;
        bool ours = peer_is_this_user(peer);
        while (ours && len < MESSAGE_MAX) {
            if (cap - len < 4096) {
                uint8_t *grown = realloc(message, cap + 65537);
                if (grown == NULL) break;
                message = grown;
                cap += 65536;
            }
            ssize_t got = read(peer, message + len, cap - len);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            len += (size_t)got;
        }
        close(peer);
        if (ours) {
            if (len > strlen(TOKEN_LINE) && memcmp(message, TOKEN_LINE, strlen(TOKEN_LINE)) == 0) {
                message[len] = 0;
                char *token = (char *)message + strlen(TOKEN_LINE);
                char *copy = strndup(token, strcspn(token, "\n"));
                rt_activation_token(copy);
                free(copy);
            }
            rt_desktop_instance_push(message, len);
            atomic_store(&g_activation, 1);
            rt_desktop_wake_signal(atomic_load(&g_command_waker));
        }
        free(message);
    }
    return NULL;
}

int32_t rt_desktop_instance_try_primary(const uint8_t *path, size_t len) {
    struct sockaddr_un at;
    // Without a place for the socket every start is the first.
    if (!address_of(path, len, &at)) return 1;
    int lock = open_lock(at.sun_path);
    if (lock < 0) return 1;
    // Belongs to the open file, not to the process, and goes with it however the program ends.
    struct flock whole = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (fcntl(lock, F_OFD_SETLK, &whole) != 0) {
        bool taken = errno == EAGAIN || errno == EACCES;
        close(lock);
        return taken ? 0 : 1;
    }
    unlink(at.sun_path);
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    mode_t before = umask(0177);
    bool bound = server >= 0 && bind(server, (struct sockaddr *)&at, sizeof(at)) == 0 && listen(server, 8) == 0;
    umask(before);
    pthread_t thread;
    if (bound && pthread_create(&thread, NULL, serve, (void *)(intptr_t)server) == 0) {
        pthread_detach(thread);
    } else if (server >= 0) {
        close(server);
    }
    // The lock stays open until the program ends.
    return 1;
}

// Asks the lock and not the socket, so the running instance is not activated.
int32_t rt_desktop_instance_is_running(const uint8_t *path, size_t len) {
    struct sockaddr_un at;
    if (!address_of(path, len, &at)) return 0;
    char name[sizeof(at.sun_path) + 8];
    snprintf(name, sizeof(name), "%s.lock", at.sun_path);
    int lock = open(name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (lock < 0) return 0;
    struct flock whole = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    bool running = fcntl(lock, F_OFD_GETLK, &whole) == 0 && whole.l_type != F_UNLCK;
    close(lock);
    return running ? 1 : 0;
}

static bool send_all(int fd, const void *bytes, size_t len) {
    for (size_t sent = 0; sent < len;) {
        ssize_t wrote = send(fd, (const uint8_t *)bytes + sent, len - sent, MSG_NOSIGNAL);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return false;
        sent += (size_t)wrote;
    }
    return true;
}

void rt_desktop_instance_notify(const uint8_t *path, size_t path_len, const uint8_t *message, size_t message_len) {
    struct sockaddr_un at;
    if (!address_of(path, path_len, &at)) return;
    for (int attempt = 0; attempt < CONNECT_ATTEMPTS; attempt++) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        if (connect(fd, (struct sockaddr *)&at, sizeof(at)) == 0) {
            if (peer_is_this_user(fd)) {
                // The desktop gave this start the right to show a window; the running instance uses it.
                const char *token = getenv("XDG_ACTIVATION_TOKEN");
                if (token == NULL) token = getenv("DESKTOP_STARTUP_ID");
                bool ok = true;
                if (token != NULL && token[0] != 0 && strchr(token, '\n') == NULL) {
                    ok = send_all(fd, TOKEN_LINE, strlen(TOKEN_LINE)) && send_all(fd, token, strlen(token)) && send_all(fd, "\n", 1);
                }
                if (ok) (void)send_all(fd, message, message_len);
            }
            close(fd);
            return;
        }
        close(fd);
        usleep(CONNECT_INTERVAL_US);
    }
}
