// The calls of teams.image on macOS and Linux, and what both decoders share: formats, GIF and the rotation of a camera. The caller has
// read the header and checked every size before.
#include "raster.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

int raster_format(const uint8_t *b, size_t len) {
    if (len >= 8 && memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0) return RASTER_PNG;
    if (len >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return RASTER_JPEG;
    if (len >= 6 && (memcmp(b, "GIF87a", 6) == 0 || memcmp(b, "GIF89a", 6) == 0)) return RASTER_GIF;
    if (len >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) return RASTER_WEBP;
    if (len >= 2 && b[0] == 'B' && b[1] == 'M') return RASTER_BMP;
    return RASTER_OTHER;
}

// ---- Exif ----

static uint32_t number(const uint8_t *at, int bytes, bool little) {
    uint32_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (uint32_t)at[i] << (little ? 8 * i : 8 * (bytes - 1 - i));
    return v;
}

int raster_orientation(const uint8_t *b, size_t len) {
    size_t at = 2;
    while (at + 4 <= len && b[at] == 0xFF && b[at + 1] != 0xDA) {
        size_t size = number(b + at + 2, 2, false);
        if (size < 2 || at + 2 + size > len) return 1;
        if (b[at + 1] == 0xE1 && size >= 16 && memcmp(b + at + 4, "Exif\0\0", 6) == 0) {
            const uint8_t *tiff = b + at + 10;
            size_t n = size - 8;
            bool little = tiff[0] == 'I';
            size_t dir = number(tiff + 4, 4, little);
            if (dir + 2 > n || dir + 2 < dir) return 1;
            uint32_t entries = number(tiff + dir, 2, little);
            for (uint32_t i = 0; i < entries && dir + 2 + (size_t)(i + 1) * 12 <= n; i++) {
                const uint8_t *entry = tiff + dir + 2 + (size_t)i * 12;
                if (number(entry, 2, little) != 274) continue;
                uint32_t value = number(entry + 8, 2, little);
                return value >= 1 && value <= 8 ? (int)value : 1;
            }
            return 1;
        }
        at += 2 + size;
    }
    return 1;
}

// ---- GIF ----

#define MAX_GIF_FRAMES 4096u

static uint32_t le16(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8; }

// Behind the blocks of data that start at `at`, 0 when the file ends in them.
static size_t skip_blocks(const uint8_t *b, size_t len, size_t at) {
    while (at < len) {
        size_t size = b[at];
        at += 1 + size;
        if (size == 0) return at <= len ? at : 0;
    }
    return 0;
}

bool gif_open(Gif *gif, const uint8_t *b, size_t len) {
    *gif = (Gif){.bytes = b, .len = len};
    if (raster_format(b, len) != RASTER_GIF || len < 13) return false;
    gif->w = le16(b + 6);
    gif->h = le16(b + 8);
    size_t at = 13, colors = b[10] & 0x80 ? 2u << (b[10] & 7) : 0, palette = colors ? at : 0;
    at += colors * 3;
    GifFrame next = {.transparent = -1};
    while (at < len && gif->count < MAX_GIF_FRAMES) {
        if (b[at] == 0x21) {
            if (at + 2 > len) break;
            if (b[at + 1] == 0xF9 && at + 8 <= len && b[at + 2] == 4) {
                next.disposal = b[at + 3] >> 2 & 7;
                next.delay = le16(b + at + 4);
                next.transparent = b[at + 3] & 1 ? b[at + 6] : -1;
            }
            at = skip_blocks(b, len, at + 2);
        } else if (b[at] == 0x2C) {
            if (at + 10 > len) break;
            GifFrame f = next;
            next = (GifFrame){.transparent = -1};
            f.x = le16(b + at + 1);
            f.y = le16(b + at + 3);
            f.w = le16(b + at + 5);
            f.h = le16(b + at + 7);
            uint8_t flags = b[at + 9];
            f.interlaced = flags & 0x40;
            f.palette = palette;
            f.colors = colors;
            at += 10;
            if (flags & 0x80) {
                f.colors = 2u << (flags & 7);
                f.palette = at;
                at += f.colors * 3;
            }
            f.data = at;
            if (!f.palette || !f.w || !f.h || at >= len) break;
            GifFrame *grown = realloc(gif->frames, (gif->count + 1) * sizeof *grown);
            if (!grown) break;
            gif->frames = grown;
            gif->frames[gif->count++] = f;
            at = skip_blocks(b, len, at + 1);
        } else {
            break;
        }
        if (at == 0) break;
    }
    return gif->count > 0;
}

void gif_close(Gif *gif) {
    free(gif->frames);
    *gif = (Gif){0};
}

// The row in the picture of the row `i` in the file.
static uint32_t row_of(uint32_t i, uint32_t h, bool interlaced) {
    if (!interlaced) return i;
    static const uint32_t start[] = {0, 4, 2, 1}, step[] = {8, 8, 4, 2};
    for (int pass = 0; pass < 4; pass++) {
        uint32_t rows = h > start[pass] ? (h - start[pass] + step[pass] - 1) / step[pass] : 0;
        if (i < rows) return start[pass] + i * step[pass];
        i -= rows;
    }
    return 0;
}

typedef struct {
    const uint8_t *b;
    size_t len, at;  // behind the current block
    size_t left;     // of the current block
    uint32_t bits;
    int count;
} BitReader;

static int next_code(BitReader *r, int size) {
    while (r->count < size) {
        if (r->left == 0) {
            if (r->at >= r->len || r->b[r->at] == 0) return -1;
            r->left = r->b[r->at++];
        }
        if (r->at >= r->len) return -1;
        r->bits |= (uint32_t)r->b[r->at++] << r->count;
        r->left--;
        r->count += 8;
    }
    int code = (int)(r->bits & ((1u << size) - 1));
    r->bits >>= size;
    r->count -= size;
    return code;
}

bool gif_frame(const Gif *gif, uint32_t index, uint8_t *rgba) {
    if (index >= gif->count) return false;
    const GifFrame *f = &gif->frames[index];
    const uint8_t *palette = gif->bytes + f->palette;
    int least = gif->bytes[f->data];
    if (least < 1 || least > 11) return false;
    size_t total = (size_t)f->w * f->h, done = 0;
    memset(rgba, 0, total * 4);
    BitReader reader = {.b = gif->bytes, .len = gif->len, .at = f->data + 1};
    uint16_t before[4096];
    uint8_t last[4096], stack[4097];
    const int clear = 1 << least, stop = clear + 1;
    int size = least + 1, next = stop + 1, old = -1;
    uint8_t first = 0;
    for (int i = 0; i < clear; i++) {
        before[i] = 0xFFFF;
        last[i] = (uint8_t)i;
    }
    uint32_t x = 0, row = 0;
    while (done < total) {
        int code = next_code(&reader, size);
        if (code < 0 || code == stop) break;
        if (code == clear) {
            size = least + 1;
            next = stop + 1;
            old = -1;
            continue;
        }
        size_t depth = 0;
        int at = code;
        if (old < 0) {
            if (code >= clear) return false;
        } else if (code >= next) {
            if (code > next) return false;
            stack[depth++] = first;
            at = old;
        }
        while (at >= clear) {
            stack[depth++] = last[at];
            at = before[at];
        }
        first = last[at];
        stack[depth++] = first;
        if (old >= 0 && next < 4096) {
            before[next] = (uint16_t)old;
            last[next++] = first;
            if (next == 1 << size && size < 12) size++;
        }
        old = code;
        while (depth && done < total) {
            uint8_t color = stack[--depth];
            if (color != f->transparent && color < f->colors) {
                uint8_t *to = rgba + ((size_t)row_of(row, f->h, f->interlaced) * f->w + x) * 4;
                memcpy(to, palette + (size_t)color * 3, 3);
                to[3] = 255;
            }
            done++;
            if (++x == f->w) x = 0, row++;
        }
    }
    // Browsers show what is there of a frame that ends early, but nothing at all is damage.
    return done > 0;
}

// ---- The calls of codec.blood ----

typedef struct {
    int format;
    uint8_t *bytes;
    size_t len;
    Gif gif;
} Reader;

void rt_image_close(uint64_t handle) {
    Reader *reader = (Reader *)(uintptr_t)handle;
    if (!reader) return;
    gif_close(&reader->gif);
    free(reader->bytes);
    free(reader);
}

// Opens a copy of the file. 0 when it is another format or broken. `missing` is for a system without a decoder, which this one has not.
uint64_t rt_image_open(int32_t format, const uint8_t *bytes, size_t len, uint32_t *frames, bool *missing) {
    *frames = 0;
    *missing = false;
    if (len == 0 || len > UINT32_MAX || format < 0 || format > RASTER_BMP || raster_format(bytes, len) != format) return 0;
    Reader *reader = calloc(1, sizeof *reader);
    if (!reader) return 0;
    reader->format = format;
    reader->len = len;
    reader->bytes = malloc(len);
    if (reader->bytes) memcpy(reader->bytes, bytes, len);
    if (!reader->bytes || (format == RASTER_GIF && !gif_open(&reader->gif, reader->bytes, len))) {
        rt_image_close((uint64_t)(uintptr_t)reader);
        return 0;
    }
    *frames = format == RASTER_GIF ? reader->gif.count : 1;
    return (uint64_t)(uintptr_t)reader;
}

// Decodes one frame. It must have exactly this size.
bool rt_image_frame(uint64_t handle, uint32_t index, uint32_t width, uint32_t height, uint8_t *out, size_t cap) {
    Reader *reader = (Reader *)(uintptr_t)handle;
    uint64_t need = (uint64_t)width * height * 4;
    if (!reader || !width || !height || need != cap || need > INT32_MAX) return false;
    if (reader->format == RASTER_GIF) {
        const Gif *gif = &reader->gif;
        return index < gif->count && gif->frames[index].w == width && gif->frames[index].h == height && gif_frame(gif, index, out);
    }
    uint32_t w = 0, h = 0, full_w = 0, full_h = 0;
    uint8_t *pixels = index == 0 ? raster_decode(reader->format, reader->bytes, reader->len, 0, &w, &h, &full_w, &full_h) : NULL;
    bool ok = pixels && w == width && h == height;
    if (ok) memcpy(out, pixels, cap);
    free(pixels);
    return ok;
}

// Encodes straight RGBA as PNG (0) or JPEG (1). Without `alpha` the file has none. Gives the length, 0 on
// failure; when that is more than `cap`, nothing was copied.
uint64_t rt_image_encode(int32_t format, bool alpha, float quality, const uint8_t *rgba, size_t len, uint32_t width, uint32_t height, uint8_t *out, size_t cap) {
    uint64_t need = (uint64_t)width * height * 4;
    if (!need || need != len || need > INT32_MAX || format < 0 || format > 1) return 0;
    size_t written = 0;
    uint8_t *file = raster_encode(format, alpha, quality, rgba, width, height, &written);
    if (!file) return 0;
    if (written <= cap) memcpy(out, file, written);
    free(file);
    return written;
}
