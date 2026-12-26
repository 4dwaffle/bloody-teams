// Reads JPEG and PNG pictures with stb_image, and the frames of a camera with libjpeg-turbo when the system has it: that
// takes a third of the time.
#include "library.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS 12000
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#include "third_party/stb_image.h"
#pragma clang diagnostic pop

#define MAX_DECODED_SIDE 12000                       // a picked file is decoded whole on each pick:
#define MAX_DECODE_BYTES (256ull * 1024 * 1024)      // keep one decode from taking the memory

// The mean of the pixels each new one covers, by their share.
static void shrink(const uint8_t *from, uint32_t fw, uint32_t fh, uint8_t *to, uint32_t tw, uint32_t th, float *row) {
    for (uint32_t y = 0; y < th; y++) {
        const double top = (double)y * fh / th, bottom = (double)(y + 1) * fh / th;
        memset(row, 0, (size_t)fw * 3 * sizeof *row);
        for (uint32_t at = (uint32_t)top; at < fh && at < bottom; at++) {
            const float share = (float)((bottom < at + 1 ? bottom : at + 1) - (top > at ? top : at));
            const uint8_t *line = from + (size_t)at * fw * 3;
            for (size_t i = 0; i < (size_t)fw * 3; i++) row[i] += line[i] * share;
        }
        for (uint32_t x = 0; x < tw; x++) {
            const double left = (double)x * fw / tw, right = (double)(x + 1) * fw / tw;
            float sum[3] = {0};
            for (uint32_t at = (uint32_t)left; at < fw && at < right; at++) {
                const float share = (float)((right < at + 1 ? right : at + 1) - (left > at ? left : at));
                for (int c = 0; c < 3; c++) sum[c] += row[(size_t)at * 3 + (size_t)c] * share;
            }
            const float area = (float)((right - left) * (bottom - top));
            for (int c = 0; c < 3; c++) {
                const float value = sum[c] / area + 0.5f;
                *to++ = (uint8_t)(value > 255.f ? 255.f : value);
            }
        }
    }
}

// Decodes to tight RGB rows, at most `max_side` wide or high. Fills the size and returns 0, or
// 1 when `cap` is too small for it, or -1 when this is no readable JPEG or PNG. The format comes
// from the file's content, not its name: a JPEG saved as .png is common.
int32_t rt_media_picture_read(const uint8_t *file, size_t file_len, uint32_t max_side, uint8_t *out, size_t cap,
                              uint32_t *width, uint32_t *height) {
    int fw, fh, parts;
    if (!file_len || file_len > MAX_DECODE_BYTES || !max_side) return -1;
    if (!stbi_info_from_memory(file, (int)file_len, &fw, &fh, &parts) || fw < 1 || fh < 1 || fw > MAX_DECODED_SIDE || fh > MAX_DECODED_SIDE || (uint64_t)fw * (uint64_t)fh * 4 > MAX_DECODE_BYTES) return -1;
    uint32_t w = (uint32_t)fw, h = (uint32_t)fh;
    if (w > max_side || h > max_side) {
        const double scale = (double)max_side / (w > h ? w : h);
        w = (uint32_t)(w * scale + 0.5) ? (uint32_t)(w * scale + 0.5) : 1;
        h = (uint32_t)(h * scale + 0.5) ? (uint32_t)(h * scale + 0.5) : 1;
    }
    *width = w;
    *height = h;
    if (cap < (size_t)w * h * 3) return 1;
    uint8_t *pixels = stbi_load_from_memory(file, (int)file_len, &fw, &fh, &parts, 3);
    if (!pixels) return -1;
    int32_t result = 0;
    if (w == (uint32_t)fw && h == (uint32_t)fh) {
        memcpy(out, pixels, (size_t)w * h * 3);
    } else {
        float *row = malloc((size_t)fw * 3 * sizeof *row);
        if (row) shrink(pixels, (uint32_t)fw, (uint32_t)fh, out, w, h, row);
        else result = -1;
        free(row);
    }
    stbi_image_free(pixels);
    return result;
}

// ---- frames of a camera ----

// TurboJPEG 2: these functions and numbers never changed since.
#define TJPF_BGRA 8
#define TJFLAG_FASTUPSAMPLE 256
#define TJERR_WARNING 0
typedef void *(*tj_init)(void);
typedef int (*tj_header)(void *tj, const unsigned char *jpeg, unsigned long len, int *width, int *height, int *subsampling, int *colorspace);
typedef int (*tj_error)(void *tj);
typedef int (*tj_decompress)(void *tj, const unsigned char *jpeg, unsigned long len, unsigned char *out, int width, int pitch, int height, int format, int flags);

static struct {
    tj_init init;
    tj_header header;
    tj_decompress decompress;
    tj_error error;
} g_turbo;
static pthread_once_t g_turbo_once = PTHREAD_ONCE_INIT;
static void load_turbo(void) {
    void *module = dlopen("libturbojpeg.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!module) return;
    g_turbo.header = (tj_header)dlsym(module, "tjDecompressHeader3");
    g_turbo.decompress = (tj_decompress)dlsym(module, "tjDecompress2");
    g_turbo.error = (tj_error)dlsym(module, "tjGetErrorCode");
    if (g_turbo.header && g_turbo.decompress && g_turbo.error) g_turbo.init = (tj_init)dlsym(module, "tjInitDecompress");
}

// One frame of a camera that sends JPEG pictures, as BGRA rows from the top. 0 and the size, 1
// when `cap` is too small, or -1 for anything that is no JPEG picture.
int32_t rt_media_jpeg_bgra(const uint8_t *data, size_t len, uint8_t *out, size_t cap, uint32_t *width, uint32_t *height) {
    static _Thread_local void *decoder; // kept by the threads that decode, a handful in the life of the program
    int w = 0, h = 0, parts;
    if (len < 4 || len > MAX_DECODE_BYTES || data[0] != 0xff || data[1] != 0xd8) return -1;
    pthread_once(&g_turbo_once, load_turbo);
    if (!decoder && g_turbo.init) decoder = g_turbo.init();
    int sampling, colours;
    if (decoder ? g_turbo.header(decoder, data, len, &w, &h, &sampling, &colours) != 0 : !stbi_info_from_memory(data, (int)len, &w, &h, &parts)) return -1;
    if (w < 1 || h < 1 || w > MAX_DECODED_SIDE || h > MAX_DECODED_SIDE) return -1;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    if (cap < (size_t)w * (size_t)h * 4) return 1;
    // Many cameras send frames with a flaw that only costs a warning.
    if (decoder) return g_turbo.decompress(decoder, data, len, out, w, w * 4, h, TJPF_BGRA, TJFLAG_FASTUPSAMPLE) == 0 || g_turbo.error(decoder) == TJERR_WARNING ? 0 : -1;
    uint8_t *pixels = stbi_load_from_memory(data, (int)len, &w, &h, &parts, 4);
    if (!pixels) return -1;
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        out[i * 4] = pixels[i * 4 + 2];
        out[i * 4 + 1] = pixels[i * 4 + 1];
        out[i * 4 + 2] = pixels[i * 4];
        out[i * 4 + 3] = 255;
    }
    stbi_image_free(pixels);
    return 0;
}
