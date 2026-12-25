// What `sound.c` and the sound of each system share.
#pragma once
#include "platform.h"

#define STATUS_OK 0
#define STATUS_FAILED 1
#define STATUS_DENIED 2

#define SAMPLE_RATE 48000
#define SOUND_WAIT_MS 100
#define DETAIL_BYTES 4096
#define SOUND_ID 1536

enum {
    KIND_COMMUNICATIONS = 0, // microphone, mono 48 kHz, communications category
    KIND_EXCLUDE_PROCESS = 1, // everything the computer plays but one process
    KIND_INCLUDE_PROCESS = 2, // only what one process plays
    KIND_ENDPOINT = 3,       // everything the default output plays
    KIND_MICROPHONE = 4,     // microphone in the format of its device
    KIND_SYNTHETIC = 100,    // a ramp, for tests: no device is opened
    KIND_HANGING = 101,      // a driver that never answers, for tests
};

typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t is_float;
    uint32_t reserved;
} sound_info;

typedef struct {
    int32_t refs;
    int32_t stop;
    int kind;
    uint32_t process_id;
    char id[SOUND_ID];
    char policy[2048];
    pf_event ready; // set once `status`, `detail` and `info` are final
    int status;
    char detail[DETAIL_BYTES];
    sound_info info;
    pf_lock lock;
    // Elements of 2 or 4 bytes: whole samples, interleaved.
    uint8_t *ring;
    size_t size, start, used;
} stream;

// Room for a second in the format of `info`. False without memory.
int stream_ring(stream *s);
void stream_push(stream *s, const uint8_t *data, size_t bytes);
void stream_silence(stream *s, size_t bytes);

typedef struct watcher watcher;
void watch_ref(watcher *w);
void watch_unref(watcher *w);
// An empty id stands for a new default device.
void watch_push(watcher *w, const char *id);

// ---- what each system brings ----
//
// Every function but the last three runs on the thread of its stream.

typedef struct sound_device sound_device;
typedef struct sound_watch sound_watch;
void sound_thread_begins(void);
void sound_thread_ends(void);
// Opens and starts what `s` asks for: sets `info` and the ring, and `detail` to the name of the device and one line per
// effect, or to the reason of a failure. An empty id is the default device.
int sound_start(stream *s, sound_device **out);
// Waits up to SOUND_WAIT_MS for sound and pushes it. False when the device is gone.
int sound_pump(stream *s, sound_device *d);
void sound_stop(sound_device *d);
// Has a microphone set up without capturing anything. One that is not present is the default one, as in Teams.
int sound_hold(const char *id, sound_device **out, char *detail);
void sound_let_go(sound_device *d);
// The id of the device the system plays to or records from; 0 bytes when there is none.
size_t sound_default(int render, char *out, size_t room);
sound_watch *sound_watch_start(watcher *events);
void sound_watch_stop(sound_watch *w);
