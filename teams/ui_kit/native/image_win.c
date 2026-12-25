// Decodes pictures with Windows' own codecs (WIC): PNG, JPEG, BMP, GIF, WebP, ICO, TIFF.
// Every frame comes out as straight-alpha RGBA8 at the full size of the picture; the frames of an
// animated GIF are put together here, because WIC gives only the changed part of each.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <propvarutil.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_EDGE 16384u
#define MAX_FRAMES 512u
#define MAX_BYTES (256u * 1024u * 1024u)

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static IWICImagingFactory *g_wic;

// One factory for all threads. It keeps COM and the codecs loaded: to start and end both for each picture took longer than a small
// picture itself.
static BOOL CALLBACK start_wic(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once; (void)parameter; (void)context;
    CO_MTA_USAGE_COOKIE cookie;
    (void)CoIncrementMTAUsage(&cookie);
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&g_wic))) g_wic = NULL;
    return g_wic != NULL;
}

static IWICImagingFactory *wic(void) { return InitOnceExecuteOnce(&g_once, start_wic, NULL, NULL) ? g_wic : NULL; }

typedef struct Picture {
    uint32_t w, h, frames, format;
    uint32_t full_w, full_h; // before it was scaled down
    uint8_t *pixels;     // frames * w * h * 4
    uint32_t delays[MAX_FRAMES];
} Picture;

enum { FMT_OTHER, FMT_PNG, FMT_JPEG, FMT_BMP, FMT_GIF, FMT_WEBP };

static uint32_t format_of(const GUID *g) {
    if (IsEqualGUID(g, &GUID_ContainerFormatPng)) return FMT_PNG;
    if (IsEqualGUID(g, &GUID_ContainerFormatJpeg)) return FMT_JPEG;
    if (IsEqualGUID(g, &GUID_ContainerFormatBmp)) return FMT_BMP;
    if (IsEqualGUID(g, &GUID_ContainerFormatGif)) return FMT_GIF;
    if (IsEqualGUID(g, &GUID_ContainerFormatWebp)) return FMT_WEBP;
    return FMT_OTHER;
}

static bool meta_u32(IWICMetadataQueryReader *m, const WCHAR *name, uint32_t *out) {
    PROPVARIANT v;
    PropVariantInit(&v);
    bool ok = false;
    if (m && SUCCEEDED(IWICMetadataQueryReader_GetMetadataByName(m, name, &v))) {
        ok = true;
        if (v.vt == VT_UI1) *out = v.bVal;
        else if (v.vt == VT_UI2) *out = v.uiVal;
        else if (v.vt == VT_UI4) *out = v.ulVal;
        else if (v.vt == VT_BOOL) *out = v.boolVal != VARIANT_FALSE;
        else ok = false;
    }
    PropVariantClear(&v);
    return ok;
}

// A phone photo stores how to turn it.
static WICBitmapTransformOptions turn_of(IWICBitmapFrameDecode *frame) {
    IWICMetadataQueryReader *m = NULL;
    uint32_t o = 1u;
    if (SUCCEEDED(IWICBitmapFrameDecode_GetMetadataQueryReader(frame, &m)) && m) {
        if (!meta_u32(m, L"/app1/ifd/{ushort=274}", &o)) (void)meta_u32(m, L"/ifd/{ushort=274}", &o);
        IWICMetadataQueryReader_Release(m);
    }
    switch (o) {
        case 2u: return WICBitmapTransformFlipHorizontal;
        case 3u: return WICBitmapTransformRotate180;
        case 4u: return WICBitmapTransformFlipVertical;
        case 5u: return WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal;
        case 6u: return WICBitmapTransformRotate90;
        case 7u: return WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal;
        case 8u: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

// The frame as RGBA8, scaled down so neither side is over `edge` (0 keeps the size). Caller frees.
static uint8_t *frame_pixels(IWICImagingFactory *f, IWICBitmapFrameDecode *frame, uint32_t edge, bool turn, uint32_t *w, uint32_t *h, uint32_t *full_w, uint32_t *full_h) {
    IWICFormatConverter *conv = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICBitmapFlipRotator *rot = NULL;
    IWICBitmap *held = NULL;
    IWICBitmapSource *src = (IWICBitmapSource *)frame;
    uint8_t *out = NULL;
    UINT sw = 0u, sh = 0u;
    if (FAILED(IWICBitmapSource_GetSize(src, &sw, &sh)) || sw == 0u || sh == 0u || sw > MAX_EDGE * 2u || sh > MAX_EDGE * 2u) return NULL;
    UINT whole_w = sw, whole_h = sh;
    if (edge != 0u && (sw > edge || sh > edge)) {
        double k = (double)edge / (double)(sw > sh ? sw : sh);
        UINT tw = (UINT)((double)sw * k + 0.5), th = (UINT)((double)sh * k + 0.5);
        if (FAILED(IWICImagingFactory_CreateBitmapScaler(f, &scaler)) ||
            FAILED(IWICBitmapScaler_Initialize(scaler, src, tw ? tw : 1u, th ? th : 1u, WICBitmapInterpolationModeFant))) goto done;
        src = (IWICBitmapSource *)scaler;
    }
    if (FAILED(IWICImagingFactory_CreateFormatConverter(f, &conv)) ||
        FAILED(IWICFormatConverter_Initialize(conv, src, &GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) goto done;
    src = (IWICBitmapSource *)conv;
    WICBitmapTransformOptions t = turn ? turn_of(frame) : WICBitmapTransformRotate0;
    if (t != WICBitmapTransformRotate0) {
        // Turning reads by columns: from memory, not from the compressed stream.
        if (FAILED(IWICImagingFactory_CreateBitmapFromSource(f, src, WICBitmapCacheOnLoad, &held)) ||
            FAILED(IWICImagingFactory_CreateBitmapFlipRotator(f, &rot)) ||
            FAILED(IWICBitmapFlipRotator_Initialize(rot, (IWICBitmapSource *)held, t))) goto done;
        src = (IWICBitmapSource *)rot;
    }
    if (FAILED(IWICBitmapSource_GetSize(src, &sw, &sh)) || sw > MAX_EDGE || sh > MAX_EDGE) goto done;
    uint64_t bytes = (uint64_t)sw * sh * 4u;
    if (bytes > MAX_BYTES) goto done;
    out = malloc((size_t)bytes);
    if (out && FAILED(IWICBitmapSource_CopyPixels(src, NULL, sw * 4u, (UINT)bytes, out))) { free(out); out = NULL; }
    *w = sw;
    *h = sh;
    if (full_w && full_h) {
        bool lies = (t & WICBitmapTransformRotate90) != 0; // 90 or 270 degrees
        *full_w = lies ? whole_h : whole_w;
        *full_h = lies ? whole_w : whole_h;
    }
done:
    if (rot) IWICBitmapFlipRotator_Release(rot);
    if (held) IWICBitmap_Release(held);
    if (conv) IWICFormatConverter_Release(conv);
    if (scaler) IWICBitmapScaler_Release(scaler);
    return out;
}

static void clear_rect(uint8_t *canvas, uint32_t cw, uint32_t ch, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    for (uint32_t r = y; r < ch && r < y + h; r++) {
        if (x >= cw) return;
        uint32_t n = w < cw - x ? w : cw - x;
        memset(canvas + ((size_t)r * cw + x) * 4u, 0, (size_t)n * 4u);
    }
}

// GIF pixels are opaque or clear, so drawing a frame over the canvas is a copy of the opaque ones.
static void draw_over(uint8_t *canvas, uint32_t cw, uint32_t ch, const uint8_t *px, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    for (uint32_t r = 0u; r < h && y + r < ch; r++) {
        for (uint32_t c = 0u; c < w && x + c < cw; c++) {
            const uint8_t *s = px + ((size_t)r * w + c) * 4u;
            if (s[3] >= 128u) memcpy(canvas + ((size_t)(y + r) * cw + x + c) * 4u, s, 4u);
        }
    }
}

static bool read_animation(IWICImagingFactory *f, IWICBitmapDecoder *dec, uint32_t count, Picture *p) {
    IWICMetadataQueryReader *m = NULL;
    uint32_t cw = 0u, ch = 0u;
    if (SUCCEEDED(IWICBitmapDecoder_GetMetadataQueryReader(dec, &m)) && m) {
        (void)meta_u32(m, L"/logscrdesc/Width", &cw);
        (void)meta_u32(m, L"/logscrdesc/Height", &ch);
        IWICMetadataQueryReader_Release(m);
    }
    if (cw == 0u || ch == 0u || cw > MAX_EDGE || ch > MAX_EDGE) return false;
    uint64_t one = (uint64_t)cw * ch * 4u;
    if (count > MAX_FRAMES) count = MAX_FRAMES;
    if (one * count > MAX_BYTES) count = (uint32_t)(MAX_BYTES / one);
    if (count == 0u) return false;
    p->pixels = malloc((size_t)(one * count));
    uint8_t *canvas = calloc(1u, (size_t)one), *before = malloc((size_t)one);
    bool ok = p->pixels && canvas && before;
    uint32_t done = 0u;
    for (uint32_t i = 0u; ok && i < count; i++) {
        IWICBitmapFrameDecode *frame = NULL;
        if (FAILED(IWICBitmapDecoder_GetFrame(dec, i, &frame)) || !frame) break;
        uint32_t x = 0u, y = 0u, w = 0u, h = 0u, delay = 0u, disposal = 0u;
        IWICMetadataQueryReader *fm = NULL;
        if (SUCCEEDED(IWICBitmapFrameDecode_GetMetadataQueryReader(frame, &fm)) && fm) {
            (void)meta_u32(fm, L"/imgdesc/Left", &x);
            (void)meta_u32(fm, L"/imgdesc/Top", &y);
            (void)meta_u32(fm, L"/grctlext/Delay", &delay);
            (void)meta_u32(fm, L"/grctlext/Disposal", &disposal);
            IWICMetadataQueryReader_Release(fm);
        }
        uint8_t *px = frame_pixels(f, frame, 0u, false, &w, &h, NULL, NULL);
        IWICBitmapFrameDecode_Release(frame);
        if (!px) break;
        if (disposal == 3u) memcpy(before, canvas, (size_t)one);
        draw_over(canvas, cw, ch, px, x, y, w, h);
        free(px);
        memcpy(p->pixels + one * i, canvas, (size_t)one);
        p->delays[i] = delay * 10u;
        if (disposal == 2u) clear_rect(canvas, cw, ch, x, y, w, h);
        else if (disposal == 3u) memcpy(canvas, before, (size_t)one);
        done = i + 1u;
    }
    free(canvas);
    free(before);
    p->w = cw;
    p->h = ch;
    p->frames = done;
    return done > 0u;
}

// 0 when the bytes are no picture Windows can read. `edge` limits the longer side of a still picture.
uint64_t rt_ui_kit_image_open(const uint8_t *data, uint64_t len, uint64_t edge) {
    if (!data || len == 0uLL || len > 0x7fffffffuLL) return 0uLL;
    IWICImagingFactory *f = wic();
    IWICStream *stream = NULL;
    IWICBitmapDecoder *dec = NULL;
    Picture *p = calloc(1u, sizeof(Picture));
    bool ok = false;
    UINT count = 0u;
    GUID fmt = { 0 };
    if (p && f &&
        SUCCEEDED(IWICImagingFactory_CreateStream(f, &stream)) &&
        SUCCEEDED(IWICStream_InitializeFromMemory(stream, (BYTE *)data, (DWORD)len)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromStream(f, (IStream *)stream, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrameCount(dec, &count)) && count > 0u) {
        (void)IWICBitmapDecoder_GetContainerFormat(dec, &fmt);
        p->format = format_of(&fmt);
        if (p->format == FMT_GIF) ok = read_animation(f, dec, count, p);
        else {
            IWICBitmapFrameDecode *frame = NULL;
            if (SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0u, &frame)) && frame) {
                p->pixels = frame_pixels(f, frame, (uint32_t)(edge > MAX_EDGE ? MAX_EDGE : edge), true, &p->w, &p->h, &p->full_w, &p->full_h);
                p->frames = 1u;
                ok = p->pixels != NULL;
                IWICBitmapFrameDecode_Release(frame);
            }
        }
    }
    if (dec) IWICBitmapDecoder_Release(dec);
    if (stream) IWICStream_Release(stream);
    if (p && p->full_w == 0u) { p->full_w = p->w; p->full_h = p->h; }
    if (!ok && p) { free(p->pixels); free(p); p = NULL; }
    return (uint64_t)(uintptr_t)p;
}

// out = width, height, frames, format (0 other, 1 PNG, 2 JPEG, 3 BMP, 4 GIF, 5 WebP), and the width and height of the original.
void rt_ui_kit_image_info(uint64_t picture, uint32_t *out, uint64_t cap) {
    const Picture *p = (const Picture *)(uintptr_t)picture;
    if (!p || cap < 4uLL) return;
    out[0] = p->w; out[1] = p->h; out[2] = p->frames; out[3] = p->format;
    if (cap >= 6uLL) { out[4] = p->full_w; out[5] = p->full_h; }
}

// Copies one frame and answers how long it shows, in milliseconds.
uint64_t rt_ui_kit_image_frame(uint64_t picture, uint64_t ix, uint8_t *out, uint64_t cap) {
    const Picture *p = (const Picture *)(uintptr_t)picture;
    if (!p || ix >= p->frames) return 0uLL;
    uint64_t one = (uint64_t)p->w * p->h * 4uLL;
    if (cap >= one) memcpy(out, p->pixels + one * ix, (size_t)one);
    return p->delays[ix];
}

void rt_ui_kit_image_close(uint64_t picture) {
    Picture *p = (Picture *)(uintptr_t)picture;
    if (p) { free(p->pixels); free(p); }
}

// Encodes RGBA8 as PNG into `out`; answers the length, or the length it needs when `cap` is short.
uint64_t rt_ui_kit_png(const uint8_t *rgba, uint64_t len, uint64_t w, uint64_t h, uint8_t *out, uint64_t cap) {
    if (!rgba || w == 0uLL || h == 0uLL || w > MAX_EDGE || h > MAX_EDGE || len < w * h * 4uLL) return 0uLL;
    IWICImagingFactory *f = wic();
    IStream *mem = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    IWICBitmap *bmp = NULL;
    uint64_t size = 0uLL;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (f &&
        SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &mem)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(enc, mem, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, (UINT)w, (UINT)h)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &pf)) &&
        SUCCEEDED(IWICImagingFactory_CreateBitmapFromMemory(f, (UINT)w, (UINT)h, &GUID_WICPixelFormat32bppRGBA, (UINT)(w * 4uLL), (UINT)(w * h * 4uLL), (BYTE *)rgba, &bmp)) &&
        SUCCEEDED(IWICBitmapFrameEncode_WriteSource(frame, (IWICBitmapSource *)bmp, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) && SUCCEEDED(IWICBitmapEncoder_Commit(enc))) {
        STATSTG st = { 0 };
        LARGE_INTEGER zero = { 0 };
        ULONG got = 0u;
        if (SUCCEEDED(IStream_Stat(mem, &st, STATFLAG_NONAME))) size = st.cbSize.QuadPart;
        if (size <= cap && size > 0uLL && (FAILED(IStream_Seek(mem, zero, STREAM_SEEK_SET, NULL)) || FAILED(mem->lpVtbl->Read(mem, out, (ULONG)size, &got)) || got != size)) size = 0uLL;
    }
    if (bmp) IWICBitmap_Release(bmp);
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (mem) IStream_Release(mem);
    return size;
}
