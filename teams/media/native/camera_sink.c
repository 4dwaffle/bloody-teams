// The filter at the end of a DirectShow graph: keeps the newest sample in a slot. The old
// `qedit.dll` could do this, but nothing should depend on it.
//
// The sink is one object with one reference count behind its filter and pin interfaces.
#include "camera_sink.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAPTURE_FPS 30

// ---- media types ----

void clear_type(AM_MEDIA_TYPE *t) {
    CoTaskMemFree(t->pbFormat);
    if (t->pUnk) IUnknown_Release(t->pUnk);
    memset(t, 0, sizeof *t);
}
void free_type(AM_MEDIA_TYPE *t) {
    if (!t) return;
    clear_type(t);
    CoTaskMemFree(t);
}
HRESULT copy_type(const AM_MEDIA_TYPE *from, AM_MEDIA_TYPE *to) {
    *to = *from;
    to->pbFormat = NULL;
    to->cbFormat = 0;
    if (from->cbFormat && from->pbFormat) {
        to->pbFormat = CoTaskMemAlloc(from->cbFormat);
        if (!to->pbFormat) {
            memset(to, 0, sizeof *to);
            return E_OUTOFMEMORY;
        }
        memcpy(to->pbFormat, from->pbFormat, from->cbFormat);
        to->cbFormat = from->cbFormat;
    }
    if (to->pUnk) IUnknown_AddRef(to->pUnk);
    return S_OK;
}

// The SDK only names the `IYUV` spelling.
static const GUID SUBTYPE_I420 = {0x30323449, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

static int pixel_of(const GUID *g) {
    if (IsEqualGUID(g, &SUBTYPE_I420) || IsEqualGUID(g, &MEDIASUBTYPE_IYUV)) return PIXEL_I420;
    if (IsEqualGUID(g, &MEDIASUBTYPE_NV12)) return PIXEL_NV12;
    if (IsEqualGUID(g, &MEDIASUBTYPE_YUY2)) return PIXEL_YUY2;
    if (IsEqualGUID(g, &MEDIASUBTYPE_RGB32)) return PIXEL_RGB32;
    if (IsEqualGUID(g, &MEDIASUBTYPE_ARGB32)) return PIXEL_ARGB32;
    if (IsEqualGUID(g, &MEDIASUBTYPE_RGB24)) return PIXEL_RGB24;
    if (IsEqualGUID(g, &MEDIASUBTYPE_MJPG)) return PIXEL_MJPEG;
    return -1;
}

// The visible part of a buffer: an empty target is all of it, one from the origin crops it, and
// any other is refused. 0 when refused, else width << 32 | height.
uint64_t rt_media_dshow_target_rect(int32_t left, int32_t top, int32_t right, int32_t bottom, uint32_t stride_pixels, uint32_t buffer_height) {
    if (!left && !top && !right && !bottom) return (uint64_t)stride_pixels << 32 | buffer_height;
    if (left || top || right <= 0 || bottom <= 0 || (uint32_t)right > stride_pixels || (uint32_t)bottom > buffer_height) return 0;
    return (uint64_t)right << 32 | (uint32_t)bottom;
}
// From 100-nanosecond units per frame, rounded. A source without a rate counts as 30 fps.
int32_t rt_media_dshow_rate(int64_t avg_time_per_frame) {
    if (avg_time_per_frame <= 0) return CAPTURE_FPS;
    int64_t rate = (10000000 + avg_time_per_frame / 2) / avg_time_per_frame;
    return rate < 1 ? 1 : (int32_t)rate;
}

static uint32_t magnitude(LONG v) { return v < 0 ? 0u - (uint32_t)v : (uint32_t)v; }

int parse_type(const AM_MEDIA_TYPE *t, camera_format *out) {
    if (!IsEqualGUID(&t->majortype, &MEDIATYPE_Video) || !t->pbFormat) return 0;
    int pixel = pixel_of(&t->subtype);
    if (pixel < 0) return 0;
    REFERENCE_TIME rate;
    RECT target;
    BITMAPINFOHEADER bitmap;
    if (IsEqualGUID(&t->formattype, &FORMAT_VideoInfo) && t->cbFormat >= sizeof(VIDEOINFOHEADER)) {
        VIDEOINFOHEADER h;
        memcpy(&h, t->pbFormat, sizeof h);
        rate = h.AvgTimePerFrame, target = h.rcTarget, bitmap = h.bmiHeader;
    } else if (IsEqualGUID(&t->formattype, &FORMAT_VideoInfo2) && t->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        VIDEOINFOHEADER2 h;
        memcpy(&h, t->pbFormat, sizeof h);
        rate = h.AvgTimePerFrame, target = h.rcTarget, bitmap = h.bmiHeader;
    } else {
        return 0;
    }
    uint32_t stride = magnitude(bitmap.biWidth), rows = magnitude(bitmap.biHeight);
    if (stride > 16384 || rows > 16384) return 0;
    uint64_t visible = rt_media_dshow_target_rect(target.left, target.top, target.right, target.bottom, stride, rows);
    uint32_t width = (uint32_t)(visible >> 32), height = (uint32_t)visible;
    if (width < 2 || height < 2 || width % 2 || height % 2) return 0;
    if ((pixel == PIXEL_I420 || pixel == PIXEL_NV12) && (stride % 2 || rows % 2)) return 0;
    int rgb = pixel == PIXEL_RGB32 || pixel == PIXEL_ARGB32 || pixel == PIXEL_RGB24;
    *out = (camera_format){pixel, (int32_t)width, (int32_t)height, (int32_t)stride, (int32_t)rows, rt_media_dshow_rate(rate), rgb && bitmap.biHeight > 0, 0};
    return 1;
}

// ---- the lists a pin and a filter hand out ----

#define OF_FILTER(p) ((sink *)(p))
#define OF_PIN(p) ((sink *)((char *)(p) - offsetof(sink, pin)))
#define OF_INPUT(p) ((sink *)((char *)(p) - offsetof(sink, input)))

ULONG sink_release(sink *s) {
    LONG left = InterlockedDecrement(&s->refs);
    if (left) return (ULONG)left;
    if (s->peer) IPin_Release(s->peer);
    if (s->allocator) IMemAllocator_Release(s->allocator);
    if (s->clock) IReferenceClock_Release(s->clock);
    clear_type(&s->type);
    for (int i = 0; i < s->offered_count; i++) clear_type(&s->offered[i]);
    free(s->offered);
    DeleteCriticalSection(&s->lock);
    free(s);
    return 0;
}

typedef struct {
    union {
        IEnumPinsVtbl *pins;
        IEnumMediaTypesVtbl *types;
    };
    volatile LONG refs;
    sink *owner;
    ULONG at;
} walker;
static IEnumPinsVtbl g_pins;
static IEnumMediaTypesVtbl g_types;

static walker *new_walker(sink *s, int types, ULONG at) {
    walker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    if (types) w->types = &g_types; else w->pins = &g_pins;
    w->refs = 1;
    w->owner = s;
    w->at = at;
    InterlockedIncrement(&s->refs);
    return w;
}
static ULONG walker_release(walker *w) {
    LONG left = InterlockedDecrement(&w->refs);
    if (!left) {
        sink_release(w->owner);
        free(w);
    }
    return (ULONG)left;
}
static HRESULT walker_query(walker *w, REFIID iid, REFIID own, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, own)) return E_NOINTERFACE;
    *out = w;
    InterlockedIncrement(&w->refs);
    return S_OK;
}
static HRESULT walker_skip(walker *w, ULONG count, ULONG end) {
    int fits = w->at + (uint64_t)count <= end;
    w->at = fits ? w->at + count : end;
    return fits ? S_OK : S_FALSE;
}

static HRESULT STDMETHODCALLTYPE pins_query(IEnumPins *me, REFIID iid, void **out) { return walker_query((walker *)me, iid, &IID_IEnumPins, out); }
static ULONG STDMETHODCALLTYPE pins_add(IEnumPins *me) { return (ULONG)InterlockedIncrement(&((walker *)me)->refs); }
static ULONG STDMETHODCALLTYPE pins_release(IEnumPins *me) { return walker_release((walker *)me); }
static HRESULT STDMETHODCALLTYPE pins_next(IEnumPins *me, ULONG count, IPin **out, ULONG *fetched) {
    walker *w = (walker *)me;
    if (!out) return E_POINTER;
    ULONG n = 0;
    if (w->at == 0 && count) {
        w->at = 1;
        InterlockedIncrement(&w->owner->refs);
        out[0] = SINK_PIN(w->owner);
        n = 1;
    }
    if (fetched) *fetched = n;
    return n == count ? S_OK : S_FALSE;
}
static HRESULT STDMETHODCALLTYPE pins_skip(IEnumPins *me, ULONG count) { return walker_skip((walker *)me, count, 1); }
static HRESULT STDMETHODCALLTYPE pins_reset(IEnumPins *me) {
    ((walker *)me)->at = 0;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE pins_clone(IEnumPins *me, IEnumPins **out) {
    if (!out) return E_POINTER;
    *out = (IEnumPins *)new_walker(((walker *)me)->owner, 0, ((walker *)me)->at);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static IEnumPinsVtbl g_pins = {pins_query, pins_add, pins_release, pins_next, pins_skip, pins_reset, pins_clone};

static HRESULT STDMETHODCALLTYPE types_query(IEnumMediaTypes *me, REFIID iid, void **out) { return walker_query((walker *)me, iid, &IID_IEnumMediaTypes, out); }
static ULONG STDMETHODCALLTYPE types_add(IEnumMediaTypes *me) { return (ULONG)InterlockedIncrement(&((walker *)me)->refs); }
static ULONG STDMETHODCALLTYPE types_release(IEnumMediaTypes *me) { return walker_release((walker *)me); }
static HRESULT STDMETHODCALLTYPE types_next(IEnumMediaTypes *me, ULONG count, AM_MEDIA_TYPE **out, ULONG *fetched) {
    walker *w = (walker *)me;
    if (!out) return E_POINTER;
    ULONG n = 0;
    for (; n < count && w->at < (ULONG)w->owner->offered_count; n++, w->at++) {
        out[n] = CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
        HRESULT hr = out[n] ? copy_type(&w->owner->offered[w->at], out[n]) : E_OUTOFMEMORY;
        if (FAILED(hr)) {
            CoTaskMemFree(out[n]);
            while (n--) free_type(out[n]);
            if (fetched) *fetched = 0;
            return hr;
        }
    }
    if (fetched) *fetched = n;
    return n == count ? S_OK : S_FALSE;
}
static HRESULT STDMETHODCALLTYPE types_skip(IEnumMediaTypes *me, ULONG count) { return walker_skip((walker *)me, count, (ULONG)((walker *)me)->owner->offered_count); }
static HRESULT STDMETHODCALLTYPE types_reset(IEnumMediaTypes *me) {
    ((walker *)me)->at = 0;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE types_clone(IEnumMediaTypes *me, IEnumMediaTypes **out) {
    if (!out) return E_POINTER;
    *out = (IEnumMediaTypes *)new_walker(((walker *)me)->owner, 1, ((walker *)me)->at);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static IEnumMediaTypesVtbl g_types = {types_query, types_add, types_release, types_next, types_skip, types_reset, types_clone};

// ---- the filter ----

static HRESULT STDMETHODCALLTYPE f_query(IBaseFilter *me, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IPersist) && !IsEqualIID(iid, &IID_IMediaFilter) && !IsEqualIID(iid, &IID_IBaseFilter)) return E_NOINTERFACE;
    *out = me;
    InterlockedIncrement(&OF_FILTER(me)->refs);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE f_add(IBaseFilter *me) { return (ULONG)InterlockedIncrement(&OF_FILTER(me)->refs); }
static ULONG STDMETHODCALLTYPE f_release(IBaseFilter *me) { return sink_release(OF_FILTER(me)); }
static HRESULT STDMETHODCALLTYPE f_class(IBaseFilter *me, CLSID *out) {
    (void)me;
    if (!out) return E_POINTER;
    memset(out, 0, sizeof *out);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_stop(IBaseFilter *me) {
    sink *s = OF_FILTER(me);
    InterlockedExchange(&s->stopped, 1);
    EnterCriticalSection(&s->lock);
    s->state = State_Stopped;
    IMemAllocator *allocator = s->allocator;
    if (allocator) IMemAllocator_AddRef(allocator);
    LeaveCriticalSection(&s->lock);
    // Frees a source thread that waits for a buffer, before that filter is stopped itself.
    if (allocator) {
        IMemAllocator_Decommit(allocator);
        IMemAllocator_Release(allocator);
    }
    return S_OK;
}
static HRESULT enter_state(sink *s, FILTER_STATE state) {
    InterlockedExchange(&s->stopped, 0);
    EnterCriticalSection(&s->lock);
    s->state = state;
    LeaveCriticalSection(&s->lock);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_pause(IBaseFilter *me) { return enter_state(OF_FILTER(me), State_Paused); }
static HRESULT STDMETHODCALLTYPE f_run(IBaseFilter *me, REFERENCE_TIME start) {
    (void)start;
    return enter_state(OF_FILTER(me), State_Running);
}
static HRESULT STDMETHODCALLTYPE f_state(IBaseFilter *me, DWORD wait_ms, FILTER_STATE *out) {
    (void)wait_ms;
    if (!out) return E_POINTER;
    *out = OF_FILTER(me)->state;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_set_clock(IBaseFilter *me, IReferenceClock *clock) {
    sink *s = OF_FILTER(me);
    if (clock) IReferenceClock_AddRef(clock);
    EnterCriticalSection(&s->lock);
    IReferenceClock *old = s->clock;
    s->clock = clock;
    LeaveCriticalSection(&s->lock);
    if (old) IReferenceClock_Release(old);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_clock(IBaseFilter *me, IReferenceClock **out) {
    sink *s = OF_FILTER(me);
    if (!out) return E_POINTER;
    EnterCriticalSection(&s->lock);
    *out = s->clock;
    if (s->clock) IReferenceClock_AddRef(s->clock);
    LeaveCriticalSection(&s->lock);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_pins(IBaseFilter *me, IEnumPins **out) {
    if (!out) return E_POINTER;
    *out = (IEnumPins *)new_walker(OF_FILTER(me), 0, 0);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE f_find(IBaseFilter *me, LPCWSTR id, IPin **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!id) return E_INVALIDARG;
    if (lstrcmpiW(id, L"In")) return VFW_E_NOT_FOUND;
    InterlockedIncrement(&OF_FILTER(me)->refs);
    *out = SINK_PIN(OF_FILTER(me));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_info(IBaseFilter *me, FILTER_INFO *out) {
    sink *s = OF_FILTER(me);
    if (!out) return E_POINTER;
    EnterCriticalSection(&s->lock);
    memcpy(out->achName, s->name, sizeof out->achName);
    out->pGraph = s->graph;
    if (s->graph) IFilterGraph_AddRef(s->graph);
    LeaveCriticalSection(&s->lock);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_join(IBaseFilter *me, IFilterGraph *graph, LPCWSTR name) {
    sink *s = OF_FILTER(me);
    EnterCriticalSection(&s->lock);
    s->graph = graph;
    lstrcpynW(s->name, name ? name : L"", 128);
    LeaveCriticalSection(&s->lock);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_vendor(IBaseFilter *me, LPWSTR *out) {
    (void)me;
    (void)out;
    return E_NOTIMPL;
}
static IBaseFilterVtbl g_filter = {f_query, f_add, f_release, f_class, f_stop, f_pause, f_run, f_state, f_set_clock, f_clock, f_pins, f_find, f_info, f_join, f_vendor};

// ---- its pin ----

static HRESULT pin_query(sink *s, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IPin)) *out = &s->pin;
    else if (IsEqualIID(iid, &IID_IMemInputPin)) *out = &s->input;
    else return E_NOINTERFACE;
    InterlockedIncrement(&s->refs);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_query(IPin *me, REFIID iid, void **out) { return pin_query(OF_PIN(me), iid, out); }
static ULONG STDMETHODCALLTYPE p_add(IPin *me) { return (ULONG)InterlockedIncrement(&OF_PIN(me)->refs); }
static ULONG STDMETHODCALLTYPE p_release(IPin *me) { return sink_release(OF_PIN(me)); }
static HRESULT STDMETHODCALLTYPE p_connect(IPin *me, IPin *peer, const AM_MEDIA_TYPE *type) {
    (void)me;
    (void)peer;
    (void)type;
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE p_receive(IPin *me, IPin *peer, const AM_MEDIA_TYPE *type) {
    sink *s = OF_PIN(me);
    if (!peer || !type) return E_POINTER;
    camera_format format;
    if (!parse_type(type, &format)) return VFW_E_TYPE_NOT_ACCEPTED;
    AM_MEDIA_TYPE copy;
    HRESULT hr = copy_type(type, &copy);
    if (FAILED(hr)) return hr;
    EnterCriticalSection(&s->lock);
    int taken = s->peer != NULL;
    if (!taken) {
        IPin_AddRef(peer);
        s->peer = peer;
        AM_MEDIA_TYPE old = s->type;
        s->type = copy;
        s->format = format;
        copy = old;
    }
    LeaveCriticalSection(&s->lock);
    clear_type(&copy);
    return taken ? VFW_E_ALREADY_CONNECTED : S_OK;
}
static HRESULT STDMETHODCALLTYPE p_disconnect(IPin *me) {
    sink *s = OF_PIN(me);
    if (!s->stopped) return VFW_E_NOT_STOPPED;
    EnterCriticalSection(&s->lock);
    IPin *peer = s->peer;
    IMemAllocator *allocator = s->allocator;
    AM_MEDIA_TYPE type = s->type;
    s->peer = NULL;
    s->allocator = NULL;
    memset(&s->type, 0, sizeof s->type);
    LeaveCriticalSection(&s->lock);
    clear_type(&type);
    if (allocator) IMemAllocator_Release(allocator);
    if (peer) IPin_Release(peer);
    return peer ? S_OK : S_FALSE;
}
static HRESULT STDMETHODCALLTYPE p_connected(IPin *me, IPin **out) {
    sink *s = OF_PIN(me);
    if (!out) return E_POINTER;
    EnterCriticalSection(&s->lock);
    *out = s->peer;
    if (s->peer) IPin_AddRef(s->peer);
    LeaveCriticalSection(&s->lock);
    return *out ? S_OK : VFW_E_NOT_CONNECTED;
}
static HRESULT STDMETHODCALLTYPE p_type(IPin *me, AM_MEDIA_TYPE *out) {
    sink *s = OF_PIN(me);
    if (!out) return E_POINTER;
    EnterCriticalSection(&s->lock);
    HRESULT hr = s->peer ? copy_type(&s->type, out) : VFW_E_NOT_CONNECTED;
    LeaveCriticalSection(&s->lock);
    if (FAILED(hr)) memset(out, 0, sizeof *out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE p_info(IPin *me, PIN_INFO *out) {
    sink *s = OF_PIN(me);
    if (!out) return E_POINTER;
    memset(out, 0, sizeof *out);
    InterlockedIncrement(&s->refs);
    out->pFilter = SINK_FILTER(s);
    out->dir = PINDIR_INPUT;
    lstrcpyW(out->achName, L"In");
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_direction(IPin *me, PIN_DIRECTION *out) {
    (void)me;
    if (!out) return E_POINTER;
    *out = PINDIR_INPUT;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_id(IPin *me, LPWSTR *out) {
    (void)me;
    if (!out) return E_POINTER;
    *out = CoTaskMemAlloc(3 * sizeof(WCHAR));
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, L"In", 3 * sizeof(WCHAR));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_accept(IPin *me, const AM_MEDIA_TYPE *type) {
    (void)me;
    camera_format format;
    return !type ? E_POINTER : parse_type(type, &format) ? S_OK : S_FALSE;
}
static HRESULT STDMETHODCALLTYPE p_types(IPin *me, IEnumMediaTypes **out) {
    if (!out) return E_POINTER;
    *out = (IEnumMediaTypes *)new_walker(OF_PIN(me), 1, 0);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE p_internal(IPin *me, IPin **pins, ULONG *count) {
    (void)me;
    (void)pins;
    (void)count;
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE p_end(IPin *me) {
    slot_end(OF_PIN(me)->slot);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_begin_flush(IPin *me) {
    slot_begin_flush(OF_PIN(me)->slot);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_end_flush(IPin *me) {
    slot_end_flush(OF_PIN(me)->slot);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE p_segment(IPin *me, REFERENCE_TIME start, REFERENCE_TIME stop, double rate) {
    (void)me;
    (void)start;
    (void)stop;
    (void)rate;
    return S_OK;
}
static IPinVtbl g_pin = {p_query, p_add, p_release, p_connect, p_receive, p_disconnect, p_connected, p_type, p_info, p_direction, p_id, p_accept, p_types, p_internal, p_end, p_begin_flush, p_end_flush, p_segment};

static HRESULT STDMETHODCALLTYPE i_query(IMemInputPin *me, REFIID iid, void **out) { return pin_query(OF_INPUT(me), iid, out); }
static ULONG STDMETHODCALLTYPE i_add(IMemInputPin *me) { return (ULONG)InterlockedIncrement(&OF_INPUT(me)->refs); }
static ULONG STDMETHODCALLTYPE i_release(IMemInputPin *me) { return sink_release(OF_INPUT(me)); }
static HRESULT STDMETHODCALLTYPE i_notify(IMemInputPin *me, IMemAllocator *allocator, BOOL read_only) {
    (void)read_only;
    sink *s = OF_INPUT(me);
    if (allocator) IMemAllocator_AddRef(allocator);
    EnterCriticalSection(&s->lock);
    IMemAllocator *old = s->allocator;
    s->allocator = allocator;
    LeaveCriticalSection(&s->lock);
    if (old) IMemAllocator_Release(old);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE i_allocator(IMemInputPin *me, IMemAllocator **out) {
    sink *s = OF_INPUT(me);
    if (!out) return E_POINTER;
    EnterCriticalSection(&s->lock);
    *out = s->allocator;
    if (*out) IMemAllocator_AddRef(*out);
    LeaveCriticalSection(&s->lock);
    if (*out) return S_OK;
    if (FAILED(CoCreateInstance(&CLSID_MemoryAllocator, NULL, CLSCTX_INPROC_SERVER, &IID_IMemAllocator, (void **)out))) return VFW_E_NO_ALLOCATOR;
    return i_notify(me, *out, FALSE);
}
static HRESULT STDMETHODCALLTYPE i_requirements(IMemInputPin *me, ALLOCATOR_PROPERTIES *out) {
    (void)me;
    (void)out;
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE i_receive(IMemInputPin *me, IMediaSample *sample) {
    sink *s = OF_INPUT(me);
    if (!sample) return E_POINTER;
    if (s->stopped) return S_FALSE;
    int64_t generation = slot_admit(s->slot);
    if (generation < 0) return S_FALSE;
    AM_MEDIA_TYPE *changed = NULL;
    if (IMediaSample_GetMediaType(sample, &changed) == S_OK && changed) {
        camera_format format;
        if (!parse_type(changed, &format)) {
            free_type(changed);
            return VFW_E_TYPE_NOT_ACCEPTED;
        }
        EnterCriticalSection(&s->lock);
        AM_MEDIA_TYPE old = s->type;
        s->type = *changed;
        s->format = format;
        LeaveCriticalSection(&s->lock);
        *changed = old;
        free_type(changed);
    }
    EnterCriticalSection(&s->lock);
    camera_format format = s->format;
    LeaveCriticalSection(&s->lock);
    LONG len = IMediaSample_GetActualDataLength(sample), room = IMediaSample_GetSize(sample);
    BYTE *data = NULL;
    if (len <= 0 || room <= 0 || len > room) return S_OK;
    HRESULT hr = IMediaSample_GetPointer(sample, &data);
    if (FAILED(hr)) return hr;
    if (data) slot_push(s->slot, &format, data, (size_t)len, generation);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE i_receive_many(IMemInputPin *me, IMediaSample **samples, long count, long *done) {
    if (!done || (!samples && count > 0)) return E_POINTER;
    for (*done = 0; *done < count; (*done)++) {
        HRESULT hr = samples[*done] ? i_receive(me, samples[*done]) : S_OK;
        if (hr != S_OK) return hr;
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE i_can_block(IMemInputPin *me) {
    (void)me;
    return S_FALSE;
}
static IMemInputPinVtbl g_input = {i_query, i_add, i_release, i_allocator, i_notify, i_requirements, i_receive, i_receive_many, i_can_block};

sink *new_sink(frame_slot *slot) {
    sink *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->filter = &g_filter;
    s->pin = &g_pin;
    s->input = &g_input;
    s->refs = 1;
    s->stopped = 1;
    s->slot = slot;
    InitializeCriticalSection(&s->lock);
    return s;
}
