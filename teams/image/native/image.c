// Compressed pixels in and out through the Windows Imaging Component. The caller has read the header and
// checked every size before; nothing here allocates by a size from the file.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ole2.h>
#include <wincodec.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The formats, in the order of the Blood enum.
static const GUID *const CONTAINERS[] = {&GUID_ContainerFormatPng, &GUID_ContainerFormatJpeg, &GUID_ContainerFormatGif,
                                         &GUID_ContainerFormatWebp, &GUID_ContainerFormatBmp};

typedef struct {
    uint8_t *bytes;
    IWICImagingFactory *wic;
    IWICStream *stream;
    IWICBitmapDecoder *decoder;
} Reader;

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

// Keeps COM up for the whole process, so any thread may call and none has to clean up.
static BOOL CALLBACK start_com(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once;
    (void)parameter;
    (void)context;
    CO_MTA_USAGE_COOKIE cookie;
    CoIncrementMTAUsage(&cookie);
    return TRUE;
}

static IWICImagingFactory *factory(void) {
    InitOnceExecuteOnce(&g_once, start_com, NULL, NULL);
    IWICImagingFactory *wic = NULL;
    CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&wic);
    return wic;
}

void rt_image_close(uint64_t handle) {
    Reader *reader = (Reader *)(uintptr_t)handle;
    if (!reader) return;
    if (reader->decoder) IWICBitmapDecoder_Release(reader->decoder);
    if (reader->stream) IWICStream_Release(reader->stream);
    if (reader->wic) IWICImagingFactory_Release(reader->wic);
    free(reader->bytes);
    free(reader);
}

// Opens a copy of the file. 0 when Windows has no decoder for it, it is another format, or it is broken.
// `missing` tells the first of these apart.
uint64_t rt_image_open(int32_t format, const uint8_t *bytes, size_t len, uint32_t *frames, bool *missing) {
    *frames = 0;
    *missing = false;
    if (len == 0 || len > UINT32_MAX || format < 0 || format >= (int32_t)(sizeof CONTAINERS / sizeof *CONTAINERS)) return 0;
    Reader *reader = calloc(1, sizeof *reader);
    if (!reader) return 0;
    GUID container;
    UINT count = 0;
    reader->bytes = malloc(len);
    if (reader->bytes) memcpy(reader->bytes, bytes, len);
    reader->wic = reader->bytes ? factory() : NULL;
    bool ok = reader->wic && SUCCEEDED(IWICImagingFactory_CreateStream(reader->wic, &reader->stream)) &&
              SUCCEEDED(IWICStream_InitializeFromMemory(reader->stream, reader->bytes, (DWORD)len));
    if (ok) {
        HRESULT hr = IWICImagingFactory_CreateDecoderFromStream(reader->wic, (IStream *)reader->stream, NULL, WICDecodeMetadataCacheOnDemand,
                                                                &reader->decoder);
        *missing = hr == WINCODEC_ERR_COMPONENTNOTFOUND;
        ok = SUCCEEDED(hr) && SUCCEEDED(IWICBitmapDecoder_GetContainerFormat(reader->decoder, &container)) &&
             IsEqualGUID(&container, CONTAINERS[format]) && SUCCEEDED(IWICBitmapDecoder_GetFrameCount(reader->decoder, &count)) && count;
    }
    if (!ok) {
        rt_image_close((uint64_t)(uintptr_t)reader);
        return 0;
    }
    *frames = count;
    return (uint64_t)(uintptr_t)reader;
}

// Decodes one frame to straight RGBA in top-down rows. It must have exactly this size.
bool rt_image_frame(uint64_t handle, uint32_t index, uint32_t width, uint32_t height, uint8_t *out, size_t cap) {
    Reader *reader = (Reader *)(uintptr_t)handle;
    uint64_t need = (uint64_t)width * height * 4;
    if (!reader || !width || !height || need != cap || need > INT32_MAX || width > INT32_MAX / 4) return false;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapSource *rgba = NULL;
    UINT real_width = 0, real_height = 0;
    bool ok = SUCCEEDED(IWICBitmapDecoder_GetFrame(reader->decoder, index, &frame)) &&
              SUCCEEDED(IWICBitmapFrameDecode_GetSize(frame, &real_width, &real_height)) && real_width == width && real_height == height &&
              SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppRGBA, (IWICBitmapSource *)frame, &rgba)) &&
              SUCCEEDED(IWICBitmapSource_CopyPixels(rgba, NULL, width * 4, (UINT)cap, out));
    if (rgba) IWICBitmapSource_Release(rgba);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    return ok;
}

// Quality from 0 to 1, and one chroma sample for each pixel.
static bool set_jpeg_options(IPropertyBag2 *options, float quality) {
    PROPBAG2 names[2] = {{.pstrName = (LPOLESTR)L"ImageQuality"}, {.pstrName = (LPOLESTR)L"JpegYCrCbSubsampling"}};
    VARIANT values[2] = {{.vt = VT_R4, .fltVal = quality}, {.vt = VT_UI1, .bVal = WICJpegYCrCbSubsampling444}};
    return SUCCEEDED(IPropertyBag2_Write(options, 2, names, values));
}

// Encodes straight RGBA as PNG (0) or JPEG (1). Without `alpha` the file has none. Gives the length, 0 on
// failure; when that is more than `cap`, nothing was copied.
uint64_t rt_image_encode(int32_t format, bool alpha, float quality, const uint8_t *rgba, size_t len, uint32_t width, uint32_t height,
                         uint8_t *out, size_t cap) {
    uint64_t need = (uint64_t)width * height * 4;
    if (!need || need != len || need > INT32_MAX || width > INT32_MAX / 4 || format < 0 || format > 1) return 0;
    IWICImagingFactory *wic = factory();
    IWICBitmap *bitmap = NULL;
    IWICBitmapSource *source = NULL;
    IStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    IPropertyBag2 *options = NULL;
    WICPixelFormatGUID wanted = alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR, pixels = wanted;
    STATSTG stat = {0};
    uint64_t written = 0;
    bool ok = wic && SUCCEEDED(IWICImagingFactory_CreateBitmapFromMemory(wic, width, height, &GUID_WICPixelFormat32bppRGBA, width * 4, (UINT)len,
                                                                         (BYTE *)rgba, &bitmap)) &&
              SUCCEEDED(WICConvertBitmapSource(&wanted, (IWICBitmapSource *)bitmap, &source)) &&
              SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &stream)) &&
              SUCCEEDED(IWICImagingFactory_CreateEncoder(wic, CONTAINERS[format], NULL, &encoder)) &&
              SUCCEEDED(IWICBitmapEncoder_Initialize(encoder, stream, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, &options)) && (format == 0 || set_jpeg_options(options, quality)) &&
              SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, options)) && SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, width, height)) &&
              SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &pixels)) && IsEqualGUID(&pixels, &wanted) &&
              SUCCEEDED(IWICBitmapFrameEncode_WriteSource(frame, source, NULL)) && SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) &&
              SUCCEEDED(IWICBitmapEncoder_Commit(encoder)) && SUCCEEDED(IStream_Stat(stream, &stat, STATFLAG_NONAME));
    if (ok) written = stat.cbSize.QuadPart;
    if (ok && written <= cap) {
        LARGE_INTEGER start = {0};
        ULONG got = 0;
        ok = SUCCEEDED(IStream_Seek(stream, start, STREAM_SEEK_SET, NULL)) && SUCCEEDED(IStream_Read(stream, out, (ULONG)written, &got)) &&
             got == written;
        if (!ok) written = 0;
    }
    if (options) IPropertyBag2_Release(options);
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (encoder) IWICBitmapEncoder_Release(encoder);
    if (stream) IStream_Release(stream);
    if (source) IWICBitmapSource_Release(source);
    if (bitmap) IWICBitmap_Release(bitmap);
    if (wic) IWICImagingFactory_Release(wic);
    return written;
}
