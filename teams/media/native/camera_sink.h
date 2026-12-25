// What `camera_dshow.c` needs of the sink filter.
#pragma once
#define COBJMACROS
#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <ks.h>
#include <ksproxy.h>
#include <stdint.h>
#include "camera.h"

typedef struct {
    IBaseFilterVtbl *filter;
    IPinVtbl *pin;
    IMemInputPinVtbl *input;
    volatile LONG refs;
    volatile LONG stopped; // samples are refused, and only then may the pin disconnect
    frame_slot *slot;
    CRITICAL_SECTION lock; // the fields below; never held during a call to another object
    IPin *peer;
    AM_MEDIA_TYPE type;
    camera_format format;
    IMemAllocator *allocator;
    IReferenceClock *clock;
    IFilterGraph *graph; // a filter must not keep its graph
    FILTER_STATE state;
    WCHAR name[128];
    AM_MEDIA_TYPE *offered;
    int offered_count;
} sink;

#define SINK_PIN(s) ((IPin *)&(s)->pin)
#define SINK_FILTER(s) ((IBaseFilter *)&(s)->filter)

sink *new_sink(frame_slot *slot);
ULONG sink_release(sink *s);

void clear_type(AM_MEDIA_TYPE *t);
void free_type(AM_MEDIA_TYPE *t);
HRESULT copy_type(const AM_MEDIA_TYPE *from, AM_MEDIA_TYPE *to);
int parse_type(const AM_MEDIA_TYPE *t, camera_format *out);
