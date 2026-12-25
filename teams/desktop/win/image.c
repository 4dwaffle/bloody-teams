// PNG reading, scaling and writing through the Windows Imaging Component.
#include "rt.h"
#include <wincodec.h>

static IWICImagingFactory *factory(void) {
    rt_com();
    IWICImagingFactory *wic = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IWICImagingFactory, (void **)&wic);
    return SUCCEEDED(hr) ? wic : NULL;
}

// Decodes an image and scales it to `size` square, straight RGBA. 1 when `out` was filled.
int32_t rt_desktop_image_rgba(const uint8_t *image, size_t len, uint32_t size, uint8_t *out,
                              size_t out_len) {
    if (len == 0 || len > UINT32_MAX || size == 0 || out_len != (size_t)size * size * 4) return 0;
    IWICImagingFactory *wic = factory();
    if (wic == NULL) return 0;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapSource *premultiplied = NULL, *straight = NULL;
    IWICBitmapScaler *scaler = NULL;
    HRESULT hr = IWICImagingFactory_CreateStream(wic, &stream);
    if (SUCCEEDED(hr)) hr = IWICStream_InitializeFromMemory(stream, (BYTE *)image, (DWORD)len);
    if (SUCCEEDED(hr)) {
        hr = IWICImagingFactory_CreateDecoderFromStream(wic, (IStream *)stream, NULL,
                                                        WICDecodeMetadataCacheOnDemand, &decoder);
    }
    if (SUCCEEDED(hr)) hr = IWICBitmapDecoder_GetFrame(decoder, 0, &frame);
    // Scaled premultiplied, so transparent pixels do not bleed their colour into the edges.
    if (SUCCEEDED(hr)) {
        hr = WICConvertBitmapSource(&GUID_WICPixelFormat32bppPRGBA, (IWICBitmapSource *)frame,
                                    &premultiplied);
    }
    if (SUCCEEDED(hr)) hr = IWICImagingFactory_CreateBitmapScaler(wic, &scaler);
    if (SUCCEEDED(hr)) {
        hr = IWICBitmapScaler_Initialize(scaler, premultiplied, size, size,
                                         WICBitmapInterpolationModeHighQualityCubic);
    }
    if (SUCCEEDED(hr)) {
        hr = WICConvertBitmapSource(&GUID_WICPixelFormat32bppRGBA, (IWICBitmapSource *)scaler,
                                    &straight);
    }
    if (SUCCEEDED(hr)) {
        hr = IWICBitmapSource_CopyPixels(straight, NULL, size * 4, (UINT)out_len, out);
    }
    if (straight != NULL) IWICBitmapSource_Release(straight);
    if (scaler != NULL) IWICBitmapScaler_Release(scaler);
    if (premultiplied != NULL) IWICBitmapSource_Release(premultiplied);
    if (frame != NULL) IWICBitmapFrameDecode_Release(frame);
    if (decoder != NULL) IWICBitmapDecoder_Release(decoder);
    if (stream != NULL) IWICStream_Release(stream);
    IWICImagingFactory_Release(wic);
    return SUCCEEDED(hr) ? 1 : 0;
}

// Writes straight RGBA pixels as a PNG file. 1 on success.
int32_t rt_desktop_png_write(const uint8_t *path, size_t path_len, const uint8_t *rgba,
                             size_t rgba_len, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || rgba_len > UINT32_MAX ||
        rgba_len != (size_t)width * height * 4) {
        return 0;
    }
    wchar_t *wide = rt_wide(path, path_len);
    IWICImagingFactory *wic = wide != NULL ? factory() : NULL;
    if (wic == NULL) {
        free(wide);
        return 0;
    }
    IWICBitmap *bitmap = NULL;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    HRESULT hr = IWICImagingFactory_CreateBitmapFromMemory(
        wic, width, height, &GUID_WICPixelFormat32bppRGBA, width * 4, (UINT)rgba_len, (BYTE *)rgba,
        &bitmap);
    if (SUCCEEDED(hr)) hr = IWICImagingFactory_CreateStream(wic, &stream);
    if (SUCCEEDED(hr)) hr = IWICStream_InitializeFromFilename(stream, wide, GENERIC_WRITE);
    if (SUCCEEDED(hr)) {
        hr = IWICImagingFactory_CreateEncoder(wic, &GUID_ContainerFormatPng, NULL, &encoder);
    }
    if (SUCCEEDED(hr)) {
        hr = IWICBitmapEncoder_Initialize(encoder, (IStream *)stream, WICBitmapEncoderNoCache);
    }
    if (SUCCEEDED(hr)) hr = IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL);
    if (SUCCEEDED(hr)) hr = IWICBitmapFrameEncode_Initialize(frame, NULL);
    if (SUCCEEDED(hr)) {
        hr = IWICBitmapFrameEncode_WriteSource(frame, (IWICBitmapSource *)bitmap, NULL);
    }
    if (SUCCEEDED(hr)) hr = IWICBitmapFrameEncode_Commit(frame);
    if (SUCCEEDED(hr)) hr = IWICBitmapEncoder_Commit(encoder);
    if (frame != NULL) IWICBitmapFrameEncode_Release(frame);
    if (encoder != NULL) IWICBitmapEncoder_Release(encoder);
    if (stream != NULL) IWICStream_Release(stream);
    if (bitmap != NULL) IWICBitmap_Release(bitmap);
    IWICImagingFactory_Release(wic);
    free(wide);
    return SUCCEEDED(hr) ? 1 : 0;
}

HICON rt_icon_from_bgra(const uint8_t *pixels, uint32_t size) {
    HBITMAP color = CreateBitmap((int)size, (int)size, 1, 32, pixels);
    HBITMAP mask = CreateBitmap((int)size, (int)size, 1, 1, NULL);
    ICONINFO info = { .fIcon = TRUE, .hbmMask = mask, .hbmColor = color };
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}
