// What the calendar clients take from Windows: a hash from CNG and the name of the time zone from ICU.
#include <windows.h>
#include <bcrypt.h>
#include <icu.h>
#include <stddef.h>
#include <stdint.h>

// SHA-256 of `data` into the 32 bytes of `out`; 0 when it worked.
int32_t rt_chatsvc_sha256(const uint8_t *data, size_t len, uint8_t *out, size_t out_len) {
    if (out_len != 32 || len > MAXDWORD) return -1;
    static uint8_t empty;
    PUCHAR input = len == 0 ? &empty : (PUCHAR)data;
    return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, input, (ULONG)len, out, (ULONG)out_len) == 0 ? 0 : -1;
}

// The IANA name of the computer's time zone as ASCII into `out`; its length, or -1.
int32_t rt_chatsvc_time_zone(uint8_t *out, size_t out_len) {
    UChar name[128];
    UErrorCode status = U_ZERO_ERROR;
    int32_t len = ucal_getHostTimeZone(name, 128, &status);
    if (U_FAILURE(status) || len <= 0 || len > 128 || (size_t)len > out_len) return -1;
    for (int32_t i = 0; i < len; i++) {
        if (name[i] == 0 || name[i] > 126) return -1;
        out[i] = (uint8_t)name[i];
    }
    return len;
}
