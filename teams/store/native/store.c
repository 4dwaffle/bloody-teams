// Windows shim of teams.store: SQLite connections, their locks, and Credential Manager.
//
// A store is one writer connection behind a lock that serves in the order of asking, a pool of read-only
// connections (WAL lets them read while the writer is busy; a read that finds none idle opens one more, up to
// RT_READERS_MAX), a connection that copies the WAL into the database in the background, and one private
// in-memory connection for values that must never reach the disk. Blood names a store by a checked handle, so a store used after it was
// closed answers RT_CLOSED and never touches freed memory.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <wincred.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"

#define RT_READERS 3
#define RT_READERS_MAX 12
// Frames of the WAL (4 KB each) after which it is copied into the database. From the second number on, the WAL could not
// start again for so long that the copy makes the writer and the readers wait for it once, 200 ms at most.
#define RT_CHECKPOINT_FRAMES 1000
#define RT_LONG_WAL_FRAMES 32768
#define RT_COPY_ROUNDS 600
#define RT_COPY_PAUSE_MS 100
#define RT_CACHED 64
#define RT_CLOSED 21  // SQLITE_MISUSE
#define RT_BUSY_MS 5000
#define RT_SLOW_WAIT_MS 50
#define RT_SLOW_HOLD_MS 100
#define RT_LABEL 64

typedef struct Conn Conn;
typedef struct Store Store;

typedef struct {
    Conn *conn;
    sqlite3_stmt *stmt;
    char *sql;
    size_t len;
    uint64_t used_at;
    int next_bind;
    int bind_error;
    bool in_use;
    bool cached;
} Stmt;

struct Conn {
    Store *store;
    sqlite3 *db;
    int kind;
    uint64_t taken_at;
    uint64_t tick;
    char label[RT_LABEL];
    Stmt cache[RT_CACHED];
};

struct Store {
    uint32_t refs;
    uint32_t active;
    uint64_t home;
    // The writer goes to the callers in the order they asked: a plain SRWLOCK lets a loop of writes starve the others.
    SRWLOCK writer_lock;
    CONDITION_VARIABLE writer_free;
    uint64_t writer_next, writer_serves;
    SRWLOCK side_lock;
    SRWLOCK pool_lock;
    CONDITION_VARIABLE pool_free;
    Conn writer;
    Conn side;
    char *path;  // NULL for a store in memory
    Conn readers[RT_READERS_MAX];
    Conn *idle[RT_READERS_MAX];
    int idle_count;
    int reader_count;
    // The writer notes the frames of the WAL here after each commit; the copy reads them at any time.
    volatile LONG wal_frames;
    int wal_copied;
    sqlite3 *pin;  // of the copy: while it reads, nobody can start the WAL again
    // Guarded by g_lock.
    sqlite3 *copier;
    bool copying;
    bool stop_copy;
    bool closing;
};

typedef struct {
    uint32_t generation;
    Store *store;
} Slot;

static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_copy_done = CONDITION_VARIABLE_INIT, g_copy_stop = CONDITION_VARIABLE_INIT;
static Slot *g_slots;
static uint32_t g_slot_count;

// ---- Reports: slow locks and warnings, drained by `take_reports` ----

#define RT_REPORTS 128
static SRWLOCK g_report_lock = SRWLOCK_INIT;
static char *g_reports[RT_REPORTS];
static uint32_t g_report_first, g_report_count;

static void report_bytes(const char *text, size_t len) {
    char *copy = malloc(len + 1);
    if (!copy) return;
    memcpy(copy, text, len);
    copy[len] = 0;
    AcquireSRWLockExclusive(&g_report_lock);
    if (g_report_count == RT_REPORTS) {
        free(g_reports[g_report_first]);
        g_report_first = (g_report_first + 1) % RT_REPORTS;
        g_report_count--;
    }
    g_reports[(g_report_first + g_report_count++) % RT_REPORTS] = copy;
    ReleaseSRWLockExclusive(&g_report_lock);
}

void rt_store_report(const uint8_t *text, size_t len) { report_bytes((const char *)text, len); }

// Copies the oldest report into `out` and drops it. -1 when there is none.
int64_t rt_store_take_report(uint8_t *out, size_t cap) {
    AcquireSRWLockExclusive(&g_report_lock);
    if (g_report_count == 0) {
        ReleaseSRWLockExclusive(&g_report_lock);
        return -1;
    }
    char *text = g_reports[g_report_first];
    g_report_first = (g_report_first + 1) % RT_REPORTS;
    g_report_count--;
    ReleaseSRWLockExclusive(&g_report_lock);
    size_t len = strlen(text);
    if (len > cap) len = cap;
    memcpy(out, text, len);
    free(text);
    return (int64_t)len;
}

static void report_slow(const char *what, uint64_t ms, const char *label) {
    char text[RT_LABEL + 96];
    int len = snprintf(text, sizeof text, "store lock %s %llu ms at %s on thread %lu", what,
                       (unsigned long long)ms, label, GetCurrentThreadId());
    if (len > 0) report_bytes(text, (size_t)len);
}

// ---- Connections ----

static char *copy_text(const uint8_t *text, size_t len) {
    if (len && memchr(text, 0, len)) return NULL;
    char *copy = malloc(len + 1);
    if (!copy) return NULL;
    if (len) memcpy(copy, text, len);
    copy[len] = 0;
    return copy;
}

static void drop_cached(Stmt *s) {
    sqlite3_finalize(s->stmt);
    free(s->sql);
    memset(s, 0, sizeof *s);
}

static void conn_close(Conn *c) {
    for (int i = 0; i < RT_CACHED; i++) {
        if (c->cache[i].stmt) drop_cached(&c->cache[i]);
    }
    sqlite3_close_v2(c->db);
    c->db = NULL;
}

static int conn_open(Conn *c, Store *store, int kind, const char *path, int flags) {
    c->store = store;
    c->kind = kind;
    int rc = sqlite3_open_v2(path, &c->db, flags | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_EXRESCODE, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_busy_timeout(c->db, RT_BUSY_MS);
    return rc;
}

static void store_free(Store *s) {
    // SQLite deletes the WAL when the last connection closes; the writer goes last so it can checkpoint.
    sqlite3_close_v2(s->pin);
    sqlite3_close_v2(s->copier);
    for (int i = 0; i < s->reader_count; i++) conn_close(&s->readers[i]);
    conn_close(&s->side);
    conn_close(&s->writer);
    free(s->path);
    free(s);
}

// ---- The lock of the writer ----

static void take_writer(Store *s) {
    AcquireSRWLockExclusive(&s->writer_lock);
    uint64_t ticket = s->writer_next++;
    while (s->writer_serves != ticket) SleepConditionVariableSRW(&s->writer_free, &s->writer_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&s->writer_lock);
}

// Only when nobody has the writer or waits for it.
static bool try_take_writer(Store *s) {
    AcquireSRWLockExclusive(&s->writer_lock);
    bool idle = s->writer_next == s->writer_serves;
    if (idle) s->writer_next++;
    ReleaseSRWLockExclusive(&s->writer_lock);
    return idle;
}

static void give_writer(Store *s) {
    AcquireSRWLockExclusive(&s->writer_lock);
    s->writer_serves++;
    ReleaseSRWLockExclusive(&s->writer_lock);
    WakeAllConditionVariable(&s->writer_free);
}

// ---- Copying the WAL into the database ----
// SQLite does it inside the commit that makes the WAL long: that write then took the time of two fsyncs, and everybody
// waited for the writer. Here a thread of the system does the same with a connection of its own.
// What a crash leaves is the same: a commit is in the WAL first, and the copy syncs the WAL before the database.

static int note_wal(void *store, sqlite3 *db, const char *name, int frames) {
    (void)db, (void)name;
    InterlockedExchange(&((Store *)store)->wal_frames, frames);
    return SQLITE_OK;
}

static void let_go(Store *s) {
    if (!sqlite3_get_autocommit(s->pin)) sqlite3_exec(s->pin, "END", NULL, NULL, NULL);
}

// Starts the WAL again when all its frames are copied and nobody writes. The first commit of a new WAL syncs its header;
// this commit, which changes nothing, does it now, so that no write of the app has to.
static bool restart_wal(Store *s, int copied) {
    if (!try_take_writer(s)) return false;
    // With frames written since the copy, this would copy and sync them while the writers wait.
    bool done = s->wal_frames == copied;
    if (done) {
        let_go(s);
        // Short reads may end meanwhile.
        sqlite3_busy_timeout(s->copier, 25);
        done = sqlite3_wal_checkpoint_v2(s->copier, NULL, SQLITE_CHECKPOINT_RESTART, NULL, NULL) == SQLITE_OK;
        sqlite3_busy_timeout(s->copier, 0);
    }
    if (done) {
        sqlite3_stmt *read = NULL;
        char write[64] = "";
        if (sqlite3_prepare_v2(s->writer.db, "PRAGMA user_version", -1, &read, NULL) == SQLITE_OK && sqlite3_step(read) == SQLITE_ROW)
            snprintf(write, sizeof write, "PRAGMA user_version = %d", sqlite3_column_int(read, 0));
        sqlite3_finalize(read);
        if (*write) sqlite3_exec(s->writer.db, write, NULL, NULL, NULL);
        s->wal_copied = 0;
    }
    give_writer(s);
    return done;
}

// Waits a moment. False when the copy should end.
static bool copy_goes_on(Store *s, DWORD ms) {
    AcquireSRWLockExclusive(&g_lock);
    if (ms && !s->closing && !s->stop_copy) SleepConditionVariableSRW(&g_copy_stop, &g_lock, ms, 0);
    bool on = !s->closing && !s->stop_copy;
    ReleaseSRWLockExclusive(&g_lock);
    return on;
}

static sqlite3 *open_for_copy(Store *s) {
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(s->path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_EXRESCODE, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_exec(db, "PRAGMA synchronous = NORMAL; PRAGMA journal_size_limit = 67108864;", NULL, NULL, NULL);
    if (rc == SQLITE_OK) return db;
    sqlite3_close_v2(db);
    return NULL;
}

static void copy_wal(Store *s) {
    if (!s->pin) s->pin = open_for_copy(s);
    if (!s->copier) {
        sqlite3 *db = open_for_copy(s);
        AcquireSRWLockExclusive(&g_lock);
        s->copier = db;
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (!s->pin || !s->copier) return;
    // Writes go on meanwhile. The WAL starts again only in a moment without any, so look for one, but not for ever.
    int frames = 0, copied = -1;
    for (int round = 0; round < RT_COPY_ROUNDS && copy_goes_on(s, round ? RT_COPY_PAUSE_MS : 0); round++) {
        if (frames >= RT_LONG_WAL_FRAMES) break;
        if (s->wal_frames != copied) {
            // A reader of the newest frames keeps a writer from starting the WAL again as soon as all are copied.
            let_go(s);
            sqlite3_exec(s->pin, "BEGIN; SELECT 1 FROM sqlite_schema LIMIT 1;", NULL, NULL, NULL);
            if (sqlite3_wal_checkpoint_v2(s->copier, NULL, SQLITE_CHECKPOINT_PASSIVE, &frames, &copied) != SQLITE_OK) break;
        }
        if (frames == copied && restart_wal(s, copied)) return;
    }
    let_go(s);
    if (frames >= RT_LONG_WAL_FRAMES && copy_goes_on(s, 0)) {
        sqlite3_busy_timeout(s->copier, 200);
        sqlite3_wal_checkpoint_v2(s->copier, NULL, SQLITE_CHECKPOINT_RESTART, NULL, NULL);
        sqlite3_busy_timeout(s->copier, 0);
    }
}

static void CALLBACK copy_wal_task(PTP_CALLBACK_INSTANCE instance, void *store) {
    if (instance) CallbackMayRunLong(instance);
    Store *s = store;
    copy_wal(s);
    AcquireSRWLockExclusive(&g_lock);
    s->copying = false;
    WakeAllConditionVariable(&g_copy_done);
    ReleaseSRWLockExclusive(&g_lock);
}

// Called by the owner of the writer: whether the WAL has grown enough since the last copy.
static bool wal_is_due(Store *s) {
    if (!s->path) return false;
    if (s->wal_frames < s->wal_copied) s->wal_copied = 0;  // it started again
    return s->wal_frames - s->wal_copied >= RT_CHECKPOINT_FRAMES;
}

// The caller holds the writer. The copy needs no lock of the writer to go on, so nobody waits for it.
static void start_copy(Store *s) {
    AcquireSRWLockExclusive(&g_lock);
    bool start = !s->copying && !s->closing;
    if (start) s->copying = true;
    ReleaseSRWLockExclusive(&g_lock);
    if (!start) return;
    s->wal_copied = s->wal_frames;
    if (!TrySubmitThreadpoolCallback(copy_wal_task, s, NULL)) copy_wal_task(NULL, s);
}

// Ends a copy that runs. The caller holds the writer, so no other one starts.
void rt_store_wait_copy(uint64_t conn) {
    Store *s = ((Conn *)(uintptr_t)conn)->store;
    AcquireSRWLockExclusive(&g_lock);
    s->stop_copy = true;
    WakeAllConditionVariable(&g_copy_stop);
    while (s->copying) SleepConditionVariableSRW(&g_copy_done, &g_lock, INFINITE, 0);
    s->stop_copy = false;
    ReleaseSRWLockExclusive(&g_lock);
}

static Store *slot_store(uint64_t handle) {
    uint32_t index = (uint32_t)handle;
    if (index == 0 || index > g_slot_count) return NULL;
    Slot *slot = &g_slots[index - 1];
    return slot->generation == (uint32_t)(handle >> 32) ? slot->store : NULL;
}

int32_t rt_store_open(const uint8_t *path, size_t len, bool memory, uint64_t *out) {
    *out = 0;
    Store *s = calloc(1, sizeof *s);
    char *name = memory ? _strdup(":memory:") : copy_text(path, len);
    if (!s || !name || !*name) {
        free(s);
        free(name);
        return SQLITE_CANTOPEN;
    }
    InitializeSRWLock(&s->writer_lock);
    InitializeConditionVariable(&s->writer_free);
    InitializeSRWLock(&s->side_lock);
    InitializeSRWLock(&s->pool_lock);
    InitializeConditionVariable(&s->pool_free);
    int rc = conn_open(&s->writer, s, 0, name, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (rc == SQLITE_OK) rc = conn_open(&s->side, s, 2, ":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (memory) free(name); else s->path = name;
    if (rc != SQLITE_OK) {
        store_free(s);
        return rc;
    }
    if (!memory) sqlite3_wal_hook(s->writer.db, note_wal, s);
    s->refs = 1;
    AcquireSRWLockExclusive(&g_lock);
    uint32_t index = 0;
    while (index < g_slot_count && g_slots[index].store) index++;
    if (index == g_slot_count) {
        uint32_t count = g_slot_count ? g_slot_count * 2 : 16;
        Slot *slots = realloc(g_slots, count * sizeof *slots);
        if (!slots) {
            ReleaseSRWLockExclusive(&g_lock);
            store_free(s);
            return SQLITE_NOMEM;
        }
        memset(slots + g_slot_count, 0, (count - g_slot_count) * sizeof *slots);
        g_slots = slots;
        g_slot_count = count;
    }
    g_slots[index].store = s;
    g_slots[index].generation++;
    *out = ((uint64_t)g_slots[index].generation << 32) | (index + 1);
    ReleaseSRWLockExclusive(&g_lock);
    return SQLITE_OK;
}

static Store *store_enter(uint64_t handle) {
    AcquireSRWLockExclusive(&g_lock);
    Store *s = slot_store(handle);
    if (s) s->active++;
    ReleaseSRWLockExclusive(&g_lock);
    return s;
}

static void store_leave(Store *s) {
    AcquireSRWLockExclusive(&g_lock);
    bool last = --s->active == 0 && s->refs == 0;
    ReleaseSRWLockExclusive(&g_lock);
    if (last) store_free(s);
}

int32_t rt_store_retain(uint64_t handle) {
    AcquireSRWLockExclusive(&g_lock);
    Store *s = slot_store(handle);
    if (s) s->refs++;
    ReleaseSRWLockExclusive(&g_lock);
    return s ? SQLITE_OK : RT_CLOSED;
}

// The last release ends the handle at once; the connections close when the last guard is given back. It ends a copy of the
// WAL first, so that the files are free when nobody else uses the store: closing the writer copies the rest.
void rt_store_release(uint64_t handle) {
    while (handle) {
        uint64_t home = 0;
        Store *closing = NULL;
        AcquireSRWLockExclusive(&g_lock);
        Store *s = slot_store(handle);
        if (s && --s->refs == 0) {
            g_slots[(uint32_t)handle - 1].store = NULL;
            home = s->home;
            s->closing = true;
            s->active++;
            WakeAllConditionVariable(&g_copy_stop);
            if (s->copying && s->copier) sqlite3_interrupt(s->copier);
            while (s->copying) SleepConditionVariableSRW(&g_copy_done, &g_lock, INFINITE, 0);
            if (--s->active == 0) closing = s;
        }
        ReleaseSRWLockExclusive(&g_lock);
        if (closing) store_free(closing);
        handle = home;
    }
}

// Kept once: a second home is ignored, as is a home that leads back to this store.
void rt_store_set_home(uint64_t handle, uint64_t home) {
    AcquireSRWLockExclusive(&g_lock);
    Store *s = slot_store(handle);
    Store *target = slot_store(home);
    bool cycle = false;
    for (Store *at = target; at; at = at->home ? slot_store(at->home) : NULL) cycle |= at == s;
    if (s && target && !s->home && !cycle) {
        s->home = home;
        target->refs++;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

uint64_t rt_store_home(uint64_t handle) {
    AcquireSRWLockShared(&g_lock);
    Store *s = slot_store(handle);
    uint64_t home = s ? s->home : 0;
    ReleaseSRWLockShared(&g_lock);
    return home;
}

// The readers beyond the first ones are rarely needed, so they keep less in memory.
static int reader_open(Store *s, Conn *c) {
    int rc = conn_open(c, s, 1, s->path, SQLITE_OPEN_READONLY);
    if (rc == SQLITE_OK) rc = sqlite3_exec(c->db, c - s->readers < RT_READERS ? "PRAGMA temp_store = MEMORY; PRAGMA cache_size = -8000;" : "PRAGMA temp_store = MEMORY; PRAGMA cache_size = -2000;", NULL, NULL, NULL);
    return rc;
}

// Opens the read-only pool. Call it before the store is shared.
int32_t rt_store_add_readers(uint64_t handle) {
    Store *s = store_enter(handle);
    if (!s) return RT_CLOSED;
    int rc = s->path ? SQLITE_OK : SQLITE_CANTOPEN;
    AcquireSRWLockExclusive(&s->pool_lock);
    while (rc == SQLITE_OK && s->reader_count < RT_READERS) {
        Conn *c = &s->readers[s->reader_count++];
        rc = reader_open(s, c);
        if (rc == SQLITE_OK) s->idle[s->idle_count++] = c;
    }
    ReleaseSRWLockExclusive(&s->pool_lock);
    store_leave(s);
    return rc;
}

// An idle reader, or one more: a read must not wait for the long reads of others. Past the limit it waits.
static Conn *take_reader(Store *s) {
    AcquireSRWLockExclusive(&s->pool_lock);
    while (s->idle_count == 0) {
        if (s->reader_count < RT_READERS_MAX) {
            Conn *c = &s->readers[s->reader_count++];
            ReleaseSRWLockExclusive(&s->pool_lock);
            if (reader_open(s, c) == SQLITE_OK) return c;
            // Its place stays empty; the readers that are there serve on.
            conn_close(c);
            AcquireSRWLockExclusive(&s->pool_lock);
            continue;
        }
        SleepConditionVariableSRW(&s->pool_free, &s->pool_lock, INFINITE, 0);
    }
    Conn *c = s->idle[--s->idle_count];
    ReleaseSRWLockExclusive(&s->pool_lock);
    return c;
}

// `kind`: 0 the writer, 1 a reader (the writer when the store has none), 2 the in-memory side store.
int32_t rt_store_lock(uint64_t handle, int32_t kind, const uint8_t *label, size_t label_len, uint64_t *out) {
    *out = 0;
    Store *s = store_enter(handle);
    if (!s) return RT_CLOSED;
    uint64_t asked = GetTickCount64();
    Conn *c;
    if (kind == 1 && s->reader_count > 0) {
        c = take_reader(s);
    } else if (kind == 2) {
        AcquireSRWLockExclusive(&s->side_lock);
        c = &s->side;
    } else {
        take_writer(s);
        c = &s->writer;
    }
    if (label_len >= RT_LABEL) label_len = RT_LABEL - 1;
    memcpy(c->label, label, label_len);
    c->label[label_len] = 0;
    c->taken_at = GetTickCount64();
    if (c->taken_at - asked >= RT_SLOW_WAIT_MS) report_slow("waited", c->taken_at - asked, c->label);
    *out = (uint64_t)(uintptr_t)c;
    return SQLITE_OK;
}

void rt_store_stmt_finish(uint64_t stmt);

// Rolls back what was not committed, then gives the connection back.
void rt_store_unlock(uint64_t conn) {
    Conn *c = (Conn *)(uintptr_t)conn;
    Store *s = c->store;
    for (int i = 0; i < RT_CACHED; i++) {
        if (c->cache[i].in_use) rt_store_stmt_finish((uint64_t)(uintptr_t)&c->cache[i]);
    }
    if (!sqlite3_get_autocommit(c->db)) sqlite3_exec(c->db, "ROLLBACK", NULL, NULL, NULL);
    uint64_t held = GetTickCount64() - c->taken_at;
    if (held >= RT_SLOW_HOLD_MS) report_slow("held", held, c->label);
    if (c->kind == 1) {
        AcquireSRWLockExclusive(&s->pool_lock);
        s->idle[s->idle_count++] = c;
        ReleaseSRWLockExclusive(&s->pool_lock);
        WakeConditionVariable(&s->pool_free);
    } else if (c->kind == 2) {
        ReleaseSRWLockExclusive(&s->side_lock);
    } else {
        // Before the writer is free, so that `rt_store_wait_copy` sees every copy.
        if (wal_is_due(s)) start_copy(s);
        give_writer(s);
    }
    store_leave(s);
}

int32_t rt_store_exec(uint64_t conn, const uint8_t *sql, size_t len) {
    char *text = copy_text(sql, len);
    if (!text) return SQLITE_ERROR;
    int rc = sqlite3_exec(((Conn *)(uintptr_t)conn)->db, text, NULL, NULL, NULL);
    free(text);
    return rc;
}

uint64_t rt_store_error_message(uint64_t conn, uint8_t *out, size_t cap) {
    const char *text = sqlite3_errmsg(((Conn *)(uintptr_t)conn)->db);
    size_t len = strlen(text);
    if (len > cap) len = cap;
    memcpy(out, text, len);
    return len;
}

uint64_t rt_store_code_message(int32_t code, uint8_t *out, size_t cap) {
    const char *text = sqlite3_errstr(code);
    size_t len = strlen(text);
    if (len > cap) len = cap;
    memcpy(out, text, len);
    return len;
}

void rt_store_busy_timeout(uint64_t conn, int32_t ms) {
    sqlite3_busy_timeout(((Conn *)(uintptr_t)conn)->db, ms);
}

int64_t rt_store_changes(uint64_t conn) { return sqlite3_changes64(((Conn *)(uintptr_t)conn)->db); }
int64_t rt_store_total_changes(uint64_t conn) { return sqlite3_total_changes64(((Conn *)(uintptr_t)conn)->db); }
int64_t rt_store_last_rowid(uint64_t conn) { return sqlite3_last_insert_rowid(((Conn *)(uintptr_t)conn)->db); }

// ---- Statements ----

int32_t rt_store_prepare(uint64_t conn, const uint8_t *sql, size_t len, uint64_t *out) {
    Conn *c = (Conn *)(uintptr_t)conn;
    *out = 0;
    Stmt *free_slot = NULL;
    for (int i = 0; i < RT_CACHED; i++) {
        Stmt *s = &c->cache[i];
        if (s->in_use) continue;
        if (s->stmt && s->len == len && memcmp(s->sql, sql, len) == 0) {
            s->in_use = true;
            s->used_at = ++c->tick;
            s->next_bind = 1;
            s->bind_error = SQLITE_OK;
            *out = (uint64_t)(uintptr_t)s;
            return SQLITE_OK;
        }
        if (!free_slot || (free_slot->stmt && (!s->stmt || s->used_at < free_slot->used_at))) free_slot = s;
    }
    if (free_slot && free_slot->stmt) drop_cached(free_slot);
    Stmt *s = free_slot ? free_slot : calloc(1, sizeof *s);
    if (!s) return SQLITE_NOMEM;
    s->sql = malloc(len + 1);
    int rc = s->sql ? sqlite3_prepare_v3(c->db, (const char *)sql, (int)len, SQLITE_PREPARE_PERSISTENT, &s->stmt, NULL)
                    : SQLITE_NOMEM;
    if (rc == SQLITE_OK && !s->stmt) rc = SQLITE_MISUSE;
    if (rc != SQLITE_OK) {
        free(s->sql);
        memset(s, 0, sizeof *s);
        if (!free_slot) free(s);
        return rc;
    }
    memcpy(s->sql, sql, len);
    s->len = len;
    s->conn = c;
    s->cached = free_slot != NULL;
    s->in_use = true;
    s->used_at = ++c->tick;
    s->next_bind = 1;
    *out = (uint64_t)(uintptr_t)s;
    return SQLITE_OK;
}

static void bound(Stmt *s, int rc) {
    if (rc != SQLITE_OK && s->bind_error == SQLITE_OK) s->bind_error = rc;
}

void rt_store_bind_null(uint64_t stmt) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    bound(s, sqlite3_bind_null(s->stmt, s->next_bind++));
}

void rt_store_bind_int(uint64_t stmt, int64_t value) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    bound(s, sqlite3_bind_int64(s->stmt, s->next_bind++, value));
}

// An empty value stays a value: a NULL pointer would bind SQL NULL.
void rt_store_bind_text(uint64_t stmt, const uint8_t *text, size_t len) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    bound(s, sqlite3_bind_text64(s->stmt, s->next_bind++, len ? (const char *)text : "", len, SQLITE_TRANSIENT, SQLITE_UTF8));
}

void rt_store_bind_blob(uint64_t stmt, const uint8_t *bytes, size_t len) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    bound(s, sqlite3_bind_blob64(s->stmt, s->next_bind++, len ? (const void *)bytes : "", len, SQLITE_TRANSIENT));
}

int32_t rt_store_step(uint64_t stmt) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    if (s->bind_error != SQLITE_OK) return s->bind_error;
    if (sqlite3_bind_parameter_count(s->stmt) != s->next_bind - 1) return SQLITE_RANGE;
    return sqlite3_step(s->stmt);
}

void rt_store_reset(uint64_t stmt) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    sqlite3_reset(s->stmt);
    sqlite3_clear_bindings(s->stmt);
    s->next_bind = 1;
    s->bind_error = SQLITE_OK;
}

void rt_store_stmt_finish(uint64_t stmt) {
    Stmt *s = (Stmt *)(uintptr_t)stmt;
    rt_store_reset(stmt);
    s->in_use = false;
    if (!s->cached) {
        drop_cached(s);
        free(s);
    }
}

int32_t rt_store_column_type(uint64_t stmt, int32_t i) { return sqlite3_column_type(((Stmt *)(uintptr_t)stmt)->stmt, i); }
int64_t rt_store_column_int(uint64_t stmt, int32_t i) { return sqlite3_column_int64(((Stmt *)(uintptr_t)stmt)->stmt, i); }
uint64_t rt_store_column_len(uint64_t stmt, int32_t i) { return (uint64_t)sqlite3_column_bytes(((Stmt *)(uintptr_t)stmt)->stmt, i); }

// `cap` is the length `rt_store_column_len` gave for this row.
void rt_store_column_copy(uint64_t stmt, int32_t i, uint8_t *out, size_t cap) {
    const void *bytes = sqlite3_column_blob(((Stmt *)(uintptr_t)stmt)->stmt, i);
    if (bytes && cap) memcpy(out, bytes, cap);
}

// ---- System ----

uint64_t rt_store_now_ms(void) { return GetTickCount64(); }

int32_t rt_store_random(uint8_t *out, size_t len) {
    return BCryptGenRandom(NULL, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}

static wchar_t *to_wide(const uint8_t *text, size_t len) {
    if (len > INT_MAX - 1 || (len && memchr(text, 0, len))) return NULL;
    int wide = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, NULL, 0) : 0;
    if (len && wide == 0) return NULL;
    wchar_t *out = calloc((size_t)wide + 1, sizeof *out);
    if (out && wide) MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, out, wide);
    return out;
}

// The folder of this program when `blood test` built it, else empty. Blood puts such a program into `.k2-<kind>.blood-tmp-<number>` in
// the folder for temporary files and removes that folder afterwards. A test of `teams.app_session` notices when that name changes.
static wchar_t g_test_folder[MAX_PATH];
static BOOL CALLBACK find_test_folder(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once, (void)parameter, (void)context;
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return TRUE;
    for (wchar_t *c = path; *c; c++) if (*c == L'/') *c = L'\\';
    wchar_t *end = wcsrchr(path, L'\\');
    if (!end) return TRUE;
    *end = 0;
    const wchar_t *name = wcsrchr(path, L'\\');
    if (name && wcsncmp(name, L"\\.k2-", 5) == 0 && wcsstr(name, L".blood-tmp-")) wcscpy_s(g_test_folder, MAX_PATH, path);
    return TRUE;
}

static const wchar_t *test_folder(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, find_test_folder, NULL, NULL);
    return g_test_folder;
}

// 0 the roaming, 1 the local application data folder. The length in bytes, or -1. A test program gets folders of its own beside itself,
// so no test can reach the data of the user, whichever account it uses.
// BLOODY_TEAMS_HOME stands for both in a trial run, so that nothing of the user is read or written.
int64_t rt_store_known_folder(int32_t which, uint8_t *out, size_t cap) {
    if (*test_folder()) {
        wchar_t own[MAX_PATH + 64];
        int chars = swprintf(own, MAX_PATH + 64, L"%ls\\folders-%lu\\%ls", test_folder(), GetCurrentProcessId(), which == 0 ? L"Roaming" : L"Local");
        int bytes = chars > 0 ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, own, -1, (char *)out, (int)cap, NULL, NULL) : 0;
        return bytes > 0 ? bytes - 1 : -1;
    }
    wchar_t trial[1024];
    DWORD n = GetEnvironmentVariableW(L"BLOODY_TEAMS_HOME", trial, 1024);
    if (n > 0 && n < 1024) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, trial, -1, (char *)out, (int)cap, NULL, NULL);
        return bytes > 0 ? bytes - 1 : -1;
    }
    if (n != 0) return -1;
    PWSTR wide = NULL;
    HRESULT hr = SHGetKnownFolderPath(which == 0 ? &FOLDERID_RoamingAppData : &FOLDERID_LocalAppData, 0, NULL, &wide);
    int64_t len = -1;
    if (SUCCEEDED(hr)) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, (char *)out, (int)cap, NULL, NULL);
        if (bytes > 0) len = bytes - 1;
    }
    CoTaskMemFree(wide);
    return len;
}

// Sets the modification time in nanoseconds since 1970.
int32_t rt_store_touch(const uint8_t *path, size_t len, int64_t ns) {
    wchar_t *wide = to_wide(path, len);
    if (!wide) return -1;
    HANDLE file = CreateFileW(wide, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return -1;
    int64_t ticks = ns / 100 + 116444736000000000LL;
    FILETIME time = {(DWORD)ticks, (DWORD)(ticks >> 32)};
    BOOL done = SetFileTime(file, NULL, NULL, &time);
    CloseHandle(file);
    return done ? 0 : -1;
}

// ---- Process state of `account.blood` ----

#define RT_NAME 64
typedef struct {
    bool read;
    uint32_t len;
    char name[RT_NAME];
} Selection;

static SRWLOCK g_account_lock = SRWLOCK_INIT;
static Selection *g_selections;
static uint32_t g_selection_count;
static uint8_t *g_bases;
static uint32_t g_base_count;

// Slot 0 is the selection of this process; tests take their own. Give the count to add one.
static Selection *selection(uint32_t slot) {
    if (slot >= g_selection_count) {
        Selection *grown = realloc(g_selections, (slot + 1) * sizeof *grown);
        if (!grown) return NULL;
        memset(grown + g_selection_count, 0, (slot + 1 - g_selection_count) * sizeof *grown);
        g_selections = grown;
        g_selection_count = slot + 1;
    }
    return &g_selections[slot];
}

uint32_t rt_store_selection_new(void) {
    AcquireSRWLockExclusive(&g_account_lock);
    uint32_t slot = g_selection_count ? g_selection_count : 1;
    selection(slot);
    ReleaseSRWLockExclusive(&g_account_lock);
    return slot;
}

// 0 set, 1 already read, 2 already set.
int32_t rt_store_selection_select(uint32_t slot, const uint8_t *name, size_t len) {
    AcquireSRWLockExclusive(&g_account_lock);
    Selection *s = selection(slot);
    int32_t rc = 0;
    if (!s || len > RT_NAME || s->len) rc = 2;
    if (s && s->read) rc = 1;
    if (rc == 0) {
        memcpy(s->name, name, len);
        s->len = (uint32_t)len;
    }
    ReleaseSRWLockExclusive(&g_account_lock);
    return rc;
}

uint32_t rt_store_selection_current(uint32_t slot, uint8_t *out, size_t cap) {
    AcquireSRWLockExclusive(&g_account_lock);
    Selection *s = selection(slot);
    uint32_t len = 0;
    if (s) {
        s->read = true;
        if (s->len <= cap) len = s->len;
        memcpy(out, s->name, len);
    }
    ReleaseSRWLockExclusive(&g_account_lock);
    return len;
}

// The folder name an account and its clones resolved: 0 not yet, else what `set` first gave.
uint32_t rt_store_account_new(void) {
    AcquireSRWLockExclusive(&g_account_lock);
    uint32_t id = g_base_count ? g_base_count : 1;
    uint8_t *grown = realloc(g_bases, id + 1);
    if (grown) {
        if (g_base_count == 0) grown[0] = 0;
        grown[id] = 0;
        g_bases = grown;
        g_base_count = id + 1;
    }
    ReleaseSRWLockExclusive(&g_account_lock);
    return grown ? id : 0;
}

// Keeps the first non-zero `value` of `id` and returns what is kept.
uint8_t rt_store_account_base(uint32_t id, uint8_t value) {
    AcquireSRWLockExclusive(&g_account_lock);
    if (g_base_count == 0) {
        g_bases = calloc(1, 1);
        if (g_bases) g_base_count = 1;
    }
    uint8_t kept = value;
    if (id < g_base_count) {
        if (!g_bases[id]) g_bases[id] = value;
        kept = g_bases[id];
    }
    ReleaseSRWLockExclusive(&g_account_lock);
    return kept;
}

// ---- Credential Manager ----
// Target `<user>.<service>`, generic, enterprise persistence, the secret as UTF-16LE.

#define RT_CRED_OK 0
#define RT_CRED_NONE 1
#define RT_CRED_FAILED 2

static SRWLOCK g_keyring = SRWLOCK_INIT;

void rt_store_keyring_lock(void) { AcquireSRWLockExclusive(&g_keyring); }
bool rt_store_keyring_try_lock(void) { return TryAcquireSRWLockExclusive(&g_keyring) != 0; }
void rt_store_keyring_unlock(void) { ReleaseSRWLockExclusive(&g_keyring); }

// The credentials of a test program: in memory, never in the credential store of the user.
typedef struct TestCredential {
    struct TestCredential *next;
    wchar_t *target;
    DWORD size;
    BYTE blob[CRED_MAX_CREDENTIAL_BLOB_SIZE];
} TestCredential;
static SRWLOCK g_test_credentials_lock = SRWLOCK_INIT;
static TestCredential *g_test_credentials;

static TestCredential **test_credential(const wchar_t *target) {
    TestCredential **at = &g_test_credentials;
    while (*at && _wcsicmp((*at)->target, target) != 0) at = &(*at)->next;
    return at;
}

static bool cred_write(CREDENTIALW *credential) {
    if (!*test_folder()) return CredWriteW(credential, 0);
    bool done = false;
    AcquireSRWLockExclusive(&g_test_credentials_lock);
    TestCredential **at = test_credential(credential->TargetName);
    if (!*at) {
        TestCredential *added = calloc(1, sizeof *added);
        if (added) added->target = _wcsdup(credential->TargetName);
        if (added && added->target) *at = added; else free(added);
    }
    if (*at) {
        (*at)->size = credential->CredentialBlobSize;
        memcpy((*at)->blob, credential->CredentialBlob, credential->CredentialBlobSize);
        done = true;
    }
    ReleaseSRWLockExclusive(&g_test_credentials_lock);
    return done;
}

// Copies the secret into `blob`. A Win32 error, 0 when it worked.
static DWORD cred_read(const wchar_t *target, BYTE blob[CRED_MAX_CREDENTIAL_BLOB_SIZE], DWORD *size) {
    if (!*test_folder()) {
        PCREDENTIALW credential = NULL;
        if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &credential)) return GetLastError();
        bool fits = credential->CredentialBlobSize <= CRED_MAX_CREDENTIAL_BLOB_SIZE;
        if (fits) {
            *size = credential->CredentialBlobSize;
            memcpy(blob, credential->CredentialBlob, *size);
        }
        if (credential->CredentialBlobSize) SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
        CredFree(credential);
        return fits ? 0 : ERROR_INSUFFICIENT_BUFFER;
    }
    AcquireSRWLockShared(&g_test_credentials_lock);
    TestCredential *found = *test_credential(target);
    if (found) {
        *size = found->size;
        memcpy(blob, found->blob, found->size);
    }
    ReleaseSRWLockShared(&g_test_credentials_lock);
    return found ? 0 : ERROR_NOT_FOUND;
}

static DWORD cred_remove(const wchar_t *target) {
    if (!*test_folder()) return CredDeleteW(target, CRED_TYPE_GENERIC, 0) ? 0 : GetLastError();
    AcquireSRWLockExclusive(&g_test_credentials_lock);
    TestCredential **at = test_credential(target), *found = *at;
    if (found) *at = found->next;
    ReleaseSRWLockExclusive(&g_test_credentials_lock);
    if (!found) return ERROR_NOT_FOUND;
    free(found->target);
    free(found);
    return 0;
}

int32_t rt_store_cred_set(const uint8_t *target, size_t target_len, const uint8_t *user, size_t user_len,
                          const uint8_t *secret, size_t secret_len) {
    if (user_len > CRED_MAX_USERNAME_LENGTH || target_len == 0 || target_len > CRED_MAX_GENERIC_TARGET_NAME_LENGTH)
        return RT_CRED_FAILED;
    wchar_t *wide_target = to_wide(target, target_len);
    wchar_t *wide_user = to_wide(user, user_len);
    wchar_t comment[] = L"keyring v3.6.3";
    wchar_t blank[] = L"";
    WCHAR blob[CRED_MAX_CREDENTIAL_BLOB_SIZE / sizeof(WCHAR)];
    int chars = 0;
    int32_t rc = RT_CRED_FAILED;
    if (secret_len <= INT_MAX && secret_len) {
        chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)secret, (int)secret_len, blob,
                                    (int)(sizeof blob / sizeof *blob));
    }
    if (wide_target && wide_user && (chars > 0 || secret_len == 0)) {
        CREDENTIALW credential = {0};
        credential.Type = CRED_TYPE_GENERIC;
        credential.TargetName = wide_target;
        credential.Comment = comment;
        credential.CredentialBlobSize = (DWORD)chars * sizeof(WCHAR);
        credential.CredentialBlob = (LPBYTE)blob;
        credential.Persist = CRED_PERSIST_ENTERPRISE;
        credential.TargetAlias = blank;
        credential.UserName = wide_user;
        if (cred_write(&credential)) rc = RT_CRED_OK;
    }
    SecureZeroMemory(blob, sizeof blob);
    free(wide_target);
    free(wide_user);
    return rc;
}

int32_t rt_store_cred_get(const uint8_t *target, size_t target_len, uint8_t *out, size_t cap, uint64_t *out_len) {
    *out_len = 0;
    wchar_t *wide = to_wide(target, target_len);
    if (!wide) return RT_CRED_FAILED;
    BYTE blob[CRED_MAX_CREDENTIAL_BLOB_SIZE];
    DWORD size = 0;
    DWORD error = cred_read(wide, blob, &size);
    free(wide);
    if (error) return error == ERROR_NOT_FOUND ? RT_CRED_NONE : RT_CRED_FAILED;
    int32_t rc = RT_CRED_FAILED;
    if (size == 0) {
        rc = RT_CRED_OK;
    } else if (size % 2 == 0) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, (LPCWCH)blob, (int)(size / 2), (char *)out, (int)cap, NULL, NULL);
        if (bytes > 0) {
            *out_len = (uint64_t)bytes;
            rc = RT_CRED_OK;
        }
    }
    SecureZeroMemory(blob, sizeof blob);
    return rc;
}

int32_t rt_store_cred_delete(const uint8_t *target, size_t target_len) {
    wchar_t *wide = to_wide(target, target_len);
    if (!wide) return RT_CRED_FAILED;
    DWORD error = cred_remove(wide);
    free(wide);
    if (!error) return RT_CRED_OK;
    return error == ERROR_NOT_FOUND ? RT_CRED_NONE : RT_CRED_FAILED;
}
