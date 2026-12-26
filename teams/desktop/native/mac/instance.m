// One running instance: a locked file says who it is, and a Unix socket beside it takes the command of a second start.
#include "rt.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define CONNECT_ATTEMPTS 20
#define CONNECT_INTERVAL_US 100000
#define MAX_COMMAND (1u << 20)

static rt_queue_t g_messages = RT_QUEUE_INIT;
static atomic_int g_activation;
static _Atomic uint64_t g_command_waker;

void rt_desktop_instance_push(const uint8_t *message, size_t len) {
    if (len > 0) rt_queue_push(&g_messages, NULL, message, len);
}

int64_t rt_desktop_instance_next(uint8_t *buf, size_t cap) { return rt_queue_take(&g_messages, NULL, buf, cap); }

int32_t rt_desktop_instance_take_activation(void) { return atomic_exchange(&g_activation, 0) != 0 ? 1 : 0; }

void rt_desktop_instance_set_waker(uint64_t id) { atomic_store(&g_command_waker, id); }

// The socket for a pipe name like `\\.\pipe\name-user`, in the folder for temporary files that macOS keeps for each user.
// A path in a socket address may have 103 bytes, so a long name becomes a number.
static bool socket_path(const uint8_t *name, size_t len, char out[104]) {
    for (size_t i = len; i > 0; i--) {
        if (name[i - 1] == '\\') {
            name += i;
            len -= i;
            break;
        }
    }
    char folder[1024];
    size_t folder_len = confstr(_CS_DARWIN_USER_TEMP_DIR, folder, sizeof(folder));
    if (len == 0 || folder_len == 0 || folder_len > sizeof(folder)) return false;
    int room = (int)(sizeof(((struct sockaddr_un *)0)->sun_path) - 1 - strlen(folder) - strlen(".lock"));
    if ((int)len <= room) {
        snprintf(out, 104, "%s%.*s", folder, (int)len, (const char *)name);
        for (char *at = out + strlen(folder); *at != 0; at++) if (*at == '/') *at = '_';
    } else {
        uint64_t hash = 14695981039346656037u;
        for (size_t i = 0; i < len; i++) hash = (hash ^ name[i]) * 1099511628211u;
        if (room < 20) return false;
        snprintf(out, 104, "%srt-%016llx", folder, (unsigned long long)hash);
    }
    return true;
}

// Opens the file whose lock the running instance holds.
static int open_lock(const char *path, bool create) {
    char lock[112];
    snprintf(lock, sizeof(lock), "%s.lock", path);
    return open(lock, O_RDWR | O_CLOEXEC | O_NOFOLLOW | (create ? O_CREAT : 0), 0600);
}

static bool is_this_user(int peer) {
    uid_t user = (uid_t)-1;
    gid_t group;
    return getpeereid(peer, &user, &group) == 0 && user == geteuid();
}

static void *serve(void *parameter) {
    int listener = (int)(intptr_t)parameter;
    for (;;) {
        int peer = accept(listener, NULL, NULL);
        if (peer < 0) {
            if (errno == EBADF || errno == EINVAL) return NULL;
            usleep(CONNECT_INTERVAL_US);
            continue;
        }
        if (is_this_user(peer)) {
            uint8_t *message = NULL;
            size_t len = 0;
            while (len < MAX_COMMAND) {
                uint8_t *grown = realloc(message, len + 4096);
                if (grown == NULL) break;
                message = grown;
                ssize_t got = read(peer, message + len, 4096);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                len += (size_t)got;
            }
            rt_desktop_instance_push(message, len);
            free(message);
            atomic_store(&g_activation, 1);
            rt_desktop_wake_signal(atomic_load(&g_command_waker));
        }
        close(peer);
    }
}

static struct sockaddr_un address_of(const char *path) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    strlcpy(address.sun_path, path, sizeof(address.sun_path));
    address.sun_len = (uint8_t)SUN_LEN(&address);
    return address;
}

// 0 only when another instance runs. One that cannot be reached must not keep the app from starting.
int32_t rt_desktop_instance_try_primary(const uint8_t *name, size_t len) {
    char path[104];
    if (!socket_path(name, len, path)) return 1;
    int lock = open_lock(path, true);
    if (lock < 0) return 1;
    if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        bool taken = errno == EWOULDBLOCK;
        close(lock);
        return taken ? 0 : 1;
    }
    // The lock lives as long as the process. A socket that is still there is a leftover.
    unlink(path);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = address_of(path);
    if (listener >= 0) fcntl(listener, F_SETFD, FD_CLOEXEC);
    pthread_t thread;
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 || chmod(path, 0600) != 0 || listen(listener, 8) != 0 ||
        pthread_create(&thread, NULL, serve, (void *)(intptr_t)listener) != 0) {
        if (listener >= 0) close(listener);
        return 1;
    }
    pthread_detach(thread);
    return 1;
}

// Looks at the lock only, so the running instance is not activated.
int32_t rt_desktop_instance_is_running(const uint8_t *name, size_t len) {
    char path[104];
    if (!socket_path(name, len, path)) return 0;
    int lock = open_lock(path, false);
    if (lock < 0) return 0;
    bool running = flock(lock, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    close(lock);
    return running ? 1 : 0;
}

void rt_desktop_instance_notify(const uint8_t *name, size_t name_len, const uint8_t *message, size_t message_len) {
    char path[104];
    if (!socket_path(name, name_len, path)) return;
    struct sockaddr_un address = address_of(path);
    for (int attempt = 0; attempt < CONNECT_ATTEMPTS; attempt++) {
        int peer = socket(AF_UNIX, SOCK_STREAM, 0);
        if (peer < 0) return;
        int on = 1;
        setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
        if (connect(peer, (struct sockaddr *)&address, sizeof(address)) == 0) {
            for (size_t sent = 0; is_this_user(peer) && sent < message_len;) {
                ssize_t wrote = write(peer, message + sent, message_len - sent);
                if (wrote < 0 && errno == EINTR) continue;
                if (wrote <= 0) break;
                sent += (size_t)wrote;
            }
            close(peer);
            return;
        }
        close(peer);
        usleep(CONNECT_INTERVAL_US);
    }
}
