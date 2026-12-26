// Decodes pictures for the screens on macOS and Linux, with the codecs of `teams/image/native`. Every frame comes out as straight-alpha
// RGBA8 at the full size of the picture; the frames of an animated GIF are put together here.
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../../image/native/posix/raster.h"

#define MAX_EDGE 16384u
#define MAX_FRAMES 512u
#define MAX_BYTES (256u * 1024u * 1024u)

typedef struct {
    uint32_t w, h, frames, format;
    uint32_t full_w, full_h;  // before it was scaled down
    uint8_t *pixels;          // frames * w * h * 4
    uint32_t delays[MAX_FRAMES];
} Picture;

enum { FMT_OTHER, FMT_PNG, FMT_JPEG, FMT_BMP, FMT_GIF, FMT_WEBP };

static uint32_t format_of(int raster) {
    switch (raster) {
    case RASTER_PNG: return FMT_PNG;
    case RASTER_JPEG: return FMT_JPEG;
    case RASTER_GIF: return FMT_GIF;
    case RASTER_WEBP: return FMT_WEBP;
    case RASTER_BMP: return FMT_BMP;
    default: return FMT_OTHER;
    }
}

// Each new pixel is the mean of the area it stands for, weighted by alpha.
static uint8_t *scale_down(const uint8_t *from, uint32_t w, uint32_t h, uint32_t tw, uint32_t th) {
    uint8_t *out = malloc((size_t)tw * th * 4);
    float *row = malloc((size_t)tw * 4 * sizeof *row), *sum = calloc((size_t)tw * 4, sizeof *sum);
    double kx = (double)w / tw, ky = (double)h / th;
    if (!out || !row || !sum) {
        free(out);
        out = NULL;
    }
    uint32_t ty = 0;
    for (uint32_t y = 0; out && y < h && ty < th; y++) {
        memset(row, 0, (size_t)tw * 4 * sizeof *row);
        for (uint32_t tx = 0; tx < tw; tx++) {
            double left = tx * kx, right = left + kx;
            float *to = row + (size_t)tx * 4;
            for (uint32_t x = (uint32_t)left; x < w && x < right; x++) {
                double part = (x + 1 < right ? x + 1 : right) - (x > left ? x : left);
                const uint8_t *p = from + ((size_t)y * w + x) * 4;
                float a = (float)part * p[3];
                to[0] += p[0] * a, to[1] += p[1] * a, to[2] += p[2] * a, to[3] += a;
            }
        }
        // The row may lie across the border of two new ones.
        for (double top = y, bottom = y + 1.0; top < bottom && ty < th;) {
            double end = (ty + 1) * ky;
            if (ty + 1 == th) end = h;
            double until = end < bottom ? end : bottom;
            float part = (float)(until - top);
            for (size_t i = 0; i < (size_t)tw * 4; i++) sum[i] += row[i] * part;
            top = until;
            if (until < end) break;
            uint8_t *line = out + (size_t)ty * tw * 4;
            for (uint32_t x = 0; x < tw; x++) {
                const float *s = sum + (size_t)x * 4;
                for (int c = 0; c < 3; c++) line[x * 4 + (uint32_t)c] = s[3] > 0 ? (uint8_t)(s[c] / s[3] + 0.5f) : 0;
                line[x * 4 + 3] = (uint8_t)(s[3] / (float)(kx * ky) + 0.5f);
            }
            memset(sum, 0, (size_t)tw * 4 * sizeof *sum);
            ty++;
        }
    }
    free(row);
    free(sum);
    return out;
}

// Turns the picture as the camera noted it. From the fifth way on, the sides change places.
static uint8_t *turned(uint8_t *from, uint32_t *w, uint32_t *h, int way) {
    if (way <= 1) return from;
    uint32_t sw = *w, sh = *h, tw = way >= 5 ? sh : sw, th = way >= 5 ? sw : sh;
    uint32_t *out = malloc((size_t)tw * th * 4);
    if (!out) return from;
    for (uint32_t y = 0; y < sh; y++) {
        for (uint32_t x = 0; x < sw; x++) {
            uint32_t tx = x, ty = y;
            switch (way) {
            case 2: tx = sw - 1 - x; break;
            case 3: tx = sw - 1 - x, ty = sh - 1 - y; break;
            case 4: ty = sh - 1 - y; break;
            case 5: tx = y, ty = x; break;
            case 6: tx = sh - 1 - y, ty = x; break;
            case 7: tx = sh - 1 - y, ty = sw - 1 - x; break;
            case 8: tx = y, ty = sw - 1 - x; break;
            }
            memcpy(&out[(size_t)ty * tw + tx], from + ((size_t)y * sw + x) * 4, 4);
        }
    }
    free(from);
    *w = tw;
    *h = th;
    return (uint8_t *)out;
}

static bool read_still(int raster, const uint8_t *data, size_t len, uint32_t edge, Picture *p) {
    uint8_t *px = raster_decode(raster, data, len, edge, &p->w, &p->h, &p->full_w, &p->full_h);
    if (!px) return false;
    uint32_t longer = p->w > p->h ? p->w : p->h;
    if (edge && longer > edge) {
        double k = (double)edge / (p->full_w > p->full_h ? p->full_w : p->full_h);
        uint32_t tw = (uint32_t)(p->full_w * k + 0.5), th = (uint32_t)(p->full_h * k + 0.5);
        uint8_t *small = scale_down(px, p->w, p->h, tw ? tw : 1, th ? th : 1);
        free(px);
        if (!small) return false;
        px = small;
        p->w = tw ? tw : 1;
        p->h = th ? th : 1;
    }
    int way = raster == RASTER_JPEG ? raster_orientation(data, len) : 1;
    px = turned(px, &p->w, &p->h, way);
    if (way >= 5) {
        uint32_t w = p->full_w;
        p->full_w = p->full_h;
        p->full_h = w;
    }
    p->pixels = px;
    p->frames = 1;
    return p->w <= MAX_EDGE && p->h <= MAX_EDGE && (uint64_t)p->w * p->h * 4 <= MAX_BYTES;
}

static void clear_rect(uint8_t *canvas, uint32_t cw, uint32_t ch, const GifFrame *f) {
    for (uint32_t r = f->y; r < ch && r < f->y + f->h && f->x < cw; r++) {
        uint32_t n = f->w < cw - f->x ? f->w : cw - f->x;
        memset(canvas + ((size_t)r * cw + f->x) * 4, 0, (size_t)n * 4);
    }
}

static void draw_over(uint8_t *canvas, uint32_t cw, uint32_t ch, const uint8_t *px, const GifFrame *f) {
    for (uint32_t r = 0; r < f->h && f->y + r < ch; r++) {
        for (uint32_t c = 0; c < f->w && f->x + c < cw; c++) {
            const uint8_t *s = px + ((size_t)r * f->w + c) * 4;
            if (s[3]) memcpy(canvas + ((size_t)(f->y + r) * cw + f->x + c) * 4, s, 4);
        }
    }
}

static bool read_animation(const uint8_t *data, size_t len, Picture *p) {
    Gif gif;
    if (!gif_open(&gif, data, len) || !gif.w || !gif.h || gif.w > MAX_EDGE || gif.h > MAX_EDGE) {
        gif_close(&gif);
        return false;
    }
    uint64_t one = (uint64_t)gif.w * gif.h * 4;
    uint32_t count = gif.count > MAX_FRAMES ? MAX_FRAMES : gif.count, done = 0;
    if (one * count > MAX_BYTES) count = (uint32_t)(MAX_BYTES / one);
    p->pixels = count ? malloc((size_t)(one * count)) : NULL;
    uint8_t *canvas = calloc(1, (size_t)one), *before = malloc((size_t)one);
    for (uint32_t i = 0; p->pixels && canvas && before && i < count; i++) {
        const GifFrame *f = &gif.frames[i];
        uint64_t bytes = (uint64_t)f->w * f->h * 4;
        uint8_t *px = bytes <= MAX_BYTES ? malloc((size_t)bytes) : NULL;
        if (!px || !gif_frame(&gif, i, px)) {
            free(px);
            break;
        }
        if (f->disposal == 3) memcpy(before, canvas, (size_t)one);
        draw_over(canvas, gif.w, gif.h, px, f);
        free(px);
        memcpy(p->pixels + one * i, canvas, (size_t)one);
        p->delays[i] = f->delay * 10;
        if (f->disposal == 2) clear_rect(canvas, gif.w, gif.h, f);
        else if (f->disposal == 3) memcpy(canvas, before, (size_t)one);
        done = i + 1;
    }
    free(canvas);
    free(before);
    p->w = p->full_w = gif.w;
    p->h = p->full_h = gif.h;
    p->frames = done;
    gif_close(&gif);
    return done > 0;
}

// 0 when the bytes are no picture the system can read. `edge` limits the longer side of a still picture.
uint64_t rt_ui_kit_image_open(const uint8_t *data, uint64_t len, uint64_t edge) {
    if (!data || len == 0 || len > INT32_MAX) return 0;
    Picture *p = calloc(1, sizeof *p);
    if (!p) return 0;
    int raster = raster_format(data, len);
    p->format = format_of(raster);
    if (raster == RASTER_GIF ? read_animation(data, len, p) : read_still(raster, data, len, (uint32_t)(edge > MAX_EDGE ? MAX_EDGE : edge), p))
        return (uint64_t)(uintptr_t)p;
    free(p->pixels);
    free(p);
    return 0;
}

// out = width, height, frames, format (0 other, 1 PNG, 2 JPEG, 3 BMP, 4 GIF, 5 WebP), and the width and height of the original.
void rt_ui_kit_image_info(uint64_t picture, uint32_t *out, uint64_t cap) {
    const Picture *p = (const Picture *)(uintptr_t)picture;
    if (!p || cap < 4) return;
    out[0] = p->w, out[1] = p->h, out[2] = p->frames, out[3] = p->format;
    if (cap >= 6) out[4] = p->full_w, out[5] = p->full_h;
}

// Copies one frame and answers how long it shows, in milliseconds.
uint64_t rt_ui_kit_image_frame(uint64_t picture, uint64_t ix, uint8_t *out, uint64_t cap) {
    const Picture *p = (const Picture *)(uintptr_t)picture;
    if (!p || ix >= p->frames) return 0;
    uint64_t one = (uint64_t)p->w * p->h * 4;
    if (cap >= one) memcpy(out, p->pixels + one * ix, (size_t)one);
    return p->delays[ix];
}

void rt_ui_kit_image_close(uint64_t picture) {
    Picture *p = (Picture *)(uintptr_t)picture;
    if (!p) return;
    free(p->pixels);
    free(p);
}

// Encodes RGBA8 as PNG into `out`; answers the length, or the length it needs when `cap` is short.
uint64_t rt_ui_kit_png(const uint8_t *rgba, uint64_t len, uint64_t w, uint64_t h, uint8_t *out, uint64_t cap) {
    if (!rgba || w == 0 || h == 0 || w > MAX_EDGE || h > MAX_EDGE || len < w * h * 4) return 0;
    size_t size = 0;
    uint8_t *file = raster_encode(RASTER_PNG, true, 1, rgba, (uint32_t)w, (uint32_t)h, &size);
    if (!file) return 0;
    if (size <= cap) memcpy(out, file, size);
    free(file);
    return size;
}
