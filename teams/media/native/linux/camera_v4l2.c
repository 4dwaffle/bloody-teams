// The cameras of Linux for `camera.c`, over Video4Linux.
#include "camera.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define BUFFERS 4
#define MAX_NODES 64
#define BY_PATH "/dev/v4l/by-path"
#define CARD_LIMIT 31 // the kernel cuts longer names

void camera_thread_begins(void) {}
void camera_thread_ends(void) {}

static int control(int file, unsigned long request, void *argument) {
    int result;
    do result = ioctl(file, request, argument);
    while (result < 0 && errno == EINTR);
    return result;
}

static const struct {
    uint32_t code;
    int pixel;
} g_formats[] = {{V4L2_PIX_FMT_NV12, PIXEL_NV12}, {V4L2_PIX_FMT_YUYV, PIXEL_YUY2}, {V4L2_PIX_FMT_MJPEG, PIXEL_MJPEG}};
#define KNOWN (int)(sizeof g_formats / sizeof *g_formats)

// ---- the list ----

// Left out are nodes that give no picture a call can use: those for metadata, raw sensors that need a pipeline set up
// first, and the infrared sensors for signing in, which only have greyscale.
static int is_camera(int file) {
    struct v4l2_capability can = {0};
    if (control(file, VIDIOC_QUERYCAP, &can) < 0) return 0;
    const uint32_t caps = can.capabilities & V4L2_CAP_DEVICE_CAPS ? can.device_caps : can.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING) || (caps & 0x20000000 /* V4L2_CAP_IO_MC */)) return 0;
    for (uint32_t i = 0; i < 64; i++) {
        struct v4l2_fmtdesc format = {.index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
        if (control(file, VIDIOC_ENUM_FMT, &format) < 0) break;
        for (int k = 0; k < KNOWN; k++) if (g_formats[k].code == format.pixelformat) return 1;
    }
    return 0;
}

// A name that was cut gives way to the name of the USB interface when that is how it goes on: "Integrated Camera:
// Integrated I" is the "Integrated IR Camera".
static void full_name(int node, char *name, size_t room) {
    char path[96], whole[256] = "";
    snprintf(path, sizeof path, "/sys/class/video4linux/video%d/device/interface", node);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (!fgets(whole, sizeof whole, f)) whole[0] = 0;
    fclose(f);
    whole[strcspn(whole, "\n")] = 0;
    const char *tail = name;
    for (const char *p = name; (p = strstr(p, ": ")); p += 2) tail = p + 2;
    if (strlen(name) + 1 >= CARD_LIMIT && tail[0] && strlen(whole) > strlen(tail) && !strncmp(whole, tail, strlen(tail))) snprintf(name, room, "%s", whole);
}

// The link that names the place a camera is plugged in stays the same when others come and go; the number does not.
static void stable_id(int node, char *out, size_t room) {
    snprintf(out, room, "/dev/video%d", node);
    DIR *links = opendir(BY_PATH);
    if (!links) return;
    char wanted[32], best[256] = "";
    snprintf(wanted, sizeof wanted, "video%d", node);
    for (struct dirent *e; (e = readdir(links));) {
        char path[512], target[256];
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof best) continue;
        snprintf(path, sizeof path, BY_PATH "/%s", e->d_name);
        const ssize_t n = readlink(path, target, sizeof target - 1);
        if (n <= 0) continue;
        target[n] = 0;
        const char *name = strrchr(target, '/');
        // Newer systems give one camera two links; the first by name is the same one every time.
        if (!strcmp(name ? name + 1 : target, wanted) && (!best[0] || strcmp(e->d_name, best) < 0)) memcpy(best, e->d_name, strlen(e->d_name) + 1);
    }
    closedir(links);
    if (best[0]) snprintf(out, room, BY_PATH "/%s", best);
}

int camera_list(int backend, char *text, size_t room, size_t *used) {
    if (backend != BACKEND_SYSTEM) return 1; // there is no second kind of camera
    int nodes[MAX_NODES], count = 0;
    DIR *all = opendir("/dev");
    if (!all) return 0;
    for (struct dirent *e; (e = readdir(all)) && count < MAX_NODES;) {
        int node, end = 0;
        if (sscanf(e->d_name, "video%d%n", &node, &end) != 1 || e->d_name[end]) continue;
        int at = count++;
        for (; at && nodes[at - 1] > node; at--) nodes[at] = nodes[at - 1];
        nodes[at] = node;
    }
    closedir(all);
    for (int i = 0; i < count; i++) {
        char path[64], id[512], name[256];
        struct v4l2_capability about = {0};
        snprintf(path, sizeof path, "/dev/video%d", nodes[i]);
        const int file = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (file < 0) continue;
        const int useful = is_camera(file) && control(file, VIDIOC_QUERYCAP, &about) >= 0;
        close(file);
        if (!useful || *used + 1024 > room) continue;
        snprintf(name, sizeof name, "%.32s", (const char *)about.card);
        full_name(nodes[i], name, sizeof name);
        stable_id(nodes[i], id, sizeof id);
        list_field(text, room, used, id, '\t');
        list_field(text, room, used, name, '\n');
    }
    return 1;
}

// ---- formats ----

static uint32_t code_of(int pixel) {
    for (int k = 0; k < KNOWN; k++) if (g_formats[k].pixel == pixel) return g_formats[k].code;
    return 0;
}
static int rate_of(struct v4l2_fract interval) { return interval.numerator ? rt_media_rounded_rate((uint64_t)interval.denominator << 32 | interval.numerator) : 0; }

static void add_format(camera *c, int pixel, uint32_t width, uint32_t height, int rate) {
    if (rate <= 0 || c->format_count == CAMERA_FORMATS) return;
    c->formats[c->format_count++] = (camera_format){pixel, (int32_t)width, (int32_t)height, (int32_t)width, (int32_t)height, rate, 0, 0};
}
static void add_size(int file, camera *c, int pixel, uint32_t width, uint32_t height) {
    int known = 0;
    for (uint32_t i = 0; i < 32; i++) {
        struct v4l2_frmivalenum interval = {.index = i, .pixel_format = code_of(pixel), .width = width, .height = height};
        if (control(file, VIDIOC_ENUM_FRAMEINTERVALS, &interval) < 0) break;
        known = 1;
        if (interval.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
            add_format(c, pixel, width, height, rate_of(interval.discrete));
            continue;
        }
        const int fastest = rate_of(interval.stepwise.min);
        add_format(c, pixel, width, height, fastest > CAPTURE_FPS ? CAPTURE_FPS : fastest);
        break;
    }
    // Virtual cameras often do not say how fast they are.
    if (!known) add_format(c, pixel, width, height, CAPTURE_FPS);
}
static void list_formats(int file, camera *c) {
    static const uint16_t sizes[][2] = {{1920, 1080}, {1280, 720}, {960, 540}, {640, 480}, {640, 360}, {320, 180}};
    for (int k = 0; k < KNOWN; k++) {
        const int pixel = g_formats[k].pixel;
        for (uint32_t i = 0; i < 128; i++) {
            struct v4l2_frmsizeenum size = {.index = i, .pixel_format = g_formats[k].code};
            if (control(file, VIDIOC_ENUM_FRAMESIZES, &size) < 0) break;
            if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                add_size(file, c, pixel, size.discrete.width, size.discrete.height);
                continue;
            }
            const struct v4l2_frmsize_stepwise s = size.stepwise;
            for (size_t n = 0; n < sizeof sizes / sizeof *sizes; n++) {
                const uint32_t w = sizes[n][0], h = sizes[n][1];
                if (w >= s.min_width && w <= s.max_width && h >= s.min_height && h <= s.max_height && !((w - s.min_width) % (s.step_width ? s.step_width : 1)) && !((h - s.min_height) % (s.step_height ? s.step_height : 1))) add_size(file, c, pixel, w, h);
            }
            break;
        }
    }
    struct v4l2_format now = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (c->format_count || control(file, VIDIOC_G_FMT, &now) < 0) return;
    for (int k = 0; k < KNOWN; k++) if (g_formats[k].code == now.fmt.pix.pixelformat) add_size(file, c, g_formats[k].pixel, now.fmt.pix.width, now.fmt.pix.height);
}

// ---- an open camera ----

typedef struct {
    int file;
    struct {
        void *at;
        size_t len;
    } buffers[BUFFERS];
    int count, streaming;
} v4l2_camera;

static void say(char *out, size_t room, const char *what) { snprintf(out, room, "%s: %s", what, strerror(errno)); }

static void stop(v4l2_camera *v) {
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (v->streaming) control(v->file, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < v->count; i++) if (v->buffers[i].at) munmap(v->buffers[i].at, v->buffers[i].len);
    struct v4l2_requestbuffers none = {.count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (v->count) control(v->file, VIDIOC_REQBUFS, &none);
    v->count = v->streaming = 0;
}

static int start(v4l2_camera *v, camera_format wanted, int any_rate, camera_format *got, char *detail, size_t room) {
    struct v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    format.fmt.pix.width = (uint32_t)wanted.width;
    format.fmt.pix.height = (uint32_t)wanted.height;
    format.fmt.pix.pixelformat = code_of(wanted.pixel);
    format.fmt.pix.field = V4L2_FIELD_ANY;
    if (control(v->file, VIDIOC_S_FMT, &format) < 0) {
        say(detail, room, "camera format");
        return 0;
    }
    // The driver answers with the nearest it can do.
    if (format.fmt.pix.pixelformat != code_of(wanted.pixel) || !format.fmt.pix.width || !format.fmt.pix.height) {
        snprintf(detail, room, "camera format: refused");
        return 0;
    }
    struct v4l2_streamparm speed = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    speed.parm.capture.timeperframe = (struct v4l2_fract){1, (uint32_t)wanted.frame_rate};
    int rate = wanted.frame_rate;
    if (control(v->file, VIDIOC_S_PARM, &speed) >= 0 && rate_of(speed.parm.capture.timeperframe)) rate = rate_of(speed.parm.capture.timeperframe);
    if (!any_rate && rate < CAPTURE_FPS) {
        snprintf(detail, room, "camera opened below 30 fps");
        return 0;
    }
    const struct v4l2_pix_format p = format.fmt.pix;
    const uint32_t stride = wanted.pixel == PIXEL_NV12 ? p.bytesperline : wanted.pixel == PIXEL_YUY2 ? p.bytesperline / 2 : p.width;
    *got = (camera_format){wanted.pixel, (int32_t)p.width, (int32_t)p.height, (int32_t)(stride ? stride : p.width), (int32_t)p.height, rate, 0, 0};

    struct v4l2_requestbuffers request = {.count = BUFFERS, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (control(v->file, VIDIOC_REQBUFS, &request) < 0 || request.count < 2) {
        say(detail, room, "camera buffers");
        return 0;
    }
    v->count = request.count < BUFFERS ? (int)request.count : BUFFERS;
    memset(v->buffers, 0, sizeof v->buffers);
    for (int i = 0; i < v->count; i++) {
        struct v4l2_buffer b = {.index = (uint32_t)i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        void *at = MAP_FAILED;
        if (control(v->file, VIDIOC_QUERYBUF, &b) >= 0) at = mmap(NULL, b.length, PROT_READ, MAP_SHARED, v->file, b.m.offset);
        if (at != MAP_FAILED) {
            v->buffers[i].at = at;
            v->buffers[i].len = b.length;
        }
        if (at == MAP_FAILED || control(v->file, VIDIOC_QBUF, &b) < 0) {
            say(detail, room, "camera buffers");
            stop(v);
            return 0;
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (control(v->file, VIDIOC_STREAMON, &type) < 0) {
        say(detail, room, "camera start");
        stop(v);
        return 0;
    }
    v->streaming = 1;
    return 1;
}

// As on Windows: no flicker under 50 Hz light, and no lower frame rate in the dark. Not every camera has these.
static void tune(int file) {
    struct v4l2_control mains = {V4L2_CID_POWER_LINE_FREQUENCY, V4L2_CID_POWER_LINE_FREQUENCY_50HZ};
    struct v4l2_control slower = {V4L2_CID_EXPOSURE_AUTO_PRIORITY, 0};
    control(file, VIDIOC_S_CTRL, &mains);
    control(file, VIDIOC_S_CTRL, &slower);
}

// One frame into the slot. False when the stream is over.
static int read_frame(v4l2_camera *v, const camera_format *format, frame_slot *slot) {
    struct pollfd ready = {.fd = v->file, .events = POLLIN};
    const int n = poll(&ready, 1, 100);
    if (n == 0 || (n < 0 && errno == EINTR)) return 1;
    struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (n < 0 || control(v->file, VIDIOC_DQBUF, &b) < 0) {
        const int why = errno;
        char text[96];
        snprintf(text, sizeof text, why == ENODEV ? "the camera stream ended (%s)" : "Could not read frame: %s", strerror(why));
        slot_problem(slot, text);
        if (why == ENODEV) return 0;
        pf_sleep_ms(RETRY_PAUSE_MS);
        return 1;
    }
    if ((b.flags & V4L2_BUF_FLAG_ERROR) || !b.bytesused || b.index >= (uint32_t)v->count) slot_problem(slot, "Buffer Size is 0");
    else slot_push(slot, format, v->buffers[b.index].at, b.bytesused < v->buffers[b.index].len ? b.bytesused : v->buffers[b.index].len, slot->generation);
    if (control(v->file, VIDIOC_QBUF, &b) < 0 && errno == ENODEV) {
        slot_problem(slot, "the camera stream ended");
        return 0;
    }
    return 1;
}

void camera_run(camera *c) {
    v4l2_camera v = {.file = -1};
    // Only cameras: an id comes from the settings.
    if (!strncmp(c->id, "/dev/video", 10) || !strncmp(c->id, BY_PATH "/", sizeof BY_PATH)) v.file = open(c->id, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    else errno = ENODEV;
    c->list_status = STATUS_FAILED;
    if (v.file < 0) {
        say(c->list_detail, sizeof c->list_detail, "Could not open device");
        return;
    }
    if (is_camera(v.file)) {
        list_formats(v.file, c);
        c->list_status = STATUS_OK;
    } else {
        snprintf(c->list_detail, sizeof c->list_detail, "Could not open device: no camera");
    }
    pf_event_set(&c->listed);
    int running = 0;
    if (c->list_status == STATUS_OK && camera_wait_for_order(c)) {
        snprintf(c->start_detail, sizeof c->start_detail, "the camera has no format for a call");
        for (int i = 0; i < c->order_count && !running && !pf_get(&c->stop); i++) {
            const attempt a = c->order[i];
            if (a.index >= 0 && a.index < c->format_count) running = start(&v, c->formats[a.index], a.any_rate, &c->active, c->start_detail, sizeof c->start_detail);
        }
        if (running) tune(v.file);
        c->start_status = running ? STATUS_OK : STATUS_FAILED;
    }
    pf_event_set(&c->started);
    while (running && !pf_get(&c->stop) && read_frame(&v, &c->active, &c->slot)) {}
    stop(&v);
    close(v.file);
}
