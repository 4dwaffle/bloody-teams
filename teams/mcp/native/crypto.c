// Random bytes and SHA-256 from Windows CNG. Exported names start with `rt_mcp_`.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <limits.h>
#include <stdint.h>

// Fills `out` from the system's generator; 0 on success.
int32_t rt_mcp_random(uint8_t *out, size_t length) {
    if (length > ULONG_MAX) return -1;
    return (int32_t)BCryptGenRandom(NULL, out, (ULONG)length, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

// Writes the 32-byte SHA-256 of `bytes`; 0 on success.
int32_t rt_mcp_sha256(const uint8_t *bytes, size_t length, uint8_t *out, size_t capacity) {
    if (length > ULONG_MAX || capacity < 32) return -1;
    return (int32_t)BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)bytes, (ULONG)length, out, 32);
}

// 1 when both have the same length and bytes. The time depends on the length only.
int32_t rt_mcp_equal(const uint8_t *left, size_t left_length, const uint8_t *right, size_t right_length) {
    if (left_length != right_length) return 0;
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < left_length; i++) difference |= left[i] ^ right[i];
    return difference == 0;
}
