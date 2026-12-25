// Still pictures through ImageIO, the codecs of macOS.
#include "../posix/raster.h"

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PIXELS (512ull * 1024 * 1024)

static uint32_t number_of(CFDictionaryRef values, CFStringRef key) {
    CFNumberRef value = values ? CFDictionaryGetValue(values, key) : NULL;
    int64_t out = 0;
    return value && CFNumberGetValue(value, kCFNumberSInt64Type, &out) && out > 0 && out <= UINT32_MAX ? (uint32_t)out : 0;
}

static CFDictionaryRef one_number(CFStringRef key, double value) {
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberDoubleType, &value);
    CFDictionaryRef out = CFDictionaryCreate(NULL, (const void **)&key, (const void **)&number, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(number);
    return out;
}

// The pixels as they are in the file, when it has 8 bits of sRGB or of plain gray. Drawing would multiply the alpha in and lose bits, and turn
// gray by its curve, which no browser does.
static bool copy_straight(CGImageRef image, uint8_t *out, size_t w, size_t h) {
    size_t depth = CGImageGetBitsPerPixel(image) / 8, stride = CGImageGetBytesPerRow(image);
    CGBitmapInfo info = CGImageGetBitmapInfo(image);
    CGImageAlphaInfo alpha = info & kCGBitmapAlphaInfoMask;
    CGColorSpaceRef space = CGImageGetColorSpace(image);
    CFStringRef name = space ? CGColorSpaceCopyName(space) : NULL;
    bool gray = name && CFEqual(name, kCGColorSpaceGenericGrayGamma2_2), color = name && CFEqual(name, kCGColorSpaceSRGB);
    if (name) CFRelease(name);
    size_t colors = gray ? 1 : 3;
    if ((!gray && !color) || CGImageGetBitsPerComponent(image) != 8 || (depth != colors && depth != colors + 1)) return false;
    if (info & kCGBitmapByteOrderMask & ~kCGBitmapByteOrder32Big) return false;
    if (depth == colors ? alpha != kCGImageAlphaNone : alpha != kCGImageAlphaLast && alpha != kCGImageAlphaNoneSkipLast) return false;
    CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(image));
    bool whole = data && (size_t)CFDataGetLength(data) >= stride * (h - 1) + w * depth;
    if (whole) {
        const uint8_t *from = CFDataGetBytePtr(data);
        for (size_t y = 0; y < h; y++) {
            for (size_t x = 0; x < w; x++) {
                const uint8_t *p = from + y * stride + x * depth;
                uint8_t *to = out + (y * w + x) * 4;
                for (size_t c = 0; c < 3; c++) to[c] = p[gray ? 0 : c];
                to[3] = alpha == kCGImageAlphaLast ? p[colors] : 255;
            }
        }
    }
    if (data) CFRelease(data);
    return whole;
}

static bool draw(CGImageRef image, uint8_t *out, size_t w, size_t h) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(out, w, h, 8, w * 4, space, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    if (!context) return false;
    CGContextSetBlendMode(context, kCGBlendModeCopy);
    CGContextDrawImage(context, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), image);
    CGContextRelease(context);
    for (size_t i = 0; i < w * h * 4; i += 4) {
        uint32_t a = out[i + 3];
        if (a == 0 || a == 255) continue;
        for (size_t c = i; c < i + 3; c++) {
            uint32_t v = (out[c] * 255u + a / 2) / a;
            out[c] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
    return true;
}

uint8_t *raster_decode(int format, const uint8_t *bytes, size_t len, uint32_t edge, uint32_t *w, uint32_t *h, uint32_t *full_w, uint32_t *full_h) {
    *w = *h = *full_w = *full_h = 0;
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, bytes, (CFIndex)len, kCFAllocatorNull);
    CGImageSourceRef source = data ? CGImageSourceCreateWithData(data, NULL) : NULL;
    CFDictionaryRef values = source ? CGImageSourceCopyPropertiesAtIndex(source, 0, NULL) : NULL;
    *full_w = number_of(values, kCGImagePropertyPixelWidth);
    *full_h = number_of(values, kCGImagePropertyPixelHeight);
    if (values) CFRelease(values);
    uint8_t *out = NULL;
    if (*full_w && *full_h && (uint64_t)*full_w * *full_h <= MAX_PIXELS / 4) {
        int skip = 1;
        while (format == RASTER_JPEG && edge && skip < 8 && (*full_w > *full_h ? *full_w : *full_h) / (uint32_t)(skip * 2) >= edge) skip *= 2;
        CFDictionaryRef options = skip > 1 ? one_number(kCGImageSourceSubsampleFactor, skip) : NULL;
        CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, options);
        if (options) CFRelease(options);
        // A picture that ends early has an image too; what is missing stays empty.
        size_t iw = image ? CGImageGetWidth(image) : 0, ih = image ? CGImageGetHeight(image) : 0;
        if (iw && ih) out = calloc(iw * ih, 4);
        if (out && !copy_straight(image, out, iw, ih) && !draw(image, out, iw, ih)) {
            free(out);
            out = NULL;
        }
        *w = (uint32_t)iw;
        *h = (uint32_t)ih;
        if (image) CGImageRelease(image);
    }
    if (source) CFRelease(source);
    if (data) CFRelease(data);
    return out;
}

uint8_t *raster_encode(int format, bool alpha, float quality, const uint8_t *rgba, uint32_t w, uint32_t h, size_t *len) {
    *len = 0;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef pixels = CGDataProviderCreateWithData(NULL, rgba, (size_t)w * h * 4, NULL);
    CGImageRef image = CGImageCreate(w, h, 8, 32, (size_t)w * 4, space, (CGBitmapInfo)(alpha ? kCGImageAlphaLast : kCGImageAlphaNoneSkipLast), pixels, NULL, false,
                                     kCGRenderingIntentDefault);
    CFMutableDataRef file = CFDataCreateMutable(NULL, 0);
    CGImageDestinationRef writer = file ? CGImageDestinationCreateWithData(file, format == RASTER_JPEG ? CFSTR("public.jpeg") : CFSTR("public.png"), 1, NULL) : NULL;
    uint8_t *out = NULL;
    if (writer && image) {
        CFDictionaryRef options = format == RASTER_JPEG ? one_number(kCGImageDestinationLossyCompressionQuality, quality) : NULL;
        CGImageDestinationAddImage(writer, image, options);
        if (options) CFRelease(options);
        if (CGImageDestinationFinalize(writer) && (out = malloc((size_t)CFDataGetLength(file) + 1))) {
            *len = (size_t)CFDataGetLength(file);
            memcpy(out, CFDataGetBytePtr(file), *len);
        }
    }
    if (writer) CFRelease(writer);
    if (file) CFRelease(file);
    if (image) CGImageRelease(image);
    CGDataProviderRelease(pixels);
    CGColorSpaceRelease(space);
    return out;
}
