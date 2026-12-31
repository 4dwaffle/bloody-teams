// The first picture of a window (bloody-teams patch): the pixels a window showed last, kept in a file. The next start shows them as soon as it
// has a window, while the program reads its state and the graphics device opens. The first real frame then takes their place.
//
// The file is written and read by the same computer, but it may be cut off or from another version, so nothing in it is believed: every
// length is checked, and a file that does not fit in one place is no picture.
#ifndef UI_FIRST_PICTURE_H
#define UI_FIRST_PICTURE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UI_PICTURE_MAGIC   0x31504642u // "BFP1"
#define UI_PICTURE_KEY_CAP 64u
#define UI_PICTURE_MAX_DIM 16384u
#define UI_PICTURE_MAX_PIXELS (48u * 1024u * 1024u) // so that no file gets to the 256 MB that are read at most

typedef struct UiPictureHead {
    uint32_t magic;
    uint32_t px_w, px_h;
    uint32_t scale_milli;    // pixels for each point, without the zoom
    uint32_t ui_scale_milli; // the zoom
    int32_t  place[5];       // as blood_ui_window_placement gives it
    uint32_t bar;            // macOS: the height of the title bar the program draws, in points, for the traffic lights in it
    uint32_t words;          // how many words of pixels follow
    uint32_t check;          // over all words and the fields above
    uint8_t  key[UI_PICTURE_KEY_CAP]; // what the program says the picture belongs to, filled up with zeros
} UiPictureHead;

typedef struct UiPicture {
    UiPictureHead head;
    uint32_t     *pixels; // BGRA, top down, without gaps
} UiPicture;

static inline uint32_t ui_picture_check(const UiPictureHead *h, const uint32_t *words, size_t n) {
    UiPictureHead c = *h;
    c.check = 0u;
    uint32_t v = 2166136261u;
    uint32_t f[sizeof(c) / 4u];
    memcpy(f, &c, sizeof(f));
    for (size_t i = 0; i < sizeof(c) / 4u; i++) v = (v ^ f[i]) * 16777619u;
    for (size_t i = 0; i < n; i++) v = (v ^ words[i]) * 16777619u;
    return v;
}

static inline bool ui_picture_key(uint8_t out[UI_PICTURE_KEY_CAP], const uint8_t *key, uint64_t len) {
    if (!key || len == 0u || len >= UI_PICTURE_KEY_CAP) return false;
    memset(out, 0, UI_PICTURE_KEY_CAP);
    memcpy(out, key, (size_t)len);
    return true;
}

// A word says what comes next and for how many pixels: the same as in the row above, one pixel again and again, or pixels as they are.
// A window is mostly plain areas, so this is small, and quicker to undo than any real compression.
#define UI_PICTURE_ABOVE 0u
#define UI_PICTURE_AGAIN 1u
#define UI_PICTURE_AS_IS 2u
#define UI_PICTURE_WORD(kind, n) (((uint32_t)(kind) << 30) | (uint32_t)(n))

// `out` has room for `n * 2 + 2` words, more than any picture takes.
static inline size_t ui_picture_pack(const uint32_t *px, uint32_t w, uint32_t h, uint32_t *out) {
    size_t n = (size_t)w * h, i = 0, o = 0, plain = 0; // `plain`: how many pixels before `i` still have to be written as they are
    while (i < n) {
        size_t above = 0, again = 1;
        if (i >= w) while (i + above < n && px[i + above] == px[i + above - w]) above++;
        while (i + again < n && px[i + again] == px[i]) again++;
        bool use_above = above >= 4u && above >= again;
        if (!use_above && again < 4u) {
            i++;
            plain++;
            if (i < n) continue;
        }
        if (plain > 0u) {
            size_t from = i - plain;
            out[o++] = UI_PICTURE_WORD(UI_PICTURE_AS_IS, plain);
            memcpy(out + o, px + from, plain * 4u);
            o += plain;
            plain = 0;
        }
        if (i >= n) break;
        if (use_above) {
            out[o++] = UI_PICTURE_WORD(UI_PICTURE_ABOVE, above);
            i += above;
        } else {
            out[o++] = UI_PICTURE_WORD(UI_PICTURE_AGAIN, again);
            out[o++] = px[i];
            i += again;
        }
    }
    return o;
}

static inline bool ui_picture_unpack(const uint32_t *in, size_t words, uint32_t w, uint32_t h, uint32_t *px) {
    size_t n = (size_t)w * h, i = 0, at = 0;
    while (at < words) {
        uint32_t kind = in[at] >> 30;
        size_t run = in[at] & 0x3FFFFFFFu;
        at++;
        if (run == 0u || run > n - i) return false;
        if (kind == UI_PICTURE_ABOVE) {
            if (i < w) return false;
            // A run longer than a row repeats what it has just written.
            for (size_t left = run; left > 0u;) {
                size_t part = left < w ? left : w;
                memcpy(px + i, px + i - w, part * 4u);
                i += part;
                left -= part;
            }
        } else if (kind == UI_PICTURE_AGAIN) {
            if (at >= words) return false;
            uint32_t c = in[at++];
            for (size_t k = 0; k < run; k++) px[i + k] = c;
            i += run;
        } else if (kind == UI_PICTURE_AS_IS) {
            if (run > words - at) return false;
            memcpy(px + i, in + at, run * 4u);
            at += run;
            i += run;
        } else {
            return false;
        }
    }
    return i == n;
}

static inline void ui_picture_free(UiPicture *p) {
    if (!p) return;
    free(p->pixels);
    free(p);
}

// The whole file is in `data`, of `len` bytes. NULL when it is no picture for `key`.
static inline UiPicture *ui_picture_read(const uint8_t *data, size_t len, const uint8_t *key, uint64_t key_len) {
    UiPictureHead h;
    uint8_t want[UI_PICTURE_KEY_CAP];
    if (!data || len < sizeof(h) || !ui_picture_key(want, key, key_len)) return NULL;
    memcpy(&h, data, sizeof(h));
    if (h.magic != UI_PICTURE_MAGIC || memcmp(h.key, want, sizeof(want)) != 0) return NULL;
    if (h.px_w == 0u || h.px_h == 0u || h.px_w > UI_PICTURE_MAX_DIM || h.px_h > UI_PICTURE_MAX_DIM) return NULL;
    if ((uint64_t)h.px_w * h.px_h > UI_PICTURE_MAX_PIXELS) return NULL;
    // A place far from any screen; its sums must not overflow either.
    for (int i = 0; i < 4; i++) if (h.place[i] < -1000000 || h.place[i] > 1000000) return NULL;
    if (h.place[2] < 1 || h.place[3] < 1) return NULL;
    if (h.scale_milli < 500u || h.scale_milli > 8000u || h.ui_scale_milli < 500u || h.ui_scale_milli > 4000u) return NULL;
    if ((len - sizeof(h)) % 4u != 0u || (len - sizeof(h)) / 4u != h.words) return NULL;
    // `data` comes from malloc and the head has whole words, so this is aligned.
    const uint32_t *words = (const uint32_t *)(const void *)(data + sizeof(h));
    if (ui_picture_check(&h, words, h.words) != h.check) return NULL;
    UiPicture *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->head = h;
    p->pixels = malloc((size_t)h.px_w * h.px_h * 4u);
    if (!p->pixels || !ui_picture_unpack(words, h.words, h.px_w, h.px_h, p->pixels)) {
        ui_picture_free(p);
        return NULL;
    }
    return p;
}

// Fills in `words` and `check` and gives the bytes of the file, for the caller to free.
static inline uint8_t *ui_picture_write(UiPictureHead h, const uint32_t *px, size_t *len) {
    size_t n = (size_t)h.px_w * h.px_h;
    if (n == 0u || n > UI_PICTURE_MAX_PIXELS || h.px_w > UI_PICTURE_MAX_DIM || h.px_h > UI_PICTURE_MAX_DIM) return NULL;
    uint8_t *data = malloc(sizeof(h) + (n * 2u + 2u) * 4u);
    if (!data) return NULL;
    uint32_t *words = (uint32_t *)(void *)(data + sizeof(h));
    h.magic = UI_PICTURE_MAGIC;
    h.words = (uint32_t)ui_picture_pack(px, h.px_w, h.px_h, words);
    h.check = ui_picture_check(&h, words, h.words);
    memcpy(data, &h, sizeof(h));
    *len = sizeof(h) + (size_t)h.words * 4u;
    return data;
}

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static inline bool ui_picture_path(char out[1024], const uint8_t *path, uint64_t len, const char *end) {
    if (!path || len == 0u || len > 1000u || memchr(path, 0, (size_t)len)) return false;
    memcpy(out, path, (size_t)len);
    strcpy(out + len, end);
    return true;
}

static inline UiPicture *ui_picture_load(const uint8_t *path, uint64_t path_len, const uint8_t *key, uint64_t key_len) {
    char file[1024];
    if (!ui_picture_path(file, path, path_len, "")) return NULL;
    int fd = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    UiPicture *p = NULL;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < (off_t)256 * 1024 * 1024) {
        size_t size = (size_t)st.st_size, got = 0u;
        uint8_t *data = malloc(size);
        while (data && got < size) {
            ssize_t n = read(fd, data + got, size - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (data && got == size) p = ui_picture_read(data, size, key, key_len);
        free(data);
    }
    close(fd);
    return p;
}

// Only the user may read it: it shows messages.
static inline bool ui_picture_save(const uint8_t *path, uint64_t path_len, UiPictureHead h, const uint32_t *px) {
    char file[1024], part[1024];
    if (!ui_picture_path(file, path, path_len, "") || !ui_picture_path(part, path, path_len, ".part")) return false;
    size_t len = 0u, put = 0u;
    uint8_t *data = ui_picture_write(h, px, &len);
    if (!data) return false;
    (void)unlink(part);
    int fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    while (fd >= 0 && put < len) {
        ssize_t n = write(fd, data + put, len - put);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        put += (size_t)n;
    }
    free(data);
    if (fd < 0) return false;
    bool ok = close(fd) == 0 && put == len && rename(part, file) == 0;
    if (!ok) (void)unlink(part);
    return ok;
}
#endif

#endif
