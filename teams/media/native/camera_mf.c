// Cameras through Media Foundation, and the choice between it and DirectShow for the virtual cameras that only exist
// there (NVIDIA Broadcast).
#define COBJMACROS
#define CINTERFACE
#include "camera_win.h"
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
#include <stdio.h>

static void say(char *out, size_t room, const char *what, HRESULT code) { snprintf(out, room, "%s: 0x%08lX", what, (unsigned long)code); }

static int pixel_of(const GUID *subtype) {
    if (IsEqualGUID(subtype, &MFVideoFormat_NV12)) return PIXEL_NV12;
    if (IsEqualGUID(subtype, &MFVideoFormat_YUY2)) return PIXEL_YUY2;
    if (IsEqualGUID(subtype, &MFVideoFormat_MJPG)) return PIXEL_MJPEG;
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB24)) return PIXEL_RGB24;
    return -1;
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
    pf_sleep_ms(RETRY_PAUSE_MS);
    return 1;
}

// ---- a camera ----

static void run_media_foundation(camera *c) {
    mf_camera m = {0};
    WCHAR id[CAMERA_ID];
    pf_widen(c->id, id, CAMERA_ID);
    c->list_status = mf_open(&m, id, c->formats, &c->format_count, c->list_detail, sizeof c->list_detail);
    pf_event_set(&c->listed);
    int running = 0;
    if (c->list_status == STATUS_OK && camera_wait_for_order(c)) {
        snprintf(c->start_detail, sizeof c->start_detail, "the camera has no format for a call");
        for (int i = 0; i < c->order_count && !running && !pf_get(&c->stop); i++) {
            if (c->order[i].index >= 0 && c->order[i].index < c->format_count) running = mf_start(&m, c->order[i].index, c->order[i].any_rate, &c->active, c->start_detail, sizeof c->start_detail);
        }
        c->start_status = running ? STATUS_OK : STATUS_FAILED;
    }
    pf_event_set(&c->started);
    // After the end of the stream the reader must not be used again.
    while (running && !pf_get(&c->stop) && mf_read(&m, &c->active, &c->slot)) {}
    mf_close(&m);
}

static void run_directshow(camera *c) {
    dshow_camera *d = NULL;
    WCHAR id[CAMERA_ID], path[CAMERA_ID];
    pf_widen(c->id, id, CAMERA_ID);
    pf_widen(c->path, path, CAMERA_ID);
    c->list_status = dshow_open(id, path, c->formats, &c->format_count, &d, c->list_detail, sizeof c->list_detail) ? STATUS_OK : STATUS_FAILED;
    pf_event_set(&c->listed);
    int running = 0;
    if (c->list_status == STATUS_OK && camera_wait_for_order(c)) {
        snprintf(c->start_detail, sizeof c->start_detail, "DirectShow camera has no connectable video pin");
        int explicit_modes[CAMERA_FORMATS], modes = 0;
        for (int i = 0; i < c->order_count && !running && !pf_get(&c->stop); i++) {
            int index = c->order[i].index;
            if (index >= c->format_count) continue;
            if (index >= 0 && modes < CAMERA_FORMATS) explicit_modes[modes++] = index;
            running = dshow_start(d, index, explicit_modes, modes, &c->slot, &c->active, c->start_detail, sizeof c->start_detail);
        }
        c->start_status = running ? STATUS_OK : STATUS_FAILED;
    }
    pf_event_set(&c->started);
    while (running && !pf_get(&c->stop)) pf_sleep_ms(10);
    slot_stop(&c->slot);
    if (d) dshow_close(d);
}

void camera_run(camera *c) {
    if (c->backend == BACKEND_DIRECTSHOW) run_directshow(c);
    else run_media_foundation(c);
}

static __declspec(thread) HRESULT t_apartment;
void camera_thread_begins(void) { t_apartment = CoInitializeEx(NULL, COINIT_MULTITHREADED); }
void camera_thread_ends(void) {
    if (SUCCEEDED(t_apartment)) CoUninitialize();
}

// ---- the list ----

void list_wide(char *text, size_t room, size_t *used, const WCHAR *value, char end) {
    char narrow[3 * CAMERA_ID];
    pf_narrow(value, narrow, sizeof narrow);
    list_field(text, room, used, narrow, end);
}

static int list_media_foundation(char *text, size_t room, size_t *used) {
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) return 0;
    IMFActivate **list = NULL;
    UINT32 found = 0;
    int ok = SUCCEEDED(list_sources(&list, &found));
    for (UINT32 i = 0; ok && i < found; i++) {
        WCHAR *link = NULL, *name = NULL;
        UINT32 len = 0;
        ok = SUCCEEDED(IMFActivate_GetAllocatedString(list[i], &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len)) &&
             SUCCEEDED(IMFActivate_GetAllocatedString(list[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len));
        if (ok && *used + 4096 < room) {
            list_wide(text, room, used, link, '\t');
            list_wide(text, room, used, name, '\n');
        }
        CoTaskMemFree(link);
        CoTaskMemFree(name);
    }
    for (UINT32 i = 0; i < found; i++) IMFActivate_Release(list[i]);
    CoTaskMemFree(list);
    MFShutdown();
    return ok;
}

int camera_list(int backend, char *text, size_t room, size_t *used) {
    return backend == BACKEND_DIRECTSHOW ? dshow_list(text, room, used) : list_media_foundation(text, room, used);
}
