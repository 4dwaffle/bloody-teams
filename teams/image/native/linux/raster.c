// Still pictures through libpng, libjpeg-turbo and libwebp. BMP is read here.
#include "../posix/raster.h"

#include <png.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>
#include <webp/decode.h>
#include <webp/demux.h>

#define MAX_PIXELS (512ull * 1024 * 1024)

static uint8_t *pixels_for(uint32_t w, uint32_t h) { return w && h && (uint64_t)w * h <= MAX_PIXELS / 4 ? calloc((size_t)w * h, 4) : NULL; }

static uint8_t *decode_png(const uint8_t *bytes, size_t len, uint32_t *w, uint32_t *h) {
    png_image image = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&image, bytes, len)) return NULL;
    image.format = PNG_FORMAT_RGBA;
    *w = image.width;
    *h = image.height;
    uint8_t *out = pixels_for(*w, *h);
    if (!out || !png_image_finish_read(&image, NULL, out, 0, NULL)) {
        png_image_free(&image);
        free(out);
        return NULL;
    }
    return out;
}

static uint8_t *decode_jpeg(const uint8_t *bytes, size_t len, uint32_t edge, uint32_t *w, uint32_t *h, uint32_t *full_w, uint32_t *full_h) {
    tjhandle reader = tjInitDecompress();
    int fw = 0, fh = 0, sampling = 0, space = 0;
    uint8_t *out = NULL;
    if (reader && tjDecompressHeader3(reader, bytes, len, &fw, &fh, &sampling, &space) == 0 && fw > 0 && fh > 0) {
        int div = 1;
        while (edge && div < 8 && (uint32_t)(fw > fh ? fw : fh) / (uint32_t)(div * 2) >= edge) div *= 2;
        tjscalingfactor scale = {1, div};
        int sw = TJSCALED(fw, scale), sh = TJSCALED(fh, scale);
        // Print shops save CMYK, which the library does not turn into RGB.
        bool ink = space == TJCS_CMYK || space == TJCS_YCCK;
        out = pixels_for((uint32_t)sw, (uint32_t)sh);
        int rc = out ? tjDecompress2(reader, bytes, len, out, sw, 0, sh, ink ? TJPF_CMYK : TJPF_RGBA, 0) : -1;
        if (rc != 0 && (!out || tjGetErrorCode(reader) != TJERR_WARNING)) {
            free(out);
            out = NULL;
        }
        if (out && ink) {
            // Such files hold the inks inverted, as Adobe writes them.
            for (size_t i = 0; i < (size_t)sw * (size_t)sh * 4; i += 4) {
                uint32_t k = out[i + 3];
                for (int c = 0; c < 3; c++) out[i + (size_t)c] = (uint8_t)(out[i + (size_t)c] * k / 255);
                out[i + 3] = 255;
            }
        }
        *w = (uint32_t)sw;
        *h = (uint32_t)sh;
        *full_w = (uint32_t)fw;
        *full_h = (uint32_t)fh;
    }
    if (reader) tjDestroy(reader);
    return out;
}

static uint8_t *decode_webp(const uint8_t *bytes, size_t len, uint32_t *w, uint32_t *h) {
    WebPBitstreamFeatures features;
    if (WebPGetFeatures(bytes, len, &features) != VP8_STATUS_OK || features.width <= 0 || features.height <= 0) return NULL;
    *w = (uint32_t)features.width;
    *h = (uint32_t)features.height;
    uint8_t *out = pixels_for(*w, *h);
    if (!out) return NULL;
    size_t size = (size_t)*w * *h * 4;
    bool ok = false;
    if (features.has_animation) {
        WebPAnimDecoder *reader = WebPAnimDecoderNew(&(WebPData){bytes, len}, NULL);
        uint8_t *frame = NULL;
        int time = 0;
        ok = reader && WebPAnimDecoderGetNext(reader, &frame, &time);
        if (ok) memcpy(out, frame, size);
        if (reader) WebPAnimDecoderDelete(reader);
    } else {
        ok = WebPDecodeRGBAInto(bytes, len, out, size, (int)(*w * 4)) != NULL;
    }
    if (ok) return out;
    free(out);
    return NULL;
}

static uint32_t le32(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }

// One channel of a pixel that `mask` cuts out, as 8 bits.
static uint8_t channel(uint32_t pixel, uint32_t mask) {
    if (!mask) return 0;
    int shift = __builtin_ctz(mask);
    uint32_t top = mask >> shift;
    return (uint8_t)((uint64_t)((pixel & mask) >> shift) * 255 / top);
}

static uint8_t *decode_bmp(const uint8_t *b, size_t len, uint32_t *w, uint32_t *h) {
    if (len < 54) return NULL;
    uint32_t start = le32(b + 10), head = le32(b + 14), packing = le32(b + 30), used = le32(b + 46);
    int32_t width = (int32_t)le32(b + 18), height = (int32_t)le32(b + 22);
    uint32_t depth = (uint32_t)b[28] | (uint32_t)b[29] << 8;
    if (head < 40 || (size_t)head + 14 > len || width <= 0 || height == 0 || height == INT32_MIN) return NULL;
    if (packing != 0 && packing != 3 && packing != 6) return NULL;
    if (depth != 1 && depth != 4 && depth != 8 && depth != 16 && depth != 24 && depth != 32) return NULL;
    *w = (uint32_t)width;
    *h = (uint32_t)(height < 0 ? -height : height);
    uint64_t stride = ((uint64_t)*w * depth + 31) / 32 * 4;
    if (start > len || stride * *h > len - start) return NULL;
    uint32_t masks[4] = {0x00FF0000, 0x0000FF00, 0x000000FF, 0};
    if (depth == 16) masks[0] = 0x7C00, masks[1] = 0x03E0, masks[2] = 0x001F;
    if (packing && (depth == 16 || depth == 32)) {
        size_t count = head >= 56 || packing == 6 ? 4 : 3;
        if (54 + count * 4 > len) return NULL;
        for (size_t i = 0; i < count; i++) masks[i] = le32(b + 54 + i * 4);
    }
    size_t palette = 14 + (size_t)head, colors = depth <= 8 ? used ? used : 1u << depth : 0;
    if (colors > 256 || palette + colors * 4 > len) return NULL;
    uint8_t *out = pixels_for(*w, *h);
    if (!out) return NULL;
    for (uint32_t y = 0; y < *h; y++) {
        const uint8_t *row = b + start + stride * (height < 0 ? y : *h - 1 - y);
        uint8_t *to = out + (size_t)y * *w * 4;
        for (uint32_t x = 0; x < *w; x++, to += 4) {
            to[3] = 255;
            if (depth <= 8) {
                uint32_t color = row[x * depth / 8] >> (8 - depth - x * depth % 8) & ((1u << depth) - 1);
                if (color >= colors) continue;
                const uint8_t *from = b + palette + (size_t)color * 4;
                to[0] = from[2], to[1] = from[1], to[2] = from[0];
            } else if (depth == 24) {
                const uint8_t *from = row + (size_t)x * 3;
                to[0] = from[2], to[1] = from[1], to[2] = from[0];
            } else {
                uint32_t pixel = depth == 16 ? (uint32_t)row[x * 2] | (uint32_t)row[x * 2 + 1] << 8 : le32(row + (size_t)x * 4);
                for (int c = 0; c < 3; c++) to[c] = channel(pixel, masks[c]);
                if (masks[3]) to[3] = channel(pixel, masks[3]);
            }
        }
    }
    return out;
}

uint8_t *raster_decode(int format, const uint8_t *bytes, size_t len, uint32_t edge, uint32_t *w, uint32_t *h, uint32_t *full_w, uint32_t *full_h) {
    uint8_t *out = NULL;
    *w = *h = *full_w = *full_h = 0;
    switch (format) {
    case RASTER_PNG: out = decode_png(bytes, len, w, h); break;
    case RASTER_JPEG: return decode_jpeg(bytes, len, edge, w, h, full_w, full_h);
    case RASTER_WEBP: out = decode_webp(bytes, len, w, h); break;
    case RASTER_BMP: out = decode_bmp(bytes, len, w, h); break;
    default: break;
    }
    *full_w = *w;
    *full_h = *h;
    return out;
}

uint8_t *raster_encode(int format, bool alpha, float quality, const uint8_t *rgba, uint32_t w, uint32_t h, size_t *len) {
    *len = 0;
    if (format == RASTER_JPEG) {
        tjhandle writer = tjInitCompress();
        unsigned char *file = NULL;
        unsigned long size = 0;
        int percent = (int)(quality * 100 + 0.5f);
        if (percent < 1) percent = 1;
        if (percent > 100) percent = 100;
        uint8_t *out = NULL;
        if (writer && tjCompress2(writer, rgba, (int)w, 0, (int)h, TJPF_RGBX, &file, &size, TJSAMP_444, percent, 0) == 0 && (out = malloc(size))) {
            memcpy(out, file, size);
            *len = size;
        }
        tjFree(file);
        if (writer) tjDestroy(writer);
        return out;
    }
    uint8_t *plain = NULL;
    if (!alpha) {
        size_t count = (size_t)w * h;
        plain = malloc(count * 3);
        if (!plain) return NULL;
        for (size_t i = 0; i < count; i++) memcpy(plain + i * 3, rgba + i * 4, 3);
    }
    png_image image = {.version = PNG_IMAGE_VERSION, .width = w, .height = h, .format = alpha ? PNG_FORMAT_RGBA : PNG_FORMAT_RGB};
    const void *pixels = alpha ? (const void *)rgba : plain;
    png_alloc_size_t size = PNG_IMAGE_PNG_SIZE_MAX(image);
    uint8_t *out = malloc(size);
    if (out && png_image_write_to_memory(&image, out, &size, 0, pixels, 0, NULL)) *len = size;
    png_image_free(&image);
    free(plain);
    if (*len) return out;
    free(out);
    return NULL;
}
