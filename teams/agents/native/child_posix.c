// A child process whose pipes one thread can wait on together, for macOS and Linux: the same calls as `child.c`.
// `command_line` holds the arguments, each ended by a NUL, because these systems keep them apart. Errors are those of `errno`.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHUNK 65536

extern char **environ;

typedef struct {
    pid_t id;
    int in, out, err;
    int ended;  // reads the end of the file once the child ended
    int tell_end;
    atomic_int code;  // -1 while it runs
    atomic_int refs;
    uint8_t *input;
    size_t input_length, input_at;
} Child;

static void close_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

static void unref(Child *child) {
    if (atomic_fetch_sub(&child->refs, 1) != 1) return;
    close_fd(&child->in);
    close_fd(&child->out);
    close_fd(&child->err);
    close_fd(&child->ended);
    close_fd(&child->tell_end);
    free(child->input);
    free(child);
}

static void *wait_for_end(void *with) {
    Child *child = with;
    int status = 0;
    while (waitpid(child->id, &status, 0) < 0 && errno == EINTR) {}
    atomic_store(&child->code, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    close_fd(&child->tell_end);
    unref(child);
    return NULL;
}

static char *copy(const uint8_t *text, size_t length) {
    char *out = calloc(1, length + 2);
    if (out && length) memcpy(out, text, length);
    return out;
}

// The texts in `block`, each ended by a NUL, as a list that ends with NULL and has room for `more` in front.
static char **list_of(char *block, size_t length, size_t more) {
    size_t count = 0;
    for (size_t i = 0; i < length; i++) count += block[i] == 0;
    char **list = calloc(count + more + 1, sizeof *list);
    if (!list) return NULL;
    size_t at = 0;
    for (size_t i = 0; i < length; i += strlen(block + i) + 1) list[more + at++] = block + i;
    return list;
}

// The parent's environment with `changes` ("NAME=value" entries) on top.
static char **environment_with(char **changes) {
    size_t total = 0, changed = 0, at = 0;
    while (environ[total]) total++;
    while (changes[changed]) changed++;
    char **out = calloc(total + changed + 1, sizeof *out);
    if (!out) return NULL;
    for (size_t i = 0; i < total; i++) {
        const char *equals = strchr(environ[i], '=');
        size_t name = equals ? (size_t)(equals - environ[i]) + 1 : 0;
        bool replaced = false;
        for (size_t k = 0; k < changed; k++) replaced |= name && strncmp(changes[k], environ[i], name) == 0;
        if (!replaced) out[at++] = environ[i];
    }
    for (size_t k = 0; k < changed; k++) out[at++] = changes[k];
    return out;
}

// Starts it with these three descriptors, or with nothing where one is below 0. An error number, 0 when it runs.
static int start(const uint8_t *program, size_t program_length, const uint8_t *arguments, size_t arguments_length, const uint8_t *cwd, size_t cwd_length,
                 const uint8_t *changes, size_t changes_length, const int ends[3], pid_t *id) {
    char *file = copy(program, program_length), *folder = copy(cwd, cwd_length);
    char *argument_block = copy(arguments, arguments_length), *change_block = copy(changes, changes_length);
    char **list = argument_block ? list_of(argument_block, arguments_length, 0) : NULL;
    char **change_list = change_block ? list_of(change_block, changes_length, 0) : NULL;
    char **environment = change_list ? environment_with(change_list) : NULL;
    int error = file && folder && list && environment ? 0 : ENOMEM;
    if (!error && (!program_length || !list[0])) error = EINVAL;
    if (!error) {
        posix_spawnattr_t how;
        posix_spawn_file_actions_t files;
        sigset_t signals;
        posix_spawnattr_init(&how);
        posix_spawn_file_actions_init(&files);
        sigemptyset(&signals);
        posix_spawnattr_setsigmask(&how, &signals);
        sigaddset(&signals, SIGPIPE);
        posix_spawnattr_setsigdefault(&how, &signals);
        // A session of its own, so that a stop reaches what it started too.
        short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSID;
#ifdef __APPLE__
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
        posix_spawnattr_setflags(&how, flags);
        for (int i = 0; i < 3; i++) {
            if (ends[i] >= 0) posix_spawn_file_actions_adddup2(&files, ends[i], i);
            else posix_spawn_file_actions_addopen(&files, i, "/dev/null", i ? O_WRONLY : O_RDONLY, 0);
        }
        if (cwd_length) error = posix_spawn_file_actions_addchdir_np(&files, folder);
        if (!error) error = posix_spawnp(id, file, &files, &how, list, environment);
        posix_spawn_file_actions_destroy(&files);
        posix_spawnattr_destroy(&how);
    }
    free(file);
    free(folder);
    free(argument_block);
    free(change_block);
    free(list);
    free(change_list);
    free(environment);
    return error;
}

// Both ends are closed on exec, and neither is one of the standard descriptors the child gets.
static int open_pipe(int *mine, int *theirs, bool child_reads) {
    int ends[2];
    if (pipe(ends) != 0) return errno;
    for (int i = 0; i < 2; i++) {
        int high = fcntl(ends[i], F_DUPFD_CLOEXEC, 3);
        close(ends[i]);
        ends[i] = high;
    }
    *mine = ends[child_reads ? 1 : 0];
    *theirs = ends[child_reads ? 0 : 1];
    if (*mine < 0 || *theirs < 0) return EMFILE;
    fcntl(*mine, F_SETFL, fcntl(*mine, F_GETFL) | O_NONBLOCK);
    return 0;
}

// Writing to a child that ended is an error, not the end of this program.
static void ignore_broken_pipes(void) {
    struct sigaction now;
    if (sigaction(SIGPIPE, NULL, &now) == 0 && now.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
}

// Starts `program`. `piped` has bit 0 for stdin, 1 for stdout and 2 for stderr; the others lead nowhere.
// Gives the child, or minus the error.
int64_t rt_agents_spawn(const uint8_t *program, size_t program_length, const uint8_t *command_line, size_t command_line_length, const uint8_t *cwd,
                        size_t cwd_length, const uint8_t *changes, size_t changes_length, uint32_t piped) {
    ignore_broken_pipes();
    Child *child = calloc(1, sizeof *child);
    if (!child) return -ENOMEM;
    atomic_init(&child->code, -1);
    atomic_init(&child->refs, 1);
    child->in = child->out = child->err = child->ended = child->tell_end = -1;
    int ends[3] = {-1, -1, -1}, nothing = -1;
    int *mine[3] = {&child->in, &child->out, &child->err};
    int error = open_pipe(&child->ended, &child->tell_end, false);
    for (int i = 0; i < 3 && !error; i++)
        if (piped >> i & 1) error = open_pipe(mine[i], &ends[i], i == 0);
    (void)nothing;
    if (!error) error = start(program, program_length, command_line, command_line_length, cwd, cwd_length, changes, changes_length, ends, &child->id);
    for (int i = 0; i < 3; i++) close_fd(&ends[i]);
    if (!error) {
        pthread_t thread;
        atomic_fetch_add(&child->refs, 1);
        if (pthread_create(&thread, NULL, wait_for_end, child) == 0) {
            pthread_detach(thread);
            return (int64_t)(intptr_t)child;
        }
        atomic_fetch_sub(&child->refs, 1);
        kill(-child->id, SIGKILL);
        waitpid(child->id, NULL, 0);
        error = EAGAIN;
    }
    unref(child);
    return -(int64_t)error;
}

static void *forget(void *id) {
    while (waitpid((pid_t)(intptr_t)id, NULL, 0) < 0 && errno == EINTR) {}
    return NULL;
}

// Starts a program that lives on by itself, such as a terminal. 0, or the error.
uint32_t rt_agents_start_detached(const uint8_t *program, size_t program_length, const uint8_t *command_line, size_t command_line_length, const uint8_t *cwd,
                                  size_t cwd_length, const uint8_t *changes, size_t changes_length) {
    pid_t id = 0;
    int error = start(program, program_length, command_line, command_line_length, cwd, cwd_length, changes, changes_length, (int[3]){-1, -1, -1}, &id);
    pthread_t thread;
    if (!error && pthread_create(&thread, NULL, forget, (void *)(intptr_t)id) == 0) pthread_detach(thread);
    return (uint32_t)error;
}

uint32_t rt_agents_pid(uint64_t handle) { return (uint32_t)((Child *)(uintptr_t)handle)->id; }

static void push_input(Child *child) {
    while (child->in >= 0 && child->input_at < child->input_length) {
        ssize_t n = write(child->in, child->input + child->input_at, child->input_length - child->input_at);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n < 0) break;
        child->input_at += (size_t)n;
    }
    close_fd(&child->in);
}

// Sends `bytes` to stdin, the rest of them while the caller waits or reads, and closes it when they are written.
void rt_agents_write_stdin(uint64_t handle, const uint8_t *bytes, size_t length) {
    Child *child = (Child *)(uintptr_t)handle;
    if (child->in < 0 || child->input) return;
    child->input = length ? malloc(length) : NULL;
    if (child->input) {
        memcpy(child->input, bytes, length);
        child->input_length = length;
    }
    push_input(child);
}

// Copies what stream 1 (stdout) or 2 (stderr) has ready: the count, 0 when nothing came yet, -1 at its end.
int64_t rt_agents_read(uint64_t handle, uint32_t which, uint8_t *out, size_t capacity) {
    Child *child = (Child *)(uintptr_t)handle;
    int *fd = which == 1 ? &child->out : &child->err;
    if (child->input && child->in >= 0) push_input(child);
    while (*fd >= 0) {
        ssize_t n = read(*fd, out, capacity < CHUNK ? capacity : CHUNK);
        if (n > 0) return n;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            // What the child left running may keep the pipe open: a child that ended has nothing more to say.
            return 0;
        }
        close_fd(fd);
    }
    return -1;
}

// Waits until a pipe has something, the child ends, or `milliseconds` pass.
void rt_agents_wait(uint64_t handle, uint32_t milliseconds) {
    Child *child = (Child *)(uintptr_t)handle;
    struct pollfd waits[4];
    nfds_t count = 0;
    if (child->input && child->in >= 0) waits[count++] = (struct pollfd){.fd = child->in, .events = POLLOUT};
    if (child->out >= 0) waits[count++] = (struct pollfd){.fd = child->out, .events = POLLIN};
    if (child->err >= 0) waits[count++] = (struct pollfd){.fd = child->err, .events = POLLIN};
    // The end stays readable, so it is only waited for when nothing else is left.
    if (!count || atomic_load(&child->code) < 0) waits[count++] = (struct pollfd){.fd = child->ended, .events = POLLIN};
    poll(waits, count, milliseconds > INT_MAX ? INT_MAX : (int)milliseconds);
    if (child->input && child->in >= 0) push_input(child);
}

// The exit code, 128 and the signal when one ended it, or -1 while the child runs.
int64_t rt_agents_exit_code(uint64_t handle) { return atomic_load(&((Child *)(uintptr_t)handle)->code); }

void rt_agents_kill(uint64_t handle) {
    Child *child = (Child *)(uintptr_t)handle;
    if (atomic_load(&child->code) >= 0) return;
    kill(-child->id, SIGKILL);
    poll(&(struct pollfd){.fd = child->ended, .events = POLLIN}, 1, 5000);
}

// Ends the child if it still runs, and frees everything.
void rt_agents_close(uint64_t handle) {
    Child *child = (Child *)(uintptr_t)handle;
    if (atomic_load(&child->code) < 0) kill(-child->id, SIGKILL);
    unref(child);
}

// The system's text for an error, as UTF-8 in `out`; gives its length.
uint64_t rt_agents_error_text(uint32_t code, uint8_t *out, size_t capacity) {
    char text[256] = "";
#ifdef __APPLE__
    strerror_r((int)code, text, sizeof text);
    const char *found = text;
#else
    const char *found = strerror_r((int)code, text, sizeof text);
#endif
    size_t length = strlen(found);
    if (length > capacity) return 0;
    memcpy(out, found, length);
    return length;
}
