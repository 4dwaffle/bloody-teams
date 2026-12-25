// What `camera.c` and its DirectShow half share.
#pragma once
#include <windows.h>
#include <stdint.h>

#define CAMERA_ID 1024
#define CAMERA_FORMATS 512

enum { PIXEL_I420 = 0, PIXEL_NV12 = 1, PIXEL_YUY2 = 2, PIXEL_RGB32 = 3, PIXEL_ARGB32 = 4, PIXEL_RGB24 = 5, PIXEL_MJPEG = 6 };

typedef struct {
    int32_t pixel, width, height;
    int32_t stride_pixels, buffer_height; // the whole buffer, which can be larger than the picture
    int32_t frame_rate;
    int32_t bottom_up;
    int32_t group; // the output pin of a DirectShow camera, best first
} camera_format;

typedef struct {
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE ready;
    uint8_t *bytes;
    size_t len, room;
    camera_format format;
    int have, ended, stopped, flushing;
    int64_t generation;
    uint64_t failed_reads;
    char problem[128];
} frame_slot;

int64_t slot_admit(frame_slot *s);
void slot_init(frame_slot *s);
void slot_free(frame_slot *s);
void slot_push(frame_slot *s, const camera_format *format, const uint8_t *data, size_t len, int64_t generation);
void slot_end(frame_slot *s);
void slot_begin_flush(frame_slot *s);
void slot_end_flush(frame_slot *s);
void slot_stop(frame_slot *s);
void slot_problem(frame_slot *s, const char *text);

void list_field(char *text, size_t room, size_t *used, const WCHAR *value, char end);

typedef struct dshow_camera dshow_camera;
int dshow_list(char *text, size_t room, size_t *used);
int dshow_open(const WCHAR *display_name, const WCHAR *device_path, camera_format *formats, int *count, dshow_camera **out, char *detail, size_t room);
// `index` is a listed format, or -1 - group to let the filters agree on one of `offered`.
int dshow_start(dshow_camera *d, int index, const int *offered, int offered_count, frame_slot *slot, camera_format *active, char *detail, size_t room);
void dshow_close(dshow_camera *d);
