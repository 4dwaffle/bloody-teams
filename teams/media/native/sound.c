// Windows sound for a call outside WebRTC: our own microphone stream, the sound of the computer,
// an endpoint that is only held open, the default devices and a watch for devices that come and go.
//
// Every stream has a thread of its own that fills a ring; the reader polls the ring. A thread that
// hangs in a driver never holds its owner up: closing marks it and leaves, the thread frees the
// stream when Windows lets it go.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <functiondiscoverykeys_devpkey.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The Windows SDK has no import library for these ids.
// Names of our own: `teams.desktop` defines some of these too, and a program links both.
#define IID_IMMDeviceEnumerator rt_IID_IMMDeviceEnumerator
#define IID_IMMNotificationClient rt_IID_IMMNotificationClient
#define IID_IAudioClient rt_IID_IAudioClient
#define IID_IAudioClient2 rt_IID_IAudioClient2
#define IID_IAudioCaptureClient rt_IID_IAudioCaptureClient
#define IID_IAudioEffectsManager rt_IID_IAudioEffectsManager
#define IID_IActivateAudioInterfaceCompletionHandler rt_IID_IActivateAudioInterfaceCompletionHandler
#define CLSID_MMDeviceEnumerator rt_CLSID_MMDeviceEnumerator
static const GUID IID_IMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID IID_IMMNotificationClient = {0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
static const GUID IID_IAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID IID_IAudioClient2 = {0x726778cd, 0xf60a, 0x4eda, {0x82, 0xde, 0xe4, 0x76, 0x10, 0xcd, 0x78, 0xaa}};
static const GUID IID_IAudioCaptureClient = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
static const GUID IID_IAudioEffectsManager = {0x4460b3ae, 0x4b44, 0x4527, {0x86, 0x76, 0x75, 0x48, 0xa8, 0xac, 0xd2, 0x60}};
static const GUID IID_IActivateAudioInterfaceCompletionHandler = {0x41d949ab, 0x9862, 0x444a, {0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb}};
static const GUID CLSID_MMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};

#define STATUS_OK 0
#define STATUS_FAILED 1
#define STATUS_DENIED 2

#define SAMPLE_RATE 48000
#define EVENT_WAIT_MS 100
#define ACTIVATION_WAIT_MS 5000
#define STOP_WAIT_MS 2000
#define DETAIL_BYTES 4096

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
    volatile LONG refs;
    volatile LONG stop;
    int kind;
    uint32_t process_id;
    WCHAR id[512];
    char policy[2048];
    HANDLE ready; // set once `status`, `detail` and `info` are final
    int status;
    char detail[DETAIL_BYTES];
    sound_info info;
    CRITICAL_SECTION lock;
    // Elements of 2 or 4 bytes: whole samples, interleaved.
    uint8_t *ring;
    size_t size, start, used;
} stream;

// Streams that were told to stop and still run. A new one waits for them, because many drivers
// refuse a second open.
static volatile LONG g_stopping;
static volatile LONG g_running;

static void widen(const uint8_t *text, uint64_t len, WCHAR *out, int room) {
    int n = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, out, room - 1) : 0;
    out[n > 0 ? n : 0] = 0;
}

static void say(char *out, const char *what, HRESULT code) { snprintf(out, DETAIL_BYTES, "%s: 0x%08lX", what, (unsigned long)code); }

static int open_failed(char *out, const char *what, HRESULT code) {
    say(out, what, code);
    return code == E_ACCESSDENIED ? STATUS_DENIED : STATUS_FAILED;
}

static HRESULT make_enumerator(IMMDeviceEnumerator **out) {
    return CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)out);
}

static HRESULT default_endpoint(IMMDeviceEnumerator *all, EDataFlow flow, IMMDevice **out) {
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, flow, eConsole, out);
    if (FAILED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, flow, eCommunications, out);
    return hr;
}

// An empty id is the system default. An id that is not an active device fails.
static int open_device(const WCHAR *id, EDataFlow flow, IMMDevice **out, char *detail) {
    IMMDeviceEnumerator *all = NULL;
    *out = NULL;
    HRESULT hr = make_enumerator(&all);
    if (FAILED(hr)) {
        say(detail, "device enumerator", hr);
        return STATUS_FAILED;
    }
    int status = STATUS_OK;
    if (id[0]) {
        DWORD state = 0;
        IMMDevice *device = NULL;
        hr = IMMDeviceEnumerator_GetDevice(all, id, &device);
        if (SUCCEEDED(hr) && SUCCEEDED(IMMDevice_GetState(device, &state)) && state == DEVICE_STATE_ACTIVE) {
            *out = device;
        } else {
            if (device) IMMDevice_Release(device);
            snprintf(detail, DETAIL_BYTES, "microphone: the chosen device is not an active capture device");
            status = STATUS_FAILED;
        }
    } else {
        hr = default_endpoint(all, flow, out);
        if (FAILED(hr)) {
            say(detail, flow == eCapture ? "default microphone" : "no output device", hr);
            status = STATUS_FAILED;
        }
    }
    IMMDeviceEnumerator_Release(all);
    return status;
}

static int to_utf8(const WCHAR *wide, char *out, int room) {
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, room, NULL, NULL);
    if (n <= 0) {
        out[0] = 0;
        return 0;
    }
    return n - 1;
}

static void friendly_name(IMMDevice *device, char *out, int room) {
    out[0] = 0;
    IPropertyStore *store = NULL;
    if (FAILED(IMMDevice_OpenPropertyStore(device, STGM_READ, &store))) return;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(IPropertyStore_GetValue(store, &PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) to_utf8(value.pwszVal, out, room);
    PropVariantClear(&value);
    IPropertyStore_Release(store);
}

// ---- effects of a microphone stream ----

static void guid_text(const GUID *g, char out[37]) {
    snprintf(out, 37, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4],
             g->Data4[5], g->Data4[6], g->Data4[7]);
}

// The policy holds lines `<guid>=<0 or 1>`. -1: Windows decides.
static int wanted_state(const char *policy, const char *guid) {
    const char *at = strstr(policy, guid);
    return at && at[36] == '=' ? at[37] == '1' : -1;
}

// Switches what the policy names, then writes one line `<guid>\t<enabled>\t<can set>` per effect.
static void apply_effects(IAudioClient *client, const char *policy, char *out, size_t room) {
    IAudioEffectsManager *manager = NULL;
    if (FAILED(IAudioClient_GetService(client, &IID_IAudioEffectsManager, (void **)&manager))) return;
    for (int pass = 0; pass < 2; pass++) {
        AUDIO_EFFECT *effects = NULL;
        UINT32 count = 0;
        if (FAILED(IAudioEffectsManager_GetAudioEffects(manager, &effects, &count)) || !effects) break;
        size_t used = 0;
        for (UINT32 i = 0; i < count; i++) {
            char id[37];
            guid_text(&effects[i].id, id);
            int on = effects[i].state == AUDIO_EFFECT_STATE_ON;
            if (pass == 0) {
                int wanted = wanted_state(policy, id);
                if (wanted >= 0 && effects[i].canSetState && wanted != on) IAudioEffectsManager_SetAudioEffectState(manager, effects[i].id, wanted ? AUDIO_EFFECT_STATE_ON : AUDIO_EFFECT_STATE_OFF);
            } else {
                int n = snprintf(out + used, room - used, "\n%s\t%d\t%d", id, on, effects[i].canSetState ? 1 : 0);
                if (n < 0 || (size_t)n >= room - used) break;
                used += (size_t)n;
            }
        }
        CoTaskMemFree(effects);
    }
    IAudioEffectsManager_Release(manager);
}

// ---- process loopback ----

typedef struct {
    IActivateAudioInterfaceCompletionHandlerVtbl *vtbl;
    volatile LONG refs;
    HANDLE done;
    HRESULT result;
    IAudioClient *client;
} activation;

static HRESULT STDMETHODCALLTYPE activation_query(IActivateAudioInterfaceCompletionHandler *me, REFIID iid, void **out) {
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IActivateAudioInterfaceCompletionHandler) || IsEqualIID(iid, &IID_IAgileObject)) {
        *out = me; // IAgileObject has no methods of its own
        InterlockedIncrement(&((activation *)me)->refs);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE activation_add(IActivateAudioInterfaceCompletionHandler *me) { return (ULONG)InterlockedIncrement(&((activation *)me)->refs); }
static ULONG STDMETHODCALLTYPE activation_release(IActivateAudioInterfaceCompletionHandler *me) {
    activation *a = (activation *)me;
    LONG left = InterlockedDecrement(&a->refs);
    if (left == 0) {
        if (a->client) IAudioClient_Release(a->client);
        CloseHandle(a->done);
        free(a);
    }
    return (ULONG)left;
}
static HRESULT STDMETHODCALLTYPE activation_completed(IActivateAudioInterfaceCompletionHandler *me, IActivateAudioInterfaceAsyncOperation *operation) {
    activation *a = (activation *)me;
    IUnknown *unknown = NULL;
    HRESULT result = E_FAIL;
    HRESULT hr = IActivateAudioInterfaceAsyncOperation_GetActivateResult(operation, &result, &unknown);
    if (SUCCEEDED(hr)) hr = result;
    if (SUCCEEDED(hr)) hr = unknown ? IUnknown_QueryInterface(unknown, &IID_IAudioClient, (void **)&a->client) : E_FAIL;
    if (unknown) IUnknown_Release(unknown);
    a->result = hr;
    SetEvent(a->done);
    return S_OK;
}
static IActivateAudioInterfaceCompletionHandlerVtbl g_activation = {activation_query, activation_add, activation_release, activation_completed};

static int activate_process(uint32_t process_id, int include, IAudioClient **out, char *detail) {
    AUDIOCLIENT_ACTIVATION_PARAMS parameters = {0};
    parameters.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    parameters.ProcessLoopbackParams.TargetProcessId = process_id;
    parameters.ProcessLoopbackParams.ProcessLoopbackMode = include ? PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT variant = {0};
    variant.vt = VT_BLOB;
    variant.blob.cbSize = sizeof parameters;
    variant.blob.pBlobData = (BYTE *)&parameters;
    activation *a = calloc(1, sizeof *a);
    if (!a) return STATUS_FAILED;
    a->vtbl = &g_activation;
    a->refs = 1;
    a->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    IActivateAudioInterfaceAsyncOperation *operation = NULL;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, &IID_IAudioClient, &variant, (IActivateAudioInterfaceCompletionHandler *)a, &operation);
    int status = STATUS_FAILED;
    if (FAILED(hr)) {
        say(detail, "activate process loopback", hr);
    } else if (WaitForSingleObject(a->done, ACTIVATION_WAIT_MS) != WAIT_OBJECT_0) {
        snprintf(detail, DETAIL_BYTES, "process loopback activation timed out");
    } else if (FAILED(a->result)) {
        say(detail, "process loopback activation", a->result);
    } else {
        *out = a->client;
        a->client = NULL;
        status = STATUS_OK;
    }
    if (operation) IActivateAudioInterfaceAsyncOperation_Release(operation);
    activation_release((IActivateAudioInterfaceCompletionHandler *)a);
    return status;
}

// ---- a stream ----

static void stream_unref(stream *s) {
    if (InterlockedDecrement(&s->refs)) return;
    CloseHandle(s->ready);
    DeleteCriticalSection(&s->lock);
    free(s->ring);
    free(s);
}

static void push(stream *s, const uint8_t *data, size_t bytes) {
    EnterCriticalSection(&s->lock);
    if (bytes > s->size) { // only the newest second counts
        data += bytes - s->size;
        bytes = s->size;
    }
    if (s->used + bytes > s->size) {
        size_t over = s->used + bytes - s->size;
        s->start = (s->start + over) % s->size;
        s->used -= over;
    }
    size_t at = (s->start + s->used) % s->size, first = min(bytes, s->size - at);
    memcpy(s->ring + at, data, first);
    memcpy(s->ring, data + first, bytes - first);
    s->used += bytes;
    LeaveCriticalSection(&s->lock);
}

static void push_silence(stream *s, size_t bytes) {
    static const uint8_t zero[4096];
    for (; bytes; bytes -= min(bytes, sizeof zero)) push(s, zero, min(bytes, sizeof zero));
}

static HRESULT drain(stream *s, IAudioCaptureClient *capture, int average) {
    size_t frame_bytes = s->info.channels * (s->info.is_float ? 4 : 2);
    UINT32 next = 0;
    HRESULT hr;
    while (SUCCEEDED(hr = IAudioCaptureClient_GetNextPacketSize(capture, &next)) && next) {
        BYTE *data = NULL;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = IAudioCaptureClient_GetBuffer(capture, &data, &frames, &flags, NULL, NULL);
        if (FAILED(hr)) return hr;
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
            push_silence(s, frames * frame_bytes);
        } else if (average) {
            const int16_t *pairs = (const int16_t *)data;
            int16_t mono[480];
            for (UINT32 done = 0; done < frames;) {
                UINT32 n = min(frames - done, 480);
                for (UINT32 i = 0; i < n; i++) mono[i] = (int16_t)(((int)pairs[(done + i) * 2] + pairs[(done + i) * 2 + 1]) / 2);
                push(s, (const uint8_t *)mono, n * 2);
                done += n;
            }
        } else {
            push(s, data, frames * frame_bytes);
        }
        hr = IAudioCaptureClient_ReleaseBuffer(capture, frames);
        if (FAILED(hr)) return hr;
    }
    return hr;
}

static WAVEFORMATEX pcm16(WORD channels) {
    WAVEFORMATEX f = {0};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = channels;
    f.nSamplesPerSec = SAMPLE_RATE;
    f.wBitsPerSample = 16;
    f.nBlockAlign = (WORD)(channels * 2);
    f.nAvgBytesPerSec = SAMPLE_RATE * f.nBlockAlign;
    return f;
}

// 1 for 32-bit float, 0 for 16-bit integers, -1 for anything else.
static int sample_kind(const WAVEFORMATEX *f) {
    WORD tag = f->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE) tag = (WORD)((const WAVEFORMATEXTENSIBLE *)f)->SubFormat.Data1;
    if (tag == WAVE_FORMAT_IEEE_FLOAT && f->wBitsPerSample == 32) return 1;
    return tag == WAVE_FORMAT_PCM && f->wBitsPerSample == 16 ? 0 : -1;
}

typedef struct {
    IAudioClient *client;
    IAudioCaptureClient *capture;
    HANDLE event;
    int average;
} running;

static void close_running(running *r) {
    if (r->capture) IAudioCaptureClient_Release(r->capture);
    if (r->client) {
        IAudioClient_Stop(r->client);
        IAudioClient_Release(r->client);
    }
    if (r->event) CloseHandle(r->event);
    memset(r, 0, sizeof *r);
}

#define STEP(call, what)                                  \
    if (FAILED(hr = (call))) {                            \
        int failed = open_failed(s->detail, what, hr);    \
        return failed;                                    \
    }

static int start_stream(stream *s, running *r) {
    HRESULT hr;
    int process = s->kind == KIND_EXCLUDE_PROCESS || s->kind == KIND_INCLUDE_PROCESS;
    char name[512] = "";
    char effects[DETAIL_BYTES - 600] = "";
    if (process) {
        int status = activate_process(s->process_id, s->kind == KIND_INCLUDE_PROCESS, &r->client, s->detail);
        if (status) return status;
    } else {
        IMMDevice *device = NULL;
        int status = open_device(s->id, s->kind == KIND_ENDPOINT ? eRender : eCapture, &device, s->detail);
        if (status) return status;
        friendly_name(device, name, sizeof name);
        hr = IMMDevice_Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&r->client);
        IMMDevice_Release(device);
        if (FAILED(hr)) return open_failed(s->detail, "activate device", hr);
    }
    if (s->kind == KIND_COMMUNICATIONS) {
        IAudioClient2 *extended = NULL;
        STEP(IAudioClient_QueryInterface(r->client, &IID_IAudioClient2, (void **)&extended), "communications category");
        AudioClientProperties properties = {0};
        properties.cbSize = sizeof properties;
        properties.eCategory = AudioCategory_Communications;
        hr = IAudioClient2_SetClientProperties(extended, &properties);
        IAudioClient2_Release(extended);
        if (FAILED(hr)) return open_failed(s->detail, "communications category", hr);
        WAVEFORMATEX format = pcm16(1);
        // Without AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY WASAPI uses Windows' better resampler.
        STEP(IAudioClient_Initialize(r->client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 0, 0, &format, NULL), "initialize microphone");
        s->info = (sound_info){SAMPLE_RATE, 1, 0, 0};
        apply_effects(r->client, s->policy, effects, sizeof effects);
    } else if (process) {
        WAVEFORMATEX format = pcm16(2);
        STEP(IAudioClient_Initialize(r->client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 0, 0, &format, NULL),
             "initialize loopback");
        s->info = (sound_info){SAMPLE_RATE, 1, 0, 0};
        r->average = 1;
    } else {
        WAVEFORMATEX *format = NULL;
        STEP(IAudioClient_GetMixFormat(r->client, &format), "device format");
        int is_float = sample_kind(format);
        s->info = (sound_info){format->nSamplesPerSec, format->nChannels, is_float == 1, 0};
        hr = is_float < 0 ? AUDCLNT_E_UNSUPPORTED_FORMAT
                          : IAudioClient_Initialize(r->client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | (s->kind == KIND_ENDPOINT ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0), 0, 0, format, NULL);
        CoTaskMemFree(format);
        if (FAILED(hr)) return open_failed(s->detail, "open input", hr);
    }
    r->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    STEP(IAudioClient_SetEventHandle(r->client, r->event), "event handle");
    STEP(IAudioClient_GetService(r->client, &IID_IAudioCaptureClient, (void **)&r->capture), "capture service");
    s->size = (size_t)s->info.sample_rate * s->info.channels * (s->info.is_float ? 4 : 2);
    s->ring = malloc(s->size);
    if (!s->ring) return STATUS_FAILED;
    STEP(IAudioClient_Start(r->client), "start");
    snprintf(s->detail, DETAIL_BYTES, "%s%s", name, effects);
    return STATUS_OK;
}

static void wait_for_stopping(void) {
    for (int waited = 0; g_stopping > 0 && waited < STOP_WAIT_MS; waited += 5) Sleep(5);
}

static void run_synthetic(stream *s) {
    int16_t next = 0;
    while (!s->stop) {
        int16_t frame[480];
        for (int i = 0; i < 480; i++) frame[i] = next++;
        push(s, (const uint8_t *)frame, sizeof frame);
        Sleep(5);
    }
}

static unsigned __stdcall stream_thread(void *argument) {
    stream *s = argument;
    wait_for_stopping();
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    running r = {0};
    if (s->kind == KIND_HANGING) {
        SetEvent(s->ready);
        while (!s->stop) Sleep(5);
        Sleep(1800); // less than STOP_WAIT_MS
    } else if (s->kind == KIND_SYNTHETIC) {
        s->info = (sound_info){SAMPLE_RATE, 1, 0, 0};
        s->size = SAMPLE_RATE * 2;
        s->ring = malloc(s->size);
        snprintf(s->detail, DETAIL_BYTES, "Test microphone");
        SetEvent(s->ready);
        run_synthetic(s);
    } else {
        s->status = start_stream(s, &r);
        int started = s->status == STATUS_OK;
        SetEvent(s->ready);
        while (started && !s->stop) {
            if (WaitForSingleObject(r.event, EVENT_WAIT_MS) == WAIT_OBJECT_0 && FAILED(drain(s, r.capture, r.average))) break;
        }
        close_running(&r);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    // The owner counts it as stopping when it closes; a stream that ends by itself waits for that.
    while (!s->stop) Sleep(20);
    InterlockedDecrement(&g_stopping);
    InterlockedDecrement(&g_running);
    stream_unref(s);
    return 0;
}

static void stream_stop(stream *s) {
    InterlockedIncrement(&g_stopping);
    InterlockedExchange(&s->stop, 1);
    stream_unref(s);
}

// Waits until the device is open or failed to open. `detail` is the reason, or the name of the
// device and one line per Windows effect.
int32_t rt_media_sound_open(int32_t kind, uint32_t process_id, const uint8_t *id, uint64_t id_len, const uint8_t *policy, uint64_t policy_len, sound_info *info, uint64_t *handle, uint8_t *detail,
                            uint64_t detail_room, uint64_t *detail_len) {
    *handle = 0;
    *detail_len = 0;
    stream *s = calloc(1, sizeof *s);
    if (!s) return STATUS_FAILED;
    s->refs = 2;
    s->kind = kind;
    s->process_id = process_id ? process_id : GetCurrentProcessId();
    widen(id, id_len, s->id, 512);
    memcpy(s->policy, policy, (size_t)min(policy_len, sizeof s->policy - 1));
    s->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    InitializeCriticalSection(&s->lock);
    InterlockedIncrement(&g_running);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, stream_thread, s, 0, NULL);
    if (!thread) {
        InterlockedDecrement(&g_running);
        s->refs = 1;
        stream_unref(s);
        return STATUS_FAILED;
    }
    CloseHandle(thread);
    WaitForSingleObject(s->ready, INFINITE);
    int status = s->status;
    size_t n = strnlen(s->detail, DETAIL_BYTES);
    *detail_len = min(n, detail_room);
    memcpy(detail, s->detail, (size_t)*detail_len);
    *info = s->info;
    if (status) stream_stop(s); else *handle = (uint64_t)(uintptr_t)s;
    return status;
}

// Takes what is there, whole frames only, and gives the count of samples.
static uint64_t take(stream *s, uint8_t *out, uint64_t samples, size_t width) {
    if (!s || !s->ring) return 0;
    EnterCriticalSection(&s->lock);
    size_t whole = s->info.channels * width;
    size_t bytes = min((size_t)samples * width, s->used) / whole * whole;
    size_t first = min(bytes, s->size - s->start);
    memcpy(out, s->ring + s->start, first);
    memcpy(out + first, s->ring, bytes - first);
    s->start = (s->start + bytes) % s->size;
    s->used -= bytes;
    LeaveCriticalSection(&s->lock);
    return bytes / width;
}
uint64_t rt_media_sound_read_i16(uint64_t handle, int16_t *out, uint64_t samples) { return take((stream *)(uintptr_t)handle, (uint8_t *)out, samples, 2); }
uint64_t rt_media_sound_read_f32(uint64_t handle, float *out, uint64_t samples) { return take((stream *)(uintptr_t)handle, (uint8_t *)out, samples, 4); }

// Never waits for the driver.
void rt_media_sound_close(uint64_t handle) {
    if (handle) stream_stop((stream *)(uintptr_t)handle);
}
// Streams whose thread has not ended, for tests.
int32_t rt_media_sound_running(void) { return (int32_t)g_running; }

// ---- an endpoint held open ----
//
// WebRTC opens the microphone on the thread that also applies SDP, and a USB headset can take
// seconds. While this stream is held Windows has the endpoint set up already. It is initialised,
// never started: it captures nothing.

typedef struct {
    volatile LONG refs;
    volatile LONG running;
    int kind; // 0 the device, 1 opens for a test after `delay`, 2 fails for a test
    uint32_t delay;
    WCHAR id[512];
    HANDLE answered, released;
    int status;
    uint64_t took_ns;
    char detail[DETAIL_BYTES];
} held;

static volatile LONG g_held_open;

static void held_unref(held *h) {
    if (InterlockedDecrement(&h->refs)) return;
    CloseHandle(h->answered);
    CloseHandle(h->released);
    free(h);
}

static int hold_endpoint(held *h, IAudioClient **out) {
    IMMDevice *device = NULL;
    // A saved microphone that is not present is the system default, as in Teams.
    int status = open_device(h->id, eCapture, &device, h->detail);
    if (status && h->id[0]) status = open_device(L"", eCapture, &device, h->detail);
    if (status) return status;
    HRESULT hr = IMMDevice_Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)out);
    IMMDevice_Release(device);
    if (FAILED(hr)) return open_failed(h->detail, "activate microphone", hr);
    WAVEFORMATEX *format = NULL;
    hr = IAudioClient_GetMixFormat(*out, &format);
    if (SUCCEEDED(hr)) {
        hr = IAudioClient_Initialize(*out, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST, 0, 0, format, NULL);
        CoTaskMemFree(format);
    }
    if (SUCCEEDED(hr)) return STATUS_OK;
    IAudioClient_Release(*out);
    *out = NULL;
    return open_failed(h->detail, "initialize microphone", hr);
}

static unsigned __stdcall held_thread(void *argument) {
    held *h = argument;
    if (WaitForSingleObject(h->released, 0) != WAIT_OBJECT_0) {
        HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        LARGE_INTEGER from, to, frequency;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&from);
        IAudioClient *client = NULL;
        if (h->kind) {
            Sleep(h->delay);
            h->status = h->kind == 1 ? STATUS_OK : STATUS_FAILED;
            if (h->status) snprintf(h->detail, DETAIL_BYTES, "access denied");
        } else {
            h->status = hold_endpoint(h, &client);
            if (h->status == STATUS_FAILED) {
                // A Bluetooth headset that switches its profile can refuse the first open.
                Sleep(150);
                h->status = hold_endpoint(h, &client);
            }
        }
        QueryPerformanceCounter(&to);
        h->took_ns = (uint64_t)((double)(to.QuadPart - from.QuadPart) * 1e9 / (double)frequency.QuadPart);
        if (h->status == STATUS_OK) InterlockedIncrement(&g_held_open);
        SetEvent(h->answered);
        if (h->status == STATUS_OK) {
            WaitForSingleObject(h->released, INFINITE);
            if (client) IAudioClient_Release(client);
            InterlockedDecrement(&g_held_open);
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }
    InterlockedExchange(&h->running, 0);
    held_unref(h);
    return 0;
}

uint64_t rt_media_hold_open(int32_t kind, uint32_t delay_ms, const uint8_t *id, uint64_t id_len) {
    held *h = calloc(1, sizeof *h);
    if (!h) return 0;
    h->refs = 2;
    h->running = 1;
    h->kind = kind;
    h->delay = delay_ms;
    widen(id, id_len, h->id, 512);
    h->answered = CreateEventW(NULL, TRUE, FALSE, NULL);
    h->released = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, held_thread, h, 0, NULL);
    if (thread) {
        CloseHandle(thread);
    } else {
        h->running = 0;
        h->status = STATUS_FAILED;
        h->refs = 1;
        snprintf(h->detail, DETAIL_BYTES, "microphone thread ended");
        SetEvent(h->answered);
    }
    return (uint64_t)(uintptr_t)h;
}
// -1 while the open still runs.
int32_t rt_media_hold_answer(uint64_t handle, uint32_t wait_ms, uint64_t *took_ns, uint8_t *detail, uint64_t room, uint64_t *detail_len) {
    held *h = (held *)(uintptr_t)handle;
    *detail_len = 0;
    if (!h) return STATUS_FAILED;
    if (WaitForSingleObject(h->answered, wait_ms) != WAIT_OBJECT_0) return -1;
    *took_ns = h->took_ns;
    *detail_len = min(strnlen(h->detail, DETAIL_BYTES), room);
    memcpy(detail, h->detail, (size_t)*detail_len);
    return h->status;
}
// Lets the endpoint go without waiting. The handle stays valid until `free`, so its thread can
// still be asked after.
void rt_media_hold_release(uint64_t handle) {
    held *h = (held *)(uintptr_t)handle;
    if (h) SetEvent(h->released);
}
int32_t rt_media_hold_running(uint64_t handle) {
    held *h = (held *)(uintptr_t)handle;
    return h ? (int32_t)h->running : 0;
}
void rt_media_hold_free(uint64_t handle) {
    held *h = (held *)(uintptr_t)handle;
    if (!h) return;
    SetEvent(h->released);
    held_unref(h);
}
int32_t rt_media_hold_count(void) { return (int32_t)g_held_open; }

// ---- default devices ----

// The endpoint id Windows plays to or records from; 0 bytes when there is none.
uint64_t rt_media_default_endpoint(int32_t render, uint8_t *out, uint64_t room) {
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *all = NULL;
    IMMDevice *device = NULL;
    LPWSTR id = NULL;
    int n = 0;
    if (SUCCEEDED(make_enumerator(&all)) && SUCCEEDED(default_endpoint(all, render ? eRender : eCapture, &device)) && SUCCEEDED(IMMDevice_GetId(device, &id))) n = to_utf8(id, (char *)out, (int)room);
    CoTaskMemFree(id);
    if (device) IMMDevice_Release(device);
    if (all) IMMDeviceEnumerator_Release(all);
    if (SUCCEEDED(com)) CoUninitialize();
    return (uint64_t)n;
}

// ---- watching ----

#define WATCH_QUEUE 64
#define WATCH_ID 200

typedef struct {
    IMMNotificationClientVtbl *vtbl;
    volatile LONG refs;
    IMMDeviceEnumerator *all;
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE filled;
    WCHAR ids[WATCH_QUEUE][WATCH_ID];
    unsigned first, used;
} watcher;

static void watch_push(watcher *w, LPCWSTR id) {
    EnterCriticalSection(&w->lock);
    // A full queue already says that everything has to be read again.
    if (w->used < WATCH_QUEUE) {
        WCHAR *slot = w->ids[(w->first + w->used++) % WATCH_QUEUE];
        lstrcpynW(slot, id ? id : L"", WATCH_ID);
    }
    WakeAllConditionVariable(&w->filled);
    LeaveCriticalSection(&w->lock);
}
static HRESULT STDMETHODCALLTYPE watch_query(IMMNotificationClient *me, REFIID iid, void **out) {
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IMMNotificationClient)) {
        *out = me;
        InterlockedIncrement(&((watcher *)me)->refs);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE watch_add(IMMNotificationClient *me) { return (ULONG)InterlockedIncrement(&((watcher *)me)->refs); }
static ULONG STDMETHODCALLTYPE watch_release(IMMNotificationClient *me) {
    watcher *w = (watcher *)me;
    LONG left = InterlockedDecrement(&w->refs);
    if (left == 0) {
        DeleteCriticalSection(&w->lock);
        free(w);
    }
    return (ULONG)left;
}
static HRESULT STDMETHODCALLTYPE watch_state(IMMNotificationClient *me, LPCWSTR id, DWORD state) {
    (void)state;
    watch_push((watcher *)me, id);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE watch_device(IMMNotificationClient *me, LPCWSTR id) {
    watch_push((watcher *)me, id);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE watch_default(IMMNotificationClient *me, EDataFlow flow, ERole role, LPCWSTR id) {
    (void)flow;
    (void)id;
    if (role == eConsole || role == eCommunications) watch_push((watcher *)me, NULL);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE watch_property(IMMNotificationClient *me, LPCWSTR id, const PROPERTYKEY key) {
    (void)me;
    (void)id;
    (void)key;
    return S_OK;
}
static IMMNotificationClientVtbl g_watch = {watch_query, watch_add, watch_release, watch_state, watch_device, watch_device, watch_default, watch_property};

uint64_t rt_media_devices_watch(void) {
    watcher *w = calloc(1, sizeof *w);
    if (!w) return 0;
    w->vtbl = &g_watch;
    w->refs = 1;
    InitializeCriticalSection(&w->lock);
    InitializeConditionVariable(&w->filled);
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = make_enumerator(&w->all);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_RegisterEndpointNotificationCallback(w->all, (IMMNotificationClient *)w);
    if (FAILED(hr)) {
        if (w->all) IMMDeviceEnumerator_Release(w->all);
        watch_release((IMMNotificationClient *)w);
        w = NULL;
    }
    // The enumerator lives on after this call, so its apartment has to: a successful start keeps
    // its count for the life of the process.
    if (!w && SUCCEEDED(com)) CoUninitialize();
    return (uint64_t)(uintptr_t)w;
}
// -1 when nothing happened in time, else the length of the endpoint id: 0 for a new default.
int64_t rt_media_devices_next(uint64_t handle, uint32_t wait_ms, uint8_t *out, uint64_t room) {
    watcher *w = (watcher *)(uintptr_t)handle;
    if (!w) return -1;
    WCHAR id[WATCH_ID];
    EnterCriticalSection(&w->lock);
    if (!w->used) SleepConditionVariableCS(&w->filled, &w->lock, wait_ms);
    int have = w->used > 0;
    if (have) {
        memcpy(id, w->ids[w->first], sizeof id);
        w->first = (w->first + 1) % WATCH_QUEUE;
        w->used--;
    }
    LeaveCriticalSection(&w->lock);
    return have ? to_utf8(id, (char *)out, (int)room) : -1;
}
void rt_media_devices_unwatch(uint64_t handle) {
    watcher *w = (watcher *)(uintptr_t)handle;
    if (!w) return;
    IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(w->all, (IMMNotificationClient *)w);
    IMMDeviceEnumerator_Release(w->all);
    watch_release((IMMNotificationClient *)w);
}
// Puts an event into the queue as Windows would, for tests.
void rt_media_devices_test_event(uint64_t handle, const uint8_t *id, uint64_t id_len) {
    WCHAR wide[WATCH_ID];
    widen(id, id_len, wide, WATCH_ID);
    if (handle) watch_push((watcher *)(uintptr_t)handle, wide);
}
