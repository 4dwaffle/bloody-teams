// The cameras of macOS for `camera.c`, over AVFoundation.
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <stdio.h>
#include "camera.h"
#include "permission.h"

void camera_thread_begins(void) {}
void camera_thread_ends(void) {}

static NSArray<AVCaptureDevice *> *cameras(void) {
    NSArray *kinds = @[AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternal, AVCaptureDeviceTypeContinuityCamera];
    NSArray<AVCaptureDevice *> *all = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:kinds mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified].devices;
    // The first one is the default camera of a call: the one the user chose in the system, as other programs do it.
    AVCaptureDevice *first = AVCaptureDevice.systemPreferredCamera;
    if (![all containsObject:first]) first = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
    if (![all containsObject:first] || all.firstObject == first) return all;
    NSMutableArray<AVCaptureDevice *> *out = [all mutableCopy];
    [out removeObject:first];
    [out insertObject:first atIndex:0];
    return out;
}

// Asks for no permission: the names are open to everyone.
int camera_list(int backend, char *text, size_t room, size_t *used) {
    if (backend != BACKEND_SYSTEM) return 1; // there is no second kind of camera
    @autoreleasepool {
        for (AVCaptureDevice *camera in cameras()) {
            const char *id = camera.uniqueID.UTF8String, *name = camera.localizedName.UTF8String;
            if (!id || !name || *used + strlen(id) + strlen(name) + 4 > room) continue;
            list_field(text, room, used, id, '\t');
            list_field(text, room, used, name, '\n');
        }
        return 1;
    }
}

// ---- frames ----

@interface CameraFrames : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end
@implementation CameraFrames {
  @public
    frame_slot *_slot; // the camera thread stops the session before the slot goes
    int32_t _rate;
    NSMutableData *_packed;
}
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
    (void)output, (void)connection;
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) {
        slot_problem(_slot, "No sample");
        return;
    }
    const size_t width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
    if (CVPixelBufferGetPlaneCount(image) == 2 && width && height && !(width % 2) && !(height % 2)) {
        const size_t len = width * height * 3 / 2;
        if (_packed.length < len) _packed = [NSMutableData dataWithLength:len];
        uint8_t *to = _packed.mutableBytes;
        for (size_t plane = 0; plane < 2; plane++) {
            const uint8_t *from = CVPixelBufferGetBaseAddressOfPlane(image, plane);
            const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane), rows = plane ? height / 2 : height;
            for (size_t y = 0; y < rows; y++, to += width) memcpy(to, from + y * stride, width);
        }
        const camera_format format = {PIXEL_NV12, (int32_t)width, (int32_t)height, (int32_t)width, (int32_t)height, _rate, 0, 0};
        slot_push(_slot, &format, _packed.bytes, len, _slot->generation);
    } else {
        slot_problem(_slot, "Buffer Size is 0");
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}
@end

// ---- an open camera ----

static void add_format(camera *c, int32_t width, int32_t height, int rate) {
    if (rate <= 0 || width < 2 || height < 2 || c->format_count == CAMERA_FORMATS) return;
    for (int i = 0; i < c->format_count; i++) if (c->formats[i].width == width && c->formats[i].height == height && c->formats[i].frame_rate == rate) return;
    c->formats[c->format_count++] = (camera_format){PIXEL_NV12, width, height, width, height, rate, 0, 0};
}
// macOS turns every format of the camera into NV12, so only the size and the rate count.
static void list_formats(AVCaptureDevice *device, camera *c) {
    for (AVCaptureDeviceFormat *format in device.formats) {
        const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
        for (AVFrameRateRange *range in format.videoSupportedFrameRateRanges) {
            if (range.minFrameRate <= CAPTURE_FPS + 0.1 && range.maxFrameRate >= CAPTURE_FPS - 0.1) add_format(c, size.width, size.height, CAPTURE_FPS);
            else add_format(c, size.width, size.height, (int)lround(range.maxFrameRate));
        }
    }
}
static int set_format(AVCaptureDevice *device, camera_format wanted) {
    for (AVCaptureDeviceFormat *format in device.formats) {
        const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
        if (size.width != wanted.width || size.height != wanted.height) continue;
        for (AVFrameRateRange *range in format.videoSupportedFrameRateRanges) {
            if (range.minFrameRate > wanted.frame_rate + 0.6 || range.maxFrameRate < wanted.frame_rate - 0.6) continue;
            CMTime duration = CMTimeMake(1, wanted.frame_rate);
            // A camera that has only 30000/1001 frames refuses 1/30.
            if (CMTimeCompare(duration, range.minFrameDuration) < 0) duration = range.minFrameDuration;
            if (CMTimeCompare(duration, range.maxFrameDuration) > 0) duration = range.maxFrameDuration;
            device.activeFormat = format;
            device.activeVideoMinFrameDuration = duration;
            device.activeVideoMaxFrameDuration = duration;
            return 1;
        }
    }
    return 0;
}

static AVCaptureSession *start(AVCaptureDevice *device, camera_format wanted, CameraFrames *frames, dispatch_queue_t queue, char *detail, size_t room) {
    NSError *error = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
    if (!input) {
        snprintf(detail, room, "Could not open device: %s", error.localizedDescription.UTF8String ?: "");
        return nil;
    }
    AVCaptureSession *session = [AVCaptureSession new];
    AVCaptureVideoDataOutput *output = [AVCaptureVideoDataOutput new];
    output.videoSettings = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey: @(wanted.width),
        (id)kCVPixelBufferHeightKey: @(wanted.height),
    };
    output.alwaysDiscardsLateVideoFrames = YES;
    [output setSampleBufferDelegate:frames queue:queue];
    if (![session canAddInput:input] || ![session canAddOutput:output]) {
        snprintf(detail, room, "camera format: refused");
        return nil;
    }
    [session beginConfiguration];
    [session addInput:input];
    [session addOutput:output];
    [session commitConfiguration];
    // The session puts its own format in place at the start, unless the device is locked until then.
    if (![device lockForConfiguration:&error]) {
        snprintf(detail, room, "camera format: %s", error.localizedDescription.UTF8String ?: "");
        return nil;
    }
    const int fits = set_format(device, wanted);
    if (fits) [session startRunning];
    [device unlockForConfiguration];
    if (fits && session.running) return session;
    snprintf(detail, room, fits ? "camera start: refused" : "camera format: refused");
    return nil;
}

static void run(camera *c) {
    c->list_status = STATUS_FAILED;
    if (!allowed(AVMediaTypeVideo, @"NSCameraUsageDescription", &c->stop, UINT32_MAX)) {
        snprintf(c->list_detail, sizeof c->list_detail, "camera access denied");
        return;
    }
    NSString *id = @(c->id);
    AVCaptureDevice *device = id.length ? [AVCaptureDevice deviceWithUniqueID:id] : nil;
    if (!device) {
        snprintf(c->list_detail, sizeof c->list_detail, "Could not open device: No device");
        return;
    }
    list_formats(device, c);
    c->list_status = STATUS_OK;
    pf_event_set(&c->listed);
    if (!camera_wait_for_order(c)) return;

    snprintf(c->start_detail, sizeof c->start_detail, "the camera has no format for a call");
    CameraFrames *frames = [CameraFrames new];
    frames->_slot = &c->slot;
    dispatch_queue_t queue = dispatch_queue_create("bloody-teams.camera", DISPATCH_QUEUE_SERIAL);
    AVCaptureSession *session = nil;
    for (int i = 0; i < c->order_count && !session && !pf_get(&c->stop); i++) {
        const attempt a = c->order[i];
        if (a.index < 0 || a.index >= c->format_count || (!a.any_rate && c->formats[a.index].frame_rate < CAPTURE_FPS)) continue;
        frames->_rate = c->formats[a.index].frame_rate;
        session = start(device, c->formats[a.index], frames, queue, c->start_detail, sizeof c->start_detail);
        if (session) c->active = c->formats[a.index];
    }
    c->start_status = session ? STATUS_OK : STATUS_FAILED;
    pf_event_set(&c->started);
    if (!session) return;
    while (!pf_get(&c->stop)) {
        pf_sleep_ms(50);
        if (device.connected && session.running) continue;
        slot_problem(&c->slot, "the camera stream ended");
        break;
    }
    [session stopRunning];
    [(AVCaptureVideoDataOutput *)session.outputs.firstObject setSampleBufferDelegate:nil queue:NULL];
    dispatch_sync(queue, ^{}); // the last frame is through
}
void camera_run(camera *c) {
    @autoreleasepool {
        run(c);
    }
}
