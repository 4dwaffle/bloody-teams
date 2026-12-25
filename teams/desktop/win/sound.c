// MP3 playback on a chosen output through Media Foundation and WASAPI.
#include "rt.h"
#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>

#define RING_POLL_MS 20

// The SDK declares these ids for C, but no library defines them.
static const CLSID rt_desktop_CLSID_MMDeviceEnumerator = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const IID rt_desktop_IID_IMMDeviceEnumerator = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const IID rt_desktop_IID_IAudioClient = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const IID rt_desktop_IID_IAudioRenderClient = { 0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 } };

// PKEY_Device_FriendlyName, whose header does not compile as C.
static const PROPERTYKEY FRIENDLY_NAME = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14
};

#define PLAY_LOOPED 1
#define PLAY_ONCE_AND_FORGET 2
// A chosen output that is gone gives way to the default one.
#define PLAY_ANYWHERE 4

// ---- Stop flags ----
// A sound gets its number before its file is loaded, so it can be stopped before it plays.

typedef struct sound {
    struct sound *next;
    uint64_t id;
    volatile LONG refs;
    volatile LONG stopped;
} sound_t;

static SRWLOCK g_sounds_lock = SRWLOCK_INIT;
static sound_t *g_sounds;
static uint64_t g_next_sound = 1;

static void release_sound(sound_t *sound) {
    if (InterlockedDecrement(&sound->refs) == 0) free(sound);
}

uint64_t rt_desktop_sound_new(void) {
    sound_t *sound = calloc(1, sizeof(*sound));
    if (sound == NULL) return 0;
    sound->refs = 1;
    AcquireSRWLockExclusive(&g_sounds_lock);
    uint64_t id = sound->id = g_next_sound++;
    sound->next = g_sounds;
    g_sounds = sound;
    ReleaseSRWLockExclusive(&g_sounds_lock);
    return id;
}

// Stops the sound for good. Playing it afterwards does nothing.
void rt_desktop_sound_stop(uint64_t id) {
    sound_t *found = NULL;
    AcquireSRWLockExclusive(&g_sounds_lock);
    for (sound_t **slot = &g_sounds; *slot != NULL; slot = &(*slot)->next) {
        if ((*slot)->id == id) {
            found = *slot;
            *slot = found->next;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_sounds_lock);
    if (found != NULL) {
        InterlockedExchange(&found->stopped, 1);
        release_sound(found);
    }
}

static sound_t *hold_sound(uint64_t id) {
    sound_t *found = NULL;
    AcquireSRWLockShared(&g_sounds_lock);
    for (sound_t *sound = g_sounds; sound != NULL; sound = sound->next) {
        if (sound->id == id) {
            found = sound;
            InterlockedIncrement(&sound->refs);
        }
    }
    ReleaseSRWLockShared(&g_sounds_lock);
    return found;
}

int32_t rt_desktop_sound_is_stopped(uint64_t id) {
    sound_t *sound = hold_sound(id);
    if (sound == NULL) return 1;
    release_sound(sound);
    return 0;
}

// ---- Outputs ----

static SRWLOCK g_output_lock = SRWLOCK_INIT;
static uint8_t *g_output;
static size_t g_output_len;

// The device key the call tones play on. An empty key is the system default.
void rt_desktop_sound_set_output(const uint8_t *key, size_t len) {
    uint8_t *copy = len > 0 ? malloc(len) : NULL;
    if (copy != NULL) memcpy(copy, key, len);
    AcquireSRWLockExclusive(&g_output_lock);
    free(g_output);
    g_output = copy;
    g_output_len = copy != NULL ? len : 0;
    ReleaseSRWLockExclusive(&g_output_lock);
}

int64_t rt_desktop_sound_output(uint8_t *buf, size_t cap) {
    AcquireSRWLockShared(&g_output_lock);
    int64_t len = (int64_t)g_output_len;
    if (g_output_len > 0 && g_output_len <= cap) memcpy(buf, g_output, g_output_len);
    ReleaseSRWLockShared(&g_output_lock);
    return len;
}

static IMMDeviceEnumerator *enumerator(void) {
    rt_com();
    IMMDeviceEnumerator *devices = NULL;
    CoCreateInstance(&rt_desktop_CLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER, &rt_desktop_IID_IMMDeviceEnumerator,
                     (void **)&devices);
    return devices;
}

typedef struct {
    uint8_t *bytes;
    size_t len;
} text_t;

static void append(text_t *text, const wchar_t *part, char end) {
    size_t len = 0;
    uint8_t *bytes = part != NULL ? rt_utf8(part, &len) : NULL;
    uint8_t *grown = realloc(text->bytes, text->len + len + 1);
    if (grown != NULL) {
        if (len > 0) memcpy(grown + text->len, bytes, len);
        grown[text->len + len] = (uint8_t)end;
        text->bytes = grown;
        text->len += len + 1;
    }
    free(bytes);
}

static void append_device(text_t *text, IMMDevice *device) {
    LPWSTR id = NULL;
    IPropertyStore *properties = NULL;
    PROPVARIANT name;
    PropVariantInit(&name);
    IMMDevice_GetId(device, &id);
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(device, STGM_READ, &properties))) {
        IPropertyStore_GetValue(properties, &FRIENDLY_NAME, &name);
        IPropertyStore_Release(properties);
    }
    append(text, id, '\t');
    append(text, name.vt == VT_LPWSTR ? name.pwszVal : NULL, '\n');
    PropVariantClear(&name);
    CoTaskMemFree(id);
}

static int64_t give(text_t *text, uint8_t *buf, size_t cap) {
    if (text->len > 0 && text->len <= cap) memcpy(buf, text->bytes, text->len);
    free(text->bytes);
    return (int64_t)text->len;
}

// One connected output per line: `id TAB name`.
int64_t rt_desktop_sound_devices(uint8_t *buf, size_t cap) {
    text_t text = { 0 };
    IMMDeviceEnumerator *devices = enumerator();
    IMMDeviceCollection *list = NULL;
    if (devices == NULL) return 0;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(devices, eRender, DEVICE_STATE_ACTIVE,
                                                         &list))) {
        UINT count = 0;
        IMMDeviceCollection_GetCount(list, &count);
        for (UINT at = 0; at < count; at++) {
            IMMDevice *device = NULL;
            if (SUCCEEDED(IMMDeviceCollection_Item(list, at, &device))) {
                append_device(&text, device);
                IMMDevice_Release(device);
            }
        }
        IMMDeviceCollection_Release(list);
    }
    IMMDeviceEnumerator_Release(devices);
    return give(&text, buf, cap);
}

int64_t rt_desktop_sound_default_device(uint8_t *buf, size_t cap) {
    text_t text = { 0 };
    IMMDeviceEnumerator *devices = enumerator();
    IMMDevice *device = NULL;
    if (devices == NULL) return 0;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eConsole,
                                                              &device))) {
        append_device(&text, device);
        IMMDevice_Release(device);
    }
    IMMDeviceEnumerator_Release(devices);
    return give(&text, buf, cap);
}

// ---- Decoding ----

typedef struct {
    WAVEFORMATEX format;
    uint8_t *bytes;
    size_t len;
} pcm_t;

static HRESULT read_samples(IMFSourceReader *reader, DWORD stream, pcm_t *out) {
    for (;;) {
        DWORD flags = 0;
        IMFSample *sample = NULL;
        IMFMediaBuffer *buffer = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(reader, stream, 0, NULL, &flags, NULL, &sample);
        if (SUCCEEDED(hr) && sample != NULL) {
            BYTE *data = NULL;
            DWORD size = 0;
            hr = IMFSample_ConvertToContiguousBuffer(sample, &buffer);
            if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buffer, &data, NULL, &size);
            if (SUCCEEDED(hr)) {
                uint8_t *grown = realloc(out->bytes, out->len + size + 1);
                if (grown == NULL) {
                    hr = E_OUTOFMEMORY;
                } else {
                    memcpy(grown + out->len, data, size);
                    out->bytes = grown;
                    out->len += size;
                }
                IMFMediaBuffer_Unlock(buffer);
            }
            if (buffer != NULL) IMFMediaBuffer_Release(buffer);
        }
        if (sample != NULL) IMFSample_Release(sample);
        if (FAILED(hr)) return hr;
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) return S_OK;
    }
}

static bool decode_mp3(const uint8_t *mp3, size_t len, pcm_t *out) {
    memset(out, 0, sizeof(*out));
    if (len == 0 || len > UINT32_MAX) return false;
    rt_com();
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
    IStream *memory = SHCreateMemStream(mp3, (UINT)len);
    IMFByteStream *stream = NULL;
    IMFAttributes *attributes = NULL;
    IMFSourceReader *reader = NULL;
    IMFMediaType *wanted = NULL, *actual = NULL;
    const DWORD audio = (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM;
    HRESULT hr = memory != NULL ? MFCreateMFByteStreamOnStream(memory, &stream) : E_OUTOFMEMORY;
    // Without a file name only the content type says what this is.
    if (SUCCEEDED(hr) && SUCCEEDED(IMFByteStream_QueryInterface(stream, &IID_IMFAttributes,
                                                                (void **)&attributes))) {
        IMFAttributes_SetString(attributes, &MF_BYTESTREAM_CONTENT_TYPE, L"audio/mpeg");
        IMFAttributes_Release(attributes);
    }
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromByteStream(stream, NULL, &reader);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&wanted);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(wanted, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(wanted, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(reader, audio, NULL, wanted);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_GetCurrentMediaType(reader, audio, &actual);
    if (SUCCEEDED(hr)) {
        UINT32 channels = 0, rate = 0, bits = 0;
        IMFMediaType_GetUINT32(actual, &MF_MT_AUDIO_NUM_CHANNELS, &channels);
        IMFMediaType_GetUINT32(actual, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        IMFMediaType_GetUINT32(actual, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
        out->format.wFormatTag = WAVE_FORMAT_PCM;
        out->format.nChannels = (WORD)channels;
        out->format.nSamplesPerSec = rate;
        out->format.wBitsPerSample = (WORD)bits;
        out->format.nBlockAlign = (WORD)(channels * bits / 8);
        out->format.nAvgBytesPerSec = rate * out->format.nBlockAlign;
        if (out->format.nBlockAlign == 0 || rate == 0) hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) hr = read_samples(reader, audio, out);
    if (actual != NULL) IMFMediaType_Release(actual);
    if (wanted != NULL) IMFMediaType_Release(wanted);
    if (reader != NULL) IMFSourceReader_Release(reader);
    if (stream != NULL) IMFByteStream_Release(stream);
    if (memory != NULL) IStream_Release(memory);
    MFShutdown();
    if (FAILED(hr) || out->len < out->format.nBlockAlign) {
        free(out->bytes);
        out->bytes = NULL;
        out->len = 0;
        return false;
    }
    return true;
}

// Decodes without playing: fills channels, sample rate and the length in milliseconds.
int32_t rt_desktop_sound_probe(const uint8_t *mp3, size_t len, uint32_t *out, size_t out_len) {
    pcm_t pcm;
    if (out_len < 3 || !decode_mp3(mp3, len, &pcm)) return 0;
    out[0] = pcm.format.nChannels;
    out[1] = pcm.format.nSamplesPerSec;
    out[2] = (uint32_t)(pcm.len * 1000 / pcm.format.nAvgBytesPerSec);
    free(pcm.bytes);
    return 1;
}

// ---- Playback ----

typedef struct {
    sound_t *sound;
    wchar_t *device;
    uint32_t flags;
    size_t len;
    uint8_t mp3[];
} playback_t;

static bool stopped(const playback_t *playback) {
    return InterlockedCompareExchange(&playback->sound->stopped, 0, 0) != 0;
}

static IAudioClient *open_output(const wchar_t *id, const WAVEFORMATEX *format) {
    IMMDeviceEnumerator *devices = enumerator();
    IMMDevice *device = NULL;
    IAudioClient *client = NULL;
    if (devices == NULL) return NULL;
    HRESULT hr = *id != 0
        ? IMMDeviceEnumerator_GetDevice(devices, id, &device)
        : IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eConsole, &device);
    if (SUCCEEDED(hr)) {
        hr = IMMDevice_Activate(device, &rt_desktop_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
        IMMDevice_Release(device);
    }
    IMMDeviceEnumerator_Release(devices);
    if (SUCCEEDED(hr)) {
        hr = IAudioClient_Initialize(
            client, AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            2000000 /* 200 ms */, 0, format, NULL);
    }
    if (FAILED(hr) && client != NULL) {
        IAudioClient_Release(client);
        client = NULL;
    }
    return client;
}

static void play_pcm(const playback_t *playback, const pcm_t *pcm) {
    IAudioClient *client = open_output(playback->device, &pcm->format);
    if (client == NULL && (playback->flags & PLAY_ANYWHERE)) client = open_output(L"", &pcm->format);
    if (client == NULL) return;
    IAudioRenderClient *render = NULL;
    UINT32 capacity = 0;
    HRESULT hr = IAudioClient_GetBufferSize(client, &capacity);
    if (SUCCEEDED(hr)) {
        hr = IAudioClient_GetService(client, &rt_desktop_IID_IAudioRenderClient, (void **)&render);
    }
    const size_t frame = pcm->format.nBlockAlign;
    const size_t frames = pcm->len / frame;
    size_t at = 0;
    bool started = false;
    while (SUCCEEDED(hr) && !stopped(playback)) {
        UINT32 queued = 0;
        hr = IAudioClient_GetCurrentPadding(client, &queued);
        if (FAILED(hr)) break;
        if (at == frames && (playback->flags & PLAY_LOOPED)) at = 0;
        if (at == frames && queued == 0) break;
        UINT32 room = capacity - queued;
        UINT32 count = frames - at < room ? (UINT32)(frames - at) : room;
        if (count > 0) {
            BYTE *target = NULL;
            hr = IAudioRenderClient_GetBuffer(render, count, &target);
            if (SUCCEEDED(hr)) {
                memcpy(target, pcm->bytes + at * frame, count * frame);
                hr = IAudioRenderClient_ReleaseBuffer(render, count, 0);
                at += count;
            }
        }
        if (SUCCEEDED(hr) && !started) {
            hr = IAudioClient_Start(client);
            started = true;
        }
        Sleep(RING_POLL_MS);
    }
    if (started) IAudioClient_Stop(client);
    if (render != NULL) IAudioRenderClient_Release(render);
    IAudioClient_Release(client);
}

static DWORD WINAPI playback_thread(void *parameter) {
    playback_t *playback = parameter;
    pcm_t pcm;
    if (!stopped(playback) && decode_mp3(playback->mp3, playback->len, &pcm)) {
        play_pcm(playback, &pcm);
        free(pcm.bytes);
    }
    if (playback->flags & PLAY_ONCE_AND_FORGET) rt_desktop_sound_stop(playback->sound->id);
    release_sound(playback->sound);
    free(playback->device);
    free(playback);
    return 0;
}

// Plays on the device with this id, or on the default one when it is empty. 1 when a thread runs.
int32_t rt_desktop_sound_play(uint64_t id, const uint8_t *mp3, size_t len, const uint8_t *device,
                              size_t device_len, uint32_t flags) {
    sound_t *sound = hold_sound(id);
    playback_t *playback = sound != NULL ? malloc(sizeof(*playback) + len) : NULL;
    wchar_t *wide = playback != NULL ? rt_wide(device, device_len) : NULL;
    if (wide != NULL) {
        playback->sound = sound;
        playback->device = wide;
        playback->flags = flags;
        playback->len = len;
        if (len > 0) memcpy(playback->mp3, mp3, len);
        HANDLE thread = CreateThread(NULL, 0, playback_thread, playback, 0, NULL);
        if (thread != NULL) {
            CloseHandle(thread);
            return 1;
        }
    }
    free(wide);
    free(playback);
    if (sound != NULL) release_sound(sound);
    return 0;
}
