// Owned wgpu-native (Vulkan) renderer for ui on Linux (pkg/ui/linux/wgpu_linux.c): 80-byte
// QuadInst, 64-byte ImageInst, 64-byte StrokeInst and 32-byte GlyphInst as instanced draws through
// shaders.wgsl.inc, in unified banded layer order (base then overlay; within each ascending draw
// band: quads, tris, images, strokes, glyphs), into a Vulkan swapchain or,
// offscreen target it can write out as a PNG. Built against wgpu-native v29 (webgpu.h + wgpu.h).
#define _POSIX_C_SOURCE 200809L
#include "ui_linux.h"

UI_LINUX_DEP_LIB("wgpu_native");
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

// C23 embeds shaders.wgsl.inc as the NUL-terminated ui_shaders_wgsl array.
#include "shaders_wgsl.h"
#include "../ui_clips.h"

// Instances each buffer starts with; reserve_instances grows it for a larger frame.
#define INITIAL_QUADS   4096u
#define INITIAL_TRIS    4096u
#define INITIAL_STROKES 4096u
#define MAX_GLYPHS      32768u
#define MAX_CLIPS       16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
#define MAX_IMAGE_INSTS 1024u
// Image ids are 1..MAX_IMAGES; 0 names none.
#define MAX_IMAGES      1024u

// One uploaded image: its texture and the bind group image_fs reads it through. Releasing them
// while a submitted frame still reads them is safe: wgpu keeps a resource alive for its work.
typedef struct {
    WGPUTexture     tex;
    WGPUTextureView view;
    WGPUBindGroup   group;
    uint32_t        w, h;
} Image;

// Refcounted device-lost latch shared by UiGpu and async wait states (DeviceWait, MapWait) whose
// WGPUDevice or WGPUBuffer can outlive UiGpu and still hold a cloned ErrorSink. wgpu-native v29
// invokes deviceLostCallbackInfo 0..N times while any handle is live and never on normal drop, so
// the callback only sets `lost` and owns no ref; each handle-holder releases its GPU handle first.
typedef struct {
    atomic_uint refs;
    atomic_bool lost;
} DeviceLost;

static DeviceLost *device_lost_retain(DeviceLost *dl) {
    if (dl) atomic_fetch_add_explicit(&dl->refs, 1u, memory_order_relaxed);
    return dl;
}

static void device_lost_release(DeviceLost *dl) {
    if (dl && atomic_fetch_sub_explicit(&dl->refs, 1u, memory_order_acq_rel) == 1u) {
        free(dl);
    }
}

static void on_device_lost(WGPUDevice const *d, WGPUDeviceLostReason reason, WGPUStringView msg, void *u1, void *u2) {
    (void)d; (void)reason; (void)msg; (void)u2;
    DeviceLost *dl = (DeviceLost *)u1;
    if (dl) atomic_store_explicit(&dl->lost, true, memory_order_release);
}

// The pipelines for one format of the target.
typedef struct {
    WGPUTextureFormat   fmt;
    WGPURenderPipeline  quad, vibrancy, tri, glyph, stroke, image;
} Pipelines;

// The graphics device and what every window draws with (bloody-teams patch): opening a second window costs no device,
// and blood_ui_warm_up opens the first one early.
typedef struct {
    uint32_t            refs; // guarded by g_shared_mu
    WGPUAdapter         adapter;
    WGPUDevice          device;
    WGPUQueue           queue;
    WGPUShaderModule    shader;
    WGPUBindGroupLayout frame_bgl;
    WGPUBindGroupLayout image_bgl;
    WGPUPipelineLayout  frame_pl;
    WGPUPipelineLayout  image_pl;
    WGPUSampler         nearest;
    WGPUSampler         linear;
    Pipelines           pipelines[2]; // guarded by g_shared_mu
    DeviceLost         *lost;
} Shared;

struct UiGpu {
    UiLinuxPostPass     post_next;
    void               *post_ctx;
    WGPUInstance        instance;
    WGPUSurface         surface;
    Shared             *shared;
    Pipelines          *pso;
    // Borrowed from `shared`.
    WGPUDevice          device;
    WGPUQueue           queue;
    WGPUBuffer          uni_buf;
    WGPUBuffer          quad_buf;
    WGPUBuffer          glyph_buf;
    WGPUBuffer          clip_buf;
    WGPUBuffer          tri_buf;
    TriInst            *tris;
    WGPUBuffer          stroke_buf;
    WGPUBuffer          image_buf;
    WGPUTexture         atlas_tex;
    WGPUTextureView     atlas_view;
    WGPUTexture         color_tex;
    WGPUTextureView     color_view;
    WGPUBindGroup       frame_bg;
    Image               images[MAX_IMAGES + UI_MAX_EXTERNAL];
    // Headless: the offscreen target every frame draws into and save_png reads. A window copies its frames there
    // from the first screenshot on.
    WGPUTexture         target_tex;
    WGPUTextureView     target_view;
    uint32_t            target_w, target_h;
    bool                capture, can_capture;
    bool                aside; // this frame goes into the target alone, and the window keeps what it shows
    WGPUBuffer          readback_buf;
    uint64_t            readback_cap;
    // Instances that fit each buffer and its CPU copy, and the largest storage buffer a shader may read.
    uint32_t            quad_cap, tri_cap, stroke_cap;
    uint64_t            max_storage;
    // The largest buffer the device makes.
    uint64_t            max_buffer;
    // The widest and tallest texture the device makes.
    uint32_t            max_dim;
    bool                short_reported, upload_reported;
    DeviceLost         *device_lost;
    // The swapchain's own format, and the plain 8-bit one the pipelines draw through views of it: the shaders write sRGB.
    WGPUTextureFormat   surface_fmt;
    WGPUTextureFormat   view_fmt;
    WGPUCompositeAlphaMode alpha_mode;
    WGPUCompositeAlphaMode panel_alpha_mode;
    WGPUPresentMode     present_mode;
    bool                surface_ok;
    bool                surface_configured;
    bool                headless;
    bool                theme_light;
    uint32_t            width_pt, height_pt;
    uint32_t            px_w, px_h;
    uint32_t            want_w, want_h; // the pixels of the surface, 0 for as many as the points take
    float               scale;
    uint32_t            frame_ix;
    UiText             *text;
    QuadInst           *quads;
    GlyphInst          *glyphs;
    ClipRect           *clips;
    uint32_t            prev_clip_count;
    StrokeInst         *strokes;
    ImageInst          *imgs;
    uint32_t            icon_run_prefix;
};

static WGPUStringView sv(const char *s) {
    return (WGPUStringView){ .data = s, .length = s ? strlen(s) : 0 };
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000uLL + (uint64_t)ts.tv_nsec;
}

// Heap-allocated 2-owner wait states (refs = 2: caller + callback) for AllowSpontaneous callbacks.
// If the caller stops waiting early, it never touches the payload and drops its ref; when the late
// callback finishes and drops the final ref, it releases any unclaimed GPU object and frees state.
typedef struct {
    atomic_uint refs;
    atomic_bool done;
    WGPUAdapter adapter;
} AdapterWait;

static void adapter_wait_release(AdapterWait *w) {
    if (atomic_fetch_sub_explicit(&w->refs, 1u, memory_order_acq_rel) == 1u) {
        if (w->adapter) wgpuAdapterRelease(w->adapter);
        free(w);
    }
}

static void on_adapter(WGPURequestAdapterStatus st, WGPUAdapter a, WGPUStringView msg, void *u1, void *u2) {
    (void)u2;
    AdapterWait *w = (AdapterWait *)u1;
    if (!w) { if (a) wgpuAdapterRelease(a); return; }
    if (st == WGPURequestAdapterStatus_Success) {
        w->adapter = a;
    } else {
        if (a) wgpuAdapterRelease(a);
        fprintf(stderr, "ui wgpu: no adapter (%d): %.*s\n", (int)st, (int)msg.length, msg.data ? msg.data : "");
    }
    atomic_store_explicit(&w->done, true, memory_order_release);
    adapter_wait_release(w);
}

typedef struct {
    atomic_uint refs;
    atomic_bool done;
    WGPUDevice  device;
    DeviceLost *lost;
} DeviceWait;

static void device_wait_release(DeviceWait *w) {
    if (atomic_fetch_sub_explicit(&w->refs, 1u, memory_order_acq_rel) == 1u) {
        if (w->device) wgpuDeviceRelease(w->device);
        device_lost_release(w->lost);
        free(w);
    }
}

static void on_device(WGPURequestDeviceStatus st, WGPUDevice d, WGPUStringView msg, void *u1, void *u2) {
    (void)u2;
    DeviceWait *w = (DeviceWait *)u1;
    if (!w) { if (d) wgpuDeviceRelease(d); return; }
    if (st == WGPURequestDeviceStatus_Success) {
        w->device = d;
    } else {
        if (d) wgpuDeviceRelease(d);
        fprintf(stderr, "ui wgpu: no device (%d): %.*s\n", (int)st, (int)msg.length, msg.data ? msg.data : "");
    }
    atomic_store_explicit(&w->done, true, memory_order_release);
    device_wait_release(w);
}

static void on_error(WGPUDevice const *d, WGPUErrorType type, WGPUStringView msg, void *u1, void *u2) {
    (void)d; (void)u1; (void)u2;
    fprintf(stderr, "ui wgpu error (%d): %.*s\n", (int)type, (int)msg.length, msg.data ? msg.data : "");
}

typedef struct {
    atomic_uint        refs;
    atomic_bool        done;
    WGPUMapAsyncStatus status;
    // Owned buffer transferred to callback if the caller times out while map is still pending.
    WGPUBuffer         buf;
    DeviceLost        *lost;
} MapWait;

static void map_wait_release(MapWait *w) {
    if (atomic_fetch_sub_explicit(&w->refs, 1u, memory_order_acq_rel) == 1u) {
        if (w->buf) {
            if (w->status == WGPUMapAsyncStatus_Success) wgpuBufferUnmap(w->buf);
            wgpuBufferRelease(w->buf);
        }
        device_lost_release(w->lost);
        free(w);
    }
}

static void on_map(WGPUMapAsyncStatus st, WGPUStringView msg, void *u1, void *u2) {
    (void)msg; (void)u2;
    MapWait *w = (MapWait *)u1;
    if (!w) return;
    w->status = st;
    atomic_store_explicit(&w->done, true, memory_order_release);
    map_wait_release(w);
}

static WGPURenderPipeline make_pso_with_blend(Shared *d, WGPUTextureFormat fmt, WGPUPipelineLayout pl, const char *vs, const char *fs, WGPUBlendState blend) {
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = fmt;
    target.blend = &blend;
    target.writeMask = WGPUColorWriteMask_All;
    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = d->shader;
    frag.entryPoint = sv(fs);
    frag.targetCount = 1;
    frag.targets = &target;
    WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    desc.layout = pl;
    desc.vertex.module = d->shader;
    desc.vertex.entryPoint = sv(vs);
    desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    desc.primitive.cullMode = WGPUCullMode_None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &frag;
    return wgpuDeviceCreateRenderPipeline(d->device, &desc);
}

// Standard pipelines blend premultiplied source-over, as metal_mac.m's do.
static WGPURenderPipeline make_pso(Shared *d, WGPUTextureFormat fmt, WGPUPipelineLayout pl, const char *vs, const char *fs) {
    WGPUBlendState blend = {
        .color = { .operation = WGPUBlendOperation_Add, .srcFactor = WGPUBlendFactor_One, .dstFactor = WGPUBlendFactor_OneMinusSrcAlpha },
        .alpha = { .operation = WGPUBlendOperation_Add, .srcFactor = WGPUBlendFactor_One, .dstFactor = WGPUBlendFactor_OneMinusSrcAlpha },
    };
    return make_pso_with_blend(d, fmt, pl, vs, fs, blend);
}

static WGPUBuffer make_buffer(UiGpu *g, WGPUBufferUsage usage, uint64_t size) {
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = usage | WGPUBufferUsage_CopyDst;
    bd.size = size;
    return wgpuDeviceCreateBuffer(g->device, &bd);
}

static WGPUTextureFormat plain_of(WGPUTextureFormat f) {
    if (f == WGPUTextureFormat_BGRA8UnormSrgb) return WGPUTextureFormat_BGRA8Unorm;
    if (f == WGPUTextureFormat_RGBA8UnormSrgb) return WGPUTextureFormat_RGBA8Unorm;
    return f;
}

static bool is_8bit(WGPUTextureFormat f) {
    return plain_of(f) == WGPUTextureFormat_BGRA8Unorm || plain_of(f) == WGPUTextureFormat_RGBA8Unorm;
}

// Picks the swapchain format (a plain 8-bit one, or an sRGB one drawn through a plain view of it) and
// the supported alpha modes before any pipeline is made for that format.
static void choose_surface_format(UiGpu *g, UiSurfaceKind kind) {
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(g->surface, g->shared->adapter, &caps) != WGPUStatus_Success) return;
    WGPUTextureFormat pick = WGPUTextureFormat_Undefined;
    for (size_t i = 0; i < caps.formatCount && pick == WGPUTextureFormat_Undefined; i++) {
        if (is_8bit(caps.formats[i]) && plain_of(caps.formats[i]) == caps.formats[i]) pick = caps.formats[i];
    }
    for (size_t i = 0; i < caps.formatCount && pick == WGPUTextureFormat_Undefined; i++) {
        if (is_8bit(caps.formats[i])) pick = caps.formats[i];
    }
    if (pick == WGPUTextureFormat_Undefined && caps.formatCount > 0) pick = caps.formats[0];
    if (pick != WGPUTextureFormat_Undefined) {
        g->surface_fmt = pick;
        g->view_fmt = plain_of(pick);
    }
    g->can_capture = (caps.usages & WGPUTextureUsage_CopySrc) != 0u;
    // Presenting waits for the screen. A program that measures its own frames turns that off, or it measures the refresh rate.
    if (getenv("BLOOD_UI_NO_VSYNC")) {
        for (size_t i = 0; i < caps.presentModeCount; i++) {
            WGPUPresentMode mode = caps.presentModes[i];
            if (mode == WGPUPresentMode_Immediate || (mode == WGPUPresentMode_Mailbox && g->present_mode == WGPUPresentMode_Fifo)) g->present_mode = mode;
        }
    }
    g->alpha_mode = WGPUCompositeAlphaMode_Auto;
    g->panel_alpha_mode = WGPUCompositeAlphaMode_Auto;
    for (size_t i = 0; i < caps.alphaModeCount; i++) {
        WGPUCompositeAlphaMode mode = caps.alphaModes[i];
        if (mode == WGPUCompositeAlphaMode_Opaque) g->alpha_mode = mode;
        // Vulkan on X11 often exposes only Opaque and Inherit. Inherit lets
        // the compositor use the ARGB visual's premultiplied pixels.
        if (mode == WGPUCompositeAlphaMode_Premultiplied) {
            g->panel_alpha_mode = mode;
        } else if (kind == UI_SURFACE_XCB && mode == WGPUCompositeAlphaMode_Inherit &&
                   g->panel_alpha_mode == WGPUCompositeAlphaMode_Auto) {
            g->panel_alpha_mode = mode;
        }
    }
    wgpuSurfaceCapabilitiesFreeMembers(caps);
}

// Like present, set/cancel on the owner thread. No hook survives a successful draw.
bool ui_gpu_post_next(UiGpu *g, UiLinuxPostPass fn, void *ctx) {
    if (!g || !g->headless) return false;
    g->post_next = fn;
    g->post_ctx = fn ? ctx : NULL;
    return true;
}

static bool is_device_lost(const UiGpu *g) {
    return g && g->device_lost && atomic_load_explicit(&g->device_lost->lost, memory_order_acquire);
}

static void mark_device_lost(UiGpu *g) {
    if (g && g->device_lost) atomic_store_explicit(&g->device_lost->lost, true, memory_order_release);
}

// wgpu-core wraps DeviceError::Lost inside outer queue/buffer/command errors via
// #[error(transparent)], which misses wgpu-native's handle_error downcast_ref::<DeviceError>()
// check so the failure arrives in the error scope instead of deviceLostCallbackInfo. Match that text too.
static bool msg_is_device_lost(WGPUStringView msg) {
    static const char needle[] = "device is lost";
    const size_t nlen = sizeof(needle) - 1u;
    if (!msg.data || msg.length < nlen) return false;
    for (size_t i = 0; i + nlen <= msg.length; i++) {
        size_t j = 0;
        for (; j < nlen; j++) {
            char c = msg.data[i + j];
            if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
            if (c != needle[j]) break;
        }
        if (j == nlen) return true;
    }
    return false;
}

static void on_scope(WGPUPopErrorScopeStatus st, WGPUErrorType type, WGPUStringView msg, void *u1, void *u2) {
    if (st != WGPUPopErrorScopeStatus_Success || type != WGPUErrorType_NoError) {
        *(bool *)u1 = true;
        UiGpu *g = (UiGpu *)u2;
        if (g && msg_is_device_lost(msg)) mark_device_lost(g);
    }
}

// wgpu returns a handle even when it could not make the object, and submitting one aborts; only the
// error scopes tell. It may report running out of memory as either kind.
static void push_scopes(UiGpu *g) {
    wgpuDevicePushErrorScope(g->device, WGPUErrorFilter_Validation);
    wgpuDevicePushErrorScope(g->device, WGPUErrorFilter_OutOfMemory);
}

// Sets *failed if anything since push_scopes failed. wgpu-native answers each pop before it returns.
static void pop_scopes(UiGpu *g, bool *failed) {
    WGPUPopErrorScopeCallbackInfo pop = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    pop.mode = WGPUCallbackMode_AllowSpontaneous;
    pop.callback = on_scope;
    pop.userdata1 = failed;
    pop.userdata2 = g;
    wgpuDevicePopErrorScope(g->device, pop);
    wgpuDevicePopErrorScope(g->device, pop);
    if (is_device_lost(g)) *failed = true;
}

// wgpu returns a non-null invalid encoder handle on OOM or device loss; check its error scopes
// before recording or finishing so invalid encoders are never passed to wgpuCommandEncoderFinish.
static WGPUCommandEncoder create_encoder_checked(UiGpu *g) {
    if (!g || !g->device || is_device_lost(g)) return NULL;
    bool failed = false;
    push_scopes(g);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    pop_scopes(g, &failed);
    if (!failed && enc && !is_device_lost(g)) return enc;
    if (enc) wgpuCommandEncoderRelease(enc);
    mark_device_lost(g);
    return NULL;
}

// Probes whether g->device is lost (or unable to create an encoder) proactively before a fatal
// surface call or after one failed without firing deviceLostCallbackInfo. Creates and immediately
// releases an unfinished encoder (0 command buffers) under error scopes, conservatively latching
// device_lost on any error.
static bool probe_device_lost(UiGpu *g) {
    if (is_device_lost(g)) return true;
    WGPUCommandEncoder enc = create_encoder_checked(g);
    if (enc) wgpuCommandEncoderRelease(enc);
    return is_device_lost(g);
}

// The offscreen target, in the size of the window in pixels.
static bool ensure_target(UiGpu *g) {
    if (g->target_tex && g->target_w == g->px_w && g->target_h == g->px_h) return true;
    if (g->target_view) wgpuTextureViewRelease(g->target_view);
    if (g->target_tex) wgpuTextureRelease(g->target_tex);
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst | WGPUTextureUsage_TextureBinding;
    td.size = (WGPUExtent3D){ g->px_w, g->px_h, 1 };
    td.format = g->headless || g->aside ? g->view_fmt : g->surface_fmt;
    bool failed = false;
    push_scopes(g);
    g->target_tex = wgpuDeviceCreateTexture(g->device, &td);
    g->target_view = g->target_tex ? wgpuTextureCreateView(g->target_tex, NULL) : NULL;
    pop_scopes(g, &failed);
    g->target_w = g->px_w; g->target_h = g->px_h;
    if (!failed && g->target_view) return true;
    if (g->target_view) wgpuTextureViewRelease(g->target_view);
    if (g->target_tex) wgpuTextureRelease(g->target_tex);
    g->target_view = NULL;
    g->target_tex = NULL;
    return false;
}

// Sizes the swapchain (windowed) or the offscreen target (headless) to the window in pixels.
static bool configure_targets(UiGpu *g) {
    if (is_device_lost(g)) return false;
    float fw = g->want_w ? (float)g->want_w : roundf((float)g->width_pt * g->scale), fh = g->want_h ? (float)g->want_h : roundf((float)g->height_pt * g->scale);
    uint32_t pw = !(fw >= 1.0f) ? 1u : (fw > (float)g->max_dim ? g->max_dim : (uint32_t)fw);
    uint32_t ph = !(fh >= 1.0f) ? 1u : (fh > (float)g->max_dim ? g->max_dim : (uint32_t)fh);
    if (g->headless) {
        g->px_w = pw; g->px_h = ph;
        return ensure_target(g);
    }
    if (g->aside) return g->px_w == pw && g->px_h == ph && ensure_target(g);
    if (g->surface_ok && g->px_w == pw && g->px_h == ph) return true;
    if (probe_device_lost(g)) return false;
    WGPUSurfaceConfiguration cfg = WGPU_SURFACE_CONFIGURATION_INIT;
    cfg.device = g->device;
    cfg.format = g->surface_fmt;
    cfg.usage = WGPUTextureUsage_RenderAttachment | (g->capture ? WGPUTextureUsage_CopySrc : 0u);
    cfg.width = pw;
    cfg.height = ph;
    cfg.viewFormatCount = g->view_fmt != g->surface_fmt ? 1 : 0;
    cfg.viewFormats = &g->view_fmt;
    cfg.alphaMode = g->alpha_mode;
    cfg.presentMode = g->present_mode;
    wgpuSurfaceConfigure(g->surface, &cfg);
    g->px_w = pw; g->px_h = ph;
    g->surface_ok = true;
    g->surface_configured = true;
    return true;
}

// The shader, the layouts and the samplers.
static bool make_layouts(Shared *d) {
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ .data = ui_shaders_wgsl, .length = sizeof(ui_shaders_wgsl) - 1 };
    WGPUShaderModuleDescriptor smd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    smd.nextInChain = &wgsl.chain;
    d->shader = wgpuDeviceCreateShaderModule(d->device, &smd);
    if (!d->shader) return false;

    // Group 0, every pipeline: uniforms, the six instance and clip buffers, the glyph atlas and that of the color glyphs.
    WGPUBindGroupLayoutEntry fe[10];
    memset(fe, 0, sizeof(fe));
    for (uint32_t b = 0; b < 6; b++) {
        fe[b].binding = b;
        fe[b].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
        fe[b].buffer.type = b == 0 ? WGPUBufferBindingType_Uniform : WGPUBufferBindingType_ReadOnlyStorage;
    }
    fe[6].binding = 6; fe[6].visibility = WGPUShaderStage_Fragment;
    fe[6].texture.sampleType = WGPUTextureSampleType_Float; fe[6].texture.viewDimension = WGPUTextureViewDimension_2D;
    fe[7].binding = 7; fe[7].visibility = WGPUShaderStage_Fragment; fe[7].sampler.type = WGPUSamplerBindingType_Filtering;
    fe[8] = fe[1]; fe[8].binding = 8;
    fe[9] = fe[6]; fe[9].binding = 9;
    WGPUBindGroupLayoutDescriptor fd = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    fd.entryCount = 10; fd.entries = fe;
    d->frame_bgl = wgpuDeviceCreateBindGroupLayout(d->device, &fd);

    // Group 1, images only: the image's texture and a linear sampler.
    WGPUBindGroupLayoutEntry ie[2];
    memset(ie, 0, sizeof(ie));
    ie[0].binding = 0; ie[0].visibility = WGPUShaderStage_Fragment;
    ie[0].texture.sampleType = WGPUTextureSampleType_Float; ie[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    ie[1].binding = 1; ie[1].visibility = WGPUShaderStage_Fragment; ie[1].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor id = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    id.entryCount = 2; id.entries = ie;
    d->image_bgl = wgpuDeviceCreateBindGroupLayout(d->device, &id);
    if (!d->frame_bgl || !d->image_bgl) return false;

    WGPUBindGroupLayout both[2] = { d->frame_bgl, d->image_bgl };
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1; pld.bindGroupLayouts = both;
    d->frame_pl = wgpuDeviceCreatePipelineLayout(d->device, &pld);
    pld.bindGroupLayoutCount = 2;
    d->image_pl = wgpuDeviceCreatePipelineLayout(d->device, &pld);

    WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    sd.addressModeU = WGPUAddressMode_ClampToEdge;
    sd.addressModeV = WGPUAddressMode_ClampToEdge;
    sd.magFilter = WGPUFilterMode_Nearest; sd.minFilter = WGPUFilterMode_Nearest;
    d->nearest = wgpuDeviceCreateSampler(d->device, &sd);
    sd.magFilter = WGPUFilterMode_Linear; sd.minFilter = WGPUFilterMode_Linear;
    d->linear = wgpuDeviceCreateSampler(d->device, &sd);
    return d->frame_pl && d->image_pl && d->nearest && d->linear;
}

static pthread_mutex_t g_shared_mu = PTHREAD_MUTEX_INITIALIZER;

// Caller holds g_shared_mu. NULL when they cannot be made or both places are taken by other formats.
static Pipelines *pipelines_for(Shared *d, WGPUTextureFormat fmt) {
    Pipelines *p = NULL;
    for (uint32_t i = 0u; i < 2u && !p; i++) if (!d->pipelines[i].quad || d->pipelines[i].fmt == fmt) p = &d->pipelines[i];
    if (!p || p->quad) return p;
    p->fmt = fmt;
    // Build only frame-1 pipelines eagerly; vibrancy, tri, and stroke are compiled lazily on first draw.
    p->quad = make_pso(d, fmt, d->frame_pl, "quad_vs", "quad_fs");
    p->glyph = make_pso(d, fmt, d->frame_pl, "glyph_vs", "glyph_fs");
    p->image = make_pso(d, fmt, d->image_pl, "image_vs", "image_fs");
    return p->quad && p->glyph && p->image ? p : NULL;
}

static WGPURenderPipeline pso_vibrancy(UiGpu *g) {
    WGPURenderPipeline known = __atomic_load_n(&g->pso->vibrancy, __ATOMIC_ACQUIRE);
    if (known) return known;
    pthread_mutex_lock(&g_shared_mu);
    if (!g->pso->vibrancy) {
        WGPUBlendState hole = {
            .color = { .operation = WGPUBlendOperation_Add, .srcFactor = WGPUBlendFactor_Zero, .dstFactor = WGPUBlendFactor_OneMinusSrcAlpha },
            .alpha = { .operation = WGPUBlendOperation_Add, .srcFactor = WGPUBlendFactor_Zero, .dstFactor = WGPUBlendFactor_OneMinusSrcAlpha },
        };
        __atomic_store_n(&g->pso->vibrancy, make_pso_with_blend(g->shared, g->pso->fmt, g->shared->frame_pl, "quad_vs", "vibrancy_fs", hole), __ATOMIC_RELEASE);
    }
    WGPURenderPipeline out = g->pso->vibrancy;
    pthread_mutex_unlock(&g_shared_mu);
    return out;
}

static WGPURenderPipeline pso_tri(UiGpu *g) {
    WGPURenderPipeline known = __atomic_load_n(&g->pso->tri, __ATOMIC_ACQUIRE);
    if (known) return known;
    pthread_mutex_lock(&g_shared_mu);
    if (!g->pso->tri) {
        __atomic_store_n(&g->pso->tri, make_pso(g->shared, g->pso->fmt, g->shared->frame_pl, "tri_vs", "tri_fs"), __ATOMIC_RELEASE);
    }
    WGPURenderPipeline out = g->pso->tri;
    pthread_mutex_unlock(&g_shared_mu);
    return out;
}

static WGPURenderPipeline pso_stroke(UiGpu *g) {
    WGPURenderPipeline known = __atomic_load_n(&g->pso->stroke, __ATOMIC_ACQUIRE);
    if (known) return known;
    pthread_mutex_lock(&g_shared_mu);
    if (!g->pso->stroke) {
        __atomic_store_n(&g->pso->stroke, make_pso(g->shared, g->pso->fmt, g->shared->frame_pl, "stroke_vs", "stroke_fs"), __ATOMIC_RELEASE);
    }
    WGPURenderPipeline out = g->pso->stroke;
    pthread_mutex_unlock(&g_shared_mu);
    return out;
}

static WGPUBindGroup make_frame_group(UiGpu *g) {
    WGPUBindGroupEntry be[10];
    memset(be, 0, sizeof(be));
    WGPUBuffer bufs[6] = { g->uni_buf, g->quad_buf, g->glyph_buf, g->clip_buf, g->stroke_buf, g->image_buf };
    for (uint32_t b = 0; b < 6; b++) {
        be[b].binding = b;
        be[b].buffer = bufs[b];
        be[b].size = wgpuBufferGetSize(bufs[b]);
    }
    be[8].binding = 8; be[8].buffer = g->tri_buf; be[8].size = wgpuBufferGetSize(g->tri_buf);
    be[6].binding = 6; be[6].textureView = g->atlas_view;
    be[7].binding = 7; be[7].sampler = g->shared->nearest;
    be[9].binding = 9; be[9].textureView = g->color_view;
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bgd.layout = g->shared->frame_bgl; bgd.entryCount = 10; bgd.entries = be;
    return wgpuDeviceCreateBindGroup(g->device, &bgd);
}

// Doubles the storage buffer in *buf until `need` instances fit, points the frame's bind group at it
// and returns a CPU copy of the same size, which the caller owns. Returns NULL with nothing changed
// when they already fit or there is no memory; past the device's limit it grows as far as that.
// Call it before this frame writes to *buf: the contents are not kept. A submitted frame may still
// read the old buffer, which wgpu keeps alive for it.
static void *reserve_instances(UiGpu *g, WGPUBuffer *buf, uint32_t *cap, uint64_t need, size_t stride) {
    if (need <= *cap) return NULL;
    uint64_t limit = g->max_storage / stride;
    if (limit > UINT32_MAX) limit = UINT32_MAX;
    uint64_t next = *cap;
    while (next < need && next < limit) next *= 2u;
    if (next > limit) next = limit;
    if (next <= *cap) return NULL;
    void *items = calloc((size_t)next, stride);
    if (!items) return NULL;

    bool failed = false;
    push_scopes(g);
    WGPUBuffer old = *buf;
    WGPUBuffer grown = make_buffer(g, WGPUBufferUsage_Storage, next * stride);
    WGPUBindGroup group = NULL;
    if (grown) {
        *buf = grown;
        group = make_frame_group(g);
    }
    pop_scopes(g, &failed);
    if (failed || !group) {
        *buf = old;
        if (group) wgpuBindGroupRelease(group);
        if (grown) wgpuBufferRelease(grown);
        free(items);
        return NULL;
    }
    wgpuBindGroupRelease(g->frame_bg);
    g->frame_bg = group;
    wgpuBufferRelease(old);
    *cap = (uint32_t)next;
    return items;
}

// Makes room for the frame's quads, triangles and strokes. What still does not fit is not drawn, and
// the first such frame says so.
static void reserve_frame(UiGpu *g, uint64_t quads, uint64_t tris, uint64_t strokes) {
    void *items = reserve_instances(g, &g->quad_buf, &g->quad_cap, quads, sizeof(QuadInst));
    if (items) { free(g->quads); g->quads = items; }
    if (is_device_lost(g)) return;
    items = reserve_instances(g, &g->tri_buf, &g->tri_cap, tris, sizeof(TriInst));
    if (items) { free(g->tris); g->tris = items; }
    if (is_device_lost(g)) return;
    items = reserve_instances(g, &g->stroke_buf, &g->stroke_cap, strokes, sizeof(StrokeInst));
    if (items) { free(g->strokes); g->strokes = items; }
    if (is_device_lost(g)) return;
    if (!g->short_reported && (quads > g->quad_cap || tris > g->tri_cap || strokes > g->stroke_cap)) {
        g->short_reported = true;
        fprintf(stderr, "ui wgpu: a frame is too large to draw whole: room for %u of %llu quads, %u of %llu triangles, %u of %llu strokes\n",
            g->quad_cap, (unsigned long long)quads, g->tri_cap, (unsigned long long)tris, g->stroke_cap, (unsigned long long)strokes);
    }
}

// A buffer to copy from and the memory to fill it through, or NULL when there is no memory for it. The
// caller unmaps it before the copy and releases it. wgpuQueueWriteBuffer and wgpuQueueWriteTexture
// allocate the same staging memory, but running out there loses the device, and wgpu-native aborts on
// the next submit.
static WGPUBuffer make_staging(UiGpu *g, uint64_t size, uint8_t **mapped) {
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = WGPUBufferUsage_MapWrite | WGPUBufferUsage_CopySrc;
    bd.size = size;
    bd.mappedAtCreation = true;
    bool failed = false;
    push_scopes(g);
    WGPUBuffer staging = wgpuDeviceCreateBuffer(g->device, &bd);
    pop_scopes(g, &failed);
    *mapped = staging && !failed ? wgpuBufferGetMappedRange(staging, 0, (size_t)size) : NULL;
    if (*mapped) return staging;
    if (staging) wgpuBufferRelease(staging);
    return NULL;
}

// Records a copy of a frame's instances into dst, ahead of the pass that draws them. False when there
// is no memory for it: the caller must not draw them, and the first such frame says so.
static bool upload_instances(UiGpu *g, WGPUCommandEncoder enc, WGPUBuffer dst, const void *items, size_t size, const char *what) {
    uint8_t *mapped;
    WGPUBuffer staging = make_staging(g, size, &mapped);
    if (!staging) {
        if (!is_device_lost(g) && !g->upload_reported) {
            g->upload_reported = true;
            fprintf(stderr, "ui wgpu: no memory to upload a frame's %s: drawing it without them\n", what);
        }
        return false;
    }
    memcpy(mapped, items, size);
    wgpuBufferUnmap(staging);
    wgpuCommandEncoderCopyBufferToBuffer(enc, staging, 0, dst, 0, size);
    wgpuBufferRelease(staging);
    return true;
}

// Bytes a row of w pixels takes in a buffer that wgpu copies to or from a texture.
static uint32_t copy_row_bytes(uint32_t w) {
    return (w * 4u + 255u) & ~255u;
}

// How many of `rows` such rows fit one buffer: 0 when not even one does.
static uint32_t copy_rows(const UiGpu *g, uint32_t row_bytes, uint32_t rows) {
    uint64_t fit = g->max_buffer / row_bytes;
    return fit < rows ? (uint32_t)fit : rows;
}

static bool make_resources(UiGpu *g) {
    WGPULimits lim = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(g->device, &lim) != WGPUStatus_Success) return false;
    g->max_storage = lim.maxStorageBufferBindingSize < lim.maxBufferSize ? lim.maxStorageBufferBindingSize : lim.maxBufferSize;
    g->max_buffer = lim.maxBufferSize;
    g->max_dim = lim.maxTextureDimension2D;
    if (g->max_dim < UI_ATLAS_DIM) return false;
    g->quad_cap = INITIAL_QUADS;
    g->tri_cap = INITIAL_TRIS;
    g->stroke_cap = INITIAL_STROKES;
    g->uni_buf = make_buffer(g, WGPUBufferUsage_Uniform, sizeof(FrameUniforms));
    g->quad_buf = make_buffer(g, WGPUBufferUsage_Storage, (uint64_t)INITIAL_QUADS * sizeof(QuadInst));
    g->glyph_buf = make_buffer(g, WGPUBufferUsage_Storage, (uint64_t)MAX_GLYPHS * sizeof(GlyphInst));
    g->clip_buf = make_buffer(g, WGPUBufferUsage_Storage, (uint64_t)MAX_CLIPS * sizeof(ClipRect));
    g->tri_buf = make_buffer(g, WGPUBufferUsage_Storage, (uint64_t)INITIAL_TRIS * sizeof(TriInst));
    g->stroke_buf = make_buffer(g, WGPUBufferUsage_Storage, (uint64_t)INITIAL_STROKES * sizeof(StrokeInst));
    g->image_buf = make_buffer(g, WGPUBufferUsage_Storage, (uint64_t)MAX_IMAGE_INSTS * sizeof(ImageInst));
    if (!g->tri_buf || !g->uni_buf || !g->quad_buf || !g->glyph_buf || !g->clip_buf || !g->stroke_buf || !g->image_buf) return false;

    WGPUTextureDescriptor ad = WGPU_TEXTURE_DESCRIPTOR_INIT;
    ad.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    ad.size = (WGPUExtent3D){ UI_ATLAS_DIM, UI_ATLAS_DIM, 1 };
    ad.format = WGPUTextureFormat_R8Unorm;
    g->atlas_tex = wgpuDeviceCreateTexture(g->device, &ad);
    g->atlas_view = g->atlas_tex ? wgpuTextureCreateView(g->atlas_tex, NULL) : NULL;

    ad.size = (WGPUExtent3D){ UI_COLOR_ATLAS_DIM, UI_COLOR_ATLAS_DIM, 1 };
    ad.format = WGPUTextureFormat_RGBA8Unorm;
    g->color_tex = wgpuDeviceCreateTexture(g->device, &ad);
    g->color_view = g->color_tex ? wgpuTextureCreateView(g->color_tex, NULL) : NULL;
    if (!g->atlas_view || !g->color_view) return false;

    g->frame_bg = make_frame_group(g);

    g->quads = calloc(INITIAL_QUADS, sizeof(QuadInst));
    g->glyphs = calloc(MAX_GLYPHS, sizeof(GlyphInst));
    g->clips = calloc(MAX_CLIPS, sizeof(ClipRect));
    g->imgs = calloc(MAX_IMAGE_INSTS, sizeof(ImageInst));
    return g->frame_bg && g->quads && g->glyphs && g->clips && g->imgs;
}

// Every window shares one instance, released with the last of them: NVIDIA's Vulkan driver (620.73.04)
// calls a null pointer when a window presents after another window's instance is gone.
static pthread_mutex_t g_instance_mu = PTHREAD_MUTEX_INITIALIZER;
static WGPUInstance    g_instance;
static uint32_t        g_instance_refs;

static WGPUInstance acquire_instance(void) {
    pthread_mutex_lock(&g_instance_mu);
    if (!g_instance) {
        WGPUInstanceDescriptor idesc = WGPU_INSTANCE_DESCRIPTOR_INIT;
        g_instance = wgpuCreateInstance(&idesc);
    }
    WGPUInstance instance = g_instance;
    if (instance) g_instance_refs++;
    pthread_mutex_unlock(&g_instance_mu);
    return instance;
}

static void release_instance(void) {
    pthread_mutex_lock(&g_instance_mu);
    if (--g_instance_refs == 0u) {
        wgpuInstanceRelease(g_instance);
        g_instance = NULL;
    }
    pthread_mutex_unlock(&g_instance_mu);
}

static WGPUAdapter request_adapter(WGPUInstance instance, WGPUSurface surface) {
    WGPURequestAdapterOptions aopts = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    aopts.backendType = WGPUBackendType_Vulkan;
    aopts.powerPreference = WGPUPowerPreference_LowPower;
    aopts.compatibleSurface = surface;
    AdapterWait *aw = calloc(1, sizeof(*aw));
    if (!aw) return NULL;
    atomic_init(&aw->refs, 2u);
    atomic_init(&aw->done, false);
    WGPURequestAdapterCallbackInfo aci = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    aci.mode = WGPUCallbackMode_AllowSpontaneous;
    aci.callback = on_adapter;
    aci.userdata1 = aw;
    wgpuInstanceRequestAdapter(instance, &aopts, aci);
    for (int i = 0; i < 1000 && !atomic_load_explicit(&aw->done, memory_order_acquire); i++) {
        wgpuInstanceProcessEvents(instance);
        if (i >= 16 && !atomic_load_explicit(&aw->done, memory_order_acquire)) {
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
        }
    }
    WGPUAdapter adapter = NULL;
    if (atomic_load_explicit(&aw->done, memory_order_acquire)) {
        adapter = aw->adapter;
        aw->adapter = NULL;
    }
    adapter_wait_release(aw);
    return adapter;
}

static bool request_device(WGPUInstance instance, Shared *d) {
    // A device allows textures up to 8192 pixels a side unless asked for more.
    WGPULimits lim = WGPU_LIMITS_INIT;
    if (wgpuAdapterGetLimits(d->adapter, &lim) != WGPUStatus_Success) {
        fprintf(stderr, "ui wgpu: could not read the adapter's limits\n");
        return false;
    }
    WGPULimits want = WGPU_LIMITS_INIT;
    want.maxTextureDimension2D = lim.maxTextureDimension2D < UI_MAX_IMAGE_DIM ? lim.maxTextureDimension2D : UI_MAX_IMAGE_DIM;
    DeviceWait *dw = calloc(1, sizeof(*dw));
    if (!dw) return false;
    atomic_init(&dw->refs, 2u);
    atomic_init(&dw->done, false);
    dw->lost = device_lost_retain(d->lost);
    WGPUDeviceDescriptor ddesc = WGPU_DEVICE_DESCRIPTOR_INIT;
    ddesc.requiredLimits = &want;
    ddesc.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
    ddesc.deviceLostCallbackInfo.callback = on_device_lost;
    ddesc.deviceLostCallbackInfo.userdata1 = d->lost;
    ddesc.uncapturedErrorCallbackInfo.callback = on_error;
    WGPURequestDeviceCallbackInfo dci = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    dci.mode = WGPUCallbackMode_AllowSpontaneous;
    dci.callback = on_device;
    dci.userdata1 = dw;
    wgpuAdapterRequestDevice(d->adapter, &ddesc, dci);
    for (int i = 0; i < 1000 && !atomic_load_explicit(&dw->done, memory_order_acquire); i++) {
        wgpuInstanceProcessEvents(instance);
        if (i >= 16 && !atomic_load_explicit(&dw->done, memory_order_acquire)) {
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
        }
    }
    if (atomic_load_explicit(&dw->done, memory_order_acquire)) {
        d->device = dw->device;
        dw->device = NULL;
    }
    device_wait_release(dw);
    return d->device != NULL;
}

static void destroy_shared(Shared *d) {
    for (uint32_t i = 0u; i < 2u; i++) {
        Pipelines *p = &d->pipelines[i];
        WGPURenderPipeline all[6] = { p->quad, p->vibrancy, p->tri, p->glyph, p->stroke, p->image };
        for (int k = 0; k < 6; k++) if (all[k]) wgpuRenderPipelineRelease(all[k]);
    }
    if (d->linear) wgpuSamplerRelease(d->linear);
    if (d->nearest) wgpuSamplerRelease(d->nearest);
    if (d->image_pl) wgpuPipelineLayoutRelease(d->image_pl);
    if (d->frame_pl) wgpuPipelineLayoutRelease(d->frame_pl);
    if (d->image_bgl) wgpuBindGroupLayoutRelease(d->image_bgl);
    if (d->frame_bgl) wgpuBindGroupLayoutRelease(d->frame_bgl);
    if (d->shader) wgpuShaderModuleRelease(d->shader);
    if (d->queue) wgpuQueueRelease(d->queue);
    if (d->device) wgpuDeviceRelease(d->device);
    if (d->adapter) wgpuAdapterRelease(d->adapter);
    device_lost_release(d->lost);
    free(d);
    release_instance();
}

static Shared *create_shared(WGPUSurface surface) {
    WGPUInstance instance = acquire_instance();
    if (!instance) return NULL;
    Shared *d = calloc(1, sizeof(*d));
    if (!d) { release_instance(); return NULL; }
    d->lost = calloc(1, sizeof(*d->lost));
    if (d->lost) {
        atomic_init(&d->lost->refs, 1u);
        atomic_init(&d->lost->lost, false);
        d->adapter = request_adapter(instance, surface);
    }
    bool ok = d->adapter && request_device(instance, d);
    if (ok) {
        d->queue = wgpuDeviceGetQueue(d->device);
        ok = d->queue && make_layouts(d) && pipelines_for(d, WGPUTextureFormat_BGRA8Unorm);
        if (!ok) fprintf(stderr, "ui wgpu: could not build the renderer\n");
    }
    if (ok) return d;
    destroy_shared(d);
    return NULL;
}

static Shared         *g_shared;
// The device that blood_ui_warm_up opened waits with one reference, which the first window takes.
static bool            g_shared_warm;

static bool can_present(const Shared *d, WGPUSurface surface) {
    if (!surface) return true;
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(surface, d->adapter, &caps) != WGPUStatus_Success) return false;
    bool ok = caps.formatCount > 0u;
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    return ok;
}

static void release_shared(Shared *d) {
    pthread_mutex_lock(&g_shared_mu);
    bool last = --d->refs == 0u;
    if (last && g_shared == d) g_shared = NULL;
    pthread_mutex_unlock(&g_shared_mu);
    if (last) destroy_shared(d);
}

// The device of the other windows, or a new one when there is none, it is lost or it cannot show this surface.
static Shared *acquire_shared(WGPUSurface surface) {
    Shared *stale = NULL;
    pthread_mutex_lock(&g_shared_mu);
    Shared *d = g_shared;
    if (d && !atomic_load_explicit(&d->lost->lost, memory_order_acquire) && can_present(d, surface)) {
        if (g_shared_warm) g_shared_warm = false;
        else d->refs++;
    } else {
        if (g_shared_warm) {
            g_shared_warm = false;
            stale = d;
        }
        d = create_shared(surface);
        if (d) {
            d->refs = 1u;
            g_shared = d;
        }
    }
    pthread_mutex_unlock(&g_shared_mu);
    if (stale) release_shared(stale);
    return d;
}

static void *warm_up_main(void *unused) {
    (void)unused;
    pthread_mutex_lock(&g_shared_mu);
    if (!g_shared) {
        g_shared = create_shared(NULL);
        if (g_shared) {
            g_shared->refs = 1u;
            g_shared_warm = true;
        }
    }
    pthread_mutex_unlock(&g_shared_mu);
    return NULL;
}

// Opens the device and its pipelines and reads the list of fonts while the program still loads what it will show. A
// window that opens meanwhile waits for the lock and then has them.
void blood_ui_warm_up(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, ui_text_warm_up, NULL) == 0) pthread_detach(th);
    if (pthread_create(&th, NULL, warm_up_main, NULL) == 0) pthread_detach(th);
}

UiGpu *ui_gpu_create(const UiSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    UiGpu *g = calloc(1, sizeof(UiGpu));
    if (!g) return NULL;
    g->width_pt = width_pt > 0 ? width_pt : 1u;
    g->height_pt = height_pt > 0 ? height_pt : 1u;
    g->scale = (isfinite(scale) && scale >= 0.25f) ? scale : 1.0f;
    g->headless = !surf || surf->kind == UI_SURFACE_HEADLESS;
    g->surface_fmt = WGPUTextureFormat_BGRA8Unorm;
    g->view_fmt = WGPUTextureFormat_BGRA8Unorm;
    g->present_mode = WGPUPresentMode_Fifo;

    g->instance = acquire_instance();
    if (!g->instance) { free(g); return NULL; }
    if (!g->headless) {
        WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
        WGPUSurfaceSourceWaylandSurface wl = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
        WGPUSurfaceSourceXCBWindow xcb = WGPU_SURFACE_SOURCE_XCB_WINDOW_INIT;
        if (surf->kind == UI_SURFACE_WAYLAND && surf->display && surf->wl_surface) {
            wl.display = surf->display;
            wl.surface = surf->wl_surface;
            sd.nextInChain = &wl.chain;
        } else if (surf->kind == UI_SURFACE_XCB && surf->display && surf->xcb_window != 0u) {
            xcb.connection = surf->display;
            xcb.window = surf->xcb_window;
            sd.nextInChain = &xcb.chain;
        } else {
            fprintf(stderr, "ui wgpu: invalid surface descriptor (kind=%d)\n", (int)surf->kind);
            ui_gpu_destroy(g);
            return NULL;
        }
        g->surface = wgpuInstanceCreateSurface(g->instance, &sd);
        if (!g->surface) {
            fprintf(stderr, "ui wgpu: no surface for the window\n");
            ui_gpu_destroy(g);
            return NULL;
        }
    }

    g->shared = acquire_shared(g->surface);
    if (!g->shared) { ui_gpu_destroy(g); return NULL; }
    g->device = g->shared->device;
    g->queue = g->shared->queue;
    g->device_lost = device_lost_retain(g->shared->lost);

    if (!g->headless) choose_surface_format(g, surf->kind);
    pthread_mutex_lock(&g_shared_mu);
    g->pso = pipelines_for(g->shared, g->view_fmt);
    pthread_mutex_unlock(&g_shared_mu);
    g->text = ui_text_create(g->scale);
    // Windowed targets are configured on first render, after the shell has
    // selected the compositing mode. Headless readback needs its target now.
    if (!g->pso || !g->text || !make_resources(g) || (g->headless && !configure_targets(g))) {
        fprintf(stderr, "ui wgpu: could not build the renderer\n");
        ui_gpu_destroy(g);
        return NULL;
    }
    return g;
}

void ui_gpu_enable_transparency(UiGpu *g) {
    if (!g) return;
    if (g->panel_alpha_mode != WGPUCompositeAlphaMode_Auto && g->alpha_mode != g->panel_alpha_mode) {
        g->alpha_mode = g->panel_alpha_mode;
        // A resize may have configured the swapchain already: the next frame does it again.
        g->surface_ok = false;
    }
}

void ui_gpu_set_theme(UiGpu *g, bool light) {
    if (!g) return;
    g->theme_light = light;
}

uint32_t ui_gpu_max_dim(const UiGpu *g) {
    return g ? g->max_dim : UI_MAX_IMAGE_DIM;
}

void ui_gpu_resize(UiGpu *g, uint32_t width_pt, uint32_t height_pt, float scale, uint32_t px_w, uint32_t px_h) {
    if (!g) return;
    uint32_t next_w = width_pt > 0 ? width_pt : g->width_pt;
    uint32_t next_h = height_pt > 0 ? height_pt : g->height_pt;
    float next_sc = (isfinite(scale) && scale >= 0.25f) ? scale : g->scale;
    bool target_ready = g->headless ? (g->target_view != NULL) : g->surface_ok;
    if (next_w == g->width_pt && next_h == g->height_pt && next_sc == g->scale && px_w == g->want_w && px_h == g->want_h && target_ready) return;
    g->want_w = px_w;
    g->want_h = px_h;
    g->width_pt = next_w;
    g->height_pt = next_h;
    if (next_sc != g->scale) {
        g->scale = next_sc;
        ui_text_set_scale(g->text, next_sc);
    }
    g->surface_ok = false;
    configure_targets(g);
}

void ui_gpu_retire_swapchain(UiGpu *g) {
    if (g) g->surface_ok = false;
}

bool ui_gpu_register_face(UiGpu *g, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!g) return false;
    return ui_text_register_face(g->text, face, spec, spec_len, weight);
}

static void drop_image(Image *im) {
    if (im->group) wgpuBindGroupRelease(im->group);
    if (im->view) wgpuTextureViewRelease(im->view);
    if (im->tex) wgpuTextureRelease(im->tex);
    memset(im, 0, sizeof(*im));
}

// External slots are disjoint from persistent still images, including auto allocation.
static uint32_t image_index(uint32_t id) {
    uint32_t slot = id & ~UI_IMAGE_EXTERNAL;
    if ((id & UI_IMAGE_EXTERNAL) && slot && slot <= UI_MAX_EXTERNAL) return MAX_IMAGES + slot - 1;
    return id && id <= MAX_IMAGES ? id - 1 : UINT32_MAX;
}

// Copies tight RGBA rows into a w by h texture, through as many staging buffers as the device's
// largest one calls for. False, with nothing submitted, when there is no memory for them.
static bool fill_texture(UiGpu *g, WGPUTexture tex, const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t row = (size_t)w * 4u;
    uint32_t bpr = copy_row_bytes(w), step = copy_rows(g, bpr, h);
    if (step == 0u) return false;
    WGPUCommandEncoder enc = create_encoder_checked(g);
    if (!enc) return false;
    bool failed = false;
    push_scopes(g);
    for (uint32_t y = 0, rows; !failed && y < h; y += rows) {
        rows = h - y < step ? h - y : step;
        uint8_t *mapped;
        WGPUBuffer staging = make_staging(g, (uint64_t)bpr * rows, &mapped);
        if (!staging) { failed = true; break; }
        for (uint32_t r = 0; r < rows; r++) memcpy(mapped + (size_t)r * bpr, rgba + (size_t)(y + r) * row, row);
        wgpuBufferUnmap(staging);
        WGPUTexelCopyBufferInfo src = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
        src.buffer = staging;
        src.layout.bytesPerRow = bpr;
        src.layout.rowsPerImage = rows;
        WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        dst.texture = tex;
        dst.origin.y = y;
        WGPUExtent3D ext = { w, rows, 1 };
        wgpuCommandEncoderCopyBufferToTexture(enc, &src, &dst, &ext);
        wgpuBufferRelease(staging);
    }
    WGPUCommandBuffer cb = (failed || is_device_lost(g)) ? NULL : wgpuCommandEncoderFinish(enc, NULL);
    wgpuCommandEncoderRelease(enc);
    pop_scopes(g, &failed);
    bool ok = cb && !failed && !is_device_lost(g);
    // Submitting now, not with the next frame, also frees what finished uploads held while a covered
    // window draws nothing.
    if (ok) wgpuQueueSubmit(g->queue, 1, &cb);
    if (cb) wgpuCommandBufferRelease(cb);
    return ok;
}

uint32_t ui_gpu_upload_image(UiGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    if (!g || !g->device || is_device_lost(g) || !rgba || w == 0 || h == 0 || w > g->max_dim || h > g->max_dim) return 0;
    if ((uint64_t)w * (uint64_t)h * 4u > len) return 0;
    uint32_t slot;
    if (image == 0) {
        slot = MAX_IMAGES;
        for (uint32_t i = 0; i < MAX_IMAGES; i++) {
            if (!g->images[i].tex) { slot = i; break; }
        }
        if (slot == MAX_IMAGES) return 0;
    } else {
        slot = image_index(image);
        if (slot == UINT32_MAX) return 0;
    }
    // New pixels of the same size go into the texture there is, behind the frames already on their way: videos.
    Image *known = &g->images[slot];
    if (known->tex && known->w == w && known->h == h) return fill_texture(g, known->tex, rgba, w, h) ? (image ? image : slot + 1) : 0;
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    td.size = (WGPUExtent3D){ w, h, 1 };
    td.format = WGPUTextureFormat_RGBA8UnormSrgb;
    bool failed = false;
    push_scopes(g);
    Image im = { .tex = wgpuDeviceCreateTexture(g->device, &td), .w = w, .h = h };
    im.view = im.tex ? wgpuTextureCreateView(im.tex, NULL) : NULL;
    WGPUBindGroupEntry be[2];
    memset(be, 0, sizeof(be));
    be[0].binding = 0; be[0].textureView = im.view;
    be[1].binding = 1; be[1].sampler = g->shared->linear;
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bgd.layout = g->shared->image_bgl; bgd.entryCount = 2; bgd.entries = be;
    im.group = im.view ? wgpuDeviceCreateBindGroup(g->device, &bgd) : NULL;
    pop_scopes(g, &failed);
    if (failed || !im.group || !fill_texture(g, im.tex, rgba, w, h)) { drop_image(&im); return 0; }
    drop_image(&g->images[slot]);
    g->images[slot] = im;
    return image ? image : slot + 1;
}

void ui_gpu_release_image(UiGpu *g, uint32_t image) {
    uint32_t slot = image_index(image);
    if (g && slot != UINT32_MAX) drop_image(&g->images[slot]);
}

// Draws 'count' image instances from 'first', one draw per run of instances naming the same image;
// an instance whose image is not uploaded draws nothing.
static void draw_images(UiGpu *g, WGPURenderPassEncoder rp, uint32_t first, uint32_t count) {
    if (count == 0) return;
    wgpuRenderPassEncoderSetPipeline(rp, g->pso->image);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g->frame_bg, 0, NULL);
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint32_t img = g->imgs[i].image;
        uint32_t j = i + 1;
        while (j < end && g->imgs[j].image == img) j++;
        uint32_t slot = image_index(img);
        if (slot != UINT32_MAX && g->images[slot].group) {
            wgpuRenderPassEncoderSetBindGroup(rp, 1, g->images[slot].group, 0, NULL);
            wgpuRenderPassEncoderDraw(rp, 6, j - i, 0, i);
        }
        i = j;
    }
}

static void draw(WGPURenderPassEncoder rp, WGPURenderPipeline pso, uint32_t first, uint32_t count) {
    if (count == 0) return;
    wgpuRenderPassEncoderSetPipeline(rp, pso);
    wgpuRenderPassEncoderDraw(rp, 6, count, 0, first);
}

// Coalesces contiguous runs of regular quads vs QUAD_VIBRANCY (kind == 1) hole punches while
// preserving exact painter's order.
static void draw_quads(UiGpu *g, WGPURenderPassEncoder rp, uint32_t first, uint32_t count) {
    if (count == 0) return;
    uint32_t i = first, end = first + count;
    while (i < end) {
        bool is_vib = g->quads[i].kind == 1u;
        uint32_t j = i + 1;
        while (j < end && (g->quads[j].kind == 1u) == is_vib) j++;
        WGPURenderPipeline p = is_vib ? pso_vibrancy(g) : g->pso->quad;
        if (p) {
            wgpuRenderPassEncoderSetPipeline(rp, p);
            wgpuRenderPassEncoderDraw(rp, 6, j - i, 0, i);
        }
        i = j;
    }
}

// Whether strokes[0..sn) can upload directly without partitioning: base before overlay, every clip
// slot valid, no overlay stroke cut off past cap, and non-decreasing draw bands within each layer.
static bool strokes_direct_banded(
    const StrokeInst *strokes, uint32_t sn, uint64_t stroke_count, uint32_t cap, uint32_t fb_cn,
    uint32_t *out_base, uint32_t *out_base_max_band, uint32_t base_mask[UI_BAND_MASK_WORDS],
    uint32_t *out_ov_max_band, uint32_t ov_mask[UI_BAND_MASK_WORDS]
) {
    uint32_t bm[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t om[UI_BAND_MASK_WORDS] = { 0 };
    bool seen_ov = false;
    uint32_t base = 0u, base_max = 0u, ov_max = 0u, prev_b = 0u;
    for (uint32_t i = 0u; i < sn; i++) {
        if (!clip_ok(strokes[i].meta[0], fb_cn)) return false;
        uint32_t b = ui_stroke_band(&strokes[i]);
        if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u) {
            if (!seen_ov) {
                seen_ov = true;
                prev_b = 0u;
            }
            if (b < prev_b) return false;
            prev_b = b;
            if (b > ov_max) ov_max = b;
            ui_band_mask_set(om, b);
        } else if (seen_ov) {
            return false;
        } else {
            if (b < prev_b) return false;
            prev_b = b;
            if (b > base_max) base_max = b;
            ui_band_mask_set(bm, b);
            base++;
        }
    }
    if (seen_ov && stroke_count > cap) return false;
    memcpy(base_mask, bm, sizeof(bm));
    memcpy(ov_mask, om, sizeof(om));
    *out_base = base;
    *out_base_max_band = base_max;
    *out_ov_max_band = ov_max;
    return true;
}

static uint32_t shape_layer_glyphs(
    UiText *text, const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len, bool overlay,
    GlyphInst *glyphs, uint32_t start,
    ClipRect *clips, uint32_t *cn, uint32_t fb_cn,
    uint32_t max_band, const uint32_t g_mask[UI_BAND_MASK_WORDS],
    uint32_t *g_first, uint32_t *g_count
) {
    if (max_band == 0u) {
        return ui_text_shape(text, runs, run_count, text_bytes, text_len, overlay,
            glyphs, start, MAX_GLYPHS, clips, cn, MAX_CLIPS, fb_cn);
    }
    memset(g_first, 0, (UI_MAX_DRAW_BAND + 1u) * sizeof(uint32_t));
    memset(g_count, 0, (UI_MAX_DRAW_BAND + 1u) * sizeof(uint32_t));
    uint32_t total = 0u;
    for (uint32_t b = ui_band_mask_next(g_mask, 0u); b <= UI_MAX_DRAW_BAND; b = ui_band_mask_next(g_mask, b + 1u)) {
        uint32_t pos = start + total;
        g_first[b] = pos;
        if (pos >= MAX_GLYPHS) break;
        uint32_t wrote = ui_text_shape_band(text, runs, run_count, text_bytes, text_len, overlay,
            glyphs, pos, MAX_GLYPHS, clips, cn, MAX_CLIPS, fb_cn, (int32_t)b);
        if (wrote > MAX_GLYPHS - pos) wrote = MAX_GLYPHS - pos;
        g_count[b] = wrote;
        total += wrote;
    }
    return total;
}

static void draw_layer(
    UiGpu *g, WGPURenderPassEncoder rp,
    uint32_t q_start, uint32_t q_count,
    uint32_t t_start, uint32_t t_count,
    uint32_t i_start, uint32_t i_count,
    const StrokeInst *s_src, uint32_t s_start, uint32_t s_count,
    uint32_t ig_start, uint32_t ig_count,
    uint32_t g_start, uint32_t g_count,
    uint32_t max_band, const uint32_t mask[UI_BAND_MASK_WORDS],
    const uint32_t ig_mask[UI_BAND_MASK_WORDS],
    const uint32_t *ig_first, const uint32_t *ig_count_by_band,
    const uint32_t g_mask[UI_BAND_MASK_WORDS],
    const uint32_t *g_first, const uint32_t *g_count_by_band
) {
    if (max_band == 0u) {
        draw_quads(g, rp, q_start, q_count);
        if (t_count) {
            WGPURenderPipeline tp = pso_tri(g);
            if (tp) {
                wgpuRenderPassEncoderSetPipeline(rp, tp);
                wgpuRenderPassEncoderDraw(rp, 3, t_count, 0, t_start);
            }
        }
        draw_images(g, rp, i_start, i_count);
        if (s_count) {
            WGPURenderPipeline sp = pso_stroke(g);
            if (sp) draw(rp, sp, s_start, s_count);
        }
        draw(rp, g->pso->glyph, ig_start, ig_count);
        draw(rp, g->pso->glyph, g_start, g_count);
        return;
    }
    uint32_t qi = q_start, qe = q_start + q_count;
    uint32_t ti = t_start, te = t_start + t_count;
    uint32_t ii = i_start, ie = i_start + i_count;
    uint32_t si = s_start, se = s_start + s_count;
    for (uint32_t b = ui_band_mask_next(mask, 0u); b <= UI_MAX_DRAW_BAND; b = ui_band_mask_next(mask, b + 1u)) {
        if (qi < qe) {
            uint32_t q_end = ui_quad_band_end(g->quads, qi, qe, b);
            draw_quads(g, rp, qi, q_end - qi);
            qi = q_end;
        }
        if (ti < te) {
            uint32_t t_end = ui_tri_band_end(g->tris, ti, te, b);
            if (t_end > ti) {
                WGPURenderPipeline tp = pso_tri(g);
                if (tp) {
                    wgpuRenderPassEncoderSetPipeline(rp, tp);
                    wgpuRenderPassEncoderDraw(rp, 3, t_end - ti, 0, ti);
                }
            }
            ti = t_end;
        }
        if (ii < ie) {
            uint32_t i_end = ui_image_band_end(g->imgs, ii, ie, b);
            draw_images(g, rp, ii, i_end - ii);
            ii = i_end;
        }
        if (si < se) {
            uint32_t s_end = ui_stroke_band_end(s_src, si, se, b);
            if (s_end > si) {
                WGPURenderPipeline sp = pso_stroke(g);
                if (sp) draw(rp, sp, si, s_end - si);
            }
            si = s_end;
        }
        if (ig_first && ui_band_mask_has(ig_mask, b)) {
            draw(rp, g->pso->glyph, ig_first[b], ig_count_by_band[b]);
        }
        if (ui_band_mask_has(g_mask, b)) {
            draw(rp, g->pso->glyph, g_first[b], g_count_by_band[b]);
        }
    }
}

void ui_gpu_set_icon_run_prefix(UiGpu *g, uint32_t count) {
    if (g) g->icon_run_prefix = count;
}

// Releasing an unpresented swapchain texture calls surface_discard, which aborts in wgpu-native
// when the parent device is lost; release the view and skip the texture release once lost (the
// intentionally abandoned handle is never called or dropped again, so its ErrorSink cannot fire).
static void release_unpresented_frame(UiGpu *g, WGPUTextureView view, WGPUTexture frame_tex) {
    if (g->headless || g->aside) return;
    if (view) wgpuTextureViewRelease(view);
    if (frame_tex && !probe_device_lost(g)) wgpuTextureRelease(frame_tex);
}

// The view this frame draws into: the offscreen target, or the swapchain's next texture. Retries
// once after reconfiguring when the swapchain reports Outdated or Lost.
static WGPUTextureView acquire(UiGpu *g, WGPUTexture *frame_tex) {
    *frame_tex = NULL;
    if (is_device_lost(g)) return NULL;
    if (g->headless || g->aside) return g->target_view;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (is_device_lost(g)) return NULL;
        WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
        wgpuSurfaceGetCurrentTexture(g->surface, &st);
        if (st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal ||
            st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
            if (st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) g->surface_ok = false;
            if (!st.texture) return NULL;
            *frame_tex = st.texture;
            WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
            vd.format = g->view_fmt;
            vd.dimension = WGPUTextureViewDimension_2D;
            vd.mipLevelCount = 1;
            vd.arrayLayerCount = 1;
            bool failed = false;
            push_scopes(g);
            WGPUTextureView view = wgpuTextureCreateView(st.texture, &vd);
            pop_scopes(g, &failed);
            if (failed || !view) {
                if (view) wgpuTextureViewRelease(view);
                return NULL;
            }
            return view;
        }
        release_unpresented_frame(g, NULL, st.texture);
        if (is_device_lost(g)) return NULL;
        if (st.status == WGPUSurfaceGetCurrentTextureStatus_Outdated ||
            st.status == WGPUSurfaceGetCurrentTextureStatus_Lost) {
            g->surface_ok = false;
            if (attempt == 0 && configure_targets(g)) continue;
        }
        return NULL;
    }
    return NULL;
}

static uint64_t present_elapsed_us(bool presented, uint64_t t0, uint64_t t1) {
    if (!presented) return 0uLL;
    uint64_t us = t1 > t0 ? (t1 - t0) / 1000uLL : 0uLL;
    return us > 0uLL ? us : 1uLL;
}

uint64_t ui_gpu_render_scene(
    UiGpu *g,
    const TriInst *tris, uint32_t tri_count,
    const QuadInst *quads, uint32_t quad_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt
) {
    if (!g) return 0;
    uint32_t ic_prefix = g->icon_run_prefix;
    g->icon_run_prefix = 0u;
    if (ic_prefix > run_count) ic_prefix = run_count;
    if (!g->device || is_device_lost(g) || !configure_targets(g)) return 0;
    bool sidebar = isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f;
    reserve_frame(g, (quads ? (uint64_t)quad_count : 0u) + sidebar, tris ? tri_count : 0u, strokes ? stroke_count : 0u);
    if (is_device_lost(g)) return 0;
    bool fresh = ui_text_begin_frame(g->text);

    uint32_t base_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t ov_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t base_max_band = 0u, ov_max_band = 0u;
    uint32_t prim_base_mask[UI_BAND_MASK_WORDS], prim_ov_mask[UI_BAND_MASK_WORDS];

    // Quads in two layers, the base window then the modal overlay, behind a sidebar backing where
    // the Mac would show its vibrancy view (band 0).
    uint32_t qn = 0u;
    if (sidebar) {
        QuadInst bg;
        memset(&bg, 0, sizeof(bg));
        bg.rect = (blood_f32x4){ 0.0f, 0.0f, sidebar_w_pt, (float)g->height_pt };
        bg.fill = (blood_f16x4){ (_Float16)0.00913f, (_Float16)0.00913f, (_Float16)0.01033f, (_Float16)1.0f };
        g->quads[qn++] = bg;
        ui_band_mask_set(base_mask, 0u);
    }
    // The frame's own clips take slots 0..fb_cn; the clips ui_text_shape appends for TextRuns
    // follow them, so neither overwrites the other.
    uint32_t fb_cn = clips ? (clip_count < MAX_CLIPS ? clip_count : MAX_CLIPS) : 0u;
    if (fb_cn > 0u) memcpy(g->clips, clips, (size_t)fb_cn * sizeof(ClipRect));

    uint32_t part_base_q = 0u, ov_q = 0u, base_q_max = 0u, ov_q_max = 0u;
    uint32_t q_cap = (g->quad_cap > qn) ? (g->quad_cap - qn) : 0u;
    ui_partition_quads_banded(quads, quad_count, fb_cn, g->quads + qn, q_cap,
        &part_base_q, &base_q_max, prim_base_mask, &ov_q, &ov_q_max, prim_ov_mask);
    uint32_t base_q = qn + part_base_q;
    qn = base_q + ov_q;
    ui_band_mask_or(base_mask, prim_base_mask);
    ui_band_mask_or(ov_mask, prim_ov_mask);
    if (base_q_max > base_max_band) base_max_band = base_q_max;
    if (ov_q_max > ov_max_band) ov_max_band = ov_q_max;

    uint32_t base_i = 0u, ov_i = 0u, base_i_max = 0u, ov_i_max = 0u;
    ui_partition_images_banded(images, image_count, fb_cn, g->imgs, MAX_IMAGE_INSTS,
        &base_i, &base_i_max, prim_base_mask, &ov_i, &ov_i_max, prim_ov_mask);
    uint32_t in_n = base_i + ov_i;
    ui_band_mask_or(base_mask, prim_base_mask);
    ui_band_mask_or(ov_mask, prim_ov_mask);
    if (base_i_max > base_max_band) base_max_band = base_i_max;
    if (ov_i_max > ov_max_band) ov_max_band = ov_i_max;

    // Partition canvas strokes into base layer and modal overlay (meta[2] & UI_STROKE_OVERLAY).
    // paint_live already emits base strokes before overlay strokes, each naming one of the frame's
    // clips, so when bands are also non-decreasing we upload directly; otherwise fall back to
    // ui_partition_strokes_banded into a lazily allocated split buffer.
    uint32_t sn = strokes ? (stroke_count < g->stroke_cap ? stroke_count : g->stroke_cap) : 0u;
    uint32_t base_s = 0u, ov_s = 0u, base_s_max = 0u, ov_s_max = 0u;
    bool strokes_sorted = true;
    if (sn > 0u) {
        strokes_sorted = strokes_direct_banded(strokes, sn, stroke_count, g->stroke_cap, fb_cn,
            &base_s, &base_s_max, prim_base_mask, &ov_s_max, prim_ov_mask);
        if (strokes_sorted) {
            ov_s = sn - base_s;
            ui_band_mask_or(base_mask, prim_base_mask);
            ui_band_mask_or(ov_mask, prim_ov_mask);
            if (base_s_max > base_max_band) base_max_band = base_s_max;
            if (ov_s_max > ov_max_band) ov_max_band = ov_s_max;
        } else {
            if (!g->strokes) g->strokes = calloc(g->stroke_cap, sizeof(StrokeInst));
            if (g->strokes) {
                ui_partition_strokes_banded(strokes, stroke_count, fb_cn, g->strokes, g->stroke_cap,
                    &base_s, &base_s_max, prim_base_mask, &ov_s, &ov_s_max, prim_ov_mask);
                sn = base_s + ov_s;
                ui_band_mask_or(base_mask, prim_base_mask);
                ui_band_mask_or(ov_mask, prim_ov_mask);
                if (base_s_max > base_max_band) base_max_band = base_s_max;
                if (ov_s_max > ov_max_band) ov_max_band = ov_s_max;
            } else {
                sn = 0u;
                base_s = 0u;
                ov_s = 0u;
            }
        }
    }

    uint32_t tn = 0u, base_t = 0u, ov_t = 0u, base_t_max = 0u, ov_t_max = 0u;
    if (tris && tri_count > 0u) {
        if (!g->tris) g->tris = calloc(g->tri_cap, sizeof(TriInst));
        if (!g->tris) return 0;
        ui_partition_tris_banded(tris, tri_count, fb_cn, g->tris, g->tri_cap,
            &base_t, &base_t_max, prim_base_mask, &ov_t, &ov_t_max, prim_ov_mask);
        tn = base_t + ov_t;
        ui_band_mask_or(base_mask, prim_base_mask);
        ui_band_mask_or(ov_mask, prim_ov_mask);
        if (base_t_max > base_max_band) base_max_band = base_t_max;
        if (ov_t_max > ov_max_band) ov_max_band = ov_t_max;
    }

    uint32_t base_ig_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t ov_ig_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t base_g_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t ov_g_mask[UI_BAND_MASK_WORDS] = { 0 };
    if (runs && run_count > 0u && text_bytes) {
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            uint32_t b = ui_run_band(tr);
            bool is_ic = i < ic_prefix;
            if ((tr->align & UI_RUN_OVERLAY) != 0u) {
                ui_band_mask_set(is_ic ? ov_ig_mask : ov_g_mask, b);
                if (b > ov_max_band) ov_max_band = b;
            } else {
                ui_band_mask_set(is_ic ? base_ig_mask : base_g_mask, b);
                if (b > base_max_band) base_max_band = b;
            }
        }
        ui_band_mask_or(base_mask, base_ig_mask);
        ui_band_mask_or(base_mask, base_g_mask);
        ui_band_mask_or(ov_mask, ov_ig_mask);
        ui_band_mask_or(ov_mask, ov_g_mask);
    }

    uint32_t base_g_first[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_g_count[UI_MAX_DRAW_BAND + 1u];
    uint32_t ov_g_first[UI_MAX_DRAW_BAND + 1u];
    uint32_t ov_g_count[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_ig_first[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_ig_count[UI_MAX_DRAW_BAND + 1u];
    uint32_t ov_ig_first[UI_MAX_DRAW_BAND + 1u];
    uint32_t ov_ig_count[UI_MAX_DRAW_BAND + 1u];
    // Shape caller TextRuns before lowered icon runs so caller text always keeps MAX_GLYPHS
    // priority; draw_layer emits the icon glyph ranges ahead of caller glyphs in each band.
    const TextRun *caller_runs = runs ? (runs + ic_prefix) : NULL;
    uint32_t caller_rn = run_count - ic_prefix;
    uint32_t cn, base_g, ov_g, base_ig, ov_ig;
    // When earlier frames' glyphs leave no room for this one's, start the atlas over and shape the
    // whole frame again: nothing of it is uploaded yet. A frame too big for an empty atlas draws
    // what fits, since another try would end the same way.
    do {
        cn = fb_cn;
        base_g = shape_layer_glyphs(g->text, caller_runs, caller_rn, text_bytes, text_len, false,
            g->glyphs, 0u, g->clips, &cn, fb_cn, base_max_band, base_g_mask,
            base_max_band ? base_g_first : NULL, base_max_band ? base_g_count : NULL);
        ov_g = shape_layer_glyphs(g->text, caller_runs, caller_rn, text_bytes, text_len, true,
            g->glyphs, base_g, g->clips, &cn, fb_cn, ov_max_band, ov_g_mask,
            ov_max_band ? ov_g_first : NULL, ov_max_band ? ov_g_count : NULL);
        base_ig = ov_ig = 0u;
        if (ic_prefix > 0u && runs) {
            base_ig = shape_layer_glyphs(g->text, runs, ic_prefix, text_bytes, text_len, false,
                g->glyphs, base_g + ov_g, g->clips, &cn, fb_cn, base_max_band, base_ig_mask,
                base_max_band ? base_ig_first : NULL, base_max_band ? base_ig_count : NULL);
            ov_ig = shape_layer_glyphs(g->text, runs, ic_prefix, text_bytes, text_len, true,
                g->glyphs, base_g + ov_g + base_ig, g->clips, &cn, fb_cn, ov_max_band, ov_ig_mask,
                ov_max_band ? ov_ig_first : NULL, ov_max_band ? ov_ig_count : NULL);
        }
    } while (!fresh && (fresh = ui_text_begin_frame(g->text)));
    uint32_t gn = base_g + ov_g + base_ig + ov_ig;
    uint32_t upload_cn = cn;
    if (cn < g->prev_clip_count) {
        memset(g->clips + cn, 0, (size_t)(g->prev_clip_count - cn) * sizeof(ClipRect));
        upload_cn = g->prev_clip_count;
    }

    if (is_device_lost(g) || (!g->headless && probe_device_lost(g))) return 0;
    uint64_t t0 = now_ns();

    WGPUTexture frame_tex = NULL;
    WGPUTextureView view = acquire(g, &frame_tex);
    if (!view) {
        release_unpresented_frame(g, NULL, frame_tex);
        return 0;
    }

    // Scope the fixed-size QueueWrite calls after acquire so repeated Timeout/Occluded frames
    // never accumulate pending_writes staging buffers; OOM or loss here latches device_lost.
    bool failed = false;
    push_scopes(g);
    uint32_t dy0 = 0, dy1 = 0;
    if (ui_text_take_dirty(g->text, &dy0, &dy1)) {
        WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        dst.texture = g->atlas_tex;
        dst.origin = (WGPUOrigin3D){ 0, dy0, 0 };
        WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        lay.bytesPerRow = UI_ATLAS_DIM;
        lay.rowsPerImage = dy1 - dy0;
        WGPUExtent3D ext = { UI_ATLAS_DIM, dy1 - dy0, 1 };
        wgpuQueueWriteTexture(g->queue, &dst, ui_text_atlas(g->text) + (size_t)dy0 * UI_ATLAS_DIM, (size_t)(dy1 - dy0) * UI_ATLAS_DIM, &lay, &ext);
    }
    uint32_t cdim = 0;
    const uint8_t *color = ui_text_take_color(g->text, &cdim, &dy0, &dy1);
    if (color) {
        WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        dst.texture = g->color_tex;
        dst.origin = (WGPUOrigin3D){ 0, dy0, 0 };
        WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        lay.bytesPerRow = cdim * 4u;
        lay.rowsPerImage = dy1 - dy0;
        WGPUExtent3D ext = { cdim, dy1 - dy0, 1 };
        wgpuQueueWriteTexture(g->queue, &dst, color + (size_t)dy0 * cdim * 4u, (size_t)(dy1 - dy0) * cdim * 4u, &lay, &ext);
    }
    FrameUniforms u = { .viewport_pt = { (float)g->px_w / g->scale, (float)g->px_h / g->scale }, .scale = g->scale, .frame_ix = g->frame_ix++ };
    wgpuQueueWriteBuffer(g->queue, g->uni_buf, 0, &u, sizeof(u));
    if (in_n) wgpuQueueWriteBuffer(g->queue, g->image_buf, 0, g->imgs, (size_t)in_n * sizeof(ImageInst));
    if (gn) wgpuQueueWriteBuffer(g->queue, g->glyph_buf, 0, g->glyphs, (size_t)gn * sizeof(GlyphInst));
    if (upload_cn) wgpuQueueWriteBuffer(g->queue, g->clip_buf, 0, g->clips, (size_t)upload_cn * sizeof(ClipRect));
    pop_scopes(g, &failed);
    if (failed) {
        release_unpresented_frame(g, view, frame_tex);
        mark_device_lost(g);
        return 0;
    }
    g->prev_clip_count = cn;

    WGPUCommandEncoder enc = create_encoder_checked(g);
    if (!enc) {
        release_unpresented_frame(g, view, frame_tex);
        return 0;
    }
    failed = false;
    push_scopes(g);
    // After the small fixed-size writes above, which cannot fail safely, so these never starve them.
    const StrokeInst *s_src = strokes_sorted ? strokes : g->strokes;
    if (qn && !upload_instances(g, enc, g->quad_buf, g->quads, (size_t)qn * sizeof(QuadInst), "quads")) base_q = ov_q = 0u;
    if (tn && !upload_instances(g, enc, g->tri_buf, g->tris, (size_t)tn * sizeof(TriInst), "triangles")) base_t = ov_t = 0u;
    if (sn && !upload_instances(g, enc, g->stroke_buf, s_src, (size_t)sn * sizeof(StrokeInst), "strokes")) base_s = ov_s = 0u;
    if (is_device_lost(g)) {
        wgpuCommandEncoderRelease(enc);
        pop_scopes(g, &failed);
        release_unpresented_frame(g, view, frame_tex);
        return 0;
    }

    bool transparent = g->alpha_mode == WGPUCompositeAlphaMode_Premultiplied ||
                       g->alpha_mode == WGPUCompositeAlphaMode_Inherit;
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = view;
    ca.loadOp = WGPULoadOp_Clear;
    ca.storeOp = WGPUStoreOp_Store;
    ca.clearValue = (transparent || g->post_next) ? (WGPUColor){0}
        : g->theme_light
            ? (WGPUColor){ 236.0 / 255.0, 236.0 / 255.0, 236.0 / 255.0, 1.0 }
            : (WGPUColor){ 22.0 / 255.0, 22.0 / 255.0, 24.0 / 255.0, 1.0 };
    WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rpd.colorAttachmentCount = 1;
    rpd.colorAttachments = &ca;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
    if (!rp) {
        wgpuCommandEncoderRelease(enc);
        pop_scopes(g, &failed);
        release_unpresented_frame(g, view, frame_tex);
        return 0;
    }
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g->frame_bg, 0, NULL);
    draw_layer(g, rp, 0u, base_q, 0u, base_t, 0u, base_i, s_src, 0u, base_s,
        base_g + ov_g, base_ig, 0u, base_g,
        base_max_band, base_mask, base_ig_mask,
        (ic_prefix && base_max_band) ? base_ig_first : NULL, (ic_prefix && base_max_band) ? base_ig_count : NULL,
        base_g_mask,
        base_max_band ? base_g_first : NULL, base_max_band ? base_g_count : NULL);
    draw_layer(g, rp, base_q, ov_q, base_t, ov_t, base_i, ov_i, s_src, base_s, ov_s,
        base_g + ov_g + base_ig, ov_ig, base_g, ov_g,
        ov_max_band, ov_mask, ov_ig_mask,
        (ic_prefix && ov_max_band) ? ov_ig_first : NULL, (ic_prefix && ov_max_band) ? ov_ig_count : NULL,
        ov_g_mask,
        ov_max_band ? ov_g_first : NULL, ov_max_band ? ov_g_count : NULL);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
    if (g->capture && !g->headless && !g->aside && !is_device_lost(g) && ensure_target(g)) {
        WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT, to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        from.texture = frame_tex;
        to.texture = g->target_tex;
        WGPUExtent3D ext = { g->px_w, g->px_h, 1 };
        wgpuCommandEncoderCopyTextureToTexture(enc, &from, &to, &ext);
    }
    if (g->post_next && !is_device_lost(g)) {
        UiLinuxPostPass fn = g->post_next;
        void *ctx = g->post_ctx;
        g->post_next = NULL;
        g->post_ctx = NULL;
        fn(ctx, g->device, enc, g->target_tex, g->px_w, g->px_h);
    }
    WGPUCommandBuffer cb = is_device_lost(g) ? NULL : wgpuCommandEncoderFinish(enc, NULL);
    wgpuCommandEncoderRelease(enc);
    pop_scopes(g, &failed);
    if (!cb || failed || is_device_lost(g)) {
        if (cb) wgpuCommandBufferRelease(cb);
        release_unpresented_frame(g, view, frame_tex);
        return 0;
    }
    wgpuQueueSubmit(g->queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    bool presented = true;
    if (!g->headless && !g->aside) {
        if (is_device_lost(g)) {
            presented = false;
            g->surface_ok = false;
            release_unpresented_frame(g, view, frame_tex);
        } else {
            presented = wgpuSurfacePresent(g->surface) == WGPUStatus_Success;
            if (presented) {
                wgpuTextureViewRelease(view);
                wgpuTextureRelease(frame_tex);
            } else {
                g->surface_ok = false;
                // wgpuSurfacePresent returns Error without firing deviceLostCallbackInfo on a lost
                // device; release_unpresented_frame probes before releasing the texture so
                // surface_discard cannot abort.
                release_unpresented_frame(g, view, frame_tex);
            }
        }
    }
    uint64_t t1 = now_ns();
    if (!is_device_lost(g)) wgpuDevicePoll(g->device, g->headless, NULL);
    return present_elapsed_us(presented, t0, t1);
}

// PNG writing without a PNG library: rows filtered Sub (1), wrapped in single-block fixed-Huffman
// deflate (falling back to stored blocks when incompressible), so the bytes need no external zlib.
static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool write_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t head[8];
    put_be32(head, len);
    memcpy(head + 4, type, 4);
    uint32_t crc = crc32_of(crc32_of(0, head + 4, 4), data, len);
    uint8_t tail[4];
    put_be32(tail, crc);
    return fwrite(head, 1, 8, fp) == 8 && (len == 0 || fwrite(data, 1, len, fp) == len) && fwrite(tail, 1, 4, fp) == 4;
}

typedef struct {
    uint8_t *out;
    size_t   cap;
    size_t   len;
    uint32_t bits;
    uint32_t nbits;
    bool     full;
} PngBitW;

static void png_bw_put(PngBitW *bw, uint32_t val, uint32_t n) {
    if (bw->full) return;
    bw->bits |= val << bw->nbits;
    bw->nbits += n;
    while (bw->nbits >= 8u) {
        if (bw->len >= bw->cap) { bw->full = true; bw->nbits = 0u; bw->bits = 0u; return; }
        bw->out[bw->len++] = (uint8_t)bw->bits;
        bw->bits >>= 8u;
        bw->nbits -= 8u;
    }
}

static void png_bw_huff(PngBitW *bw, uint32_t code, uint32_t n) {
    uint32_t rev = 0u;
    for (uint32_t i = 0u; i < n; i++) rev = (rev << 1u) | ((code >> i) & 1u);
    png_bw_put(bw, rev, n);
}

static void png_bw_sym(PngBitW *bw, uint32_t sym) {
    if (sym <= 143u)      png_bw_huff(bw, 0x30u + sym, 8u);
    else if (sym <= 255u) png_bw_huff(bw, 0x190u + (sym - 144u), 9u);
    else if (sym <= 279u) png_bw_huff(bw, sym - 256u, 7u);
    else                  png_bw_huff(bw, 0xC0u + (sym - 280u), 8u);
}

static uint32_t adler32_of(const uint8_t *p, size_t n) {
    uint32_t a = 1u, b = 0u;
    size_t i = 0u;
    while (i < n) {
        size_t chunk = n - i;
        if (chunk > 5552u) chunk = 5552u;
        for (size_t k = 0u; k < chunk; k++) { a += p[i + k]; b += a; }
        a %= 65521u;
        b %= 65521u;
        i += chunk;
    }
    return (b << 16u) | a;
}

// Single-block RFC 1950/1951 fixed-Huffman LZ77 deflate; keeps zero extra shared-library deps
// (no libz/libpng link entry). Returns 0 if cap is reached or hash allocation fails.
static size_t zlib_deflate_fixed(const uint8_t *src, size_t n, uint8_t *out, size_t cap, uint32_t adler) {
    static const uint16_t lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    enum { HASH_BITS = 14, HASH_SIZE = 1 << HASH_BITS, HASH_MASK = HASH_SIZE - 1 };
    if (cap < 10u) return 0u;
    uint32_t *ht = calloc((size_t)HASH_SIZE, sizeof(uint32_t));
    if (!ht) return 0u;
    out[0] = 0x78u;
    out[1] = 0x01u;
    PngBitW bw = { .out = out + 2, .cap = cap - 6u };
    png_bw_put(&bw, 3u, 3u); // BFINAL=1, BTYPE=01 (fixed Huffman)
    size_t i = 0u;
    while (i < n && !bw.full) {
        size_t best_len = 0u, best_dist = 0u;
        if (i + 3u <= n) {
            uint32_t h = ((uint32_t)src[i] << 16u) | ((uint32_t)src[i + 1u] << 8u) | src[i + 2u];
            h = (h * 0x1E35A7BDu) >> (32u - HASH_BITS);
            uint32_t prev1 = ht[h & HASH_MASK];
            ht[h & HASH_MASK] = (uint32_t)(i + 1u); // 1-based so 0 marks empty; n <= 0x7FFFFFFF
            if (prev1 > 0u) {
                size_t p = (size_t)(prev1 - 1u);
                size_t dist = i - p;
                if (dist >= 1u && dist <= 32768u &&
                    src[p] == src[i] && src[p + 1u] == src[i + 1u] && src[p + 2u] == src[i + 2u]) {
                    size_t lim = n - i;
                    if (lim > 258u) lim = 258u;
                    size_t ml = 3u;
                    while (ml < lim && src[p + ml] == src[i + ml]) ml++;
                    best_len = ml;
                    best_dist = dist;
                }
            }
        }
        if (best_len >= 3u) {
            uint32_t li = 0u;
            while (li < 28u && best_len >= (size_t)lbase[li + 1u]) li++;
            png_bw_sym(&bw, 257u + li);
            if (lext[li]) png_bw_put(&bw, (uint32_t)(best_len - lbase[li]), lext[li]);
            uint32_t di = 0u;
            while (di < 29u && best_dist >= (size_t)dbase[di + 1u]) di++;
            png_bw_huff(&bw, di, 5u);
            if (dext[di]) png_bw_put(&bw, (uint32_t)(best_dist - dbase[di]), dext[di]);
            i += best_len;
        } else {
            png_bw_sym(&bw, src[i++]);
        }
    }
    free(ht);
    png_bw_sym(&bw, 256u);
    if (bw.nbits > 0u) png_bw_put(&bw, 0u, 8u - bw.nbits);
    if (bw.full) return 0u;
    size_t total = 2u + bw.len;
    put_be32(out + total, adler);
    return total + 4u;
}

static bool write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || w == 0u || h == 0u || (size_t)w > (SIZE_MAX - 1u) / 4u) return false;
    size_t bpr = (size_t)w * 4u;
    size_t row = bpr + 1u;
    if ((size_t)h > SIZE_MAX / row) return false;
    size_t raw_len = row * (size_t)h;
    if (raw_len > 0x7FFFFFFFu) return false;
    size_t blocks = (raw_len + 65534u) / 65535u;
    size_t z_cap = 2u + raw_len + blocks * 5u + 4u;
    if (z_cap > 0x7FFFFFFFu) return false;
    uint8_t *raw = malloc(raw_len);
    uint8_t *z = malloc(z_cap);
    if (!raw || !z) { free(raw); free(z); return false; }
    // PNG Sub filter (1): turns flat UI fills and horizontal gradients into zero runs.
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * bpr;
        dst[0] = 1u;
        for (size_t x = 0u; x < bpr; x++) {
            dst[1u + x] = (uint8_t)(src[x] - (x >= 4u ? src[x - 4u] : 0u));
        }
    }
    uint32_t adler = adler32_of(raw, raw_len);
    size_t o = zlib_deflate_fixed(raw, raw_len, z, z_cap, adler);
    if (o == 0u) {
        z[0] = 0x78u;
        z[1] = 0x01u;
        o = 2u;
        size_t left = raw_len, pos = 0u;
        while (left > 0u) {
            uint16_t n = (uint16_t)(left > 65535u ? 65535u : left);
            z[o++] = left <= 65535u ? 1u : 0u;
            uint16_t nn = (uint16_t)~n;
            z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8u);
            z[o++] = (uint8_t)nn; z[o++] = (uint8_t)(nn >> 8u);
            memcpy(z + o, raw + pos, n);
            o += n;
            pos += n;
            left -= n;
        }
        put_be32(z + o, adler);
        o += 4u;
    }
    free(raw);
    FILE *fp = fopen(path, "wb");
    bool ok = fp != NULL;
    if (ok) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        uint8_t ihdr[13];
        put_be32(ihdr, w);
        put_be32(ihdr + 4, h);
        ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
        static const uint8_t srgb_intent[1] = { 0 }; // Perceptual sRGB
        ok = fwrite(sig, 1, 8, fp) == 8 && write_chunk(fp, "IHDR", ihdr, 13) &&
             write_chunk(fp, "sRGB", srgb_intent, 1) &&
             write_chunk(fp, "IDAT", z, (uint32_t)o) && write_chunk(fp, "IEND", NULL, 0);
        ok = fclose(fp) == 0 && ok;
    }
    free(z);
    return ok;
}

UiText *ui_gpu_text(UiGpu *g) {
    return g ? g->text : NULL;
}

static void drop_readback_buf(UiGpu *g) {
    if (g->readback_buf) {
        wgpuBufferRelease(g->readback_buf);
        g->readback_buf = NULL;
    }
    g->readback_cap = 0uLL;
}

// Grows the headless readback buffer under its own scopes so a failed allocation never finishes
// an invalid command buffer (which wgpu-native retains until teardown if never submitted).
static bool ensure_readback_buf(UiGpu *g, uint64_t stage_total) {
    if (g->readback_buf && g->readback_cap >= stage_total) return true;
    drop_readback_buf(g);
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    bd.size = stage_total;
    bool failed = false;
    push_scopes(g);
    g->readback_buf = wgpuDeviceCreateBuffer(g->device, &bd);
    pop_scopes(g, &failed);
    if (failed || !g->readback_buf) { drop_readback_buf(g); return false; }
    g->readback_cap = stage_total;
    return true;
}

// Reads `rows` rows of the headless target, from row y, into dst as tight BGRA.
static bool read_rows(UiGpu *g, uint8_t *dst, uint32_t y, uint32_t rows) {
    if (is_device_lost(g)) return false;
    uint32_t bpr = copy_row_bytes(g->px_w);
    uint64_t stage_total = (uint64_t)bpr * rows;
    if (!ensure_readback_buf(g, stage_total)) return false;
    WGPUCommandEncoder enc = create_encoder_checked(g);
    if (!enc) { drop_readback_buf(g); return false; }
    bool failed = false;
    push_scopes(g);
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src.texture = g->target_tex;
    src.origin.y = y;
    WGPUTexelCopyBufferInfo cpy = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    cpy.buffer = g->readback_buf;
    cpy.layout.bytesPerRow = bpr;
    cpy.layout.rowsPerImage = rows;
    WGPUExtent3D ext = { g->px_w, rows, 1 };
    wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &cpy, &ext);
    WGPUCommandBuffer cb = is_device_lost(g) ? NULL : wgpuCommandEncoderFinish(enc, NULL);
    wgpuCommandEncoderRelease(enc);
    pop_scopes(g, &failed);
    bool ok = cb && !failed && !is_device_lost(g);
    if (ok) wgpuQueueSubmit(g->queue, 1, &cb);
    if (cb) wgpuCommandBufferRelease(cb);
    if (!ok) { drop_readback_buf(g); return false; }

    MapWait *mw = calloc(1, sizeof(*mw));
    if (!mw) { drop_readback_buf(g); return false; }
    atomic_init(&mw->refs, 2u);
    atomic_init(&mw->done, false);
    mw->buf = g->readback_buf;
    mw->lost = device_lost_retain(g->device_lost);
    WGPUBufferMapCallbackInfo mci = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    mci.mode = WGPUCallbackMode_AllowSpontaneous;
    mci.callback = on_map;
    mci.userdata1 = mw;
    bool map_failed = false;
    push_scopes(g);
    wgpuBufferMapAsync(g->readback_buf, WGPUMapMode_Read, 0, (size_t)stage_total, mci);
    pop_scopes(g, &map_failed);
    if (map_failed && !atomic_load_explicit(&mw->done, memory_order_acquire)) {
        wgpuInstanceProcessEvents(g->instance);
    }
    if (!map_failed && !atomic_load_explicit(&mw->done, memory_order_acquire) && !is_device_lost(g)) {
        wgpuDevicePoll(g->device, true, NULL);
    }
    for (int i = 0; i < 64 && !map_failed && !atomic_load_explicit(&mw->done, memory_order_acquire) && !is_device_lost(g); i++) {
        wgpuInstanceProcessEvents(g->instance);
        if (!atomic_load_explicit(&mw->done, memory_order_acquire) && !is_device_lost(g)) {
            wgpuDevicePoll(g->device, true, NULL);
        }
    }
    if (!atomic_load_explicit(&mw->done, memory_order_acquire)) {
        // Timed out with map still pending: detach readback_buf into mw so the late callback
        // unmaps (if mapped) and releases it safely without UAF or poisoning future readbacks.
        g->readback_buf = NULL;
        g->readback_cap = 0uLL;
        map_wait_release(mw);
        return false;
    }
    WGPUMapAsyncStatus map_st = mw->status;
    mw->buf = NULL; // caller retains ownership of g->readback_buf
    map_wait_release(mw);
    if (map_failed || map_st != WGPUMapAsyncStatus_Success) {
        drop_readback_buf(g);
        return false;
    }

    const uint8_t *mapped = wgpuBufferGetConstMappedRange(g->readback_buf, 0, (size_t)stage_total);
    if (!mapped) {
        wgpuBufferUnmap(g->readback_buf);
        drop_readback_buf(g);
        return false;
    }

    bool bgra = g->view_fmt == WGPUTextureFormat_BGRA8Unorm;
    size_t tight_bpr = (size_t)g->px_w * 4u;
    if (bgra && bpr == tight_bpr) {
        memcpy(dst, mapped, tight_bpr * rows);
    } else if (bgra) {
        for (uint32_t r = 0; r < rows; r++) {
            memcpy(dst + r * tight_bpr, mapped + (size_t)r * bpr, tight_bpr);
        }
    } else {
        for (uint32_t r = 0; r < rows; r++) {
            const uint8_t *srow = mapped + (size_t)r * bpr;
            uint8_t *drow = dst + r * tight_bpr;
            for (uint32_t x = 0; x < g->px_w; x++) {
                const uint8_t *sp = srow + (size_t)x * 4u;
                uint8_t *dp = drow + (size_t)x * 4u;
                dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = sp[3];
            }
        }
    }
    wgpuBufferUnmap(g->readback_buf);
    return true;
}

static void drop_target(UiGpu *g) {
    if (g->target_view) wgpuTextureViewRelease(g->target_view);
    if (g->target_tex) wgpuTextureRelease(g->target_tex);
    g->target_view = NULL;
    g->target_tex = NULL;
    g->target_w = g->target_h = 0u;
}

void ui_gpu_draw_aside(UiGpu *g, bool on) {
    if (!g || g->headless || g->aside == on) return;
    // A screenshot may have left one in the format of the surface.
    if (on) drop_target(g);
    g->aside = on;
}

void ui_gpu_drop_offscreen(UiGpu *g) {
    if (g && !g->headless) drop_target(g);
}

uint64_t ui_gpu_read_pixels(UiGpu *g, uint8_t *dst, uint64_t dst_cap) {
    if (!g || !g->device || is_device_lost(g) || !g->target_tex || g->target_w != g->px_w || g->target_h != g->px_h) return 0uLL;
    if (dst_cap == 0uLL) {
        return ((uint64_t)g->px_w << 32) | (uint64_t)g->px_h;
    }
    if (!dst) return 0uLL;
    uint64_t tight_bpr = (uint64_t)g->px_w * 4uLL;
    if ((uint64_t)g->px_h > UINT64_MAX / tight_bpr) return 0uLL;
    uint64_t tight_total = tight_bpr * (uint64_t)g->px_h;
    if (dst_cap < tight_total || tight_total > (uint64_t)SIZE_MAX) return 0uLL;

    uint32_t step = copy_rows(g, copy_row_bytes(g->px_w), g->px_h);
    if (step == 0u) return 0uLL;
    for (uint32_t y = 0, rows; y < g->px_h; y += rows) {
        rows = g->px_h - y < step ? g->px_h - y : step;
        if (!read_rows(g, dst + (size_t)y * (size_t)tight_bpr, y, rows)) return 0uLL;
    }
    return tight_total;
}

bool ui_gpu_save_png(UiGpu *g, const char *path) {
    if (!g || is_device_lost(g) || !path) return false;
    if (!g->headless && !g->capture && g->can_capture) {
        // The next frame leaves a copy.
        g->capture = true;
        g->surface_ok = false;
        return false;
    }
    if (!g->target_tex) return false;
    uint64_t tight_bpr = (uint64_t)g->px_w * 4uLL;
    if ((uint64_t)g->px_h > UINT64_MAX / tight_bpr) return false;
    uint64_t total = tight_bpr * (uint64_t)g->px_h;
    if (total > (uint64_t)SIZE_MAX) return false;
    uint8_t *px = malloc((size_t)total);
    if (!px) return false;
    if (ui_gpu_read_pixels(g, px, total) != total) {
        free(px);
        return false;
    }
    // Tight premultiplied BGRA in sRGB becomes straight RGBA.
    for (size_t i = 0; i < (size_t)total; i += 4u) {
        uint32_t a = px[i + 3u], half = a / 2u;
        uint32_t rgb[3] = { px[i + 2u], px[i + 1u], px[i] };
        for (size_t k = 0; k < 3u; k++) {
            uint32_t v = a == 0u ? 0u : (rgb[k] * 255u + half) / a;
            px[i + k] = (uint8_t)(v > 255u ? 255u : v);
        }
    }
    bool ok = write_png(path, px, g->px_w, g->px_h);
    free(px);
    return ok;
}

void ui_gpu_destroy(UiGpu *g) {
    if (!g) return;
    // Let every submitted frame finish before its buffers and textures go away.
    if (g->device && !is_device_lost(g)) wgpuDevicePoll(g->device, true, NULL);
    // The swapchain is the device's and the queue's: unconfigure it before either is released, or
    // wgpu destroys a surface that still points at them.
    if (g->surface && g->surface_configured) wgpuSurfaceUnconfigure(g->surface);
    for (uint32_t i = 0; i < MAX_IMAGES + UI_MAX_EXTERNAL; i++) drop_image(&g->images[i]);
    ui_text_destroy(g->text);
    free(g->tris);
    if (g->tri_buf) wgpuBufferRelease(g->tri_buf);
    free(g->quads); free(g->glyphs); free(g->clips); free(g->strokes); free(g->imgs);
    if (g->readback_buf) wgpuBufferRelease(g->readback_buf);
    if (g->target_view) wgpuTextureViewRelease(g->target_view);
    if (g->target_tex) wgpuTextureRelease(g->target_tex);
    if (g->frame_bg) wgpuBindGroupRelease(g->frame_bg);
    if (g->atlas_view) wgpuTextureViewRelease(g->atlas_view);
    if (g->atlas_tex) wgpuTextureRelease(g->atlas_tex);
    WGPUBuffer bufs[6] = { g->uni_buf, g->quad_buf, g->glyph_buf, g->clip_buf, g->stroke_buf, g->image_buf };
    for (int i = 0; i < 6; i++) if (bufs[i]) wgpuBufferRelease(bufs[i]);
    if (g->color_view) wgpuTextureViewRelease(g->color_view);
    if (g->color_tex) wgpuTextureRelease(g->color_tex);
    if (g->surface) wgpuSurfaceRelease(g->surface);
    device_lost_release(g->device_lost);
    g->device_lost = NULL;
    if (g->shared) release_shared(g->shared);
    if (g->instance) release_instance();
    free(g);
}

uint64_t ui_gpu_render(
    UiGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt
) {
    return ui_gpu_render_scene(g, NULL, 0, quads, quad_count, runs, run_count, text_bytes, text_len,
                               strokes, stroke_count, images, image_count, clips, clip_count, sidebar_w_pt);
}
