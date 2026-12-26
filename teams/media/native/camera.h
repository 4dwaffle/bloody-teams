// What `camera.c` and the camera drivers share.
#pragma once
#include "platform.h"

#define CAMERA_TEXT 3072 // bytes of an id
#define CAMERA_FORMATS 512
#define CAPTURE_FPS 30
#define RETRY_PAUSE_MS 20

#define STATUS_OK 0
#define STATUS_FAILED 1
#define STATUS_BUSY 3

enum { BACKEND_SYSTEM = 0, BACKEND_DIRECTSHOW = 1, BACKEND_SYNTHETIC = 100 };
enum { PIXEL_I420 = 0, PIXEL_NV12 = 1, PIXEL_YUY2 = 2, PIXEL_RGB32 = 3, PIXEL_ARGB32 = 4, PIXEL_RGB24 = 5, PIXEL_MJPEG = 6 };

typedef struct {
    int32_t pixel, width, height;
    int32_t stride_pixels, buffer_height; // the whole buffer, which can be larger than the picture
    int32_t frame_rate;
    int32_t bottom_up;
    int32_t group; // the output pin of a DirectShow camera, best first
} camera_format;

typedef struct {
    pf_lock lock;
    pf_cond ready;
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

typedef struct {
    int32_t index;    // a listed format, or for DirectShow -1 - group to let the filters agree
    int32_t any_rate; // also take it below 30 fps
} attempt;

typedef struct {
    int32_t refs;
    int32_t stop;
    int backend;
    char id[CAMERA_TEXT], path[CAMERA_TEXT];
    pf_event listed, ordered, started;
    int list_status, start_status;
    char list_detail[512], start_detail[512];
    camera_format formats[CAMERA_FORMATS];
    int format_count;
    attempt order[CAMERA_FORMATS + 16];
    int order_count;
    camera_format active;
    frame_slot slot;
} camera;

// False when the camera was closed first.
int camera_wait_for_order(camera *c);
// Appends a field of the list and `end`.
void list_field(char *text, size_t room, size_t *used, const char *value, char end);
int32_t rt_media_rounded_rate(uint64_t ratio);
int32_t rt_media_dshow_rate(int64_t avg_time_per_frame);
uint64_t rt_media_dshow_target_rect(int32_t left, int32_t top, int32_t right, int32_t bottom, uint32_t stride_pixels, uint32_t buffer_height);

// ---- what each system brings ----

// The whole life of the camera `c->id`: fills the formats and sets `listed`, waits for the order, sets `started`, and
// pushes frames until `c->stop`. Everything is closed when it returns.
void camera_run(camera *c);
// Lists without opening a camera. False on failure.
int camera_list(int backend, char *text, size_t room, size_t *used);
// Around everything a thread does with the drivers.
void camera_thread_begins(void);
void camera_thread_ends(void);
