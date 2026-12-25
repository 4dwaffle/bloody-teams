// Cameras through Media Foundation, and through DirectShow for the virtual cameras that only exist
// there (NVIDIA Broadcast).
//
// A camera has a thread of its own that does every driver call. It lists its formats, waits for
// the order to try them in, and then keeps the newest frame in a slot. Nobody else ever waits for
// a driver: every other call here has a limit, and closing a camera that hangs leaves its thread
// behind, which gives the camera free when the driver returns.
#define COBJMACROS
#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <ks.h>
#include <ksproxy.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "camera.h"

#define STATUS_OK 0
#define STATUS_FAILED 1
#define STATUS_BUSY 3
#define STATUS_WAITING (-1)

#define BUSY_WAIT_MS 2000
#define RETRY_PAUSE_MS 20
#define CAPTURE_FPS 30
#define MAX_FRAME_BYTES (256u * 1024 * 1024)

enum { BACKEND_MEDIA_FOUNDATION = 0, BACKEND_DIRECTSHOW = 1, BACKEND_SYNTHETIC = 100 };

// ---- the newest frame ----

void slot_init(frame_slot *s) {
    memset(s, 0, sizeof *s);
    InitializeCriticalSection(&s->lock);
    InitializeConditionVariable(&s->ready);
}
void slot_free(frame_slot *s) {
    DeleteCriticalSection(&s->lock);
    free(s->bytes);
}
// The generation a sample belongs to, or -1 while none are taken.
int64_t slot_admit(frame_slot *s) {
    EnterCriticalSection(&s->lock);
    int64_t g = s->stopped || s->flushing ? -1 : s->generation;
    LeaveCriticalSection(&s->lock);
    return g;
}
void slot_push(frame_slot *s, const camera_format *format, const uint8_t *data, size_t len, int64_t generation) {
    if (!len || len > MAX_FRAME_BYTES) return;
    EnterCriticalSection(&s->lock);
    if (!s->stopped && !s->flushing && s->generation == generation) {
        if (s->room < len) {
            free(s->bytes);
            s->bytes = malloc(len);
            s->room = s->bytes ? len : 0;
        }
        if (s->bytes) {
            memcpy(s->bytes, data, len);
            s->len = len;
            s->format = *format;
            s->have = 1;
            WakeAllConditionVariable(&s->ready);
        }
    }
    LeaveCriticalSection(&s->lock);
}
void slot_end(frame_slot *s) {
    EnterCriticalSection(&s->lock);
    s->ended = 1;
    WakeAllConditionVariable(&s->ready);
    LeaveCriticalSection(&s->lock);
}
void slot_begin_flush(frame_slot *s) {
    EnterCriticalSection(&s->lock);
    s->flushing = 1;
    s->generation++;
    s->have = 0;
    s->ended = 0;
    WakeAllConditionVariable(&s->ready);
    LeaveCriticalSection(&s->lock);
}
void slot_end_flush(frame_slot *s) {
    EnterCriticalSection(&s->lock);
    s->flushing = 0;
    LeaveCriticalSection(&s->lock);
}
void slot_stop(frame_slot *s) {
    EnterCriticalSection(&s->lock);
    s->stopped = 1;
    s->have = 0;
    WakeAllConditionVariable(&s->ready);
    LeaveCriticalSection(&s->lock);
}
void slot_problem(frame_slot *s, const char *text) {
    EnterCriticalSection(&s->lock);
    s->failed_reads++;
    snprintf(s->problem, sizeof s->problem, "%s", text);
    LeaveCriticalSection(&s->lock);
}

// ---- which cameras are open ----

// The camera stays claimed until its thread is out of the driver, without blocking other cameras.
static SRWLOCK g_claims_lock = SRWLOCK_INIT;
static WCHAR g_claims[16][CAMERA_ID];

static int claim(const WCHAR *id) {
    int slot = -1;
    AcquireSRWLockExclusive(&g_claims_lock);
    for (int i = 0; i < 16; i++) {
        if (g_claims[i][0] && !lstrcmpiW(g_claims[i], id)) {
            slot = -1;
            break;
        }
        if (!g_claims[i][0] && slot < 0) slot = i;
    }
    if (slot >= 0) lstrcpynW(g_claims[slot], id[0] ? id : L"?", CAMERA_ID);
    ReleaseSRWLockExclusive(&g_claims_lock);
    return slot;
}
static void unclaim(int slot) {
    AcquireSRWLockExclusive(&g_claims_lock);
    g_claims[slot][0] = 0;
    ReleaseSRWLockExclusive(&g_claims_lock);
}

// ---- Media Foundation ----

static void say(char *out, size_t room, const char *what, HRESULT code) { snprintf(out, room, "%s: 0x%08lX", what, (unsigned long)code); }

static int pixel_of(const GUID *subtype) {
    if (IsEqualGUID(subtype, &MFVideoFormat_NV12)) return PIXEL_NV12;
    if (IsEqualGUID(subtype, &MFVideoFormat_YUY2)) return PIXEL_YUY2;
    if (IsEqualGUID(subtype, &MFVideoFormat_MJPG)) return PIXEL_MJPEG;
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB24)) return PIXEL_RGB24;
    return -1;
}

// MF_MT_FRAME_RATE holds the numerator above the denominator: 30000/1001 is 30.
int32_t rt_media_rounded_rate(uint64_t ratio) {
    uint64_t numerator = ratio >> 32, denominator = ratio & 0xffffffffu;
    return denominator ? (int32_t)min((numerator + denominator / 2) / denominator, 0x7fffffffu) : 0;
}

static int read_type(IMFMediaType *type, camera_format *out) {
    GUID subtype;
    UINT64 size = 0, rate = 0;
    if (FAILED(IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)) || FAILED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &size))) return 0;
    IMFMediaType_GetUINT64(type, &MF_MT_FRAME_RATE, &rate);
    int pixel = pixel_of(&subtype);
    if (pixel < 0) return 0;
    int32_t width = (int32_t)(size >> 32), height = (int32_t)size;
    *out = (camera_format){pixel, width, height, width, height, rt_media_rounded_rate(rate), 0, 0};
    return out->frame_rate > 0;
}

static HRESULT list_sources(IMFActivate ***list, UINT32 *count) {
    IMFAttributes *wanted = NULL;
    HRESULT hr = MFCreateAttributes(&wanted, 1);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetGUID(wanted, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (SUCCEEDED(hr)) hr = MFEnumDeviceSources(wanted, list, count);
    if (wanted) IMFAttributes_Release(wanted);
    return hr;
}

typedef struct {
    int started;
    IMFActivate *activate;
    IMFMediaSource *source;
    IMFSourceReader *reader;
    int types[CAMERA_FORMATS]; // the native media type of each listed format
} mf_camera;

static void mf_close(mf_camera *m) {
    // The reader goes before the source, and both before Media Foundation.
    if (m->reader) {
        IMFSourceReader_Flush(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        IMFSourceReader_Release(m->reader);
    }
    if (m->source) {
        IMFMediaSource_Shutdown(m->source);
        IMFMediaSource_Release(m->source);
    }
    if (m->activate) {
        IMFActivate_ShutdownObject(m->activate);
        IMFActivate_Release(m->activate);
    }
    if (m->started) MFShutdown();
    memset(m, 0, sizeof *m);
}

// `id` is a symbolic link, or for an old save the position in the list.
static int mf_open(mf_camera *m, const WCHAR *id, camera_format *formats, int *count, char *detail, size_t room) {
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        say(detail, room, "Media Foundation", hr);
        return STATUS_FAILED;
    }
    m->started = 1;
    IMFActivate **list = NULL;
    UINT32 found = 0;
    hr = list_sources(&list, &found);
    if (FAILED(hr)) {
        say(detail, room, "camera list", hr);
        return STATUS_FAILED;
    }
    int position = -1;
    if (id[0] >= L'0' && id[0] <= L'9' && lstrlenW(id) <= 3) position = _wtoi(id);
    for (UINT32 i = 0; i < found; i++) {
        WCHAR *link = NULL;
        UINT32 len = 0;
        int same = (int)i == position;
        if (!same && SUCCEEDED(IMFActivate_GetAllocatedString(list[i], &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len))) same = !lstrcmpiW(link, id);
        CoTaskMemFree(link);
        if (same && !m->activate) m->activate = list[i]; else IMFActivate_Release(list[i]);
    }
    CoTaskMemFree(list);
    if (!m->activate) {
        snprintf(detail, room, "Could not open device: No device");
        return STATUS_FAILED;
    }
    hr = IMFActivate_ActivateObject(m->activate, &IID_IMFMediaSource, (void **)&m->source);
    if (FAILED(hr)) {
        say(detail, room, "Could not open device", hr);
        return STATUS_FAILED;
    }
    IMFAttributes *options = NULL;
    hr = MFCreateAttributes(&options, 1);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(options, &MF_READWRITE_DISABLE_CONVERTERS, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(m->source, options, &m->reader);
    if (options) IMFAttributes_Release(options);
    if (FAILED(hr)) {
        say(detail, room, "camera reader", hr);
        return STATUS_FAILED;
    }
    *count = 0;
    for (DWORD i = 0; *count < CAMERA_FORMATS; i++) {
        IMFMediaType *type = NULL;
        if (FAILED(IMFSourceReader_GetNativeMediaType(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &type))) break;
        if (read_type(type, &formats[*count])) m->types[(*count)++] = (int)i;
        IMFMediaType_Release(type);
    }
    return STATUS_OK;
}

static int mf_start(mf_camera *m, int index, int any_rate, camera_format *got, char *detail, size_t room) {
    IMFMediaType *type = NULL;
    HRESULT hr = IMFSourceReader_GetNativeMediaType(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, (DWORD)m->types[index], &type);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, type);
    if (type) IMFMediaType_Release(type);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetStreamSelection(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    type = NULL;
    if (SUCCEEDED(hr)) hr = IMFSourceReader_GetCurrentMediaType(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &type);
    if (FAILED(hr)) {
        say(detail, room, "camera format", hr);
        return 0;
    }
    int known = read_type(type, got);
    IMFMediaType_Release(type);
    // The camera can run at another rate than the one it was asked for.
    if (known && (any_rate || got->frame_rate >= CAPTURE_FPS)) return 1;
    snprintf(detail, room, "camera opened below 30 fps");
    return 0;
}

// One frame into the slot. False when the stream is over.
static int mf_read(mf_camera *m, const camera_format *format, frame_slot *slot) {
    DWORD flags = 0;
    LONGLONG at = 0;
    IMFSample *sample = NULL;
    char text[96];
    HRESULT hr = IMFSourceReader_ReadSample(m->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &at, &sample);
    if (FAILED(hr)) {
        say(text, sizeof text, "Could not read frame", hr);
        slot_problem(slot, text);
    } else if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) {
        snprintf(text, sizeof text, "the camera stream ended (flags 0x%lx)", flags);
        slot_problem(slot, text);
        if (sample) IMFSample_Release(sample);
        return 0;
    } else if (!sample) {
        slot_problem(slot, "No sample"); // a gap in the stream
    } else {
        IMFMediaBuffer *buffer = NULL;
        BYTE *data = NULL;
        DWORD len = 0;
        hr = IMFSample_ConvertToContiguousBuffer(sample, &buffer);
        if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buffer, &data, NULL, &len);
        if (SUCCEEDED(hr)) {
            if (data && len) slot_push(slot, format, data, len, slot->generation); else slot_problem(slot, "Buffer Size is 0");
            IMFMediaBuffer_Unlock(buffer);
        } else {
            say(text, sizeof text, "Could not read frame", hr);
            slot_problem(slot, text);
        }
        if (buffer) IMFMediaBuffer_Release(buffer);
        IMFSample_Release(sample);
        if (SUCCEEDED(hr)) return 1;
    }
    Sleep(RETRY_PAUSE_MS);
    return 1;
}

// ---- a camera ----

typedef struct {
    int32_t index;    // a listed format, or for DirectShow -1 - group to let the filters agree
    int32_t any_rate; // also take it below 30 fps
} attempt;

typedef struct {
    volatile LONG refs;
    volatile LONG stop;
    int backend;
    WCHAR id[CAMERA_ID], path[CAMERA_ID];
    HANDLE listed, ordered, started;
    int list_status, start_status;
    char list_detail[512], start_detail[512];
    camera_format formats[CAMERA_FORMATS];
    int format_count;
    attempt order[CAMERA_FORMATS + 16];
    int order_count;
    camera_format active;
    frame_slot slot;
} camera;

static volatile LONG g_threads;

static void camera_unref(camera *c) {
    if (InterlockedDecrement(&c->refs)) return;
    CloseHandle(c->listed);
    CloseHandle(c->ordered);
    CloseHandle(c->started);
    slot_free(&c->slot);
    free(c);
}

static int wait_for_order(camera *c) {
    while (!c->stop) {
        if (WaitForSingleObject(c->ordered, 50) == WAIT_OBJECT_0) return !c->stop;
    }
    return 0;
}

static void run_media_foundation(camera *c) {
    mf_camera m = {0};
    c->list_status = mf_open(&m, c->id, c->formats, &c->format_count, c->list_detail, sizeof c->list_detail);
    SetEvent(c->listed);
    int running = 0;
    if (c->list_status == STATUS_OK && wait_for_order(c)) {
        snprintf(c->start_detail, sizeof c->start_detail, "the camera has no format for a call");
        for (int i = 0; i < c->order_count && !running && !c->stop; i++) {
            if (c->order[i].index >= 0 && c->order[i].index < c->format_count) running = mf_start(&m, c->order[i].index, c->order[i].any_rate, &c->active, c->start_detail, sizeof c->start_detail);
        }
        c->start_status = running ? STATUS_OK : STATUS_FAILED;
    }
    SetEvent(c->started);
    // After the end of the stream the reader must not be used again.
    while (running && !c->stop && mf_read(&m, &c->active, &c->slot)) {}
    mf_close(&m);
}

static void run_directshow(camera *c) {
    dshow_camera *d = NULL;
    c->list_status = dshow_open(c->id, c->path, c->formats, &c->format_count, &d, c->list_detail, sizeof c->list_detail) ? STATUS_OK : STATUS_FAILED;
    SetEvent(c->listed);
    int running = 0;
    if (c->list_status == STATUS_OK && wait_for_order(c)) {
        snprintf(c->start_detail, sizeof c->start_detail, "DirectShow camera has no connectable video pin");
        int explicit_modes[CAMERA_FORMATS], modes = 0;
        for (int i = 0; i < c->order_count && !running && !c->stop; i++) {
            int index = c->order[i].index;
            if (index >= c->format_count) continue;
            if (index >= 0 && modes < CAMERA_FORMATS) explicit_modes[modes++] = index;
            running = dshow_start(d, index, explicit_modes, modes, &c->slot, &c->active, c->start_detail, sizeof c->start_detail);
        }
        c->start_status = running ? STATUS_OK : STATUS_FAILED;
    }
    SetEvent(c->started);
    while (running && !c->stop) Sleep(10);
    slot_stop(&c->slot);
    if (d) dshow_close(d);
}

// Frames without a camera, for tests. The id says what goes wrong: `hang-open`, `hang-read`,
// `ends`, `below-30`.
static void run_synthetic(camera *c) {
    if (!lstrcmpW(c->id, L"hang-open")) {
        while (!c->stop) Sleep(10);
        Sleep(1800);
        return;
    }
    int slow = !lstrcmpW(c->id, L"below-30");
    c->formats[0] = (camera_format){PIXEL_NV12, 64, 36, 64, 36, slow ? 15 : 30, 0, 0};
    c->formats[1] = (camera_format){PIXEL_YUY2, 64, 48, 64, 48, slow ? 15 : 30, 0, 0};
    c->format_count = 2;
    SetEvent(c->listed);
    if (!wait_for_order(c)) return;
    c->start_status = STATUS_FAILED;
    snprintf(c->start_detail, sizeof c->start_detail, "no format of test-camera works");
    for (int i = 0; i < c->order_count && c->start_status; i++) {
        int index = c->order[i].index;
        if (index < 0 || index > 1 || (c->formats[index].frame_rate < CAPTURE_FPS && !c->order[i].any_rate)) continue;
        c->active = c->formats[index];
        c->start_status = STATUS_OK;
    }
    SetEvent(c->started);
    if (c->start_status || !lstrcmpW(c->id, L"hang-read")) {
        while (!c->stop) Sleep(10);
        return;
    }
    uint8_t data[64 * 48 * 2];
    size_t len = c->active.pixel == PIXEL_NV12 ? 64 * 36 * 3 / 2 : 64 * 48 * 2;
    for (int n = 0; !c->stop; n++) {
        if (!lstrcmpW(c->id, L"ends") && n == 3) {
            slot_problem(&c->slot, "the camera stream ended (flags 0x2)");
            return;
        }
        for (size_t i = 0; i < len; i++) data[i] = (uint8_t)(c->active.pixel == PIXEL_NV12 && i >= 64 * 36 ? 128 : 60 + (i + (size_t)n) % 100);
        slot_push(&c->slot, &c->active, data, len, c->slot.generation);
        Sleep(10);
    }
}

static unsigned __stdcall camera_thread(void *argument) {
    camera *c = argument;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int slot = claim(c->id);
    for (int waited = 0; slot < 0 && waited < BUSY_WAIT_MS && !c->stop; waited += 5) {
        Sleep(5);
        slot = claim(c->id);
    }
    if (slot < 0) {
        c->list_status = STATUS_BUSY;
        snprintf(c->list_detail, sizeof c->list_detail, "camera still in use");
    } else if (!c->stop) {
        if (c->backend == BACKEND_DIRECTSHOW) run_directshow(c);
        else if (c->backend == BACKEND_SYNTHETIC) run_synthetic(c);
        else run_media_foundation(c);
    }
    if (slot >= 0) unclaim(slot);
    SetEvent(c->listed);
    SetEvent(c->started);
    if (SUCCEEDED(com)) CoUninitialize();
    InterlockedDecrement(&g_threads);
    camera_unref(c);
    return 0;
}

static void widen(const uint8_t *text, uint64_t len, WCHAR *out) {
    int n = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, out, CAMERA_ID - 1) : 0;
    out[n > 0 ? n : 0] = 0;
}

static void give_text(const char *text, uint8_t *out, uint64_t room, uint64_t *len) {
    *len = min((uint64_t)strlen(text), room);
    memcpy(out, text, (size_t)*len);
}

// Never waits. `path` is the device path of a DirectShow camera, used when its name is gone.
uint64_t rt_media_camera_open(int32_t backend, const uint8_t *id, uint64_t id_len, const uint8_t *path, uint64_t path_len) {
    camera *c = calloc(1, sizeof *c);
    if (!c) return 0;
    c->refs = 2;
    c->backend = backend;
    widen(id, id_len, c->id);
    widen(path, path_len, c->path);
    c->listed = CreateEventW(NULL, TRUE, FALSE, NULL);
    c->ordered = CreateEventW(NULL, TRUE, FALSE, NULL);
    c->started = CreateEventW(NULL, TRUE, FALSE, NULL);
    slot_init(&c->slot);
    InterlockedIncrement(&g_threads);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, camera_thread, c, 0, NULL);
    if (!thread) {
        InterlockedDecrement(&g_threads);
        c->refs = 1;
        camera_unref(c);
        return 0;
    }
    CloseHandle(thread);
    return (uint64_t)(uintptr_t)c;
}

int32_t rt_media_camera_formats(uint64_t handle, uint32_t wait_ms, camera_format *out, uint64_t room, uint64_t *count, uint8_t *detail, uint64_t detail_room, uint64_t *detail_len) {
    camera *c = (camera *)(uintptr_t)handle;
    *count = 0;
    *detail_len = 0;
    if (!c) return STATUS_FAILED;
    if (WaitForSingleObject(c->listed, wait_ms) != WAIT_OBJECT_0) return STATUS_WAITING;
    *count = min((uint64_t)c->format_count, room);
    memcpy(out, c->formats, (size_t)*count * sizeof *out);
    give_text(c->list_detail, detail, detail_room, detail_len);
    return c->list_status;
}

// The formats to try, best first, two numbers each: see `attempt`.
void rt_media_camera_start(uint64_t handle, const int32_t *order, uint64_t numbers) {
    camera *c = (camera *)(uintptr_t)handle;
    if (!c || WaitForSingleObject(c->ordered, 0) == WAIT_OBJECT_0) return;
    c->order_count = (int)min(numbers / 2, (uint64_t)(CAMERA_FORMATS + 16));
    memcpy(c->order, order, (size_t)c->order_count * sizeof(attempt));
    SetEvent(c->ordered);
}

int32_t rt_media_camera_started(uint64_t handle, uint32_t wait_ms, camera_format *active, uint8_t *detail, uint64_t detail_room, uint64_t *detail_len) {
    camera *c = (camera *)(uintptr_t)handle;
    *detail_len = 0;
    if (!c) return STATUS_FAILED;
    if (WaitForSingleObject(c->started, wait_ms) != WAIT_OBJECT_0) return STATUS_WAITING;
    *active = c->active;
    give_text(c->start_detail, detail, detail_room, detail_len);
    return c->start_status;
}

// 1 with a frame, 0 when none came in time, -1 when the stream is over, 2 when `room` is too
// small: then `len` says how much it takes and the frame stays.
int32_t rt_media_camera_read(uint64_t handle, uint32_t wait_ms, uint8_t *out, uint64_t room, camera_format *format, uint64_t *len) {
    camera *c = (camera *)(uintptr_t)handle;
    *len = 0;
    if (!c) return -1;
    frame_slot *s = &c->slot;
    int32_t result = 0;
    EnterCriticalSection(&s->lock);
    if (!s->have && !s->ended && !s->stopped && wait_ms) SleepConditionVariableCS(&s->ready, &s->lock, wait_ms);
    if (s->have) {
        *format = s->format;
        *len = s->len;
        if (s->len > room) {
            result = 2;
        } else {
            memcpy(out, s->bytes, s->len);
            s->have = 0;
            result = 1;
        }
    } else if (s->ended || s->stopped) {
        result = -1;
    }
    LeaveCriticalSection(&s->lock);
    return result;
}

// Reads that failed since the last call, and what the last one said.
uint64_t rt_media_camera_problems(uint64_t handle, uint8_t *detail, uint64_t detail_room, uint64_t *detail_len) {
    camera *c = (camera *)(uintptr_t)handle;
    *detail_len = 0;
    if (!c) return 0;
    EnterCriticalSection(&c->slot.lock);
    uint64_t failed = c->slot.failed_reads;
    c->slot.failed_reads = 0;
    give_text(c->slot.problem, detail, detail_room, detail_len);
    LeaveCriticalSection(&c->slot.lock);
    return failed;
}

// Never waits for the driver.
void rt_media_camera_close(uint64_t handle) {
    camera *c = (camera *)(uintptr_t)handle;
    if (!c) return;
    InterlockedExchange(&c->stop, 1);
    SetEvent(c->ordered);
    slot_stop(&c->slot);
    camera_unref(c);
}
// Camera threads that still run, for tests.
int32_t rt_media_camera_running(void) { return (int32_t)g_threads; }

// ---- the list ----

typedef struct {
    volatile LONG refs;
    int backend;
    HANDLE done;
    int ok;
    size_t used;
    char text[32768];
} listing;

static void listing_unref(listing *l) {
    if (InterlockedDecrement(&l->refs)) return;
    CloseHandle(l->done);
    free(l);
}

void list_field(char *text, size_t room, size_t *used, const WCHAR *value, char end) {
    int n = value ? WideCharToMultiByte(CP_UTF8, 0, value, -1, text + *used, (int)(room - *used - 2), NULL, NULL) : 0;
    if (n > 0) {
        // The separators can't be part of a name.
        for (int i = 0; i < n - 1; i++) if (text[*used + (size_t)i] == '\t' || text[*used + (size_t)i] == '\n') text[*used + (size_t)i] = ' ';
        *used += (size_t)n - 1;
    }
    text[(*used)++] = end;
}

static int list_media_foundation(listing *l) {
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) return 0;
    IMFActivate **list = NULL;
    UINT32 found = 0;
    int ok = SUCCEEDED(list_sources(&list, &found));
    for (UINT32 i = 0; ok && i < found; i++) {
        WCHAR *link = NULL, *name = NULL;
        UINT32 len = 0;
        ok = SUCCEEDED(IMFActivate_GetAllocatedString(list[i], &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len)) &&
             SUCCEEDED(IMFActivate_GetAllocatedString(list[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len));
        if (ok && l->used + 4096 < sizeof l->text) {
            list_field(l->text, sizeof l->text, &l->used, link, '\t');
            list_field(l->text, sizeof l->text, &l->used, name, '\n');
        }
        CoTaskMemFree(link);
        CoTaskMemFree(name);
    }
    for (UINT32 i = 0; i < found; i++) IMFActivate_Release(list[i]);
    CoTaskMemFree(list);
    MFShutdown();
    return ok;
}

static unsigned __stdcall listing_thread(void *argument) {
    listing *l = argument;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (l->backend == BACKEND_SYNTHETIC) Sleep(1800); // a driver that hangs
    else l->ok = l->backend == BACKEND_DIRECTSHOW ? dshow_list(l->text, sizeof l->text, &l->used) : list_media_foundation(l);
    if (SUCCEEDED(com)) CoUninitialize();
    SetEvent(l->done);
    listing_unref(l);
    return 0;
}

// Lists the cameras without opening one: lines `<link>\t<name>`, or for DirectShow
// `<display name>\t<name>\t<device path>`. The length, or -1 when the list failed or took longer
// than `limit_ms`.
int64_t rt_media_cameras_list(int32_t backend, uint32_t limit_ms, uint8_t *out, uint64_t room) {
    listing *l = calloc(1, sizeof *l);
    if (!l) return -1;
    l->refs = 2;
    l->backend = backend;
    l->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, listing_thread, l, 0, NULL);
    if (!thread) {
        l->refs = 1;
        listing_unref(l);
        return -1;
    }
    CloseHandle(thread);
    int64_t result = -1;
    if (WaitForSingleObject(l->done, limit_ms) == WAIT_OBJECT_0 && l->ok) {
        result = (int64_t)min((uint64_t)l->used, room);
        memcpy(out, l->text, (size_t)result);
    }
    listing_unref(l);
    return result;
}
