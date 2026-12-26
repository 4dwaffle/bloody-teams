// PNG reading, scaling and writing through ImageIO.
#include "rt.h"
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

// Decodes an image and scales it to `size` square, straight RGBA. 1 when `out` was filled.
int32_t rt_desktop_image_rgba(const uint8_t *image, size_t len, uint32_t size, uint8_t *out, size_t out_len) {
    if (len == 0 || size == 0 || out_len != (size_t)size * size * 4) return 0;
    @autoreleasepool {
        NSData *data = [NSData dataWithBytesNoCopy:(void *)image length:len freeWhenDone:NO];
        CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
        CGImageRef picture = source != NULL ? CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
        if (source != NULL) CFRelease(source);
        if (picture == NULL) return 0;
        memset(out, 0, out_len);
        CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        // Scaled premultiplied, so transparent pixels do not bleed their colour into the edges.
        CGContextRef context = CGBitmapContextCreate(out, size, size, 8, (size_t)size * 4, colors,
                                                     (CGBitmapInfo)kCGBitmapByteOrder32Big | (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        if (context != NULL) {
            CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
            CGContextDrawImage(context, CGRectMake(0, 0, size, size), picture);
            CGContextRelease(context);
        }
        CGColorSpaceRelease(colors);
        CGImageRelease(picture);
        if (context == NULL) return 0;
    }
    for (size_t at = 0; at < out_len; at += 4) {
        uint32_t alpha = out[at + 3];
        if (alpha == 0 || alpha == 255) continue;
        for (int c = 0; c < 3; c++) {
            uint32_t straight = (out[at + c] * 255u + alpha / 2) / alpha;
            out[at + c] = (uint8_t)(straight > 255 ? 255 : straight);
        }
    }
    return 1;
}

// Writes straight RGBA pixels as a PNG file. 1 on success.
int32_t rt_desktop_png_write(const uint8_t *path, size_t path_len, const uint8_t *rgba, size_t rgba_len, uint32_t width, uint32_t height) {
    if (path_len == 0 || width == 0 || height == 0 || rgba_len != (size_t)width * height * 4) return 0;
    @autoreleasepool {
        NSData *data = [NSData dataWithBytesNoCopy:(void *)rgba length:rgba_len freeWhenDone:NO];
        CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
        CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGImageRef picture = CGImageCreate(width, height, 8, 32, (size_t)width * 4, colors,
                                           (CGBitmapInfo)kCGBitmapByteOrder32Big | (CGBitmapInfo)kCGImageAlphaLast, provider, NULL, false,
                                           kCGRenderingIntentDefault);
        NSURL *file = [NSURL fileURLWithPath:rt_text(path, path_len) ?: @"" isDirectory:NO];
        CGImageDestinationRef to = picture != NULL ? CGImageDestinationCreateWithURL((__bridge CFURLRef)file, CFSTR("public.png"), 1, NULL) : NULL;
        bool written = false;
        if (to != NULL) {
            CGImageDestinationAddImage(to, picture, NULL);
            written = CGImageDestinationFinalize(to);
            CFRelease(to);
        }
        if (picture != NULL) CGImageRelease(picture);
        CGColorSpaceRelease(colors);
        CGDataProviderRelease(provider);
        return written ? 1 : 0;
    }
}
