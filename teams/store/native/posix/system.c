// The folders and files of macOS and Linux, for teams.store, and the credentials around the store each system has for them
// (`mac/keychain.c`, `linux/secrets.c`).
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "credentials.h"
#include "win_sync.h"

int32_t rt_store_random(uint8_t *out, size_t len) {
    for (size_t at = 0; at < len; at += 256) {
        size_t part = len - at < 256 ? len - at : 256;
        if (getentropy(out + at, part) != 0) return -1;
    }
    return 0;
}

// ---- Folders ----

// The folder of this program when `blood test` built it, else empty. Blood puts such a program into a folder named
// `.<kind>.blood-tmp-<number>`. A test of `teams.app_session` notices when that name changes.
static char g_test_folder[PATH_MAX];

static void find_test_folder(void) {
    char path[PATH_MAX];
#ifdef __APPLE__
    uint32_t cap = sizeof path;
    if (_NSGetExecutablePath(path, &cap) != 0) return;
#else
    ssize_t len = readlink("/proc/self/exe", path, sizeof path - 1);
    if (len <= 0) return;
    path[len] = 0;
#endif
    char *end = strrchr(path, '/');
    if (!end) return;
    *end = 0;
    const char *name = strrchr(path, '/');
    if (name && name[1] == '.' && strstr(name, ".blood-tmp-")) snprintf(g_test_folder, sizeof g_test_folder, "%s", path);
}

const char *rt_store_test_folder(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_test_folder);
    return g_test_folder;
}

// The folder for the data of programs, for both questions: only Windows has one that roams. A test program gets folders of its own
// beside itself, so no test can reach the data of the user, whichever account it uses.
// BLOODY_TEAMS_HOME stands for it in a trial run, so that nothing of the user is read or written.
int64_t rt_store_known_folder(int32_t which, uint8_t *out, size_t cap) {
    char path[PATH_MAX];
    int len = -1;
    const char *trial = getenv("BLOODY_TEAMS_HOME"), *home = getenv("HOME");
    if (*rt_store_test_folder()) {
        len = snprintf(path, sizeof path, "%s/folders-%d/%s", rt_store_test_folder(), (int)getpid(), which == 0 ? "Roaming" : "Local");
    } else if (trial && *trial) {
        len = snprintf(path, sizeof path, "%s", trial);
#ifdef __APPLE__
    } else if (home && *home == '/') {
        len = snprintf(path, sizeof path, "%s/Library/Application Support", home);
#else
    } else {
        const char *data = getenv("XDG_DATA_HOME");
        if (data && *data == '/') len = snprintf(path, sizeof path, "%s", data);
        else if (home && *home == '/') len = snprintf(path, sizeof path, "%s/.local/share", home);
#endif
    }
    if (len <= 0 || (size_t)len >= sizeof path || (size_t)len > cap) return -1;
    memcpy(out, path, (size_t)len);
    return len;
}

// Sets the modification time in nanoseconds since 1970.
int32_t rt_store_touch(const uint8_t *path, size_t len, int64_t ns) {
    char name[PATH_MAX];
    if (len == 0 || len >= sizeof name || memchr(path, 0, len)) return -1;
    memcpy(name, path, len);
    name[len] = 0;
    int64_t seconds = ns / 1000000000, rest = ns % 1000000000;
    if (rest < 0) seconds--, rest += 1000000000;
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = seconds, .tv_nsec = rest}};
    return utimensat(AT_FDCWD, name, times, 0) == 0 ? 0 : -1;
}

// ---- Credentials ----

#define MAX_NAME 512
// The limit of Windows, 2560 bytes of UTF-16, so that what is stored here can be stored there.
#define MAX_UNITS 1280

// The credentials of a test program: in memory, never in the store of the user.
typedef struct TestCredential {
    struct TestCredential *next;
    char *target;
    size_t len;
    uint8_t secret[];
} TestCredential;
static pthread_mutex_t g_test_lock = PTHREAD_MUTEX_INITIALIZER;
static TestCredential *g_test_credentials;

static void wipe(void *bytes, size_t len) {
    volatile uint8_t *at = bytes;
    while (len--) *at++ = 0;
}

static TestCredential **test_credential(const char *target) {
    TestCredential **at = &g_test_credentials;
    while (*at && strcmp((*at)->target, target) != 0) at = &(*at)->next;
    return at;
}

static bool to_name(const uint8_t *text, size_t len, char out[MAX_NAME]) {
    if (len >= MAX_NAME || (len && memchr(text, 0, len))) return false;
    if (len) memcpy(out, text, len);
    out[len] = 0;
    return true;
}

static bool fits_limit(const uint8_t *text, size_t len) {
    size_t units = 0;
    for (size_t i = 0; i < len; i++) units += (text[i] & 0xC0) != 0x80 ? text[i] >= 0xF0 ? 2 : 1 : 0;
    return units <= MAX_UNITS;
}

int32_t rt_store_cred_delete(const uint8_t *target, size_t target_len) {
    char name[MAX_NAME];
    if (!to_name(target, target_len, name)) return RT_CRED_FAILED;
    if (!*rt_store_test_folder()) return rt_store_system_cred_delete(name);
    pthread_mutex_lock(&g_test_lock);
    TestCredential **at = test_credential(name), *found = *at;
    if (found) *at = found->next;
    pthread_mutex_unlock(&g_test_lock);
    if (!found) return RT_CRED_NONE;
    free(found->target);
    free(found);
    return RT_CRED_OK;
}

int32_t rt_store_cred_set(const uint8_t *target, size_t target_len, const uint8_t *user, size_t user_len, const uint8_t *secret, size_t secret_len) {
    char name[MAX_NAME], who[MAX_NAME];
    if (target_len == 0 || !fits_limit(secret, secret_len) || !to_name(target, target_len, name) || !to_name(user, user_len, who)) return RT_CRED_FAILED;
    if (!*rt_store_test_folder()) return rt_store_system_cred_set(name, who, secret, secret_len);
    TestCredential *added = calloc(1, sizeof *added + secret_len);
    if (added) added->target = strdup(name);
    if (!added || !added->target) {
        free(added);
        return RT_CRED_FAILED;
    }
    added->len = secret_len;
    if (secret_len) memcpy(added->secret, secret, secret_len);
    rt_store_cred_delete(target, target_len);
    pthread_mutex_lock(&g_test_lock);
    added->next = g_test_credentials;
    g_test_credentials = added;
    pthread_mutex_unlock(&g_test_lock);
    return RT_CRED_OK;
}

int32_t rt_store_cred_get(const uint8_t *target, size_t target_len, uint8_t *out, size_t cap, uint64_t *out_len) {
    char name[MAX_NAME];
    *out_len = 0;
    if (!to_name(target, target_len, name)) return RT_CRED_FAILED;
    if (!*rt_store_test_folder()) {
        uint8_t *secret = NULL;
        size_t len = 0;
        int32_t rc = rt_store_system_cred_get(name, &secret, &len);
        if (rc == RT_CRED_OK && len > cap) rc = RT_CRED_FAILED;
        if (rc == RT_CRED_OK) {
            if (len) memcpy(out, secret, len);
            *out_len = len;
        }
        if (secret) wipe(secret, len);
        free(secret);
        return rc;
    }
    pthread_mutex_lock(&g_test_lock);
    TestCredential *found = *test_credential(name);
    bool fits = found && found->len <= cap;
    if (fits) {
        memcpy(out, found->secret, found->len);
        *out_len = found->len;
    }
    pthread_mutex_unlock(&g_test_lock);
    return !found ? RT_CRED_NONE : fits ? RT_CRED_OK : RT_CRED_FAILED;
}
