// Pictures in and out on macOS and Linux, for teams.image and teams.ui_kit. Pixels are straight RGBA in top-down rows.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The formats, in the order of the Blood enum `teams.image.Format`.
enum { RASTER_PNG, RASTER_JPEG, RASTER_GIF, RASTER_WEBP, RASTER_BMP, RASTER_OTHER };

int raster_format(const uint8_t *bytes, size_t len);

// The first picture of a file that is no GIF, or NULL. With `edge` the decoder may skip pixels as long as the longer side stays at least
// that long; `full_w` and `full_h` are the size in the file. A rotation noted by a camera is not applied. The caller frees it.
uint8_t *raster_decode(int format, const uint8_t *bytes, size_t len, uint32_t edge, uint32_t *w, uint32_t *h, uint32_t *full_w, uint32_t *full_h);

// PNG, or JPEG with a quality from 0 to 1. The caller frees it.
uint8_t *raster_encode(int format, bool alpha, float quality, const uint8_t *rgba, uint32_t w, uint32_t h, size_t *len);

// How a camera held the picture, 1 to 8 as in Exif.
int raster_orientation(const uint8_t *jpeg, size_t len);

typedef struct {
    uint32_t x, y, w, h;
    uint32_t delay;     // in hundredths of a second
    uint32_t disposal;  // as in the file: 2 clears the frame, 3 brings back what was before
    int transparent;    // -1 without one
    bool interlaced;
    size_t palette, colors, data;
} GifFrame;

typedef struct {
    const uint8_t *bytes;  // of the caller
    size_t len;
    uint32_t w, h;
    GifFrame *frames;
    uint32_t count;
} Gif;

bool gif_open(Gif *gif, const uint8_t *bytes, size_t len);
// Writes the frame alone, `w` times `h` pixels of it. False when it is damaged.
bool gif_frame(const Gif *gif, uint32_t index, uint8_t *rgba);
void gif_close(Gif *gif);
