// The capture of a screen or window. Windows Graphics Capture hands its frames to the message
// queue of the thread that asked for them, and the capturers of the other systems also want one thread, so the capturer
// stays on a thread of its own, which keeps the newest frame.
#include "platform.h"
#include "rt_media_api.h"

// `loader.c` forwards these to the library.
#define X(ret, name, params, args) ret rt_media_##name params;
RT_MEDIA_FUNCTIONS(X)
#undef X

#define SOURCE_GONE_AFTER_NS 3000000000ull
#define KIND_WINDOW 1
// The dialog of the system picks the source; it opens with the capture.
#define KIND_PICK_SCREEN 2
#define KIND_PICK_WINDOW 3
#define KIND_SYNTHETIC 100

void rt_media_sleep_precise(uint64_t nanoseconds);
// Lets the system deliver what waits for the calling thread.
void rt_media_screen_turn(void);

enum { SCREEN_RUNS = 0, SCREEN_GONE = -1, SCREEN_UNAVAILABLE = -2, SCREEN_STOPPED = -3, SCREEN_FAILED = -4 };

typedef struct {
    int32_t refs;
    int32_t stop;
    int32_t fps;
    int32_t kind;
    uint64_t source;
    pf_lock lock;
    pf_cond ready;
    uint64_t frame; // 0 without one
    RtFrameInfo info;
    int32_t state;
} screen;

static int32_t g_running;

// From the extended style of a Windows window: some shells set APPWINDOW on non-activating surfaces to expose a taskbar
// entry.
int32_t rt_media_shareable_style(uint32_t style) { return (style & 0x08000000) == 0; }

static void screen_unref(screen *s) {
    if (pf_down(&s->refs)) return;
    if (s->frame) rt_media_release(s->frame);
    pf_cond_free(&s->ready);
    pf_lock_free(&s->lock);
    free(s);
}
static void put_frame(screen *s, uint64_t frame, const RtFrameInfo *info) {
    pf_enter(&s->lock);
    uint64_t old = s->stop ? frame : s->frame;
    if (!s->stop) {
        s->frame = frame;
        s->info = *info;
        pf_wake(&s->ready);
    }
    pf_leave(&s->lock);
    if (old) rt_media_release(old);
}
static void end_with(screen *s, int32_t state) {
    pf_enter(&s->lock);
    s->state = state;
    pf_wake(&s->ready);
    pf_leave(&s->lock);
}
// A picture without a screen, for tests. Source 2 is one that went away.
static int32_t synthetic_frame(const screen *s, int n, uint64_t *frame, RtFrameInfo *info) {
    static uint8_t luma[64 * 36], chroma[32 * 18];
    if (s->source == 2) return RT_CAPTURE_PERMANENT;
    memset(luma, 40 + n % 100, sizeof luma);
    memset(chroma, 128, sizeof chroma);
    *frame = rt_media_frame_from_i420(64, 36, luma, sizeof luma, 64, chroma, sizeof chroma, 32, chroma, sizeof chroma, 32);
    return *frame ? rt_media_frame_info(*frame, info) : RT_CAPTURE_TEMPORARY;
}

static void screen_thread(void *argument) {
    screen *s = argument;
    int synthetic = s->kind == KIND_SYNTHETIC;
    const int picks = s->kind == KIND_PICK_SCREEN || s->kind == KIND_PICK_WINDOW;
    uint64_t capturer = synthetic ? 0 : rt_media_desktop_new(s->kind == KIND_WINDOW || s->kind == KIND_PICK_WINDOW, 1);
    int32_t limit = s->fps;
    int32_t state = SCREEN_RUNS;
    if (!synthetic) {
        if (!capturer) state = SCREEN_UNAVAILABLE;
        else if (!picks && rt_media_desktop_select(capturer, s->source) != RT_OK) state = SCREEN_GONE;
        else if (rt_media_desktop_start(capturer, (uint32_t)limit) != RT_OK) state = SCREEN_UNAVAILABLE;
    }
    uint64_t gone_since = 0;
    for (int n = 0; state == SCREEN_RUNS && !pf_get(&s->stop); n++) {
        const uint64_t started = pf_now_ns();
        rt_media_screen_turn();
        uint64_t frame = 0;
        RtFrameInfo info;
        int32_t result = synthetic ? synthetic_frame(s, n, &frame, &info) : rt_media_desktop_capture(capturer, &frame, &info);
        if (result == RT_OK) {
            gone_since = 0;
            put_frame(s, frame, &info);
        } else if (result == RT_CAPTURE_PERMANENT) {
            if (!gone_since) gone_since = started;
            if (started - gone_since >= SOURCE_GONE_AFTER_NS) state = SCREEN_GONE;
        } else if (result == RT_CAPTURE_STOPPED || result == RT_CAPTURE_FAILED) {
            state = result == RT_CAPTURE_STOPPED ? SCREEN_STOPPED : SCREEN_FAILED;
        }
        const uint64_t spent = pf_now_ns() - started;
        const int32_t fps = pf_get(&s->fps);
        if (picks && fps != limit && fps > 0) rt_media_desktop_start(capturer, (uint32_t)(limit = fps));
        const uint64_t period = 1000000000ull / (uint64_t)(fps > 0 ? fps : 1);
        if (spent < period) rt_media_sleep_precise(period - spent);
    }
    if (state != SCREEN_RUNS) end_with(s, state);
    if (capturer) rt_media_release(capturer);
    rt_media_screen_turn();
    pf_down(&g_running);
    screen_unref(s);
}

uint64_t rt_media_screen_open(int32_t kind, uint64_t source, uint32_t fps) {
    screen *s = calloc(1, sizeof *s);
    if (!s) return 0;
    s->refs = 2;
    s->kind = kind;
    s->source = source;
    s->fps = (int32_t)fps;
    pf_lock_init(&s->lock);
    pf_cond_init(&s->ready);
    pf_up(&g_running);
    if (!pf_thread(screen_thread, s)) {
        pf_down(&g_running);
        s->refs = 1;
        screen_unref(s);
        return 0;
    }
    return (uint64_t)(uintptr_t)s;
}
void rt_media_screen_set_fps(uint64_t handle, uint32_t fps) {
    screen *s = (screen *)(uintptr_t)handle;
    if (s) pf_set(&s->fps, (int32_t)fps);
}
// 1 with a frame the caller releases, 0 when none came in time, -1 when the source is gone, -2
// when there is no capture on this computer, -3 when the user closed the dialog of the system or
// stopped the share there, -4 when the system failed.
int32_t rt_media_screen_next(uint64_t handle, uint32_t wait_ms, uint64_t *frame, RtFrameInfo *info) {
    screen *s = (screen *)(uintptr_t)handle;
    *frame = 0;
    if (!s) return SCREEN_UNAVAILABLE;
    pf_enter(&s->lock);
    if (!s->frame && s->state == SCREEN_RUNS) pf_cond_wait(&s->ready, &s->lock, wait_ms);
    int32_t result = s->frame ? 1 : s->state;
    if (s->frame) {
        *frame = s->frame;
        *info = s->info;
        s->frame = 0;
    }
    pf_leave(&s->lock);
    return result;
}
void rt_media_screen_close(uint64_t handle) {
    screen *s = (screen *)(uintptr_t)handle;
    if (!s) return;
    pf_enter(&s->lock);
    pf_set(&s->stop, 1);
    pf_leave(&s->lock);
    screen_unref(s);
}
// Capture threads that still run, for tests.
int32_t rt_media_screen_running(void) { return pf_get(&g_running); }
