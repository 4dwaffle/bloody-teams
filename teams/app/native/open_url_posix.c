// Opens a link in the program the system has for it, on macOS and Linux. Only `open_url` in system.blood calls this, after it
// checked the link.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

extern char **environ;

static void *forget(void *id) {
    while (waitpid((pid_t)(intptr_t)id, NULL, 0) < 0 && errno == EINTR) {}
    return NULL;
}

// 1 when a program took it. The text goes as one argument, never through a shell.
uint64_t rt_app_open_url(const uint8_t *url, uint64_t len) {
    char text[8192];
    if (len == 0 || len > 8000 || memchr(url, 0, len) || *url == '-') return 0;
    memcpy(text, url, len);
    text[len] = 0;
#ifdef __APPLE__
    char *arguments[] = {"/usr/bin/open", text, NULL};
#else
    char *arguments[] = {"xdg-open", text, NULL};
#endif
    posix_spawnattr_t how;
    posix_spawn_file_actions_t files;
    sigset_t signals;
    posix_spawnattr_init(&how);
    posix_spawn_file_actions_init(&files);
    sigemptyset(&signals);
    posix_spawnattr_setsigmask(&how, &signals);
    sigaddset(&signals, SIGPIPE);
    posix_spawnattr_setsigdefault(&how, &signals);
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSID;
#ifdef __APPLE__
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&how, flags);
    for (int i = 0; i < 3; i++) posix_spawn_file_actions_addopen(&files, i, "/dev/null", i ? O_WRONLY : O_RDONLY, 0);
    pid_t child = 0;
    int error = posix_spawnp(&child, arguments[0], &files, &how, arguments, environ);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&how);
    if (error) return 0;
    pthread_t thread;
    if (pthread_create(&thread, NULL, forget, (void *)(intptr_t)child) == 0) pthread_detach(thread);
    return 1;
}

// The same for a file or folder of this computer. Only `open_with_system` in system.blood calls this, after it checked the path.
uint64_t rt_app_open_path(const uint8_t *path, uint64_t len) { return rt_app_open_url(path, len); }

// Shows why the program does not start, but only when nobody reads its error output.
void rt_app_show_problem(const uint8_t *title, uint64_t title_len, const uint8_t *text, uint64_t len) {
    struct stat errors, nothing;
    if (fstat(STDERR_FILENO, &errors) == 0 && stat("/dev/null", &nothing) == 0 && errors.st_rdev != nothing.st_rdev) return;
#ifdef __APPLE__
    CFStringRef head = CFStringCreateWithBytes(NULL, title, (CFIndex)title_len, kCFStringEncodingUTF8, false);
    CFStringRef body = CFStringCreateWithBytes(NULL, text, (CFIndex)len, kCFStringEncodingUTF8, false);
    CFOptionFlags answer;
    if (head && body) CFUserNotificationDisplayAlert(0, kCFUserNotificationStopAlertLevel, NULL, NULL, NULL, head, body, NULL, NULL, NULL, &answer);
    if (head) CFRelease(head);
    if (body) CFRelease(body);
#else
    char summary[256], body[2048];
    snprintf(summary, sizeof summary, "%.*s", (int)(title_len > 200 ? 200 : title_len), (const char *)title);
    snprintf(body, sizeof body, "%.*s", (int)(len > 2000 ? 2000 : len), (const char *)text);
    char *arguments[] = {"notify-send", "--urgency=critical", "--app-name=Bloody Teams", "--", summary, body, NULL};
    pid_t child = 0;
    if (posix_spawnp(&child, arguments[0], NULL, NULL, arguments, environ) == 0) forget((void *)(intptr_t)child);
#endif
}

// Takes a variable out of the environment that programs started from here inherit.
void rt_app_forget_variable(const uint8_t *name, uint64_t len) {
    char text[256];
    if (len == 0 || len >= sizeof text || memchr(name, 0, len)) return;
    memcpy(text, name, len);
    text[len] = 0;
    unsetenv(text);
}

// The time this thread has worked, in nanoseconds: without the time it waited or other programs had the processor. For measuring only.
uint64_t rt_app_thread_work_ns(void) {
    struct timespec t;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0 ? (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec : 0;
}
