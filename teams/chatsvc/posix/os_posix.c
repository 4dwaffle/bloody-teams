// What the calendar clients take from macOS and Linux: a hash and the name of the time zone.
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#endif

// SHA-256 of `data` into the 32 bytes of `out`; 0 when it worked.
int32_t rt_chatsvc_sha256(const uint8_t *data, size_t len, uint8_t *out, size_t out_len) {
    if (out_len != 32 || len > UINT32_MAX) return -1;
#ifdef __APPLE__
    return CC_SHA256(data, (CC_LONG)len, out) ? 0 : -1;
#else
    return EVP_Digest(len ? data : (const uint8_t *)"", len, out, NULL, EVP_sha256(), NULL) == 1 ? 0 : -1;
#endif
}

static int32_t give(const char *name, uint8_t *out, size_t out_len) {
    size_t len = strlen(name);
    if (len == 0 || len > 127 || len > out_len || *name == '/') return -1;
    for (size_t i = 0; i < len; i++) if (name[i] <= 32 || name[i] > 126) return -1;
    memcpy(out, name, len);
    return (int32_t)len;
}

// The IANA name of the computer's time zone as ASCII into `out`; its length, or -1.
int32_t rt_chatsvc_time_zone(uint8_t *out, size_t out_len) {
    static const char folder[] = "/zoneinfo/";
    const char *named = getenv("TZ");
    if (named && *named == ':') named++;
    // Only a name; a rule such as `CET-1CEST` has none.
    if (named && strchr(named, '/') && *named != '/') return give(named, out, out_len);
    if (named && strcmp(named, "UTC") == 0) return give(named, out, out_len);
    char path[PATH_MAX], text[256] = "";
    if (realpath("/etc/localtime", path)) {
        char *at = strstr(path, folder);
#ifdef __APPLE__
        // The files lie in a folder with the version of the data: `zoneinfo.default/Europe/Prague`.
        if (!at && (at = strstr(path, "/zoneinfo."))) at = strchr(at + 1, '/');
        else if (at) at += sizeof folder - 2;
        if (at) return give(at + 1, out, out_len);
#else
        if (at) return give(at + sizeof folder - 1, out, out_len);
#endif
    }
    // Some distributions copy the file instead of linking it.
    FILE *file = fopen("/etc/timezone", "r");
    if (file) {
        if (fgets(text, sizeof text, file)) text[strcspn(text, "\n")] = 0;
        fclose(file);
    }
    return give(*text ? text : "UTC", out, out_len);
}
