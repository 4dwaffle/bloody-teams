// The sound devices of macOS for `sound.c`, straight from Core Audio.
//
// A microphone and a tap on what programs play are both devices that give sound to a callback. The thread of the
// stream only looks after them.
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include "permission.h"
#include "sound.h"

#define ASK_LIMIT_MS 60000
#define CONVERTED_FRAMES 4096

struct sound_device {
    AudioObjectID device, tap, aggregate; // the last two for the sound of programs
    AudioDeviceIOProcID callback;
    stream *into;
    AudioStreamBasicDescription format; // of the device now
    AudioConverterRef converter;        // to the format the stream began with, once the device has another one
    AudioBufferList *given;             // what the converter reads
    UInt32 given_frames;
    UInt32 given_at;
};

void sound_thread_begins(void) {}
void sound_thread_ends(void) {}

// ---- properties ----

static AudioObjectPropertyAddress property(AudioObjectPropertySelector what, AudioObjectPropertyScope scope) { return (AudioObjectPropertyAddress){what, scope, kAudioObjectPropertyElementMain}; }
static OSStatus read_property(AudioObjectID of, AudioObjectPropertySelector what, AudioObjectPropertyScope scope, void *out, UInt32 size) {
    const AudioObjectPropertyAddress address = property(what, scope);
    return AudioObjectGetPropertyData(of, &address, 0, NULL, &size, out);
}
static NSString *text_of(AudioObjectID device, AudioObjectPropertySelector what) {
    CFStringRef text = NULL;
    if (read_property(device, what, kAudioObjectPropertyScopeGlobal, &text, sizeof text) || !text) return @"";
    return CFBridgingRelease(text);
}
static NSArray<NSNumber *> *devices(void) {
    const AudioObjectPropertyAddress address = property(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    UInt32 size = 0;
    NSMutableArray<NSNumber *> *out = [NSMutableArray array];
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, NULL, &size) || !size) return out;
    NSMutableData *ids = [NSMutableData dataWithLength:size];
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, ids.mutableBytes)) return out;
    const AudioObjectID *at = ids.bytes;
    for (UInt32 i = 0; i < size / sizeof *at; i++) [out addObject:@(at[i])];
    return out;
}
static int has_input(AudioObjectID device) {
    const AudioObjectPropertyAddress address = property(kAudioDevicePropertyStreams, kAudioDevicePropertyScopeInput);
    UInt32 size = 0;
    return AudioObjectGetPropertyDataSize(device, &address, 0, NULL, &size) == noErr && size > 0;
}
static AudioObjectID default_device(int render) {
    AudioObjectID device = kAudioObjectUnknown;
    read_property(kAudioObjectSystemObject, render ? kAudioHardwarePropertyDefaultOutputDevice : kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, &device, sizeof device);
    return device;
}
// By its UID or, for an old choice, its name. An empty id is the default.
static AudioObjectID find_microphone(const char *id) {
    if (!id[0]) return default_device(0);
    NSString *wanted = @(id);
    if (!wanted) return kAudioObjectUnknown;
    AudioObjectID named = kAudioObjectUnknown;
    for (NSNumber *number in devices()) {
        const AudioObjectID device = number.unsignedIntValue;
        if (!has_input(device)) continue;
        if ([text_of(device, kAudioDevicePropertyDeviceUID) isEqualToString:wanted]) return device;
        if (named == kAudioObjectUnknown && [text_of(device, kAudioObjectPropertyName) isEqualToString:wanted]) named = device;
    }
    return named;
}

size_t sound_default(int render, char *out, size_t room) {
    @autoreleasepool {
        const AudioObjectID device = default_device(render);
        const char *id = device == kAudioObjectUnknown ? "" : text_of(device, kAudioDevicePropertyDeviceUID).UTF8String;
        const size_t len = strlen(id);
        if (len > room) return 0;
        memcpy(out, id, len);
        return len;
    }
}

// ---- the callback ----

static OSStatus feed_converter(AudioConverterRef converter, UInt32 *packets, AudioBufferList *data, AudioStreamPacketDescription **descriptions, void *user) {
    (void)converter, (void)descriptions;
    sound_device *d = user;
    const UInt32 left = d->given_frames - d->given_at, frame = d->format.mBytesPerFrame;
    *packets = MIN(*packets, left);
    data->mBuffers[0] = d->given->mBuffers[0];
    data->mBuffers[0].mData = (uint8_t *)d->given->mBuffers[0].mData + d->given_at * frame;
    data->mBuffers[0].mDataByteSize = *packets * frame;
    d->given_at += *packets;
    return *packets ? noErr : 1; // for now
}
static OSStatus on_sound(AudioObjectID device, const AudioTimeStamp *now, const AudioBufferList *input, const AudioTimeStamp *input_time, AudioBufferList *output, const AudioTimeStamp *output_time, void *user) {
    (void)device, (void)now, (void)input_time, (void)output, (void)output_time;
    sound_device *d = user;
    // A device with several streams gives several buffers; the first is the microphone.
    if (!input || !input->mNumberBuffers || !input->mBuffers[0].mData || !d->format.mBytesPerFrame) return noErr;
    if (!d->converter) {
        stream_push(d->into, input->mBuffers[0].mData, input->mBuffers[0].mDataByteSize);
        return noErr;
    }
    d->given = (AudioBufferList *)(uintptr_t)input;
    d->given_frames = input->mBuffers[0].mDataByteSize / d->format.mBytesPerFrame;
    d->given_at = 0;
    const UInt32 channels = d->into->info.channels;
    for (;;) {
        float out[CONVERTED_FRAMES];
        UInt32 frames = CONVERTED_FRAMES / channels;
        AudioBufferList to = {1, {{channels, sizeof out, out}}};
        const OSStatus status = AudioConverterFillComplexBuffer(d->converter, feed_converter, d, &frames, &to, NULL);
        if (frames) stream_push(d->into, (const uint8_t *)out, (size_t)frames * channels * sizeof(float));
        if (status || !frames) return noErr;
    }
}

// ---- a stream ----

static int refuse(char *detail, const char *what, OSStatus code) {
    snprintf(detail, DETAIL_BYTES, "%s: %d", what, (int)code);
    return code == kAudioDevicePermissionsError ? STATUS_DENIED : STATUS_FAILED;
}
static int is_float(const AudioStreamBasicDescription *f) {
    return f->mFormatID == kAudioFormatLinearPCM && (f->mFormatFlags & kAudioFormatFlagIsFloat) && f->mBitsPerChannel == 32 && f->mChannelsPerFrame && f->mSampleRate > 0 && f->mBytesPerFrame == 4 * f->mChannelsPerFrame;
}
static AudioStreamBasicDescription float_format(double rate, UInt32 channels) {
    return (AudioStreamBasicDescription){rate, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, 4 * channels, 1, 4 * channels, channels, 32, 0};
}

// The sound of programs: a tap, and a device around it that nobody else sees.
static OSStatus open_tap(sound_device *d, int kind, uint32_t process_id) {
    if (@available(macOS 14.4, *)) {
        NSArray<NSNumber *> *programs = @[];
        if (kind != KIND_ENDPOINT) {
            const AudioObjectPropertyAddress address = property(kAudioHardwarePropertyTranslatePIDToProcessObject, kAudioObjectPropertyScopeGlobal);
            const pid_t pid = (pid_t)process_id;
            AudioObjectID program = kAudioObjectUnknown;
            UInt32 size = sizeof program;
            const OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof pid, &pid, &size, &program);
            if (status) return status;
            // Without the program left out the call would hear itself.
            if (program == kAudioObjectUnknown) return kAudioHardwareBadObjectError;
            programs = @[@(program)];
        }
        CATapDescription *about = kind == KIND_INCLUDE_PROCESS ? [[CATapDescription alloc] initMonoMixdownOfProcesses:programs] : [[CATapDescription alloc] initMonoGlobalTapButExcludeProcesses:programs];
        about.name = @"Bloody Teams";
        about.privateTap = YES;
        about.muteBehavior = CATapUnmuted;
        OSStatus status = AudioHardwareCreateProcessTap(about, &d->tap);
        if (status) return status;
        NSDictionary *around = @{
            @kAudioAggregateDeviceNameKey: @"Bloody Teams",
            @kAudioAggregateDeviceUIDKey: NSUUID.UUID.UUIDString,
            @kAudioAggregateDeviceIsPrivateKey: @YES,
            @kAudioAggregateDeviceTapAutoStartKey: @NO,
            @kAudioAggregateDeviceTapListKey: @[@{@kAudioSubTapUIDKey: about.UUID.UUIDString, @kAudioSubTapDriftCompensationKey: @YES}],
        };
        status = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)around, &d->aggregate);
        d->device = d->aggregate;
        return status;
    }
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus begin(sound_device *d) {
    OSStatus status = AudioDeviceCreateIOProcID(d->device, on_sound, d, &d->callback);
    if (!status) status = AudioDeviceStart(d->device, d->callback);
    return status;
}
static void end(sound_device *d) {
    if (d->callback) {
        AudioDeviceStop(d->device, d->callback);
        AudioDeviceDestroyIOProcID(d->device, d->callback); // the callback does not run after this
    }
    d->callback = NULL;
    if (d->converter) AudioConverterDispose(d->converter);
    d->converter = NULL;
}

static int start(stream *s, sound_device *d) {
    const int microphone = s->kind == KIND_COMMUNICATIONS || s->kind == KIND_MICROPHONE;
    NSString *name = @"";
    d->into = s;
    if (microphone) {
        if (!allowed(AVMediaTypeAudio, @"NSMicrophoneUsageDescription", &s->stop, ASK_LIMIT_MS)) {
            snprintf(s->detail, DETAIL_BYTES, "microphone access denied");
            return STATUS_DENIED;
        }
        d->device = find_microphone(s->id);
        if (d->device == kAudioObjectUnknown) {
            snprintf(s->detail, DETAIL_BYTES, s->id[0] ? "microphone: the chosen device is not an active capture device" : "default microphone: there is none");
            return STATUS_FAILED;
        }
        name = text_of(d->device, kAudioObjectPropertyName);
    } else {
        const OSStatus status = open_tap(d, s->kind, s->process_id);
        if (status) return refuse(s->detail, "process tap", status);
    }
    const OSStatus status = read_property(d->device, kAudioDevicePropertyStreamFormat, kAudioDevicePropertyScopeInput, &d->format, sizeof d->format);
    if (status) return refuse(s->detail, "device format", status);
    if (!is_float(&d->format)) {
        snprintf(s->detail, DETAIL_BYTES, "device format: no float samples");
        return STATUS_FAILED;
    }
    s->info = (sound_info){(uint32_t)d->format.mSampleRate, d->format.mChannelsPerFrame, 1, 0};
    if (!stream_ring(s)) return STATUS_FAILED;
    const OSStatus started = begin(d);
    if (started) return refuse(s->detail, "start", started);
    snprintf(s->detail, DETAIL_BYTES, "%s", [name stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
    return STATUS_OK;
}

int sound_start(stream *s, sound_device **out) {
    @autoreleasepool {
        sound_device *d = calloc(1, sizeof *d);
        if (!d) return STATUS_FAILED;
        const int status = start(s, d);
        if (status == STATUS_OK) *out = d;
        else sound_stop(d);
        return status;
    }
}
int sound_pump(stream *s, sound_device *d) {
    pf_sleep_ms(SOUND_WAIT_MS);
    UInt32 alive = 0;
    AudioStreamBasicDescription now;
    if (read_property(d->device, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, &alive, sizeof alive) || !alive) return 0;
    if (read_property(d->device, kAudioDevicePropertyStreamFormat, kAudioDevicePropertyScopeInput, &now, sizeof now)) return 0;
    if (now.mSampleRate == d->format.mSampleRate && now.mChannelsPerFrame == d->format.mChannelsPerFrame) return 1;
    // A Bluetooth headset changes its format when it switches to its call profile. The reader keeps the one it knows.
    end(d);
    if (!is_float(&now)) return 0;
    d->format = now;
    if (now.mSampleRate != s->info.sample_rate || now.mChannelsPerFrame != s->info.channels) {
        const AudioStreamBasicDescription wanted = float_format(s->info.sample_rate, s->info.channels);
        if (AudioConverterNew(&now, &wanted, &d->converter)) return 0;
    }
    return begin(d) == noErr;
}
void sound_stop(sound_device *d) {
    @autoreleasepool {
        end(d);
        if (d->aggregate) AudioHardwareDestroyAggregateDevice(d->aggregate);
        if (@available(macOS 14.4, *)) {
            if (d->tap) AudioHardwareDestroyProcessTap(d->tap);
        }
        free(d);
    }
}

// ---- a microphone held open ----
//
// macOS opens devices quickly. What takes time is the question of the first call, so that is asked here.

int sound_hold(const char *id, sound_device **out, char *detail) {
    @autoreleasepool {
        if (!allowed(AVMediaTypeAudio, @"NSMicrophoneUsageDescription", NULL, ASK_LIMIT_MS)) {
            snprintf(detail, DETAIL_BYTES, "microphone access denied");
            return STATUS_DENIED;
        }
        if (find_microphone(id) == kAudioObjectUnknown && find_microphone("") == kAudioObjectUnknown) {
            snprintf(detail, DETAIL_BYTES, "default microphone: there is none");
            return STATUS_FAILED;
        }
        *out = calloc(1, sizeof **out);
        return *out ? STATUS_OK : STATUS_FAILED;
    }
}
void sound_let_go(sound_device *d) { free(d); }

// ---- watching ----

struct sound_watch {
    void *state; // SoundWatch
};

@interface SoundWatch : NSObject
@end
@implementation SoundWatch {
  @public
    watcher *_events;
    dispatch_queue_t _queue;
    AudioObjectPropertyListenerBlock _on_devices, _on_default;
    NSDictionary<NSNumber *, NSString *> *_known;
}
- (void)dealloc {
    watch_unref(_events);
}
@end

static const AudioObjectPropertySelector g_defaults[] = {kAudioHardwarePropertyDefaultInputDevice, kAudioHardwarePropertyDefaultOutputDevice};

static NSDictionary<NSNumber *, NSString *> *ids_of_devices(void) {
    NSMutableDictionary<NSNumber *, NSString *> *out = [NSMutableDictionary dictionary];
    for (NSNumber *device in devices()) out[device] = text_of(device.unsignedIntValue, kAudioDevicePropertyDeviceUID);
    return out;
}

sound_watch *sound_watch_start(watcher *events) {
    @autoreleasepool {
        SoundWatch *w = [SoundWatch new];
        watch_ref(events);
        w->_events = events;
        w->_queue = dispatch_queue_create("bloody-teams.sound-devices", DISPATCH_QUEUE_SERIAL);
        w->_known = ids_of_devices();
        __weak SoundWatch *weak = w;
        w->_on_devices = ^(UInt32 count, const AudioObjectPropertyAddress *what) {
            (void)count, (void)what;
            SoundWatch *me = weak;
            if (!me) return;
            NSDictionary<NSNumber *, NSString *> *before = me->_known, *now = ids_of_devices();
            me->_known = now;
            for (NSNumber *device in before) if (!now[device]) watch_push(me->_events, before[device].UTF8String);
            for (NSNumber *device in now) if (!before[device]) watch_push(me->_events, now[device].UTF8String);
        };
        w->_on_default = ^(UInt32 count, const AudioObjectPropertyAddress *what) {
            (void)count, (void)what;
            SoundWatch *me = weak;
            if (me) watch_push(me->_events, "");
        };
        const AudioObjectPropertyAddress all = property(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
        sound_watch *out = calloc(1, sizeof *out);
        if (!out || AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &all, w->_queue, w->_on_devices)) {
            free(out);
            return NULL;
        }
        for (int i = 0; i < 2; i++) {
            const AudioObjectPropertyAddress one = property(g_defaults[i], kAudioObjectPropertyScopeGlobal);
            AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &one, w->_queue, w->_on_default);
        }
        out->state = (void *)CFBridgingRetain(w);
        return out;
    }
}
void sound_watch_stop(sound_watch *watch) {
    @autoreleasepool {
        SoundWatch *w = CFBridgingRelease(watch->state);
        const AudioObjectPropertyAddress all = property(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
        AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &all, w->_queue, w->_on_devices);
        for (int i = 0; i < 2; i++) {
            const AudioObjectPropertyAddress one = property(g_defaults[i], kAudioObjectPropertyScopeGlobal);
            AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &one, w->_queue, w->_on_default);
        }
        free(watch);
    }
}
