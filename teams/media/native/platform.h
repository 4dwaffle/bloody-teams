// What the shims need of the operating system: locks, events, threads and time. Everything is static, so the
// files that share it add no symbols to the program.
#pragma once

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#endif

#define PF_FOREVER 0xffffffffu
#define PF_UNUSED __attribute__((unused)) static inline

#define pf_get(at) __atomic_load_n((at), __ATOMIC_SEQ_CST)
#define pf_set(at, value) __atomic_store_n((at), (value), __ATOMIC_SEQ_CST)
#define pf_up(at) __atomic_add_fetch((at), 1, __ATOMIC_SEQ_CST)
#define pf_down(at) __atomic_sub_fetch((at), 1, __ATOMIC_SEQ_CST)

typedef void (*pf_thread_fn)(void *argument);
typedef struct {
    pf_thread_fn run;
    void *argument;
} pf_start;

#ifdef _WIN32

typedef SRWLOCK pf_lock;
typedef CONDITION_VARIABLE pf_cond;
#define PF_LOCK_INIT SRWLOCK_INIT

PF_UNUSED void pf_lock_init(pf_lock *l) { InitializeSRWLock(l); }
PF_UNUSED void pf_lock_free(pf_lock *l) { (void)l; }
PF_UNUSED void pf_enter(pf_lock *l) { AcquireSRWLockExclusive(l); }
PF_UNUSED int pf_try_enter(pf_lock *l) { return TryAcquireSRWLockExclusive(l); }
PF_UNUSED void pf_leave(pf_lock *l) { ReleaseSRWLockExclusive(l); }
PF_UNUSED void pf_cond_init(pf_cond *c) { InitializeConditionVariable(c); }
PF_UNUSED void pf_cond_free(pf_cond *c) { (void)c; }
PF_UNUSED void pf_wake(pf_cond *c) { WakeAllConditionVariable(c); }
// Can also end early.
PF_UNUSED void pf_cond_wait(pf_cond *c, pf_lock *l, uint32_t ms) { SleepConditionVariableSRW(c, l, ms, 0); }

PF_UNUSED void pf_sleep_ms(uint32_t ms) { Sleep(ms); }
PF_UNUSED uint64_t pf_now_ns(void) {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return (uint64_t)(now.QuadPart / frequency.QuadPart * 1000000000 + now.QuadPart % frequency.QuadPart * 1000000000 / frequency.QuadPart);
}

static unsigned __stdcall pf_thread_main(void *argument) {
    pf_start start = *(pf_start *)argument;
    free(argument);
    start.run(start.argument);
    return 0;
}
// A thread nobody joins. 0 when it could not be started.
PF_UNUSED int pf_thread(pf_thread_fn run, void *argument) {
    pf_start *start = malloc(sizeof *start);
    if (!start) return 0;
    *start = (pf_start){run, argument};
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, pf_thread_main, start, 0, NULL);
    if (!thread) {
        free(start);
        return 0;
    }
    CloseHandle(thread);
    return 1;
}

PF_UNUSED void pf_widen(const char *text, WCHAR *out, int room) {
    int n = text[0] ? MultiByteToWideChar(CP_UTF8, 0, text, -1, out, room) : 0;
    if (n <= 0) out[0] = 0;
}
// The length without the zero at the end; 0 when it does not fit.
PF_UNUSED int pf_narrow(const WCHAR *wide, char *out, int room) {
    int n = wide ? WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, room, NULL, NULL) : 0;
    if (n <= 0) {
        if (room > 0) out[0] = 0;
        return 0;
    }
    return n - 1;
}

#else

typedef pthread_mutex_t pf_lock;
typedef pthread_cond_t pf_cond;
#define PF_LOCK_INIT PTHREAD_MUTEX_INITIALIZER

PF_UNUSED void pf_lock_init(pf_lock *l) { pthread_mutex_init(l, NULL); }
PF_UNUSED void pf_lock_free(pf_lock *l) { pthread_mutex_destroy(l); }
PF_UNUSED void pf_enter(pf_lock *l) { pthread_mutex_lock(l); }
PF_UNUSED int pf_try_enter(pf_lock *l) { return pthread_mutex_trylock(l) == 0; }
PF_UNUSED void pf_leave(pf_lock *l) { pthread_mutex_unlock(l); }
PF_UNUSED void pf_cond_init(pf_cond *c) {
#ifdef __APPLE__
    pthread_cond_init(c, NULL);
#else
    pthread_condattr_t steady;
    pthread_condattr_init(&steady);
    pthread_condattr_setclock(&steady, CLOCK_MONOTONIC);
    pthread_cond_init(c, &steady);
    pthread_condattr_destroy(&steady);
#endif
}
PF_UNUSED void pf_cond_free(pf_cond *c) { pthread_cond_destroy(c); }
PF_UNUSED void pf_wake(pf_cond *c) { pthread_cond_broadcast(c); }
// Can also end early.
PF_UNUSED void pf_cond_wait(pf_cond *c, pf_lock *l, uint32_t ms) {
    if (ms == PF_FOREVER) {
        pthread_cond_wait(c, l);
        return;
    }
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
#ifdef __APPLE__
    pthread_cond_timedwait_relative_np(c, l, &t);
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    t.tv_sec += now.tv_sec;
    t.tv_nsec += now.tv_nsec;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(c, l, &t);
#endif
}

PF_UNUSED void pf_sleep_ns(uint64_t ns) {
    struct timespec left = {(time_t)(ns / 1000000000), (long)(ns % 1000000000)};
    while (nanosleep(&left, &left) && errno == EINTR) {}
}
PF_UNUSED void pf_sleep_ms(uint32_t ms) { pf_sleep_ns((uint64_t)ms * 1000000); }
PF_UNUSED uint64_t pf_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

PF_UNUSED void *pf_thread_main(void *argument) {
    pf_start start = *(pf_start *)argument;
    free(argument);
    start.run(start.argument);
    return NULL;
}
// A thread nobody joins. 0 when it could not be started.
PF_UNUSED int pf_thread(pf_thread_fn run, void *argument) {
    pf_start *start = malloc(sizeof *start);
    if (!start) return 0;
    *start = (pf_start){run, argument};
    pthread_t thread;
    if (pthread_create(&thread, NULL, pf_thread_main, start)) {
        free(start);
        return 0;
    }
    pthread_detach(thread);
    return 1;
}

#endif

// An event that stays set.
typedef struct {
    pf_lock lock;
    pf_cond changed;
    int is_set;
} pf_event;

PF_UNUSED void pf_event_init(pf_event *e) {
    pf_lock_init(&e->lock);
    pf_cond_init(&e->changed);
    e->is_set = 0;
}
PF_UNUSED void pf_event_free(pf_event *e) {
    pf_cond_free(&e->changed);
    pf_lock_free(&e->lock);
}
PF_UNUSED void pf_event_set(pf_event *e) {
    pf_enter(&e->lock);
    e->is_set = 1;
    pf_wake(&e->changed);
    pf_leave(&e->lock);
}
// Whether it is set, after at most `ms`.
PF_UNUSED int pf_event_wait(pf_event *e, uint32_t ms) {
    const uint64_t until = pf_now_ns() + (uint64_t)ms * 1000000;
    pf_enter(&e->lock);
    while (!e->is_set) {
        uint32_t left = PF_FOREVER;
        if (ms != PF_FOREVER) {
            const uint64_t now = pf_now_ns();
            if (now >= until) break;
            left = (uint32_t)((until - now + 999999) / 1000000);
        }
        pf_cond_wait(&e->changed, &e->lock, left);
    }
    const int result = e->is_set;
    pf_leave(&e->lock);
    return result;
}

PF_UNUSED uint64_t pf_min(uint64_t a, uint64_t b) { return a < b ? a : b; }
// Text of a Blood string as a C string, cut to `room`.
PF_UNUSED void pf_text(const uint8_t *text, uint64_t len, char *out, size_t room) {
    size_t n = (size_t)pf_min(len, room - 1);
    // Never in the middle of a character.
    while (n < len && n && (text[n] & 0xc0) == 0x80) n--;
    if (n) memcpy(out, text, n);
    out[n] = 0;
}
