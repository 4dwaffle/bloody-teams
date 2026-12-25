// A clock that jumps to the next time somebody waits for as soon as the process has nothing left to do. So a test about waiting takes only the time of
// its own work, and that work does not count.
#include <stdint.h>
#include <stdbool.h>
#include <windows.h>

#define SLEEPERS 512
// For so long, in milliseconds, the process must have been quiet.
#define QUIET_MS 6
// More of one processor, in cycles for each millisecond, is work. Threads that only look whether they are due stay below it.
#define BUSY_CYCLES_PER_MS 1200000ull

static SRWLOCK g_lock = SRWLOCK_INIT;
static uint64_t g_now;
static uint64_t g_until[SLEEPERS];
static bool g_used[SLEEPERS];
static uint64_t g_cycles, g_looked, g_busy;

static uint64_t real_us(void) {
    static LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    return (uint64_t)(now.QuadPart / (double)frequency.QuadPart * 1e6);
}

// Called with the lock.
static void look(void) {
    uint64_t now = real_us();
    if (now - g_looked < 1000) return;
    ULONG64 cycles = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &cycles);
    if ((cycles - g_cycles) * 1000 / (now - g_looked) > BUSY_CYCLES_PER_MS) g_busy = now;
    g_cycles = cycles;
    g_looked = now;
}

uint64_t rt_bench_clock_now(void) {
    AcquireSRWLockShared(&g_lock);
    uint64_t now = g_now;
    ReleaseSRWLockShared(&g_lock);
    return now;
}

// Begins to wait for `ns`. The number of the sleeper, or -1 when there are too many.
int64_t rt_bench_clock_enter(uint64_t ns) {
    AcquireSRWLockExclusive(&g_lock);
    int64_t found = -1;
    for (int i = 0; i < SLEEPERS && found < 0; i++) {
        if (g_used[i]) continue;
        g_used[i] = true;
        g_until[i] = g_now + ns;
        found = i;
    }
    // Whoever begins to wait just worked.
    g_busy = real_us();
    ReleaseSRWLockExclusive(&g_lock);
    return found;
}

// Whether the sleeper is due; it is forgotten then. The first one in line moves the clock when everything is quiet.
bool rt_bench_clock_due(int64_t sleeper) {
    AcquireSRWLockExclusive(&g_lock);
    look();
    bool first = true;
    for (int i = 0; i < SLEEPERS; i++) if (g_used[i] && g_until[i] < g_until[sleeper]) first = false;
    if (g_until[sleeper] > g_now && first && real_us() - g_busy > QUIET_MS * 1000) g_now = g_until[sleeper];
    bool due = g_until[sleeper] <= g_now;
    if (due) {
        g_used[sleeper] = false;
        g_busy = real_us();
    }
    ReleaseSRWLockExclusive(&g_lock);
    return due;
}

void rt_bench_clock_leave(int64_t sleeper) {
    AcquireSRWLockExclusive(&g_lock);
    g_used[sleeper] = false;
    ReleaseSRWLockExclusive(&g_lock);
}
