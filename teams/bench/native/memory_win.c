// How much memory this process holds for itself, in bytes.
#include <stdint.h>
#include <windows.h>
#include <psapi.h>

uint64_t rt_bench_memory(void) {
    PROCESS_MEMORY_COUNTERS_EX counters = {.cb = sizeof counters};
    return K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&counters, sizeof counters) ? counters.PrivateUsage : 0;
}
