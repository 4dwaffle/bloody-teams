// The locks, waits and counters of Windows that C code shared by all systems uses, over pthreads.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <pthread/pthread.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

typedef uint32_t DWORD;
typedef int32_t LONG;
typedef int64_t LONG64;
#define INFINITE UINT32_MAX
#define CALLBACK
#define _strdup strdup

// Like the lock of Windows and unlike that of pthreads, another thread than the one that took it may give it back.
typedef struct {
    pthread_mutex_t inside;
    pthread_cond_t changed;
    uint32_t readers;
    bool writer;
} SRWLOCK;
#define SRWLOCK_INIT {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, false}

static inline void InitializeSRWLock(SRWLOCK *l) {
    pthread_mutex_init(&l->inside, NULL);
    pthread_cond_init(&l->changed, NULL);
    l->readers = 0;
    l->writer = false;
}

static inline void AcquireSRWLockExclusive(SRWLOCK *l) {
    pthread_mutex_lock(&l->inside);
    while (l->writer || l->readers) pthread_cond_wait(&l->changed, &l->inside);
    l->writer = true;
    pthread_mutex_unlock(&l->inside);
}

static inline int TryAcquireSRWLockExclusive(SRWLOCK *l) {
    pthread_mutex_lock(&l->inside);
    bool free = !l->writer && !l->readers;
    if (free) l->writer = true;
    pthread_mutex_unlock(&l->inside);
    return free;
}

static inline void ReleaseSRWLockExclusive(SRWLOCK *l) {
    pthread_mutex_lock(&l->inside);
    l->writer = false;
    pthread_cond_broadcast(&l->changed);
    pthread_mutex_unlock(&l->inside);
}

static inline void AcquireSRWLockShared(SRWLOCK *l) {
    pthread_mutex_lock(&l->inside);
    while (l->writer) pthread_cond_wait(&l->changed, &l->inside);
    l->readers++;
    pthread_mutex_unlock(&l->inside);
}

static inline void ReleaseSRWLockShared(SRWLOCK *l) {
    pthread_mutex_lock(&l->inside);
    if (--l->readers == 0) pthread_cond_broadcast(&l->changed);
    pthread_mutex_unlock(&l->inside);
}

typedef pthread_cond_t CONDITION_VARIABLE;
#define CONDITION_VARIABLE_INIT PTHREAD_COND_INITIALIZER
static inline void InitializeConditionVariable(CONDITION_VARIABLE *v) { pthread_cond_init(v, NULL); }
static inline void WakeConditionVariable(CONDITION_VARIABLE *v) { pthread_cond_signal(v); }
static inline void WakeAllConditionVariable(CONDITION_VARIABLE *v) { pthread_cond_broadcast(v); }

// The caller holds the lock exclusively. It is given back and the wait begins in one step for everybody who takes the lock before
// a wake, as all callers here do.
static inline void SleepConditionVariableSRW(CONDITION_VARIABLE *v, SRWLOCK *l, DWORD ms, DWORD flags) {
    (void)flags;
    pthread_mutex_lock(&l->inside);
    l->writer = false;
    pthread_cond_broadcast(&l->changed);
    if (ms == INFINITE) {
        pthread_cond_wait(v, &l->inside);
    } else {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += ms / 1000;
        until.tv_nsec += (long)(ms % 1000) * 1000000;
        if (until.tv_nsec >= 1000000000) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(v, &l->inside, &until);
    }
    while (l->writer || l->readers) pthread_cond_wait(&l->changed, &l->inside);
    l->writer = true;
    pthread_mutex_unlock(&l->inside);
}

static inline LONG InterlockedExchange(volatile LONG *at, LONG value) { return __atomic_exchange_n(at, value, __ATOMIC_SEQ_CST); }
static inline LONG64 InterlockedExchange64(volatile LONG64 *at, LONG64 value) { return __atomic_exchange_n(at, value, __ATOMIC_SEQ_CST); }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *at, LONG64 value, LONG64 expected) {
    __atomic_compare_exchange_n(at, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

// Milliseconds since the computer started. As on Windows, the time it slept counts.
static inline uint64_t GetTickCount64(void) {
    struct timespec t;
#ifdef __APPLE__
    clock_gettime(CLOCK_MONOTONIC, &t);
#else
    clock_gettime(CLOCK_BOOTTIME, &t);
#endif
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static inline unsigned long GetCurrentThreadId(void) {
#ifdef __APPLE__
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    return (unsigned long)id;
#else
    return (unsigned long)syscall(SYS_gettid);
#endif
}

// A job on a thread of its own instead of one of a pool.
typedef void *PTP_CALLBACK_INSTANCE;
typedef struct {
    void (*run)(PTP_CALLBACK_INSTANCE, void *);
    void *with;
} WinSyncJob;

static inline void CallbackMayRunLong(PTP_CALLBACK_INSTANCE instance) { (void)instance; }

static inline void *win_sync_run(void *job) {
    WinSyncJob j = *(WinSyncJob *)job;
    free(job);
    j.run(NULL, j.with);
    return NULL;
}

static inline bool TrySubmitThreadpoolCallback(void (*run)(PTP_CALLBACK_INSTANCE, void *), void *with, void *environment) {
    (void)environment;
    WinSyncJob *job = malloc(sizeof *job);
    pthread_t thread;
    if (!job) return false;
    *job = (WinSyncJob){run, with};
    if (pthread_create(&thread, NULL, win_sync_run, job) != 0) {
        free(job);
        return false;
    }
    pthread_detach(thread);
    return true;
}
