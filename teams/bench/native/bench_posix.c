// The clock that jumps and the memory of the process for macOS and Linux; `clock_win.c` says how the clock works.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#define SLEEPERS 512
// For so long, in milliseconds, the process must have been quiet.
#define QUIET_MS 6
// More of one processor, in percent, is work. Threads that only look whether they are due stay below it.
#define BUSY_PERCENT 40

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_now;
static uint64_t g_until[SLEEPERS];
static bool g_used[SLEEPERS];
static uint64_t g_worked, g_looked, g_busy;

static uint64_t us_of(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

// Called with the lock.
static void look(void) {
    uint64_t now = us_of(CLOCK_MONOTONIC);
    if (now - g_looked < 1000) return;
    uint64_t worked = us_of(CLOCK_PROCESS_CPUTIME_ID);
    if ((worked - g_worked) * 100 / (now - g_looked) > BUSY_PERCENT) g_busy = now;
    g_worked = worked;
    g_looked = now;
}

uint64_t rt_bench_clock_now(void) {
    pthread_mutex_lock(&g_lock);
    uint64_t now = g_now;
    pthread_mutex_unlock(&g_lock);
    return now;
}

// Begins to wait for `ns`. The number of the sleeper, or -1 when there are too many.
int64_t rt_bench_clock_enter(uint64_t ns) {
    pthread_mutex_lock(&g_lock);
    int64_t found = -1;
    for (int i = 0; i < SLEEPERS && found < 0; i++) {
        if (g_used[i]) continue;
        g_used[i] = true;
        g_until[i] = g_now + ns;
        found = i;
    }
    // Whoever begins to wait just worked.
    g_busy = us_of(CLOCK_MONOTONIC);
    pthread_mutex_unlock(&g_lock);
    return found;
}

// Whether the sleeper is due; it is forgotten then. The first one in line moves the clock when everything is quiet.
bool rt_bench_clock_due(int64_t sleeper) {
    pthread_mutex_lock(&g_lock);
    look();
    bool first = true;
    for (int i = 0; i < SLEEPERS; i++) if (g_used[i] && g_until[i] < g_until[sleeper]) first = false;
    if (g_until[sleeper] > g_now && first && us_of(CLOCK_MONOTONIC) - g_busy > QUIET_MS * 1000) g_now = g_until[sleeper];
    bool due = g_until[sleeper] <= g_now;
    if (due) {
        g_used[sleeper] = false;
        g_busy = us_of(CLOCK_MONOTONIC);
    }
    pthread_mutex_unlock(&g_lock);
    return due;
}

void rt_bench_clock_leave(int64_t sleeper) {
    pthread_mutex_lock(&g_lock);
    g_used[sleeper] = false;
    pthread_mutex_unlock(&g_lock);
}

// How much memory this process holds for itself, in bytes.
uint64_t rt_bench_memory(void) {
#ifdef __APPLE__
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS ? info.phys_footprint : 0;
#else
    unsigned long long total = 0, resident = 0, shared = 0;
    FILE *file = fopen("/proc/self/statm", "re");
    if (!file) return 0;
    int got = fscanf(file, "%llu %llu %llu", &total, &resident, &shared);
    fclose(file);
    return got == 3 ? (resident - shared) * (uint64_t)sysconf(_SC_PAGESIZE) : 0;
#endif
}
