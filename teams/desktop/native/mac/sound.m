// MP3 playback on a chosen output through AudioToolbox. An output is named by its UID, which stays the same while the
// device comes and goes.
#include "rt.h"
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#include <stdatomic.h>
#include <unistd.h>

#define POLL_US 20000
#define BUFFERS 3
#define BUFFER_MS 100

#define PLAY_LOOPED 1
#define PLAY_ONCE_AND_FORGET 2
// A chosen output that is gone gives way to the default one.
#define PLAY_ANYWHERE 4

// ---- Stop flags ----
// A sound gets its number before its file is loaded, so it can be stopped before it plays.

typedef struct sound {
    struct sound *next;
    uint64_t id;
    atomic_int refs;
    atomic_bool stopped;
} sound_t;

static pthread_mutex_t g_sounds_lock = PTHREAD_MUTEX_INITIALIZER;
static sound_t *g_sounds;
static uint64_t g_next_sound = 1;

static void release_sound(sound_t *sound) {
    if (atomic_fetch_sub(&sound->refs, 1) == 1) free(sound);
}

uint64_t rt_desktop_sound_new(void) {
    sound_t *sound = calloc(1, sizeof(*sound));
    if (sound == NULL) return 0;
    atomic_init(&sound->refs, 1);
    pthread_mutex_lock(&g_sounds_lock);
    uint64_t id = sound->id = g_next_sound++;
    sound->next = g_sounds;
    g_sounds = sound;
    pthread_mutex_unlock(&g_sounds_lock);
    return id;
}

// Stops the sound for good. Playing it afterwards does nothing.
void rt_desktop_sound_stop(uint64_t id) {
    sound_t *found = NULL;
    pthread_mutex_lock(&g_sounds_lock);
    for (sound_t **slot = &g_sounds; *slot != NULL; slot = &(*slot)->next) {
        if ((*slot)->id == id) {
            found = *slot;
            *slot = found->next;
            break;
        }
    }
    pthread_mutex_unlock(&g_sounds_lock);
    if (found != NULL) {
        atomic_store(&found->stopped, true);
        release_sound(found);
    }
}

static sound_t *hold_sound(uint64_t id) {
    pthread_mutex_lock(&g_sounds_lock);
    sound_t *sound = g_sounds;
    while (sound != NULL && sound->id != id) sound = sound->next;
    if (sound != NULL) atomic_fetch_add(&sound->refs, 1);
    pthread_mutex_unlock(&g_sounds_lock);
    return sound;
}

int32_t rt_desktop_sound_is_stopped(uint64_t id) {
    sound_t *sound = hold_sound(id);
    if (sound == NULL) return 1;
    release_sound(sound);
    return 0;
}

// ---- Outputs ----

static pthread_mutex_t g_output_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_output;
static size_t g_output_len;

// The device key the call tones play on. An empty key is the system default.
void rt_desktop_sound_set_output(const uint8_t *key, size_t len) {
    uint8_t *copy = len > 0 ? malloc(len) : NULL;
    if (copy != NULL) memcpy(copy, key, len);
    pthread_mutex_lock(&g_output_lock);
    free(g_output);
    g_output = copy;
    g_output_len = copy != NULL ? len : 0;
    pthread_mutex_unlock(&g_output_lock);
}

int64_t rt_desktop_sound_output(uint8_t *buf, size_t cap) {
    pthread_mutex_lock(&g_output_lock);
    int64_t len = (int64_t)g_output_len;
    if (g_output_len > 0 && g_output_len <= cap) memcpy(buf, g_output, g_output_len);
    pthread_mutex_unlock(&g_output_lock);
    return len;
}

static AudioObjectPropertyAddress property(AudioObjectPropertySelector selector, AudioObjectPropertyScope scope) {
    return (AudioObjectPropertyAddress){ selector, scope, kAudioObjectPropertyElementMain };
}

static NSString *text_property(AudioObjectID device, AudioObjectPropertySelector selector) {
    AudioObjectPropertyAddress address = property(selector, kAudioObjectPropertyScopeGlobal);
    CFStringRef text = NULL;
    UInt32 size = sizeof(text);
    if (AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &text) != noErr) return nil;
    return CFBridgingRelease(text);
}

static bool has_output(AudioObjectID device) {
    AudioObjectPropertyAddress address = property(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
    UInt32 size = 0;
    return AudioObjectGetPropertyDataSize(device, &address, 0, NULL, &size) == noErr && size > 0;
}

static void append_device(NSMutableString *list, AudioObjectID device) {
    NSString *uid = text_property(device, kAudioDevicePropertyDeviceUID);
    NSString *name = text_property(device, kAudioObjectPropertyName) ?: @"";
    if (uid.length == 0) return;
    name = [[name stringByReplacingOccurrencesOfString:@"\n" withString:@" "] stringByReplacingOccurrencesOfString:@"\t" withString:@" "];
    [list appendFormat:@"%@\t%@\n", uid, name];
}

// One connected output per line: `id TAB name`.
int64_t rt_desktop_sound_devices(uint8_t *buf, size_t cap) {
    @autoreleasepool {
        NSMutableString *list = [NSMutableString string];
        AudioObjectPropertyAddress address = property(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, NULL, &size) != noErr || size == 0) return 0;
        NSMutableData *ids = [NSMutableData dataWithLength:size];
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, ids.mutableBytes) != noErr) return 0;
        const AudioObjectID *devices = ids.bytes;
        for (UInt32 i = 0; i < size / sizeof(AudioObjectID); i++) if (has_output(devices[i])) append_device(list, devices[i]);
        return rt_give(list, buf, cap);
    }
}

int64_t rt_desktop_sound_default_device(uint8_t *buf, size_t cap) {
    @autoreleasepool {
        NSMutableString *list = [NSMutableString string];
        AudioObjectPropertyAddress address = property(kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal);
        AudioObjectID device = kAudioObjectUnknown;
        UInt32 size = sizeof(device);
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, &device) == noErr && device != kAudioObjectUnknown) append_device(list, device);
        return rt_give(list, buf, cap);
    }
}

// ---- Decoding ----

typedef struct {
    AudioStreamBasicDescription format;
    uint8_t *bytes;
    size_t len;
} pcm_t;

typedef struct {
    const uint8_t *bytes;
    size_t len;
} source_t;

static OSStatus read_source(void *parameter, SInt64 at, UInt32 wanted, void *to, UInt32 *got) {
    const source_t *source = parameter;
    *got = 0;
    if (at < 0 || (size_t)at >= source->len) return noErr;
    size_t left = source->len - (size_t)at;
    *got = left < wanted ? (UInt32)left : wanted;
    memcpy(to, source->bytes + at, *got);
    return noErr;
}

static SInt64 source_size(void *parameter) { return (SInt64)((const source_t *)parameter)->len; }

static bool read_samples(ExtAudioFileRef file, pcm_t *out) {
    AudioStreamBasicDescription from = { 0 };
    UInt32 size = sizeof(from);
    if (ExtAudioFileGetProperty(file, kExtAudioFileProperty_FileDataFormat, &size, &from) != noErr || from.mChannelsPerFrame == 0 || from.mSampleRate <= 0) return false;
    UInt32 frame = from.mChannelsPerFrame * 2;
    out->format = (AudioStreamBasicDescription){
        .mSampleRate = from.mSampleRate, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = frame, .mFramesPerPacket = 1, .mBytesPerFrame = frame, .mChannelsPerFrame = from.mChannelsPerFrame, .mBitsPerChannel = 16,
    };
    if (ExtAudioFileSetProperty(file, kExtAudioFileProperty_ClientDataFormat, sizeof(out->format), &out->format) != noErr) return false;
    for (size_t cap = 0;;) {
        UInt32 frames = 8192;
        if (cap - out->len < (size_t)frames * frame) {
            cap = cap * 2 + (size_t)frames * frame;
            uint8_t *grown = realloc(out->bytes, cap);
            if (grown == NULL) return false;
            out->bytes = grown;
        }
        AudioBufferList list = { .mNumberBuffers = 1, .mBuffers = { { from.mChannelsPerFrame, frames * frame, out->bytes + out->len } } };
        if (ExtAudioFileRead(file, &frames, &list) != noErr) return false;
        if (frames == 0) return out->len > 0;
        out->len += (size_t)frames * frame;
    }
}

static bool decode_mp3(const uint8_t *mp3, size_t len, pcm_t *out) {
    memset(out, 0, sizeof(*out));
    if (len == 0) return false;
    source_t source = { mp3, len };
    AudioFileID opened = NULL;
    ExtAudioFileRef file = NULL;
    bool done = AudioFileOpenWithCallbacks(&source, read_source, NULL, source_size, NULL, kAudioFileMP3Type, &opened) == noErr &&
                ExtAudioFileWrapAudioFileID(opened, false, &file) == noErr && read_samples(file, out);
    if (file != NULL) ExtAudioFileDispose(file);
    if (opened != NULL) AudioFileClose(opened);
    if (!done) {
        free(out->bytes);
        out->bytes = NULL;
        out->len = 0;
    }
    return done;
}

// Decodes without playing: fills channels, sample rate and the length in milliseconds.
int32_t rt_desktop_sound_probe(const uint8_t *mp3, size_t len, uint32_t *out, size_t out_len) {
    pcm_t pcm;
    if (out_len < 3 || !decode_mp3(mp3, len, &pcm)) return 0;
    out[0] = pcm.format.mChannelsPerFrame;
    out[1] = (uint32_t)pcm.format.mSampleRate;
    out[2] = (uint32_t)((double)(pcm.len / pcm.format.mBytesPerFrame) * 1000 / pcm.format.mSampleRate);
    free(pcm.bytes);
    return 1;
}

// ---- Playback ----

typedef struct {
    sound_t *sound;
    CFStringRef device; // NULL for the default one
    uint32_t flags;
    size_t len;
    uint8_t mp3[];
} playback_t;

typedef struct {
    const pcm_t *pcm;
    size_t at;
    bool looped;
    atomic_int queued;
} player_t;

// Fills a buffer with what comes next. False when the sound is over.
static bool fill(player_t *player, AudioQueueBufferRef buffer) {
    buffer->mAudioDataByteSize = 0;
    while (buffer->mAudioDataByteSize < buffer->mAudioDataBytesCapacity) {
        if (player->at == player->pcm->len) {
            if (!player->looped) break;
            player->at = 0;
        }
        size_t left = player->pcm->len - player->at, room = buffer->mAudioDataBytesCapacity - buffer->mAudioDataByteSize;
        size_t count = left < room ? left : room;
        memcpy((uint8_t *)buffer->mAudioData + buffer->mAudioDataByteSize, player->pcm->bytes + player->at, count);
        player->at += count;
        buffer->mAudioDataByteSize += (UInt32)count;
    }
    return buffer->mAudioDataByteSize > 0;
}

static void buffer_played(void *parameter, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    player_t *player = parameter;
    if (!fill(player, buffer) || AudioQueueEnqueueBuffer(queue, buffer, 0, NULL) != noErr) atomic_fetch_sub(&player->queued, 1);
}

static bool play_on(const playback_t *playback, const pcm_t *pcm, CFStringRef device) {
    player_t player = { .pcm = pcm, .looped = (playback->flags & PLAY_LOOPED) != 0 };
    AudioQueueRef queue = NULL;
    if (AudioQueueNewOutput(&pcm->format, buffer_played, &player, NULL, NULL, 0, &queue) != noErr) return false;
    bool started = device == NULL || AudioQueueSetProperty(queue, kAudioQueueProperty_CurrentDevice, &device, sizeof(device)) == noErr;
    UInt32 size = (UInt32)(pcm->format.mSampleRate * BUFFER_MS / 1000) * pcm->format.mBytesPerFrame;
    for (int i = 0; i < BUFFERS && started; i++) {
        AudioQueueBufferRef buffer = NULL;
        started = AudioQueueAllocateBuffer(queue, size, &buffer) == noErr;
        if (!started || !fill(&player, buffer)) break;
        atomic_fetch_add(&player.queued, 1);
        started = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL) == noErr;
    }
    started = started && AudioQueueStart(queue, NULL) == noErr;
    // A device that sleeps, as behind a closed lid, takes no sound and says nothing. A sound that does not repeat ends by the clock then.
    double seconds = (double)pcm->len / (pcm->format.mSampleRate * pcm->format.mBytesPerFrame) + 3.0;
    uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)(seconds * 1e9);
    while (started && !atomic_load(&playback->sound->stopped) && atomic_load(&player.queued) > 0 && (player.looped || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until)) usleep(POLL_US);
    // The last buffer is given back when it was read, which is a moment before it was heard.
    if (started && !atomic_load(&playback->sound->stopped)) usleep(BUFFER_MS * 1000);
    AudioQueueDispose(queue, true);
    return started;
}

static void *playback_thread(void *parameter) {
    playback_t *playback = parameter;
    @autoreleasepool {
        pcm_t pcm;
        if (!atomic_load(&playback->sound->stopped) && decode_mp3(playback->mp3, playback->len, &pcm)) {
            if (!play_on(playback, &pcm, playback->device) && playback->device != NULL && (playback->flags & PLAY_ANYWHERE)) (void)play_on(playback, &pcm, NULL);
            free(pcm.bytes);
        }
    }
    if (playback->flags & PLAY_ONCE_AND_FORGET) rt_desktop_sound_stop(playback->sound->id);
    release_sound(playback->sound);
    if (playback->device != NULL) CFRelease(playback->device);
    free(playback);
    return NULL;
}

// Plays on the device with this id, or on the default one when it is empty. 1 when a thread runs.
int32_t rt_desktop_sound_play(uint64_t id, const uint8_t *mp3, size_t len, const uint8_t *device, size_t device_len, uint32_t flags) {
    sound_t *sound = hold_sound(id);
    if (sound == NULL) return 0;
    playback_t *playback = malloc(sizeof(*playback) + len);
    if (playback != NULL) {
        *playback = (playback_t){ .sound = sound, .flags = flags, .len = len };
        if (device_len > 0) playback->device = CFStringCreateWithBytes(NULL, device, (CFIndex)device_len, kCFStringEncodingUTF8, false);
        if (len > 0) memcpy(playback->mp3, mp3, len);
        pthread_t thread;
        if (pthread_create(&thread, NULL, playback_thread, playback) == 0) {
            pthread_detach(thread);
            return 1;
        }
        if (playback->device != NULL) CFRelease(playback->device);
        free(playback);
    }
    release_sound(sound);
    return 0;
}
