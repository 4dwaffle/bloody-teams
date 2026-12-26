// Random bytes and SHA-256 from macOS and Linux. Exported names start with `rt_mcp_`.
#include <stddef.h>
#include <stdint.h>
#include <sys/random.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#endif

// Fills `out` from the system's generator; 0 on success.
int32_t rt_mcp_random(uint8_t *out, size_t length) {
    for (size_t at = 0; at < length; at += 256) {
        if (getentropy(out + at, length - at < 256 ? length - at : 256) != 0) return -1;
    }
    return 0;
}

// Writes the 32-byte SHA-256 of `bytes`; 0 on success.
int32_t rt_mcp_sha256(const uint8_t *bytes, size_t length, uint8_t *out, size_t capacity) {
    if (length > UINT32_MAX || capacity < 32) return -1;
#ifdef __APPLE__
    return CC_SHA256(bytes, (CC_LONG)length, out) ? 0 : -1;
#else
    return EVP_Digest(length ? bytes : (const uint8_t *)"", length, out, NULL, EVP_sha256(), NULL) == 1 ? 0 : -1;
#endif
}

// 1 when both have the same length and bytes. The time depends on the length only.
int32_t rt_mcp_equal(const uint8_t *left, size_t left_length, const uint8_t *right, size_t right_length) {
    if (left_length != right_length) return 0;
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < left_length; i++) difference |= left[i] ^ right[i];
    return difference == 0;
}

// There is no WSL here; the Blood side does not ask for it either.
int64_t rt_mcp_wsl(const uint8_t *command_line, size_t length, uint8_t *out, size_t capacity) {
    (void)command_line, (void)length, (void)out, (void)capacity;
    return -1;
}
