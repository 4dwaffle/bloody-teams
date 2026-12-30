// Compiled and run by `patch_tests.blood`.
#ifdef __linux__
#define _POSIX_C_SOURCE 200809L
#endif
#include "ui_first_picture.h"
static uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
#define NEED(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    uint32_t s = 7u;
    for (int round = 0; round < 400; round++) {
        uint32_t w = 1u + rnd(&s) % 90u, h = 1u + rnd(&s) % 60u, colors = 1u + rnd(&s) % 5u, wild = rnd(&s) % 3u;
        uint32_t *px = malloc((size_t)w * h * 4u);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint32_t r = rnd(&s) % 12u;
            px[i] = wild == 2u ? rnd(&s) : r < 7u && i ? px[i - 1u] : r < 11u && i >= w ? px[i - w] : 0xFF000000u + rnd(&s) % colors;
        }
        UiPictureHead head = { .px_w = w, .px_h = h, .scale_milli = 1500u, .ui_scale_milli = 1000u, .place = { -5, 6, 7, 8, 1 } };
        NEED(ui_picture_key(head.key, (const uint8_t *)"key", 3u));
        size_t len = 0u;
        uint8_t *file = ui_picture_write(head, px, &len);
        NEED(file && len >= sizeof(head) && len <= sizeof(head) + ((size_t)w * h * 2u + 2u) * 4u);
        UiPicture *back = ui_picture_read(file, len, (const uint8_t *)"key", 3u);
        NEED(back && back->head.place[0] == -5 && back->head.place[4] == 1);
        NEED(memcmp(back->pixels, px, (size_t)w * h * 4u) == 0);
        ui_picture_free(back);
        NEED(!ui_picture_read(file, len, (const uint8_t *)"other", 5u));
        for (size_t cut = 0; cut < len; cut += 1u + len / 40u) NEED(!ui_picture_read(file, cut, (const uint8_t *)"key", 3u));
        // Whatever stands in the words, unpacking stays inside the picture and the file. On macOS the address sanitizer looks.
        uint32_t *words = (uint32_t *)(void *)(file + sizeof(head));
        size_t n = (len - sizeof(head)) / 4u;
        uint32_t *out = malloc((size_t)w * h * 4u);
        for (int k = 0; k < 20; k++) { words[rnd(&s) % n] = rnd(&s) << (rnd(&s) % 9u); (void)ui_picture_unpack(words, n, w, h, out); }
        NEED(!ui_picture_read(file, len, (const uint8_t *)"key", 3u));
        free(out); free(file); free(px);
    }
    // Words that mean nothing: a fourth kind, a row above the first, a run of none, one that is too long.
    uint32_t out[6], bad[4] = { UI_PICTURE_WORD(3u, 6u), UI_PICTURE_WORD(UI_PICTURE_ABOVE, 6u), UI_PICTURE_WORD(UI_PICTURE_AGAIN, 0u), UI_PICTURE_WORD(UI_PICTURE_AS_IS, 7u) };
    for (int i = 0; i < 4; i++) NEED(!ui_picture_unpack(&bad[i], 1u, 3u, 2u, out));
    // Heads that fit their check but not the world.
    uint32_t six[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
    for (int i = 0; i < 6; i++) {
        UiPictureHead h = { .px_w = 3u, .px_h = 2u, .scale_milli = 1000u, .ui_scale_milli = 1000u, .place = { 0, 0, 3, 2, 0 } };
        NEED(ui_picture_key(h.key, (const uint8_t *)"key", 3u));
        if (i == 1) h.place[0] = INT32_MAX;
        if (i == 2) h.place[2] = 0;
        if (i == 3) h.scale_milli = 1u;
        if (i == 4) h.ui_scale_milli = 9000u;
        if (i == 5) h.place[3] = INT32_MIN;
        size_t len = 0u;
        uint8_t *file = ui_picture_write(h, six, &len);
        UiPicture *p = ui_picture_read(file, len, (const uint8_t *)"key", 3u);
        NEED((p != NULL) == (i == 0));
        ui_picture_free(p);
        free(file);
    }
#ifndef _WIN32
    UiPictureHead kept = { .px_w = 3u, .px_h = 2u, .scale_milli = 1000u, .ui_scale_milli = 1000u, .place = { 0, 0, 3, 2, 0 } };
    NEED(ui_picture_key(kept.key, (const uint8_t *)"key", 3u));
    char name[] = "/tmp/first-picture-XXXXXX";
    int fd = mkstemp(name);
    NEED(fd >= 0 && close(fd) == 0);
    NEED(ui_picture_save((const uint8_t *)name, strlen(name), kept, six));
    UiPicture *loaded = ui_picture_load((const uint8_t *)name, strlen(name), (const uint8_t *)"key", 3u);
    NEED(loaded && memcmp(loaded->pixels, six, sizeof(six)) == 0);
    ui_picture_free(loaded);
    NEED(unlink(name) == 0);
    NEED(!ui_picture_load((const uint8_t *)name, strlen(name), (const uint8_t *)"key", 3u));
#endif
    uint8_t key[UI_PICTURE_KEY_CAP], big[UI_PICTURE_KEY_CAP] = { 1 };
    NEED(!ui_picture_key(key, big, sizeof(big)) && !ui_picture_key(key, big, 0u));
    puts("ok");
    return 0;
}
