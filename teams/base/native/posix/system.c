// What teams.base takes from macOS and Linux alike: folders, processes, files and hashes. The errors are those of `errno`.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#include <sys/xattr.h>
#else
#include <openssl/evp.h>
#endif

#include "../system.h"
#include "posix.h"

extern char **environ;
const char *rt_store_test_folder(void);

// Blood asks for the error in a call of its own, and what runs in between may change `errno`.
static _Thread_local int g_error;

static bool keep_error(bool ok) {
    if (!ok) g_error = errno;
    return ok;
}

int32_t rt_base_last_error(void) { return g_error; }

uint64_t rt_base_give(const char *text, uint8_t *out, size_t cap) {
    size_t len = strlen(text);
    if (len > cap) return 0;
    memcpy(out, text, len);
    return len;
}

bool rt_base_name(const uint8_t *text, size_t len, char *out, size_t cap) {
    if (len >= cap || (len && memchr(text, 0, len))) return false;
    if (len) memcpy(out, text, len);
    out[len] = 0;
    return true;
}

static bool to_path(const uint8_t *text, size_t len, char out[PATH_MAX]) {
    if (len && rt_base_name(text, len, out, PATH_MAX)) return true;
    g_error = errno = len ? ENAMETOOLONG : ENOENT;
    return false;
}

uint64_t rt_base_error_text(int32_t code, uint8_t *out, size_t cap) {
    char text[256] = "";
#ifdef __APPLE__
    if (strerror_r(code, text, sizeof text) != 0) return 0;
    return rt_base_give(text, out, cap);
#else
    return rt_base_give(strerror_r(code, text, sizeof text), out, cap);
#endif
}

// ---- Folders ----

#ifndef __APPLE__
// `XDG_DOWNLOAD_DIR="$HOME/Downloads"` in the file with the folders of the user.
static bool named_downloads(const char *home, char out[PATH_MAX]) {
    char path[PATH_MAX], line[PATH_MAX + 64];
    const char *config = getenv("XDG_CONFIG_HOME");
    if (config && *config == '/') snprintf(path, sizeof path, "%s/user-dirs.dirs", config);
    else snprintf(path, sizeof path, "%s/.config/user-dirs.dirs", home);
    FILE *file = fopen(path, "re");
    if (!file) return false;
    bool found = false;
    static const char key[] = "XDG_DOWNLOAD_DIR=\"";
    while (fgets(line, sizeof line, file)) {
        if (strncmp(line, key, sizeof key - 1) != 0) continue;
        char *value = line + sizeof key - 1, *end = strrchr(value, '"');
        if (!end) continue;
        *end = 0;
        static const char below[] = "$HOME/";
        int len = 0;
        if (strncmp(value, below, sizeof below - 1) == 0) len = snprintf(out, PATH_MAX, "%s/%s", home, value + sizeof below - 1);
        else if (*value == '/') len = snprintf(out, PATH_MAX, "%s", value);
        found = len > 0 && len < PATH_MAX;
    }
    fclose(file);
    // Like the home folder itself, a folder that is not there is no answer.
    return found && access(out, F_OK) == 0;
}
#endif

// 0 the home folder, 1 the Downloads folder, 2 the folder for temporary files. A test program has a Downloads folder of its own.
uint64_t rt_base_folder(int32_t which, uint8_t *out, size_t cap) {
    char path[PATH_MAX];
    const char *home = getenv("HOME");
    if (which == 2) {
        const char *named = getenv("TMPDIR");
        size_t len = named ? strlen(named) : 0;
        while (len > 1 && named[len - 1] == '/') len--;
        if (len && *named == '/' && len <= cap) {
            memcpy(out, named, len);
            return len;
        }
        return rt_base_give("/tmp", out, cap);
    }
    if (which == 1 && *rt_store_test_folder()) {
        int len = snprintf(path, sizeof path, "%s/Downloads", rt_store_test_folder());
        return len > 0 && (size_t)len < sizeof path ? rt_base_give(path, out, cap) : 0;
    }
    if (!home || *home != '/') return 0;
    if (which == 0) return rt_base_give(home, out, cap);
#ifdef __APPLE__
    int len = snprintf(path, sizeof path, "%s/Downloads", home);
    return len > 0 && (size_t)len < sizeof path ? rt_base_give(path, out, cap) : 0;
#else
    return named_downloads(home, path) ? rt_base_give(path, out, cap) : 0;
#endif
}

// ---- Processes ----

uint32_t rt_base_process_id(void) { return (uint32_t)getpid(); }

static bool executable(char out[PATH_MAX]) {
#ifdef __APPLE__
    char raw[PATH_MAX];
    uint32_t cap = sizeof raw;
    return _NSGetExecutablePath(raw, &cap) == 0 && realpath(raw, out);
#else
    ssize_t len = readlink("/proc/self/exe", out, PATH_MAX - 1);
    if (len > 0) out[len] = 0;
    return len > 0;
#endif
}

uint64_t rt_base_executable(uint8_t *out, size_t cap) {
    char path[PATH_MAX];
    return keep_error(executable(path)) ? rt_base_give(path, out, cap) : 0;
}

static void pause_ms(uint32_t ms) { nanosleep(&(struct timespec){.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000}, NULL); }

// The other process is no child of this one, so it can only be looked for.
void rt_base_wait_for_exit(uint32_t process_id, uint32_t timeout_ms) {
    if (process_id == 0 || process_id > INT32_MAX) return;
    for (uint32_t waited = 0; waited < timeout_ms; waited += 50) {
        if (kill((pid_t)process_id, 0) != 0 && errno == ESRCH) return;
        pause_ms(50);
    }
}

// Ends at once: what the media and browser libraries do at the end takes seconds and keeps the database locked.
void rt_base_terminate(void) { _exit(0); }

static void *terminate_later(void *delay) {
    pause_ms((uint32_t)(uintptr_t)delay);
    _exit(0);
}

void rt_base_terminate_after(uint32_t ms) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, terminate_later, (void *)(uintptr_t)ms) == 0) pthread_detach(thread);
}

bool rt_base_arm64(void) {
#ifdef __aarch64__
    return true;
#else
    return false;
#endif
}

// Takes a command line apart by the rules `quoted` of updater.blood follows. `out` gets the arguments one after another.
int rt_base_split_command(const char *line, char *out, char **arguments, int cap) {
    int count = 0;
    while (*line) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line) break;
        if (count == cap) return -1;
        arguments[count++] = out;
        bool inside = false;
        while (*line && (inside || (*line != ' ' && *line != '\t'))) {
            size_t slashes = strspn(line, "\\");
            line += slashes;
            if (*line != '"') {
                while (slashes--) *out++ = '\\';
                if (*line && (inside || (*line != ' ' && *line != '\t'))) *out++ = *line++;
                continue;
            }
            for (size_t i = 0; i < slashes / 2; i++) *out++ = '\\';
            if (slashes % 2) *out++ = '"';
            else inside = !inside;
            line++;
        }
        *out++ = 0;
    }
    return count;
}

static void *wait_for_child(void *id) {
    int status;
    while (waitpid((pid_t)(intptr_t)id, &status, 0) < 0 && errno == EINTR) {}
    return NULL;
}

#define MAX_ARGUMENTS 256

// Starts a program and does not wait. `command` is the whole command line; a name and value for the
// environment of the new process may be empty. 0 when it started, else `errno`.
int32_t rt_base_spawn(const uint8_t *command, size_t len, const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len) {
    if (len == 0 || memchr(command, 0, len) || (name_len && memchr(name, 0, name_len)) || (value_len && memchr(value, 0, value_len))) return EINVAL;
    char *line = calloc(1, len + 1), *parts = calloc(1, len + 2), *entry = calloc(1, name_len + value_len + 2);
    char *arguments[MAX_ARGUMENTS + 1] = {0};
    size_t variables = 0;
    while (environ[variables]) variables++;
    char **environment = calloc(variables + 2, sizeof *environment);
    int error = ENOMEM;
    if (line && parts && entry && environment) {
        memcpy(line, command, len);
        size_t at = 0;
        if (name_len) {
            memcpy(entry, name, name_len);
            entry[name_len] = '=';
            if (value_len) memcpy(entry + name_len + 1, value, value_len);
            environment[at++] = entry;
        }
        for (size_t i = 0; i < variables; i++) {
            if (!name_len || strncmp(environ[i], entry, name_len + 1) != 0) environment[at++] = environ[i];
        }
        error = rt_base_split_command(line, parts, arguments, MAX_ARGUMENTS) > 0 ? 0 : EINVAL;
    }
    if (!error) {
        posix_spawnattr_t how;
        sigset_t signals;
        posix_spawnattr_init(&how);
        // This program ignores a broken pipe; the new one should not inherit that. It also lives on without this one.
        sigemptyset(&signals);
        posix_spawnattr_setsigmask(&how, &signals);
        sigaddset(&signals, SIGPIPE);
        posix_spawnattr_setsigdefault(&how, &signals);
        short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSID;
#ifdef __APPLE__
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
        posix_spawnattr_setflags(&how, flags);
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
#ifdef __APPLE__
        posix_spawn_file_actions_addinherit_np(&files, 1);
        posix_spawn_file_actions_addinherit_np(&files, 2);
#endif
        pid_t child = 0;
        error = posix_spawnp(&child, arguments[0], &files, &how, arguments, environment);
        posix_spawn_file_actions_destroy(&files);
        posix_spawnattr_destroy(&how);
        pthread_t thread;
        if (!error && pthread_create(&thread, NULL, wait_for_child, (void *)(intptr_t)child) == 0) pthread_detach(thread);
    }
    free(line);
    free(parts);
    free(entry);
    free(environment);
    return error;
}

// ---- Files of a download ----

// 0 means none, so a handle is the descriptor and one.
static uint64_t handle_of(int fd) { return (uint64_t)fd + 1; }
static int fd_of(uint64_t handle) { return (int)handle - 1; }

// A handle that keeps the regular file at `path` and its identity (volume, index). 0 without one.
uint64_t rt_base_hold_file(const uint8_t *path, size_t len, uint32_t *volume, uint64_t *index) {
    char name[PATH_MAX];
    struct stat info;
    *volume = 0;
    *index = 0;
    if (!to_path(path, len, name)) return 0;
    int fd = open(name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (!keep_error(fd >= 0)) return 0;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return 0;
    }
    *volume = (uint32_t)((uint64_t)info.st_dev ^ (uint64_t)info.st_dev >> 32);
    *index = (uint64_t)info.st_ino;
    return handle_of(fd);
}

void rt_base_close(uint64_t handle) {
    if (handle) close(fd_of(handle));
}

uint64_t rt_base_canonical(const uint8_t *path, size_t len, uint8_t *out, size_t cap) {
    char name[PATH_MAX], real[PATH_MAX];
    return to_path(path, len, name) && keep_error(realpath(name, real) != NULL) ? rt_base_give(real, out, cap) : 0;
}

// Creates a file that must not exist yet. 0 on failure.
uint64_t rt_base_create_new(const uint8_t *path, size_t len, int32_t *error) {
    char name[PATH_MAX];
    int fd = to_path(path, len, name) ? open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666) : -1;
    *error = fd < 0 ? errno : 0;
    return fd < 0 ? 0 : handle_of(fd);
}

// Opens or creates a file that no other process of the app may write. 0 on failure.
uint64_t rt_base_open_exclusive(const uint8_t *path, size_t len, uint64_t *size, int32_t *error) {
    char name[PATH_MAX];
    *size = 0;
    int fd = to_path(path, len, name) ? open(name, O_RDWR | O_CREAT | O_CLOEXEC, 0666) : -1;
    *error = fd < 0 ? errno : 0;
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        *error = errno;
        close(fd);
        return 0;
    }
    off_t end = lseek(fd, 0, SEEK_END);
    if (end > 0) *size = (uint64_t)end;
    return handle_of(fd);
}

bool rt_base_write(uint64_t handle, const uint8_t *bytes, size_t len) {
    while (len) {
        ssize_t done = write(fd_of(handle), bytes, len > 1u << 20 ? 1u << 20 : len);
        if (done < 0 && errno == EINTR) continue;
        if (!keep_error(done > 0)) return false;
        bytes += done;
        len -= (size_t)done;
    }
    return true;
}

// Empties the file and goes back to its start.
bool rt_base_truncate(uint64_t handle) { return keep_error(lseek(fd_of(handle), 0, SEEK_SET) == 0 && ftruncate(fd_of(handle), 0) == 0); }

int32_t rt_base_replace(const uint8_t *from, size_t from_len, const uint8_t *to, size_t to_len) {
    char a[PATH_MAX], b[PATH_MAX];
    return to_path(from, from_len, a) && to_path(to, to_len, b) && rename(a, b) == 0 ? 0 : errno;
}

int32_t rt_base_delete(const uint8_t *path, size_t len) {
    char name[PATH_MAX];
    return to_path(path, len, name) && unlink(name) == 0 ? 0 : errno;
}

// macOS asks before it opens a file with this mark. Linux has none that programs look at.
int32_t rt_base_mark_internet(const uint8_t *path, size_t len, const uint8_t *zone, size_t zone_len) {
    (void)zone, (void)zone_len;
    char name[PATH_MAX];
    if (!to_path(path, len, name)) return errno;
#ifdef __APPLE__
    char mark[64];
    int size = snprintf(mark, sizeof mark, "0081;%08llx;Bloody Teams;", (unsigned long long)time(NULL));
    return setxattr(name, "com.apple.quarantine", mark, (size_t)size, 0, 0) == 0 ? 0 : errno;
#else
    return access(name, F_OK) == 0 ? 0 : errno;
#endif
}

// ---- Hashes ----

bool rt_base_hash(bool sha512, const uint8_t *const parts[3], const size_t lens[3], uint8_t *out, size_t out_len) {
    if (out_len != (sha512 ? 64 : 32)) return false;
#ifdef __APPLE__
    CC_SHA256_CTX small;
    CC_SHA512_CTX large;
    if (sha512) CC_SHA512_Init(&large);
    else CC_SHA256_Init(&small);
    for (int i = 0; i < 3; i++) {
        for (size_t at = 0; at < lens[i];) {
            CC_LONG part = lens[i] - at > 1u << 30 ? 1u << 30 : (CC_LONG)(lens[i] - at);
            if (sha512) CC_SHA512_Update(&large, parts[i] + at, part);
            else CC_SHA256_Update(&small, parts[i] + at, part);
            at += part;
        }
    }
    if (sha512) CC_SHA512_Final(out, &large);
    else CC_SHA256_Final(out, &small);
    return true;
#else
    EVP_MD_CTX *state = EVP_MD_CTX_new();
    bool ok = state && EVP_DigestInit_ex(state, sha512 ? EVP_sha512() : EVP_sha256(), NULL) == 1;
    for (int i = 0; ok && i < 3; i++) ok = lens[i] == 0 || EVP_DigestUpdate(state, parts[i], lens[i]) == 1;
    ok = ok && EVP_DigestFinal_ex(state, out, NULL) == 1;
    EVP_MD_CTX_free(state);
    return ok;
#endif
}

// ---- The timeline of a start ----

static int64_t wall_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int64_t born_ns(void) {
#ifdef __APPLE__
    struct kinfo_proc info;
    size_t size = sizeof info;
    int name[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    if (sysctl(name, 4, &info, &size, NULL, 0) != 0) return wall_ns();
    return (int64_t)info.kp_proc.p_starttime.tv_sec * 1000000000 + (int64_t)info.kp_proc.p_starttime.tv_usec * 1000;
#else
    char text[1024];
    unsigned long long ticks = 0;
    struct timespec up;
    int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    ssize_t len = fd >= 0 ? read(fd, text, sizeof text - 1) : 0;
    if (fd >= 0) close(fd);
    text[len > 0 ? len : 0] = 0;
    char *at = strrchr(text, ')');
    if (!at || sscanf(at + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu", &ticks) != 1) return wall_ns();
    clock_gettime(CLOCK_BOOTTIME, &up);
    int64_t since_boot = (int64_t)up.tv_sec * 1000000000 + up.tv_nsec, started = (int64_t)(ticks * 1000000000ull / (unsigned long long)sysconf(_SC_CLK_TCK));
    return wall_ns() - (since_boot - started);
#endif
}

static int g_trace = -1;
static int64_t g_born;

static void open_trace(void) {
    const char *path = getenv("BLOODY_TEAMS_START_TRACE");
    if (!path || !*path) return;
    g_born = born_ns();
    g_trace = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
}

// Writes how long this program runs already, and `label`, into the file that BLOODY_TEAMS_START_TRACE names. Without the variable it does nothing.
void rt_base_start_mark(const uint8_t *label, uint64_t len) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_trace);
    if (g_trace < 0) return;
    char line[300];
    int64_t spent = (wall_ns() - g_born) / 100000;
    int size = snprintf(line, sizeof line, "%lld.%lld ms %.*s\n", (long long)(spent / 10), (long long)(spent % 10), (int)(len > 200 ? 200 : len), (const char *)label);
    if (size > 0 && write(g_trace, line, (size_t)size) < 0) g_trace = -1;
}
