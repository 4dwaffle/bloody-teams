// Reads a JPEG or PNG file with the Windows Imaging Component.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <wincodec.h>
#include <stdint.h>

#define MAX_DECODED_SIDE 12000                       // a picked file is decoded whole on each pick:
#define MAX_DECODE_BYTES (256ull * 1024 * 1024)      // keep one decode from taking the memory

// Decodes to tight RGB rows, at most `max_side` wide or high. Fills the size and returns 0, or
// 1 when `cap` is too small for it, or -1 when this is no readable JPEG or PNG. The format comes
// from the file's content, not its name: a JPEG saved as .png is common.
int32_t rt_media_picture_read(const uint8_t *file, size_t file_len, uint32_t max_side, uint8_t *out, size_t cap,
                              uint32_t *width, uint32_t *height) {
  if (!file_len || file_len > MAX_DECODE_BYTES) return -1;
  const HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IWICImagingFactory *factory = NULL;
  IWICStream *stream = NULL;
  IWICBitmapDecoder *decoder = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICBitmapScaler *scaler = NULL;
  IWICFormatConverter *converter = NULL;
  int32_t result = -1;
  UINT w = 0, h = 0;
  GUID format;
#define TRY(call) \
  if (FAILED(call)) goto done
  TRY(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&factory));
  TRY(IWICImagingFactory_CreateStream(factory, &stream));
  TRY(IWICStream_InitializeFromMemory(stream, (BYTE *)(uintptr_t)file, (DWORD)file_len));
  TRY(IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL, WICDecodeMetadataCacheOnDemand, &decoder));
  TRY(IWICBitmapDecoder_GetContainerFormat(decoder, &format));
  if (!IsEqualGUID(&format, &GUID_ContainerFormatJpeg) && !IsEqualGUID(&format, &GUID_ContainerFormatPng)) goto done;
  TRY(IWICBitmapDecoder_GetFrame(decoder, 0, &frame));
  TRY(IWICBitmapFrameDecode_GetSize(frame, &w, &h));
  if (!w || !h || w > MAX_DECODED_SIDE || h > MAX_DECODED_SIDE || (uint64_t)w * h * 4 > MAX_DECODE_BYTES) goto done;
  IWICBitmapSource *source = (IWICBitmapSource *)frame;
  if (w > max_side || h > max_side) {
    const double scale = (double)max_side / (w > h ? w : h);
    w = (UINT)(w * scale + 0.5) ? (UINT)(w * scale + 0.5) : 1;
    h = (UINT)(h * scale + 0.5) ? (UINT)(h * scale + 0.5) : 1;
    TRY(IWICImagingFactory_CreateBitmapScaler(factory, &scaler));
    TRY(IWICBitmapScaler_Initialize(scaler, source, w, h, WICBitmapInterpolationModeFant));
    source = (IWICBitmapSource *)scaler;
  }
  *width = w;
  *height = h;
  if (cap < (size_t)w * h * 3) {
    result = 1;
    goto done;
  }
  TRY(IWICImagingFactory_CreateFormatConverter(factory, &converter));
  TRY(IWICFormatConverter_Initialize(converter, source, &GUID_WICPixelFormat24bppRGB, WICBitmapDitherTypeNone, NULL, 0,
                                     WICBitmapPaletteTypeCustom));
  TRY(IWICFormatConverter_CopyPixels(converter, NULL, w * 3, w * h * 3, out));
  result = 0;
#undef TRY
done:
  if (converter) IWICFormatConverter_Release(converter);
  if (scaler) IWICBitmapScaler_Release(scaler);
  if (frame) IWICBitmapFrameDecode_Release(frame);
  if (decoder) IWICBitmapDecoder_Release(decoder);
  if (stream) IWICStream_Release(stream);
  if (factory) IWICImagingFactory_Release(factory);
  if (SUCCEEDED(com)) CoUninitialize();
  return result;
}

// One factory for all frames of a camera: making it is most of the work for a small picture. Its
// apartment stays with it for the life of the process.
static IWICImagingFactory *shared_factory(void) {
  static IWICImagingFactory *volatile shared;
  IWICImagingFactory *made = shared;
  if (made) return made;
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&made))) return NULL;
  IWICImagingFactory *other = InterlockedCompareExchangePointer((void *volatile *)&shared, made, NULL);
  if (!other) return made;
  IWICImagingFactory_Release(made);
  return other;
}

void rt_media_swap_red_blue(uint8_t *pixels, size_t len) {
  for (size_t at = 0; at + 4 <= len; at += 4) {
    const uint8_t blue = pixels[at];
    pixels[at] = pixels[at + 2];
    pixels[at + 2] = blue;
  }
}

// One frame of a camera that sends JPEG pictures, as BGRA rows from the top. 0 and the size, 1
// when `cap` is too small, or -1 for anything that is no JPEG picture.
int32_t rt_media_jpeg_bgra(const uint8_t *data, size_t len, uint8_t *out, size_t cap, uint32_t *width, uint32_t *height) {
  if (len < 4 || len > MAX_DECODE_BYTES || data[0] != 0xff || data[1] != 0xd8) return -1;
  const HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IWICImagingFactory *factory = shared_factory();
  IWICStream *stream = NULL;
  IWICBitmapDecoder *decoder = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICFormatConverter *converter = NULL;
  int32_t result = -1;
  UINT w = 0, h = 0;
#define TRY(call) \
  if (FAILED(call)) goto done
  if (!factory) goto done;
  TRY(IWICImagingFactory_CreateStream(factory, &stream));
  TRY(IWICStream_InitializeFromMemory(stream, (BYTE *)(uintptr_t)data, (DWORD)len));
  TRY(IWICImagingFactory_CreateDecoder(factory, &GUID_ContainerFormatJpeg, NULL, &decoder));
  TRY(IWICBitmapDecoder_Initialize(decoder, (IStream *)stream, WICDecodeMetadataCacheOnDemand));
  TRY(IWICBitmapDecoder_GetFrame(decoder, 0, &frame));
  TRY(IWICBitmapFrameDecode_GetSize(frame, &w, &h));
  if (!w || !h || w > MAX_DECODED_SIDE || h > MAX_DECODED_SIDE) goto done;
  *width = w;
  *height = h;
  if (cap < (size_t)w * h * 4) {
    result = 1;
    goto done;
  }
  TRY(IWICImagingFactory_CreateFormatConverter(factory, &converter));
  TRY(IWICFormatConverter_Initialize(converter, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom));
  TRY(IWICFormatConverter_CopyPixels(converter, NULL, w * 4, w * h * 4, out));
  result = 0;
#undef TRY
done:
  if (converter) IWICFormatConverter_Release(converter);
  if (frame) IWICBitmapFrameDecode_Release(frame);
  if (decoder) IWICBitmapDecoder_Release(decoder);
  if (stream) IWICStream_Release(stream);
  if (SUCCEEDED(com)) CoUninitialize();
  return result;
}
