// What the two camera drivers of Windows share.
#pragma once
#include "camera.h"

#define CAMERA_ID 1024

void list_wide(char *text, size_t room, size_t *used, const WCHAR *value, char end);

typedef struct dshow_camera dshow_camera;
int dshow_list(char *text, size_t room, size_t *used);
int dshow_open(const WCHAR *display_name, const WCHAR *device_path, camera_format *formats, int *count, dshow_camera **out, char *detail, size_t room);
// `index` is a listed format, or -1 - group to let the filters agree on one of `offered`.
int dshow_start(dshow_camera *d, int index, const int *offered, int offered_count, frame_slot *slot, camera_format *active, char *detail, size_t room);
void dshow_close(dshow_camera *d);
