// What is left of a crash, a hang and a trap on macOS and Linux. A "dump" is a text here: the signal, the address and the return
// addresses of the thread. The system keeps its own report with more.
#include <dirent.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#else
#include <link.h>
#endif

#include "../system.h"
#include "posix.h"

#define HANG_MS 10000
#define WATCH_MS 1000
#define MAX_DUMPS 5

static char g_dump_folder[PATH_MAX], g_crash_log[PATH_MAX], g_build[64];
static atomic_llong g_heartbeat;
static atomic_int g_writing;

// Where the program lies in memory: the addresses of a trap mean something only with it.
#ifdef __APPLE__
static const void *program_place(void) { return _dyld_get_image_header(0); }
#else
static int first_object(struct dl_phdr_info *info, size_t size, void *out) {
    (void)size;
    *(uintptr_t *)out = (uintptr_t)info->dlpi_addr;
    return 1;
}
static const void *program_place(void) {
    uintptr_t place = 0;
    dl_iterate_phdr(first_object, &place);
    return (const void *)place;
}
#endif

static int64_t now_ms(void) {
    struct timespec t;
#ifdef __APPLE__
    clock_gettime(CLOCK_MONOTONIC, &t);
#else
    clock_gettime(CLOCK_BOOTTIME, &t);
#endif
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool put(int fd, const char *text, size_t len) {
    while (len) {
        ssize_t n = write(fd, text, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        text += n;
        len -= (size_t)n;
    }
    return true;
}

// The date from seconds since 1970, without the calls a signal handler may not make.
typedef struct {
    int year, month, day, hour, minute, second;
} Date;

static Date date_of(int64_t seconds) {
    int64_t days = seconds / 86400, rest = seconds % 86400;
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int month = (int)(mp < 10 ? mp + 3 : mp - 9);
    return (Date){(int)(yoe + era * 400 + (month <= 2)), month, (int)(doy - (153 * mp + 2) / 5 + 1), (int)(rest / 3600), (int)(rest / 60 % 60), (int)(rest % 60)};
}

static void append_crash_log(const char *detail) {
    int fd = open(g_crash_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    Date d = date_of(now.tv_sec);
    char line[512];
    int len = snprintf(line, sizeof line, "=== %04d-%02d-%02dT%02d:%02d:%02d.%03ld+00:00 build %s %s\n", d.year, d.month, d.day, d.hour, d.minute, d.second,
                       now.tv_nsec / 1000000, g_build, detail);
    if (len > 0) put(fd, line, len < (int)sizeof line ? (size_t)len : sizeof line - 1);
    close(fd);
}

// Deletes the oldest dumps so that at most MAX_DUMPS are left after the next one.
static void prune_dumps(const char *folder) {
    for (;;) {
        DIR *list = opendir(folder);
        if (!list) return;
        char oldest[NAME_MAX + 1] = "";
        struct timespec oldest_time = {0};
        int count = 0;
        for (struct dirent *entry; (entry = readdir(list));) {
            size_t len = strlen(entry->d_name);
            struct stat info;
            if (len < 5 || strcmp(entry->d_name + len - 4, ".dmp") != 0 || fstatat(dirfd(list), entry->d_name, &info, 0) != 0) continue;
#ifdef __APPLE__
            struct timespec at = info.st_mtimespec;
#else
            struct timespec at = info.st_mtim;
#endif
            count++;
            int64_t order = at.tv_sec != oldest_time.tv_sec ? at.tv_sec - oldest_time.tv_sec : at.tv_nsec - oldest_time.tv_nsec;
            if (!*oldest || order < 0 || (order == 0 && strcmp(entry->d_name, oldest) < 0)) {
                oldest_time = at;
                snprintf(oldest, sizeof oldest, "%s", entry->d_name);
            }
        }
        bool gone = count >= MAX_DUMPS && unlinkat(dirfd(list), oldest, 0) == 0;
        closedir(list);
        if (!gone) return;
    }
}

// The rule for the tests: makes room in `folder` as before a dump.
void rt_base_dumps_prune(const uint8_t *folder, size_t len) {
    char path[PATH_MAX];
    if (rt_base_name(folder, len, path, sizeof path)) prune_dumps(path);
}

static const int SIGNALS[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
static struct sigaction g_before[sizeof SIGNALS / sizeof *SIGNALS];

static void on_crash(int number, siginfo_t *info, void *context) {
    (void)context;
    // Whatever handled it before gets the signal again when this returns.
    for (size_t i = 0; i < sizeof SIGNALS / sizeof *SIGNALS; i++) sigaction(SIGNALS[i], &g_before[i], NULL);
    if (!atomic_exchange(&g_writing, 1)) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        Date d = date_of(now.tv_sec);
        const char *kind = number == SIGABRT ? "abort" : "crash";
        char name[64], path[PATH_MAX + 80], text[256];
        snprintf(name, sizeof name, "%s-%04d%02d%02dT%02d%02d%02dZ.dmp", kind, d.year, d.month, d.day, d.hour, d.minute, d.second);
        snprintf(path, sizeof path, "%s/%s", g_dump_folder, name);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) {
            int len = snprintf(text, sizeof text, "build %s\nsignal %d code %d address %p\nprogram at %p\n", g_build, number, info->si_code, info->si_addr, program_place());
            if (len > 0) put(fd, text, (size_t)len);
            void *frames[96];
            backtrace_symbols_fd(frames, backtrace(frames, 96), fd);
            close(fd);
            snprintf(text, sizeof text, number == SIGABRT ? "abort dump %s" : "native crash signal %d dump %s", number == SIGABRT ? (const void *)name : (const void *)(intptr_t)number, name);
            append_crash_log(text);
        }
    }
    raise(number);
}

static void *watch_for_hangs(void *unused) {
    (void)unused;
    bool reported = false;
    for (;;) {
        int64_t slept = now_ms();
        nanosleep(&(struct timespec){.tv_sec = WATCH_MS / 1000}, NULL);
        int64_t now = now_ms();
        // The machine slept: the old heartbeat says nothing about the app.
        if (now - slept >= HANG_MS) reported = true;
        int64_t beat = atomic_load(&g_heartbeat), age = beat ? now - beat : -1;
        if (!rt_base_stall_observe(HANG_MS, age, &reported)) continue;
        char detail[64];
        snprintf(detail, sizeof detail, "hang %llds", (long long)(age / 1000));
        append_crash_log(detail);
    }
    return NULL;
}

// Only the first call counts.
bool rt_base_dumps_install(const uint8_t *folder, size_t len, const uint8_t *log, size_t log_len, const uint8_t *build, size_t build_len) {
    static atomic_int installed;
    if (len >= sizeof g_dump_folder || log_len >= sizeof g_crash_log || atomic_exchange(&installed, 1)) return false;
    rt_base_name(folder, len, g_dump_folder, sizeof g_dump_folder);
    rt_base_name(log, log_len, g_crash_log, sizeof g_crash_log);
    rt_base_name(build, build_len >= sizeof g_build ? sizeof g_build - 1 : build_len, g_build, sizeof g_build);
    prune_dumps(g_dump_folder);
    // The first call loads a library, which a signal handler must not do.
    void *frame[1];
    backtrace(frame, 1);
    struct sigaction action = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof SIGNALS / sizeof *SIGNALS; i++) sigaction(SIGNALS[i], &action, &g_before[i]);
    pthread_t thread;
    if (pthread_create(&thread, NULL, watch_for_hangs, NULL) == 0) pthread_detach(thread);
    return true;
}

void rt_base_heartbeat(void) { atomic_store(&g_heartbeat, now_ms()); }

// ---- The text of a trap ----
//
// A trap of Blood writes one line and the return addresses to standard error and ends the process. A program with a window
// has no standard error anybody reads, so it gets a file, and the next start moves what is in it to the crash log.

#define TRAP_MARK "blood trap: "
#define TRAP_CAP 16384

// Takes the text of the last run out of `path`, adds it to `log` and gives the empty file, or 0 when another
// process of the app has it. Close it with rt_base_trap_file_close.
int64_t rt_base_trap_file_open(const uint8_t *path, size_t len, const uint8_t *log, size_t log_len, const uint8_t *build, size_t build_len) {
    char name[PATH_MAX], log_name[PATH_MAX];
    if (!rt_base_name(path, len, name, sizeof name) || !rt_base_name(log, log_len, log_name, sizeof log_name)) return 0;
    int fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return 0;
    }
    static char text[TRAP_CAP + 1];
    struct stat info = {0};
    fstat(fd, &info);
    ssize_t got = pread(fd, text, TRAP_CAP, 0);
    text[got > 0 ? got : 0] = 0;
    char *trap = strstr(text, TRAP_MARK), *end = strchr(text, '\n');
    int out = trap && end ? open(log_name, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644) : -1;
    if (out >= 0) {
        char head[64];
        Date d = date_of(info.st_mtime);
        int size = snprintf(head, sizeof head, "=== %04d-%02d-%02dT%02d:%02d:%02d.000+00:00 ", d.year, d.month, d.day, d.hour, d.minute, d.second);
        put(out, head, (size_t)size);
        put(out, text, (size_t)(end + 1 - text));
        put(out, trap, (size_t)(text + got - trap));
        close(out);
    }
    if (ftruncate(fd, 0) == 0) lseek(fd, 0, SEEK_SET);
    int size = snprintf(text, TRAP_CAP, "build %.*s program at %p\n", (int)(build_len > 64 ? 64 : build_len), (const char *)build, program_place());
    put(fd, text, (size_t)size);
    return (int64_t)fd + 1;
}

void rt_base_trap_file_close(int64_t file) {
    if (file) close((int)file - 1);
}

// True for a program that the Finder or a desktop started: its standard error leads nowhere.
bool rt_base_lacks_stderr(void) {
    struct stat now, nothing;
    if (fstat(STDERR_FILENO, &now) != 0) return true;
    return stat("/dev/null", &nothing) == 0 && S_ISCHR(now.st_mode) && now.st_rdev == nothing.st_rdev;
}

// Traps write to `file` from now on.
void rt_base_trap_file_use(int64_t file) { dup2((int)file - 1, STDERR_FILENO); }
