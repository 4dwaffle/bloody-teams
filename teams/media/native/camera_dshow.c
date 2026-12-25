// The DirectShow half of `camera_mf.c`: lists video sources without binding them, and runs a graph
// from one of them into the sink of `camera_sink.c`.
#include "camera_sink.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PINS 16

static void say(char *out, size_t room, const char *what, HRESULT code) { snprintf(out, room, "%s: 0x%08lX", what, (unsigned long)code); }

// ---- finding cameras ----

static int read_bag(IPropertyBag *bag, LPCWSTR name, WCHAR *out) {
    VARIANT v;
    VariantInit(&v);
    out[0] = 0;
    if (SUCCEEDED(IPropertyBag_Read(bag, name, &v, NULL)) && v.vt == VT_BSTR && v.bstrVal) lstrcpynW(out, v.bstrVal, CAMERA_ID);
    VariantClear(&v);
    for (const WCHAR *p = out; *p; p++) if (*p != L' ' && *p != L'\t') return 1;
    return 0;
}
static int display_name(IMoniker *moniker, WCHAR *out) {
    IBindCtx *context = NULL;
    LPOLESTR text = NULL;
    out[0] = 0;
    if (SUCCEEDED(CreateBindCtx(0, &context)) && SUCCEEDED(IMoniker_GetDisplayName(moniker, context, NULL, &text)) && text) lstrcpynW(out, text, CAMERA_ID);
    CoTaskMemFree(text);
    if (context) IBindCtx_Release(context);
    return out[0] != 0;
}

typedef struct {
    WCHAR display[CAMERA_ID], friendly[CAMERA_ID], path[CAMERA_ID];
} source_name;

static HRESULT open_list(IEnumMoniker **out) {
    ICreateDevEnum *devices = NULL;
    *out = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER, &IID_ICreateDevEnum, (void **)&devices);
    if (SUCCEEDED(hr)) hr = ICreateDevEnum_CreateClassEnumerator(devices, &CLSID_VideoInputDeviceCategory, out, 0);
    if (devices) ICreateDevEnum_Release(devices);
    return hr; // S_FALSE without a camera
}
// Nothing is bound. A camera without a name of its own is left out, rather than known by the
// name it shows: a saved key has to stay with one source.
static int name_source(IMoniker *moniker, source_name *out) {
    IPropertyBag *bag = NULL;
    if (FAILED(IMoniker_BindToStorage(moniker, NULL, NULL, &IID_IPropertyBag, (void **)&bag))) return 0;
    int named = read_bag(bag, L"FriendlyName", out->friendly);
    if (!read_bag(bag, L"DevicePath", out->path)) out->path[0] = 0;
    if (!display_name(moniker, out->display)) {
        if (out->path[0]) lstrcpyW(out->display, out->path);
        else named = named && read_bag(bag, L"CLSID", out->display);
    }
    IPropertyBag_Release(bag);
    return named;
}

int dshow_list(char *text, size_t room, size_t *used) {
    IEnumMoniker *all = NULL;
    HRESULT hr = open_list(&all);
    if (FAILED(hr)) return 0;
    IMoniker *moniker = NULL;
    source_name *name = malloc(sizeof *name);
    while (all && name && (hr = IEnumMoniker_Next(all, 1, &moniker, NULL)) == S_OK) {
        if (name_source(moniker, name) && *used + 9 * CAMERA_ID < room) {
            list_wide(text, room, used, name->display, '\t');
            list_wide(text, room, used, name->friendly, '\t');
            list_wide(text, room, used, name->path, '\n');
        }
        IMoniker_Release(moniker);
    }
    free(name);
    if (all) IEnumMoniker_Release(all);
    return SUCCEEDED(hr);
}

// Two cameras under one name can't be told apart, so neither is opened.
static IMoniker *find_source(const WCHAR *display, const WCHAR *path, char *detail, size_t room) {
    snprintf(detail, room, "DirectShow camera is no longer available");
    source_name *name = malloc(sizeof *name);
    IMoniker *found = NULL;
    for (int by_path = 0; name && by_path < 2 && !found; by_path++) {
        const WCHAR *wanted = by_path ? path : display;
        IEnumMoniker *all = NULL;
        IMoniker *moniker = NULL;
        int matches = 0;
        if (!wanted[0]) continue;
        if (FAILED(open_list(&all))) break;
        while (all && IEnumMoniker_Next(all, 1, &moniker, NULL) == S_OK) {
            int same = name_source(moniker, name) && !lstrcmpiW(by_path ? name->path : name->display, wanted);
            if (same && ++matches == 1) found = moniker;
            else IMoniker_Release(moniker);
        }
        if (all) IEnumMoniker_Release(all);
        if (matches > 1) {
            IMoniker_Release(found);
            found = NULL;
            snprintf(detail, room, "DirectShow camera identity is ambiguous");
            break;
        }
    }
    free(name);
    return found;
}

// ---- an open camera ----

typedef struct {
    IPin *pin;
    int priority;
    int advertises_video;
    int count;
    AM_MEDIA_TYPE **types;
    camera_format *formats;
} output;

struct dshow_camera {
    IBaseFilter *source;
    output pins[MAX_PINS];
    int pin_count;
    // For each listed format its pin and its place there.
    int pin_of[CAMERA_FORMATS], place_of[CAMERA_FORMATS];
    IGraphBuilder *graph;
    IMediaControl *control;
    IPin *connected;
    sink *sink;
};

static void add_type(output *o, AM_MEDIA_TYPE *type) {
    camera_format format;
    if (!type) return;
    if (IsEqualGUID(&type->majortype, &MEDIATYPE_Video)) o->advertises_video = 1;
    if (o->count >= CAMERA_FORMATS || !parse_type(type, &format)) {
        free_type(type);
        return;
    }
    if (o->count % 32 == 0) {
        AM_MEDIA_TYPE **types = realloc(o->types, (size_t)(o->count + 32) * sizeof *types);
        if (types) o->types = types;
        camera_format *formats = realloc(o->formats, (size_t)(o->count + 32) * sizeof *formats);
        if (formats) o->formats = formats;
        if (!types || !formats) {
            free_type(type);
            return;
        }
    }
    o->types[o->count] = type;
    o->formats[o->count++] = format;
}

static void collect_types(output *o) {
    IAMStreamConfig *config = NULL;
    if (SUCCEEDED(IPin_QueryInterface(o->pin, &IID_IAMStreamConfig, (void **)&config))) {
        int count = 0, size = 0;
        if (SUCCEEDED(IAMStreamConfig_GetNumberOfCapabilities(config, &count, &size)) && size >= 0) {
            BYTE *caps = calloc(1, (size_t)size + 1);
            for (int i = 0; caps && i < count; i++) {
                AM_MEDIA_TYPE *type = NULL;
                if (SUCCEEDED(IAMStreamConfig_GetStreamCaps(config, i, &type, caps))) add_type(o, type);
            }
            free(caps);
        }
        IAMStreamConfig_Release(config);
    }
    if (o->count) return;
    // NVIDIA Broadcast has no IAMStreamConfig and only enumerates its types.
    IEnumMediaTypes *all = NULL;
    AM_MEDIA_TYPE *type = NULL;
    if (FAILED(IPin_EnumMediaTypes(o->pin, &all))) return;
    while (IEnumMediaTypes_Next(all, 1, &type, NULL) == S_OK) add_type(o, type);
    IEnumMediaTypes_Release(all);
}

// Capture before preview before a pin without a category; still pictures don't count.
static int category_rank(IPin *pin) {
    IKsPropertySet *set = NULL;
    GUID category;
    DWORD returned = 0;
    if (FAILED(IPin_QueryInterface(pin, &IID_IKsPropertySet, (void **)&set))) return 2;
    HRESULT hr = IKsPropertySet_Get(set, &AMPROPSETID_Pin, AMPROPERTY_PIN_CATEGORY, NULL, 0, &category, sizeof category, &returned);
    IKsPropertySet_Release(set);
    if (FAILED(hr) || returned != sizeof category) return 2;
    if (IsEqualGUID(&category, &PIN_CATEGORY_STILL)) return 0;
    return IsEqualGUID(&category, &PIN_CATEGORY_CAPTURE) ? 4 : IsEqualGUID(&category, &PIN_CATEGORY_PREVIEW) ? 3 : 1;
}

static void close_output(output *o) {
    for (int i = 0; i < o->count; i++) free_type(o->types[i]);
    free(o->types);
    free(o->formats);
    if (o->pin) IPin_Release(o->pin);
    memset(o, 0, sizeof *o);
}

int dshow_open(const WCHAR *display, const WCHAR *path, camera_format *formats, int *count, dshow_camera **out, char *detail, size_t room) {
    IMoniker *moniker = find_source(display, path, detail, room);
    if (!moniker) return 0;
    dshow_camera *d = calloc(1, sizeof *d);
    if (!d) {
        IMoniker_Release(moniker);
        return 0;
    }
    *out = d;
    HRESULT hr = IMoniker_BindToObject(moniker, NULL, NULL, &IID_IBaseFilter, (void **)&d->source);
    IMoniker_Release(moniker);
    IEnumPins *all = NULL;
    if (SUCCEEDED(hr)) hr = IBaseFilter_EnumPins(d->source, &all);
    if (FAILED(hr)) {
        say(detail, room, "open DirectShow camera", hr);
        return 0;
    }
    IPin *pin = NULL;
    while (d->pin_count < MAX_PINS && IEnumPins_Next(all, 1, &pin, NULL) == S_OK) {
        PIN_DIRECTION direction;
        int rank = SUCCEEDED(IPin_QueryDirection(pin, &direction)) && direction == PINDIR_OUTPUT ? category_rank(pin) : 0;
        if (!rank) {
            IPin_Release(pin);
            continue;
        }
        output o = {.pin = pin};
        collect_types(&o);
        if (!o.advertises_video) {
            close_output(&o);
            continue;
        }
        o.priority = rank * 2 + (o.count > 0);
        // Best first; equal ones stay in the order of the filter.
        int at = d->pin_count++;
        for (; at > 0 && d->pins[at - 1].priority < o.priority; at--) d->pins[at] = d->pins[at - 1];
        d->pins[at] = o;
    }
    IEnumPins_Release(all);
    if (!d->pin_count) {
        snprintf(detail, room, "DirectShow camera has no video output pin");
        return 0;
    }
    *count = 0;
    for (int p = 0; p < d->pin_count; p++) {
        for (int i = 0; i < d->pins[p].count && *count < CAMERA_FORMATS; i++, (*count)++) {
            formats[*count] = d->pins[p].formats[i];
            formats[*count].group = p;
            d->pin_of[*count] = p;
            d->place_of[*count] = i;
        }
    }
    detail[0] = 0;
    return 1;
}

static void stop_graph(dshow_camera *d) {
    if (d->control) {
        IMediaControl_Stop(d->control);
        IMediaControl_Release(d->control);
    }
    if (d->sink) InterlockedExchange(&d->sink->stopped, 1);
    if (d->graph) {
        if (d->connected) IGraphBuilder_Disconnect(d->graph, d->connected);
        if (d->sink) {
            IGraphBuilder_Disconnect(d->graph, SINK_PIN(d->sink));
            IGraphBuilder_RemoveFilter(d->graph, SINK_FILTER(d->sink));
        }
        IGraphBuilder_RemoveFilter(d->graph, d->source);
        IGraphBuilder_Release(d->graph);
    }
    if (d->sink) {
        IPin_Disconnect(SINK_PIN(d->sink));
        sink_release(d->sink);
    }
    d->control = NULL;
    d->graph = NULL;
    d->connected = NULL;
    d->sink = NULL;
}

int dshow_start(dshow_camera *d, int index, const int *offered, int offered_count, frame_slot *slot, camera_format *active, char *detail, size_t room) {
    int group = index >= 0 ? d->pin_of[index] : -1 - index;
    if (group >= d->pin_count) return 0;
    IPin *pin = d->pins[group].pin;
    AM_MEDIA_TYPE *type = index >= 0 ? d->pins[group].types[d->place_of[index]] : NULL;
    // Frames of an attempt before this one.
    slot_begin_flush(slot);
    slot_end_flush(slot);
    d->sink = new_sink(slot);
    if (!d->sink) return 0;
    d->sink->offered = calloc((size_t)offered_count + 1, sizeof(AM_MEDIA_TYPE));
    for (int i = 0; d->sink->offered && i < offered_count; i++) {
        int one = offered[i];
        if (d->pin_of[one] != group || (type && one != index)) continue;
        if (SUCCEEDED(copy_type(d->pins[group].types[d->place_of[one]], &d->sink->offered[d->sink->offered_count]))) d->sink->offered_count++;
    }
    const char *step = "DirectShow FilterGraph";
    HRESULT hr = CoCreateInstance(&CLSID_FilterGraph, NULL, CLSCTX_INPROC_SERVER, &IID_IGraphBuilder, (void **)&d->graph);
    if (SUCCEEDED(hr)) {
        step = "DirectShow AddFilter(source)";
        hr = IGraphBuilder_AddFilter(d->graph, d->source, L"source");
    }
    if (SUCCEEDED(hr)) {
        step = "DirectShow AddFilter(sink)";
        hr = IGraphBuilder_AddFilter(d->graph, SINK_FILTER(d->sink), L"sink");
    }
    if (SUCCEEDED(hr)) {
        step = "DirectShow connect pins";
        d->connected = pin;
        if (type) {
            IAMStreamConfig *config = NULL;
            if (SUCCEEDED(IPin_QueryInterface(pin, &IID_IAMStreamConfig, (void **)&config))) {
                IAMStreamConfig_SetFormat(config, type);
                IAMStreamConfig_Release(config);
            }
            hr = IGraphBuilder_ConnectDirect(d->graph, pin, SINK_PIN(d->sink), type);
        } else {
            hr = IGraphBuilder_ConnectDirect(d->graph, pin, SINK_PIN(d->sink), NULL);
            if (FAILED(hr)) hr = IGraphBuilder_Connect(d->graph, pin, SINK_PIN(d->sink));
        }
    }
    if (SUCCEEDED(hr)) {
        step = "DirectShow IMediaControl";
        hr = IGraphBuilder_QueryInterface(d->graph, &IID_IMediaControl, (void **)&d->control);
    }
    if (SUCCEEDED(hr)) {
        step = "DirectShow Run";
        hr = IMediaControl_Run(d->control);
    }
    if (FAILED(hr)) {
        say(detail, room, step, hr);
        stop_graph(d);
        return 0;
    }
    EnterCriticalSection(&d->sink->lock);
    *active = d->sink->format;
    LeaveCriticalSection(&d->sink->lock);
    return 1;
}

void dshow_close(dshow_camera *d) {
    stop_graph(d);
    for (int i = 0; i < d->pin_count; i++) close_output(&d->pins[i]);
    if (d->source) IBaseFilter_Release(d->source);
    free(d);
}
