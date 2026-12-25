// The small services of a call that macOS and Linux share.
#include "platform.h"

// Both kernels wake a sleeping thread within a tenth of a millisecond.
void rt_media_sleep_precise(uint64_t nanoseconds) {
    if (nanoseconds) pf_sleep_ns(nanoseconds);
}

// How long the processor has worked on this thread.
uint64_t rt_media_thread_cpu_ns(void) {
    struct timespec used;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &used) ? 0 : (uint64_t)used.tv_sec * 1000000000 + (uint64_t)used.tv_nsec;
}
