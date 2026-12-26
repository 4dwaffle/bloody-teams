// Reads JPEG and PNG pictures with Image I/O.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#define MAX_DECODED_SIDE 12000                       // a picked file is decoded whole on each pick:
#define MAX_DECODE_BYTES (256ull * 1024 * 1024)      // keep one decode from taking the memory

// The first picture of a file when it is a JPEG or PNG of a sane size. The caller releases it.
static CGImageRef decode(const uint8_t *data, size_t len, uint32_t *width, uint32_t *height) {
    CFDataRef bytes = CFDataCreateWithBytesNoCopy(NULL, data, (CFIndex)len, kCFAllocatorNull);
    CGImageSourceRef source = bytes ? CGImageSourceCreateWithData(bytes, NULL) : NULL;
    CGImageRef image = NULL;
    CFStringRef type = source ? CGImageSourceGetType(source) : NULL;
    if (type && (CFEqual(type, CFSTR("public.jpeg")) || CFEqual(type, CFSTR("public.png")))) {
        // The size first: nothing is decoded for it.
        NSDictionary *about = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
        const uint64_t w = [about[(id)kCGImagePropertyPixelWidth] unsignedLongLongValue], h = [about[(id)kCGImagePropertyPixelHeight] unsignedLongLongValue];
        if (w && h && w <= MAX_DECODED_SIDE && h <= MAX_DECODED_SIDE && w * h * 4 <= MAX_DECODE_BYTES) {
            // Decoded at once, so nothing reads `data` after this call.
            image = CGImageSourceCreateImageAtIndex(source, 0, (__bridge CFDictionaryRef)@{(id)kCGImageSourceShouldCacheImmediately: @YES});
            *width = (uint32_t)w;
            *height = (uint32_t)h;
        }
    }
    if (source) CFRelease(source);
    if (bytes) CFRelease(bytes);
    return image;
}

// Draws into rows of 4 bytes. The colours stay as they are in the file, whatever its profile says.
static int draw(CGImageRef image, uint8_t *out, uint32_t width, uint32_t height, CGBitmapInfo order) {
    CGColorSpaceRef space = CGImageGetColorSpace(image);
    space = space && CGColorSpaceGetModel(space) == kCGColorSpaceModelRGB && CGColorSpaceSupportsOutput(space) ? CGColorSpaceRetain(space) : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(out, width, height, 8, (size_t)width * 4, space, order);
    CGColorSpaceRelease(space);
    if (!context) return 0;
    CGContextSetBlendMode(context, kCGBlendModeCopy);
    CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
    CGContextRelease(context);
    return 1;
}

// Decodes to tight RGB rows, at most `max_side` wide or high. Fills the size and returns 0, or
// 1 when `cap` is too small for it, or -1 when this is no readable JPEG or PNG. The format comes
// from the file's content, not its name: a JPEG saved as .png is common.
int32_t rt_media_picture_read(const uint8_t *file, size_t file_len, uint32_t max_side, uint8_t *out, size_t cap,
                              uint32_t *width, uint32_t *height) {
    if (!file_len || file_len > MAX_DECODE_BYTES || !max_side) return -1;
    @autoreleasepool {
        uint32_t w = 0, h = 0;
        CGImageRef image = decode(file, file_len, &w, &h);
        if (!image) return -1;
        if (w > max_side || h > max_side) {
            const double scale = (double)max_side / (w > h ? w : h);
            w = (uint32_t)(w * scale + 0.5) ? (uint32_t)(w * scale + 0.5) : 1;
            h = (uint32_t)(h * scale + 0.5) ? (uint32_t)(h * scale + 0.5) : 1;
        }
        *width = w;
        *height = h;
        int32_t result = 1;
        if (cap >= (size_t)w * h * 3) {
            uint8_t *pixels = calloc((size_t)w * h, 4);
            result = pixels && draw(image, pixels, w, h, (CGBitmapInfo)kCGImageAlphaPremultipliedLast) ? 0 : -1;
            for (size_t i = 0; !result && i < (size_t)w * h; i++) {
                const uint8_t *p = pixels + i * 4;
                // A transparent picture shows its own colours, as without the alpha channel.
                for (int c = 0; c < 3; c++) out[i * 3 + (size_t)c] = p[3] && p[3] < 255 ? (uint8_t)MIN(255, (p[c] * 255 + p[3] / 2) / p[3]) : p[c];
            }
            free(pixels);
        }
        CGImageRelease(image);
        return result;
    }
}

// One frame of a camera that sends JPEG pictures, as BGRA rows from the top. 0 and the size, 1
// when `cap` is too small, or -1 for anything that is no JPEG picture.
int32_t rt_media_jpeg_bgra(const uint8_t *data, size_t len, uint8_t *out, size_t cap, uint32_t *width, uint32_t *height) {
    if (len < 4 || len > MAX_DECODE_BYTES || data[0] != 0xff || data[1] != 0xd8) return -1;
    @autoreleasepool {
        uint32_t w = 0, h = 0;
        CGImageRef image = decode(data, len, &w, &h);
        if (!image) return -1;
        *width = w;
        *height = h;
        int32_t result = 1;
        if (cap >= (size_t)w * h * 4) result = draw(image, out, w, h, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little) ? 0 : -1;
        CGImageRelease(image);
        return result;
    }
}
