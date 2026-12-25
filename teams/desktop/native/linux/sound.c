// MP3 playback on a chosen output through PulseAudio, which PipeWire answers too.
#include "rt.h"
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>
#include <stdatomic.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_STDIO
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include "minimp3_ex.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#define PLAY_LOOPED 1
#define PLAY_ONCE_AND_FORGET 2
// A chosen output that is gone gives way to the default one.
#define PLAY_ANYWHERE 4

// How much is written between two looks at the stop flag.
#define CHUNK_MS 20
#define BUFFER_MS 100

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
    sound_t *found = g_sounds;
    while (found != NULL && found->id != id) found = found->next;
    if (found != NULL) atomic_fetch_add(&found->refs, 1);
    pthread_mutex_unlock(&g_sounds_lock);
    return found;
}

int32_t rt_desktop_sound_is_stopped(uint64_t id) {
    sound_t *sound = hold_sound(id);
    if (sound == NULL) return 1;
    release_sound(sound);
    return 0;
}

// ---- Outputs ----

static pthread_mutex_t g_output_lock = PTHREAD_MUTEX_INITIALIZER;
static char *g_output;

// The device key the call tones play on. An empty key is the system default.
void rt_desktop_sound_set_output(const uint8_t *key, size_t len) {
    char *copy = g_strndup((const char *)key, len);
    pthread_mutex_lock(&g_output_lock);
    g_free(g_output);
    g_output = copy;
    pthread_mutex_unlock(&g_output_lock);
}

int64_t rt_desktop_sound_output(uint8_t *buf, size_t cap) {
    pthread_mutex_lock(&g_output_lock);
    int64_t len = rt_give(g_output != NULL ? g_output : "", buf, cap);
    pthread_mutex_unlock(&g_output_lock);
    return len;
}

// The name PulseAudio gives a sink stays the same while the device comes and goes.
typedef struct {
    GString *list, *first;
    char *default_name;
    pa_operation *op;
    int step;
} outputs_t;

static void sink_found(pa_context *context, const pa_sink_info *sink, int end, void *data) {
    (void)context;
    outputs_t *outputs = data;
    if (end != 0 || sink == NULL) return;
    char *line = g_strdup_printf("%s\t%s\n", sink->name, sink->description != NULL ? sink->description : sink->name);
    g_string_append(outputs->list, line);
    if (outputs->default_name != NULL && strcmp(outputs->default_name, sink->name) == 0) g_string_assign(outputs->first, line);
    g_free(line);
}

static void server_found(pa_context *context, const pa_server_info *server, void *data) {
    (void)context;
    if (server != NULL) ((outputs_t *)data)->default_name = g_strdup(server->default_sink_name);
}

// Asks the sound server for its outputs. Gives up after two seconds.
static void list_outputs(outputs_t *outputs) {
    outputs->list = g_string_new(NULL);
    outputs->first = g_string_new(NULL);
    pa_mainloop *loop = pa_mainloop_new();
    pa_context *context = pa_context_new(pa_mainloop_get_api(loop), "Bloody Teams");
    gint64 until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    bool going = pa_context_connect(context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) >= 0;
    while (going && g_get_monotonic_time() < until) {
        pa_context_state_t state = pa_context_get_state(context);
        if (!PA_CONTEXT_IS_GOOD(state)) break;
        if (state == PA_CONTEXT_READY && (outputs->op == NULL || pa_operation_get_state(outputs->op) != PA_OPERATION_RUNNING)) {
            if (outputs->op != NULL) pa_operation_unref(outputs->op);
            outputs->op = NULL;
            if (outputs->step == 0) outputs->op = pa_context_get_server_info(context, server_found, outputs);
            else if (outputs->step == 1) outputs->op = pa_context_get_sink_info_list(context, sink_found, outputs);
            else break;
            outputs->step++;
        }
        if (pa_mainloop_prepare(loop, 50000) < 0 || pa_mainloop_poll(loop) < 0) break;
        pa_mainloop_dispatch(loop);
    }
    if (outputs->op != NULL) pa_operation_unref(outputs->op);
    pa_context_disconnect(context);
    pa_context_unref(context);
    pa_mainloop_free(loop);
}

static int64_t outputs_text(bool only_default, uint8_t *buf, size_t cap) {
    outputs_t outputs = { 0 };
    list_outputs(&outputs);
    int64_t len = rt_give(only_default ? outputs.first->str : outputs.list->str, buf, cap);
    g_string_free(outputs.list, TRUE);
    g_string_free(outputs.first, TRUE);
    g_free(outputs.default_name);
    return len;
}

// One connected output per line: `id TAB name`.
int64_t rt_desktop_sound_devices(uint8_t *buf, size_t cap) { return outputs_text(false, buf, cap); }

int64_t rt_desktop_sound_default_device(uint8_t *buf, size_t cap) { return outputs_text(true, buf, cap); }

// ---- Decoding ----

static bool decode_mp3(const uint8_t *mp3, size_t len, mp3dec_file_info_t *out) {
    mp3dec_t decoder;
    memset(out, 0, sizeof(*out));
    if (len == 0) return false;
    bool ok = mp3dec_load_buf(&decoder, mp3, len, out, NULL, NULL) == 0 && out->samples > 0 && out->channels > 0 && out->hz > 0;
    if (!ok) {
        free(out->buffer);
        out->buffer = NULL;
    }
    return ok;
}

// Decodes without playing: fills channels, sample rate and the length in milliseconds.
int32_t rt_desktop_sound_probe(const uint8_t *mp3, size_t len, uint32_t *out, size_t out_len) {
    mp3dec_file_info_t pcm;
    if (out_len < 3 || !decode_mp3(mp3, len, &pcm)) return 0;
    out[0] = (uint32_t)pcm.channels;
    out[1] = (uint32_t)pcm.hz;
    out[2] = (uint32_t)(pcm.samples / (size_t)pcm.channels * 1000 / (size_t)pcm.hz);
    free(pcm.buffer);
    return 1;
}

// ---- Playback ----

typedef struct {
    sound_t *sound;
    char *device;
    uint32_t flags;
    size_t len;
    uint8_t mp3[];
} playback_t;

static pa_simple *open_output(const char *device, const pa_sample_spec *format) {
    pa_buffer_attr buffer = {
        .maxlength = (uint32_t)-1, .prebuf = (uint32_t)-1, .minreq = (uint32_t)-1, .fragsize = (uint32_t)-1,
        .tlength = (uint32_t)pa_usec_to_bytes(BUFFER_MS * PA_USEC_PER_MSEC, format),
    };
    // Sounds of the app are no music: the desktop mixes and mutes them as those of messages and calls.
    return pa_simple_new(NULL, "Bloody Teams", PA_STREAM_PLAYBACK, device[0] != 0 ? device : NULL, "Sound", format, NULL, &buffer, NULL);
}

static void play_pcm(const playback_t *playback, const mp3dec_file_info_t *pcm) {
    pa_sample_spec format = { .format = PA_SAMPLE_S16NE, .rate = (uint32_t)pcm->hz, .channels = (uint8_t)pcm->channels };
    pa_simple *output = open_output(playback->device, &format);
    if (output == NULL && (playback->flags & PLAY_ANYWHERE)) output = open_output("", &format);
    if (output == NULL) return;
    const size_t chunk = (size_t)pcm->hz * CHUNK_MS / 1000 * (size_t)pcm->channels;
    bool failed = false;
    for (size_t at = 0; !failed && !atomic_load(&playback->sound->stopped);) {
        if (at == pcm->samples) {
            if (!(playback->flags & PLAY_LOOPED)) break;
            at = 0;
        }
        size_t count = pcm->samples - at < chunk ? pcm->samples - at : chunk;
        failed = pa_simple_write(output, pcm->buffer + at, count * sizeof(mp3d_sample_t), NULL) < 0;
        at += count;
    }
    if (atomic_load(&playback->sound->stopped)) (void)pa_simple_flush(output, NULL);
    else if (!failed) (void)pa_simple_drain(output, NULL);
    pa_simple_free(output);
}

static void *playback_thread(void *arg) {
    playback_t *playback = arg;
    mp3dec_file_info_t pcm;
    if (!atomic_load(&playback->sound->stopped) && decode_mp3(playback->mp3, playback->len, &pcm)) {
        play_pcm(playback, &pcm);
        free(pcm.buffer);
    }
    if (playback->flags & PLAY_ONCE_AND_FORGET) rt_desktop_sound_stop(playback->sound->id);
    release_sound(playback->sound);
    g_free(playback->device);
    free(playback);
    return NULL;
}

// Plays on the device with this id, or on the default one when it is empty. 1 when a thread runs.
int32_t rt_desktop_sound_play(uint64_t id, const uint8_t *mp3, size_t len, const uint8_t *device, size_t device_len, uint32_t flags) {
    sound_t *sound = hold_sound(id);
    if (sound == NULL) return 0;
    playback_t *playback = malloc(sizeof(*playback) + len);
    if (playback != NULL) {
        *playback = (playback_t){ .sound = sound, .device = g_strndup((const char *)device, device_len), .flags = flags, .len = len };
        if (len > 0) memcpy(playback->mp3, mp3, len);
        pthread_t thread;
        if (pthread_create(&thread, NULL, playback_thread, playback) == 0) {
            pthread_detach(thread);
            return 1;
        }
        g_free(playback->device);
        free(playback);
    }
    release_sound(sound);
    return 0;
}
