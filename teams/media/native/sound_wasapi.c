// The sound devices of Windows for `sound.c`, straight from WASAPI.
#define COBJMACROS
#include "sound.h"
#include <initguid.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>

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

#define ACTIVATION_WAIT_MS 5000
#define ID_ROOM 512

struct sound_device {
    IAudioClient *client;
    IAudioCaptureClient *capture;
    HANDLE event;
    int average;
};

static __declspec(thread) HRESULT t_apartment;
void sound_thread_begins(void) { t_apartment = CoInitializeEx(NULL, COINIT_MULTITHREADED); }
void sound_thread_ends(void) {
    if (SUCCEEDED(t_apartment)) CoUninitialize();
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

static void friendly_name(IMMDevice *device, char *out, int room) {
    out[0] = 0;
    IPropertyStore *store = NULL;
    if (FAILED(IMMDevice_OpenPropertyStore(device, STGM_READ, &store))) return;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(IPropertyStore_GetValue(store, &PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) pf_narrow(value.pwszVal, out, room);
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
            stream_silence(s, frames * frame_bytes);
        } else if (average) {
            const int16_t *pairs = (const int16_t *)data;
            int16_t mono[480];
            for (UINT32 done = 0; done < frames;) {
                UINT32 n = min(frames - done, 480);
                for (UINT32 i = 0; i < n; i++) mono[i] = (int16_t)(((int)pairs[(done + i) * 2] + pairs[(done + i) * 2 + 1]) / 2);
                stream_push(s, (const uint8_t *)mono, n * 2);
                done += n;
            }
        } else {
            stream_push(s, data, frames * frame_bytes);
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

static void close_running(sound_device *r) {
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

static int start(stream *s, sound_device *r) {
    HRESULT hr;
    int process = s->kind == KIND_EXCLUDE_PROCESS || s->kind == KIND_INCLUDE_PROCESS;
    char name[512] = "";
    char effects[DETAIL_BYTES - 600] = "";
    if (process) {
        int status = activate_process(s->process_id, s->kind == KIND_INCLUDE_PROCESS, &r->client, s->detail);
        if (status) return status;
    } else {
        IMMDevice *device = NULL;
        WCHAR id[ID_ROOM];
        pf_widen(s->id, id, ID_ROOM);
        int status = open_device(id, s->kind == KIND_ENDPOINT ? eRender : eCapture, &device, s->detail);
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
    if (!stream_ring(s)) return STATUS_FAILED;
    STEP(IAudioClient_Start(r->client), "start");
    snprintf(s->detail, DETAIL_BYTES, "%s%s", name, effects);
    return STATUS_OK;
}

int sound_start(stream *s, sound_device **out) {
    sound_device *d = calloc(1, sizeof *d);
    if (!d) return STATUS_FAILED;
    const int status = start(s, d);
    if (status == STATUS_OK) *out = d;
    else sound_stop(d);
    return status;
}
int sound_pump(stream *s, sound_device *d) { return WaitForSingleObject(d->event, SOUND_WAIT_MS) != WAIT_OBJECT_0 || SUCCEEDED(drain(s, d->capture, d->average)); }
void sound_stop(sound_device *d) {
    close_running(d);
    free(d);
}

// ---- an endpoint held open ----
//
// Initialised and never started: it captures nothing.

static int hold(const WCHAR *id, IAudioClient **out, char *detail) {
    IMMDevice *device = NULL;
    // A saved microphone that is not present is the system default, as in Teams.
    int status = open_device(id, eCapture, &device, detail);
    if (status && id[0]) status = open_device(L"", eCapture, &device, detail);
    if (status) return status;
    HRESULT hr = IMMDevice_Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)out);
    IMMDevice_Release(device);
    if (FAILED(hr)) return open_failed(detail, "activate microphone", hr);
    WAVEFORMATEX *format = NULL;
    hr = IAudioClient_GetMixFormat(*out, &format);
    if (SUCCEEDED(hr)) {
        hr = IAudioClient_Initialize(*out, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST, 0, 0, format, NULL);
        CoTaskMemFree(format);
    }
    if (SUCCEEDED(hr)) return STATUS_OK;
    IAudioClient_Release(*out);
    *out = NULL;
    return open_failed(detail, "initialize microphone", hr);
}

int sound_hold(const char *id, sound_device **out, char *detail) {
    WCHAR wide[ID_ROOM];
    pf_widen(id, wide, ID_ROOM);
    sound_device *d = calloc(1, sizeof *d);
    if (!d) return STATUS_FAILED;
    const int status = hold(wide, &d->client, detail);
    if (status == STATUS_OK) *out = d;
    else free(d);
    return status;
}
void sound_let_go(sound_device *d) {
    IAudioClient_Release(d->client);
    free(d);
}

// ---- default devices ----

size_t sound_default(int render, char *out, size_t room) {
    sound_thread_begins();
    IMMDeviceEnumerator *all = NULL;
    IMMDevice *device = NULL;
    LPWSTR id = NULL;
    int n = 0;
    if (SUCCEEDED(make_enumerator(&all)) && SUCCEEDED(default_endpoint(all, render ? eRender : eCapture, &device)) && SUCCEEDED(IMMDevice_GetId(device, &id))) n = pf_narrow(id, out, (int)room);
    CoTaskMemFree(id);
    if (device) IMMDevice_Release(device);
    if (all) IMMDeviceEnumerator_Release(all);
    sound_thread_ends();
    return (size_t)n;
}

// ---- watching ----

struct sound_watch {
    IMMNotificationClientVtbl *vtbl;
    volatile LONG refs;
    IMMDeviceEnumerator *all;
    watcher *events;
};

static void report(IMMNotificationClient *me, LPCWSTR id) {
    char narrow[3 * ID_ROOM] = "";
    if (id) pf_narrow(id, narrow, sizeof narrow);
    watch_push(((sound_watch *)me)->events, narrow);
}
static HRESULT STDMETHODCALLTYPE watch_query(IMMNotificationClient *me, REFIID iid, void **out) {
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IMMNotificationClient)) {
        *out = me;
        InterlockedIncrement(&((sound_watch *)me)->refs);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE watch_add(IMMNotificationClient *me) { return (ULONG)InterlockedIncrement(&((sound_watch *)me)->refs); }
static ULONG STDMETHODCALLTYPE watch_release(IMMNotificationClient *me) {
    sound_watch *w = (sound_watch *)me;
    LONG left = InterlockedDecrement(&w->refs);
    if (left == 0) {
        watch_unref(w->events);
        free(w);
    }
    return (ULONG)left;
}
static HRESULT STDMETHODCALLTYPE watch_state(IMMNotificationClient *me, LPCWSTR id, DWORD state) {
    (void)state;
    report(me, id);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE watch_device(IMMNotificationClient *me, LPCWSTR id) {
    report(me, id);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE watch_default(IMMNotificationClient *me, EDataFlow flow, ERole role, LPCWSTR id) {
    (void)flow;
    (void)id;
    if (role == eConsole || role == eCommunications) report(me, NULL);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE watch_property(IMMNotificationClient *me, LPCWSTR id, const PROPERTYKEY key) {
    (void)me;
    (void)id;
    (void)key;
    return S_OK;
}
static IMMNotificationClientVtbl g_watch = {watch_query, watch_add, watch_release, watch_state, watch_device, watch_device, watch_default, watch_property};

sound_watch *sound_watch_start(watcher *events) {
    sound_watch *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->vtbl = &g_watch;
    w->refs = 1;
    w->events = events;
    watch_ref(events);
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
    return w;
}
void sound_watch_stop(sound_watch *w) {
    IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(w->all, (IMMNotificationClient *)w);
    IMMDeviceEnumerator_Release(w->all);
    watch_release((IMMNotificationClient *)w);
}
