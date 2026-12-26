// The credentials of teams.store in the Secret Service (GNOME Keyring, KWallet, KeePassXC) through libsecret, which is loaded when it
// is first needed: a program that is only looked at with `--demo` needs none. Without a service, setting fails, as with a locked
// Credential Manager; nothing is ever written to a file instead.
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../posix/credentials.h"

// The types of libsecret and GLib as far as they are used here.
typedef struct {
    const char *name;
    int type;  // 0 is a string
} Attribute;
typedef struct {
    const char *name;
    int flags;
    Attribute attributes[32];
    int reserved;
    void *more[7];
} Schema;
typedef struct {
    uint32_t domain;
    int code;
    char *message;
} Error;

static const Schema SCHEMA = {.name = "bloody-teams", .attributes = {{"target", 0}}};

static struct {
    int (*store)(const Schema *, const char *collection, const char *label, const char *password, void *cancel, Error **error, ...);
    char *(*lookup)(const Schema *, void *cancel, Error **error, ...);
    int (*clear)(const Schema *, void *cancel, Error **error, ...);
    void (*free_password)(char *);
    void (*free_error)(Error *);
    bool ready;
} g_lib;

static void load(void) {
    void *lib = dlopen("libsecret-1.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    g_lib.store = dlsym(lib, "secret_password_store_sync");
    g_lib.lookup = dlsym(lib, "secret_password_lookup_sync");
    g_lib.clear = dlsym(lib, "secret_password_clear_sync");
    g_lib.free_password = dlsym(lib, "secret_password_free");
    g_lib.free_error = dlsym(lib, "g_error_free");
    g_lib.ready = g_lib.store && g_lib.lookup && g_lib.clear && g_lib.free_password && g_lib.free_error;
}

static bool is_ready(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, load);
    return g_lib.ready;
}

static bool failed(Error *error) {
    if (error) g_lib.free_error(error);
    return error != NULL;
}

int32_t rt_store_system_cred_set(const char *target, const char *user, const uint8_t *secret, size_t len) {
    (void)user;  // part of the target already
    if (!is_ready() || (len && memchr(secret, 0, len))) return RT_CRED_FAILED;
    char *text = malloc(len + 1);
    if (!text) return RT_CRED_FAILED;
    if (len) memcpy(text, secret, len);
    text[len] = 0;
    Error *error = NULL;
    int stored = g_lib.store(&SCHEMA, "default", "Bloody Teams", text, NULL, &error, "target", target, NULL);
    explicit_bzero(text, len);
    free(text);
    return !failed(error) && stored ? RT_CRED_OK : RT_CRED_FAILED;
}

int32_t rt_store_system_cred_get(const char *target, uint8_t **secret, size_t *len) {
    *secret = NULL;
    *len = 0;
    if (!is_ready()) return RT_CRED_FAILED;
    Error *error = NULL;
    char *text = g_lib.lookup(&SCHEMA, NULL, &error, "target", target, NULL);
    if (failed(error)) return RT_CRED_FAILED;
    if (!text) return RT_CRED_NONE;
    size_t size = strlen(text);
    *secret = malloc(size + 1);
    if (*secret) memcpy(*secret, text, size);
    g_lib.free_password(text);
    if (!*secret) return RT_CRED_FAILED;
    *len = size;
    return RT_CRED_OK;
}

int32_t rt_store_system_cred_delete(const char *target) {
    if (!is_ready()) return RT_CRED_FAILED;
    Error *error = NULL;
    int removed = g_lib.clear(&SCHEMA, NULL, &error, "target", target, NULL);
    if (failed(error)) return RT_CRED_FAILED;
    return removed ? RT_CRED_OK : RT_CRED_NONE;
}
