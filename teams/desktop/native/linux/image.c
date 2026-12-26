// PNG reading, scaling and writing through Cairo.
#include "rt.h"
#include <cairo.h>
#include <stdio.h>

typedef struct { const uint8_t *at; size_t left; } source_t;

static cairo_status_t read_source(void *closure, unsigned char *data, unsigned int len) {
    source_t *source = closure;
    if (len > source->left) return CAIRO_STATUS_READ_ERROR;
    memcpy(data, source->at, len);
    source->at += len;
    source->left -= len;
    return CAIRO_STATUS_SUCCESS;
}

// Decodes an image and scales it to `size` square, straight RGBA. 1 when `out` was filled.
int32_t rt_desktop_image_rgba(const uint8_t *image, size_t len, uint32_t size, uint8_t *out, size_t out_len) {
    if (len == 0 || size == 0 || size > 8192 || out_len != (size_t)size * size * 4) return 0;
    source_t source = { image, len };
    cairo_surface_t *picture = cairo_image_surface_create_from_png_stream(read_source, &source);
    int width = cairo_image_surface_get_width(picture), height = cairo_image_surface_get_height(picture);
    if (cairo_surface_status(picture) != CAIRO_STATUS_SUCCESS || width <= 0 || height <= 0) {
        cairo_surface_destroy(picture);
        return 0;
    }
    // Cairo's pixels are premultiplied, so transparent ones do not bleed their colour into the edges.
    cairo_surface_t *scaled = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)size, (int)size);
    cairo_t *cr = cairo_create(scaled);
    cairo_scale(cr, (double)size / width, (double)size / height);
    cairo_set_source_surface(cr, picture, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    // Without it the edge mixes with the nothing outside.
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_flush(scaled);
    const uint8_t *pixels = cairo_image_surface_get_data(scaled);
    int stride = cairo_image_surface_get_stride(scaled);
    for (uint32_t y = 0; ok && pixels != NULL && y < size; y++) {
        for (uint32_t x = 0; x < size; x++) {
            uint32_t p;
            memcpy(&p, pixels + (size_t)y * (size_t)stride + (size_t)x * 4, sizeof(p));
            uint32_t a = p >> 24;
            uint8_t *to = out + ((size_t)y * size + x) * 4;
            for (int c = 0; c < 3; c++) {
                uint32_t v = (p >> (16 - 8 * c)) & 0xff;
                v = a == 0 ? 0 : (v * 255 + a / 2) / a;
                to[c] = (uint8_t)(v > 255 ? 255 : v);
            }
            to[3] = (uint8_t)a;
        }
    }
    cairo_surface_destroy(scaled);
    cairo_surface_destroy(picture);
    return ok && pixels != NULL ? 1 : 0;
}

// Writes straight RGBA pixels as a PNG file. 1 on success.
int32_t rt_desktop_png_write(const uint8_t *path, size_t path_len, const uint8_t *rgba, size_t rgba_len, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > 32767 || height > 32767 || rgba_len != (size_t)width * height * 4) return 0;
    char *name = strndup((const char *)path, path_len);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)width, (int)height);
    uint8_t *pixels = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    for (uint32_t y = 0; pixels != NULL && y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t *from = rgba + ((size_t)y * width + x) * 4;
            uint32_t a = from[3], p = a << 24;
            for (int c = 0; c < 3; c++) p |= (from[c] * a + 127) / 255 << (16 - 8 * c);
            memcpy(pixels + (size_t)y * (size_t)stride + (size_t)x * 4, &p, sizeof(p));
        }
    }
    cairo_surface_mark_dirty(surface);
    bool ok = name != NULL && pixels != NULL && cairo_surface_write_to_png(surface, name) == CAIRO_STATUS_SUCCESS;
    cairo_surface_destroy(surface);
    free(name);
    return ok ? 1 : 0;
}
