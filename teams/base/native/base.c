// Shim of teams.base: files built into the program and process state. What each system does itself is in `win/system.c` and
// `posix/system.c`.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include "../../store/native/posix/win_sync.h"
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "system.h"
#include "crypto/curve25519/internal.h"

// ---- Files built in ----

static const uint8_t f_icon[] = {
#embed "../../ui_kit/native/icon/bloody-teams-256.png"
};
static const uint8_t f_host_page[] = {
#embed "host_page.html"
};
// Regenerate the compressed catalogs with tools/pack-locales.py.
static const uint8_t f_ar[] = {
#embed "catalogs/ar.yml.gz"
};
static const uint8_t f_de[] = {
#embed "catalogs/de.yml.gz"
};
static const uint8_t f_en[] = {
#embed "../locales/en.yml"
};
static const uint8_t f_es[] = {
#embed "catalogs/es.yml.gz"
};
static const uint8_t f_fr[] = {
#embed "catalogs/fr.yml.gz"
};
static const uint8_t f_it[] = {
#embed "catalogs/it.yml.gz"
};
static const uint8_t f_ja[] = {
#embed "catalogs/ja.yml.gz"
};
static const uint8_t f_ko[] = {
#embed "catalogs/ko.yml.gz"
};
static const uint8_t f_nl[] = {
#embed "catalogs/nl.yml.gz"
};
static const uint8_t f_pl[] = {
#embed "catalogs/pl.yml.gz"
};
static const uint8_t f_pt_br[] = {
#embed "catalogs/pt-BR.yml.gz"
};
static const uint8_t f_sk[] = {
#embed "catalogs/sk.yml.gz"
};
static const uint8_t f_tr[] = {
#embed "catalogs/tr.yml.gz"
};
static const uint8_t f_uk[] = {
#embed "catalogs/uk.yml.gz"
};
static const uint8_t f_zh_cn[] = {
#embed "catalogs/zh-CN.yml.gz"
};
static const uint8_t f_zh_tw[] = {
#embed "catalogs/zh-TW.yml.gz"
};

typedef struct {
    const char *name;
    const uint8_t *bytes;
    size_t len;
} File;

#define FILE_OF(name, id) {name, id, sizeof id}

// 0 the icon, 1 the task dialog page, from 2 the catalogs by language code.
static const File g_files[] = {
    FILE_OF("icon", f_icon),   FILE_OF("host_page", f_host_page),
    FILE_OF("ar", f_ar),       FILE_OF("de", f_de),
    FILE_OF("en", f_en),       FILE_OF("es", f_es),
    FILE_OF("fr", f_fr),       FILE_OF("it", f_it),
    FILE_OF("ja", f_ja),       FILE_OF("ko", f_ko),
    FILE_OF("nl", f_nl),       FILE_OF("pl", f_pl),
    FILE_OF("pt-BR", f_pt_br), FILE_OF("sk", f_sk),
    FILE_OF("tr", f_tr),       FILE_OF("uk", f_uk),
    FILE_OF("zh-CN", f_zh_cn), FILE_OF("zh-TW", f_zh_tw),
};

uint32_t rt_base_file_count(void) { return sizeof g_files / sizeof *g_files; }

static uint64_t copy_out(const void *bytes, size_t len, uint8_t *out, size_t cap) {
    if (len <= cap && len) memcpy(out, bytes, len);
    return len;
}

uint64_t rt_base_file_name(uint32_t i, uint8_t *out, size_t cap) {
    return copy_out(g_files[i].name, strlen(g_files[i].name), out, cap);
}
uint64_t rt_base_file_len(uint32_t i) { return g_files[i].len; }
void rt_base_file_copy(uint32_t i, uint8_t *out, size_t cap) { copy_out(g_files[i].bytes, g_files[i].len, out, cap); }

// ---- Process state: texts and flags other packages read at any time ----

#define RT_TEXTS 8
static SRWLOCK g_state_lock = SRWLOCK_INIT;
static struct {
    char *text;
    size_t len;
} g_texts[RT_TEXTS];
static volatile LONG64 g_numbers[RT_TEXTS];

// False when `once` is asked for and the slot is already set.
bool rt_base_text_set(uint32_t slot, const uint8_t *text, size_t len, bool once) {
    AcquireSRWLockExclusive(&g_state_lock);
    bool set = !(once && g_texts[slot].text);
    char *copy = set ? malloc(len + 1) : NULL;
    if (copy) {
        if (len) memcpy(copy, text, len);
        free(g_texts[slot].text);
        g_texts[slot].text = copy;
        g_texts[slot].len = len;
    }
    ReleaseSRWLockExclusive(&g_state_lock);
    return copy != NULL;
}

// The length, -1 when it was never set.
int64_t rt_base_text_get(uint32_t slot, uint8_t *out, size_t cap) {
    AcquireSRWLockShared(&g_state_lock);
    int64_t len = g_texts[slot].text ? (int64_t)copy_out(g_texts[slot].text, g_texts[slot].len, out, cap) : -1;
    ReleaseSRWLockShared(&g_state_lock);
    return len;
}

void rt_base_number_set(uint32_t slot, int64_t value) { InterlockedExchange64(&g_numbers[slot], value); }
int64_t rt_base_number_get(uint32_t slot) { return InterlockedCompareExchange64(&g_numbers[slot], 0, 0); }

// ---- Hashes and signatures ----

bool rt_base_sha256(const uint8_t *bytes, size_t len, uint8_t *out, size_t cap) {
    return cap == 32 && rt_base_hash(false, (const uint8_t *const[]){bytes, NULL, NULL}, (const size_t[]){len, 0, 0}, out, 32);
}

// What the curve code of ring needs from outside: 0 when equal, without an early end.
int CRYPTO_memcmp(const void *a, const void *b, size_t len) {
    const uint8_t *x = a, *y = b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= x[i] ^ y[i];
    return diff;
}

int x25519_ge_frombytes_vartime(ge_p3 *h, const uint8_t s[32]);
void x25519_sc_reduce(uint8_t s[64]);
void x25519_fe_invert(fe *out, const fe *z);
void x25519_fe_mul_ttt(fe *h, const fe *f, const fe *g);
void x25519_fe_neg(fe *f);
void x25519_fe_tobytes(uint8_t s[32], const fe *h);
void x25519_ge_double_scalarmult_vartime(ge_p2 *r, const uint8_t *a, const ge_p3 *A, const uint8_t *b);

// Ed25519 as `ring` checks it, with the curve code of `ring` and SHA-512 of the system.
bool rt_base_ed25519_verify(const uint8_t *key, size_t key_len, const uint8_t *message, size_t len, const uint8_t *signature,
                            size_t signature_len) {
    if (key_len != 32 || signature_len != 64) return false;
    // S must be below the order of the group, or one signature would have several forms.
    static const uint8_t order[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                      0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                                      0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};
    bool below = false;
    for (int i = 31; i >= 0 && !below; i--) {
        if (signature[32 + i] > order[i]) return false;
        below = signature[32 + i] < order[i];
    }
    if (!below) return false;
    ge_p3 a;
    if (!x25519_ge_frombytes_vartime(&a, key)) return false;
    x25519_fe_neg(&a.X);
    x25519_fe_neg(&a.T);
    uint8_t digest[64];
    if (!rt_base_hash(true, (const uint8_t *const[]){signature, key, message}, (const size_t[]){32, 32, len}, digest, 64))
        return false;
    x25519_sc_reduce(digest);
    ge_p2 r;
    x25519_ge_double_scalarmult_vartime(&r, digest, &a, signature + 32);
    fe recip, x, y;
    x25519_fe_invert(&recip, &r.Z);
    x25519_fe_mul_ttt(&x, &r.X, &recip);
    x25519_fe_mul_ttt(&y, &r.Y, &recip);
    uint8_t encoded[32], x_bytes[32];
    x25519_fe_tobytes(encoded, &y);
    x25519_fe_tobytes(x_bytes, &x);
    encoded[31] ^= (uint8_t)((x_bytes[0] & 1) << 7);
    return memcmp(encoded, signature, 32) == 0;
}

// ---- Hangs ----

// Whether a stall is to be reported: once, when the heartbeat is `threshold` old, and again only after
// the heart beat in between. `age` below 0 means there was no heartbeat yet.
bool rt_base_stall_observe(int64_t threshold, int64_t age, bool *reported) {
    if (age < 0) return false;
    if (age < threshold) {
        *reported = false;
        return false;
    }
    if (*reported) return false;
    *reported = true;
    return true;
}
