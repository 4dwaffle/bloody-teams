// A system without sound devices or cameras: every open fails the way a computer without them fails.
#include "camera.h"
#include "sound.h"

#include <stdio.h>

void sound_thread_begins(void) {}
void sound_thread_ends(void) {}
int sound_start(stream *s, sound_device **out) {
    *out = NULL;
    snprintf(s->detail, DETAIL_BYTES, "no sound device");
    return STATUS_FAILED;
}
int sound_pump(stream *s, sound_device *d) {
    (void)s, (void)d;
    return 0;
}
void sound_stop(sound_device *d) { (void)d; }
int sound_hold(const char *id, sound_device **out, char *detail) {
    (void)id;
    *out = NULL;
    snprintf(detail, DETAIL_BYTES, "no microphone");
    return STATUS_FAILED;
}
void sound_let_go(sound_device *d) { (void)d; }
size_t sound_default(int render, char *out, size_t room) {
    (void)render, (void)out, (void)room;
    return 0;
}
sound_watch *sound_watch_start(watcher *events) { return (sound_watch *)events; }
void sound_watch_stop(sound_watch *w) { (void)w; }

void camera_thread_begins(void) {}
void camera_thread_ends(void) {}
void camera_run(camera *c) {
    c->list_status = STATUS_FAILED;
    snprintf(c->list_detail, sizeof c->list_detail, "no camera");
}
int camera_list(int backend, char *text, size_t room, size_t *used) {
    (void)backend, (void)text, (void)room, (void)used;
    return 1;
}
