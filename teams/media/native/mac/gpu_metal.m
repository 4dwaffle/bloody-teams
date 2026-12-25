// Composes the camera's background on the GPU with Metal compute shaders, as `gpu_effects.c` does with Direct3D.
//
// One device serves every camera of the process. A camera opens a compositor with buffers of its own. The device and the
// shaders are made on a thread of their own; until they are there `rt_media_gpu_compose` answers RT_GPU_OPENING and the
// frame is composed on the CPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include "gpu_shaders.h"
#include "platform.h"

#define RT_GPU_DONE 0
#define RT_GPU_OPENING 1
#define RT_GPU_TIMEOUT 2
#define RT_GPU_OFF 3

// The parameters, first, and the buffers are members of a struct around the shaders, so they read them by name.
static const char BEFORE[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "#define ENTRY(name) void name(uint3 id)\n"
    "struct Params {" GPU_PARAMS_TEXT "};\n"
    "struct Shader {" GPU_PARAMS_TEXT "\n"
    "const device uint *luma; const device uint *blue; const device uint *red; const device float4 *coefficients;\n"
    "const device float *prior; const device uint *matte; const device float4 *source; const device float4 *plain;\n"
    "const device float4 *wrap; const device uint *backdrop; const device float *soft;\n"
    "device uint *words; device float4 *cells;\n";
static const char AFTER[] =
    "};\n"
    "#define KERNEL(name) kernel void run_##name(constant Params &p [[buffer(13)]],"
    " const device uint *luma [[buffer(0)]], const device uint *blue [[buffer(1)]], const device uint *red [[buffer(2)]],"
    " const device float4 *coefficients [[buffer(3)]], const device float *prior [[buffer(4)]], const device uint *matte [[buffer(5)]],"
    " const device float4 *source [[buffer(6)]], const device float4 *plain [[buffer(7)]], const device float4 *wrap [[buffer(8)]],"
    " const device uint *backdrop [[buffer(9)]], const device float *soft [[buffer(10)]],"
    " device uint *words [[buffer(11)]], device float4 *cells [[buffer(12)]], uint3 id [[thread_position_in_grid]]) {"
    " Shader s; *reinterpret_cast<thread Params *>(&s) = p;"
    " s.luma = luma; s.blue = blue; s.red = red; s.coefficients = coefficients; s.prior = prior; s.matte = matte;"
    " s.source = source; s.plain = plain; s.wrap = wrap; s.backdrop = backdrop; s.soft = soft; s.words = words; s.cells = cells;"
    " s.name(id); }\n"
    "KERNEL(make_matte) KERNEL(make_cells) KERNEL(weigh) KERNEL(blur_across) KERNEL(blur_down) KERNEL(estimate) KERNEL(compose)\n";

enum { INPUTS = 11, WORDS = 11, CELL_OUTPUT = 12, PARAMS = 13 };

@interface GpuShared : NSObject {
  @public
    int32_t _state; // 0 opening, 1 ready, 2 off
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLComputePipelineState> _shaders[SHADER_COUNT];
    NSString *_name, *_reason;
}
@end
@implementation GpuShared
@end

@interface GpuCompositor : NSObject {
  @public
    GpuShared *_gpu;
    id<MTLBuffer> _uploads[UPLOADS], _results[RESULTS], _planes[3], _soft[3];
    uint64_t _picture;
    size_t _picture_width, _picture_height;
}
@end
@implementation GpuCompositor
@end

static pf_lock g_lock = PF_LOCK_INIT;
static GpuShared *g_shared;

static NSString *open_device(GpuShared *s) {
    const char *setting = getenv("CALLING_GPU_EFFECTS");
    if (setting && !strcmp(setting, "0")) return @"GPU effects are off";
    s->_device = MTLCreateSystemDefaultDevice();
    if (!s->_device) return @"no usable GPU";
    s->_queue = [s->_device newCommandQueue];
    if (!s->_queue) return @"no command queue";
    MTLCompileOptions *options = [MTLCompileOptions new];
    // The CPU path is the reference: no reordering of the arithmetic.
    if (@available(macOS 15.0, *)) {
        options.mathMode = MTLMathModeSafe;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        options.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
    NSError *error = nil;
    id<MTLLibrary> library = [s->_device newLibraryWithSource:[NSString stringWithFormat:@"%s%s%s", BEFORE, GPU_SHADERS, AFTER] options:options error:&error];
    if (!library) return error.localizedDescription ?: @"shaders";
    for (int i = 0; i < SHADER_COUNT; i++) {
        id<MTLFunction> function = [library newFunctionWithName:[NSString stringWithFormat:@"run_%s", ENTRIES[i]]];
        s->_shaders[i] = function ? [s->_device newComputePipelineStateWithFunction:function error:&error] : nil;
        if (!s->_shaders[i]) return error.localizedDescription ?: @(ENTRIES[i]);
    }
    return nil;
}
static void open_shared(void *data) {
    @autoreleasepool {
        GpuShared *s = CFBridgingRelease(data);
        s->_reason = open_device(s);
        s->_name = s->_device.name ?: @"GPU";
        pf_set(&s->_state, s->_reason ? 2 : 1);
    }
}

uint64_t rt_media_gpu_open(void) {
    @autoreleasepool {
        GpuCompositor *c = [GpuCompositor new];
        pf_enter(&g_lock);
        // The device stays for the life of the process. One that failed is made again for the next camera.
        if (!g_shared || (pf_get(&g_shared->_state) == 2 && g_shared->_device)) {
            GpuShared *s = [GpuShared new];
            void *given = (void *)CFBridgingRetain(s);
            if (pf_thread(open_shared, given)) {
                g_shared = s;
            } else {
                CFRelease(given);
                g_shared = nil;
            }
        }
        c->_gpu = g_shared;
        pf_leave(&g_lock);
        return c->_gpu ? (uint64_t)(uintptr_t)CFBridgingRetain(c) : 0;
    }
}
void rt_media_gpu_close(uint64_t handle) {
    if (handle) CFRelease((CFTypeRef)(uintptr_t)handle);
}
static GpuCompositor *of(uint64_t handle) { return (__bridge GpuCompositor *)(void *)(uintptr_t)handle; }

// The name of the GPU, or why there is none. Empty while it is opened.
uint64_t rt_media_gpu_describe(uint64_t handle, uint8_t *out, size_t out_len) {
    @autoreleasepool {
        GpuCompositor *c = of(handle);
        const int32_t state = c ? pf_get(&c->_gpu->_state) : 0;
        if (!state) return 0;
        const char *text = (state == 1 ? c->_gpu->_name : c->_gpu->_reason ?: @"a GPU command failed").UTF8String;
        const size_t n = MIN(strlen(text), out_len);
        memcpy(out, text, n);
        return n;
    }
}
// Nobody composes on this device anymore; the next camera opens a new one.
void rt_media_gpu_mark_failed(uint64_t handle) {
    if (handle) pf_set(&of(handle)->_gpu->_state, 2);
}

// A buffer of at least `bytes`, kept from the frame before when it is large enough.
static id<MTLBuffer> fit(id<MTLDevice> device, id<MTLBuffer> __strong *b, size_t bytes, MTLResourceOptions options) {
    if ((*b).length < MAX(bytes, 16)) *b = [device newBufferWithLength:MAX(bytes, 16) options:options];
    return *b;
}
// Writes `rows` rows of `width` bytes, `pitch` bytes apart on the GPU.
static int put(id<MTLDevice> device, id<MTLBuffer> __strong *b, const void *data, size_t width, size_t rows, size_t pitch) {
    uint8_t *to = fit(device, b, pitch * rows, MTLResourceStorageModeShared).contents;
    if (!to) return 0;
    if (pitch == width) memcpy(to, data, width * rows);
    else for (size_t y = 0; y < rows; y++) memcpy(to + y * pitch, (const uint8_t *)data + y * width, width);
    return 1;
}

typedef struct {
    __unsafe_unretained GpuCompositor *c;
    __unsafe_unretained id<MTLComputeCommandEncoder> encoder; // runs one pass after the other
    Params params;
} Pass;

static void run(Pass *p, int shader, const __unsafe_unretained id<MTLBuffer> inputs[INPUTS], id<MTLBuffer> output, size_t columns, size_t rows) {
    [p->encoder setComputePipelineState:p->c->_gpu->_shaders[shader]];
    // Every slot holds a buffer; the shaders do not read those a pass has no use for.
    for (NSUInteger i = 0; i < INPUTS; i++) [p->encoder setBuffer:inputs[i] ?: p->c->_uploads[PRIOR] offset:0 atIndex:i];
    // A pass writes words or cells, through the one or the other.
    [p->encoder setBuffer:output offset:0 atIndex:WORDS];
    [p->encoder setBuffer:output offset:0 atIndex:CELL_OUTPUT];
    [p->encoder setBytes:&p->params length:sizeof p->params atIndex:PARAMS];
    [p->encoder dispatchThreadgroups:MTLSizeMake((columns + GPU_GROUP - 1) / GPU_GROUP, (rows + GPU_GROUP - 1) / GPU_GROUP, 1) threadsPerThreadgroup:MTLSizeMake(GPU_GROUP, GPU_GROUP, 1)];
}
static void run_cells(Pass *p, int shader, id<MTLBuffer> source, id<MTLBuffer> plain, id<MTLBuffer> wrap, id<MTLBuffer> output) {
    const __unsafe_unretained id<MTLBuffer> in[INPUTS] = {[6] = source, [7] = plain, [8] = wrap};
    run(p, shader, in, output, p->params.cells_width, p->params.cells_height);
}
// `passes` times the box blur of teams.media.composite.blurred. Gives back where the result is.
static id<MTLBuffer> blur(Pass *p, id<MTLBuffer> from, id<MTLBuffer> a, id<MTLBuffer> b, uint32_t radius, uint32_t passes) {
    p->params.radius = radius;
    for (uint32_t i = 0; i < passes; i++) {
        id<MTLBuffer> to = from == a ? b : a;
        run_cells(p, ACROSS, from, nil, nil, p->c->_results[B_PART]);
        run_cells(p, DOWN, p->c->_results[B_PART], nil, nil, to);
        from = to;
    }
    return from;
}

// The parameters are those of `rt_media_gpu_compose` in `gpu_effects.c`.
static int32_t compose(GpuCompositor *c, uint64_t picture, const uint32_t *sizes, const float *numbers, const float *coefficients, size_t coefficients_len, const float *prior, size_t prior_len,
                       const uint8_t *const back[3], const size_t back_len[3], const float *const soft[3], const size_t soft_len[3], uint8_t *const planes[3], const size_t lengths[3]) {
    GpuShared *s = c->_gpu;
    const int32_t state = pf_get(&s->_state);
    if (state != 1) return state == 0 ? RT_GPU_OPENING : RT_GPU_OFF;
    const size_t width = sizes[0], height = sizes[1], chroma_width = (width + 1) / 2, chroma_height = (height + 1) / 2;
    const size_t cells = (size_t)sizes[5] * sizes[6], small_cells = (size_t)sizes[2] * sizes[3];
    if (!width || !height || width > 16384 || height > 16384 || !small_cells || sizes[5] != (width + 3) / 4 || sizes[6] != (height + 3) / 4) return RT_GPU_OFF;
    const size_t widths[3] = {width, chroma_width, chroma_width}, heights[3] = {height, chroma_height, chroma_height};
    if (prior_len != small_cells || (!sizes[4] && coefficients_len != small_cells * 4)) return RT_GPU_OFF;
    for (int i = 0; i < 3; i++) {
        if (lengths[i] != widths[i] * heights[i] || (picture && (back_len[i] != lengths[i] || soft_len[i] != cells))) return RT_GPU_OFF;
    }

    Pass p = {.c = c};
    p.params = (Params){.width = sizes[0], .height = sizes[1], .luma_pitch = (uint32_t)(width + 3) / 4 * 4, .chroma_pitch = (uint32_t)(chroma_width + 3) / 4 * 4,
                        .chroma_width = (uint32_t)chroma_width, .chroma_height = (uint32_t)chroma_height, .small_width = sizes[2], .small_height = sizes[3],
                        .matting = sizes[4], .cells_width = sizes[5], .cells_height = sizes[6], .has_picture = picture != 0};
    memcpy(&p.params.edge_low, numbers, 9 * sizeof(float));
    const size_t pitches[3] = {p.params.luma_pitch, p.params.chroma_pitch, p.params.chroma_pitch};

    id<MTLDevice> device = s->_device;
    int ok = put(device, &c->_uploads[PRIOR], prior, prior_len * 4, 1, prior_len * 4) && (sizes[4] || put(device, &c->_uploads[COEFFICIENTS], coefficients, coefficients_len * 4, 1, coefficients_len * 4));
    for (int i = 0; i < 3; i++) ok = ok && put(device, &c->_uploads[LUMA + i], planes[i], widths[i], heights[i], pitches[i]);
    if (picture && (c->_picture != picture || c->_picture_width != width || c->_picture_height != height)) {
        c->_picture = 0;
        for (int i = 0; i < 3; i++) ok = ok && put(device, &c->_planes[i], back[i], back_len[i], 1, (back_len[i] + 3) / 4 * 4) && put(device, &c->_soft[i], soft[i], cells * 4, 1, cells * 4);
        if (ok) c->_picture = picture, c->_picture_width = width, c->_picture_height = height;
    }
    id<MTLBuffer> __strong *r = c->_results;
    for (int i = 0; i < RESULTS; i++) {
        if (i >= B_OUT_LUMA) ok = ok && fit(device, &r[i], pitches[i - B_OUT_LUMA] * heights[i - B_OUT_LUMA], MTLResourceStorageModeShared);
        else ok = ok && fit(device, &r[i], i == B_MATTE ? pitches[0] * height : cells * 16, MTLResourceStorageModePrivate);
    }
    id<MTLCommandBuffer> commands = ok ? [s->_queue commandBuffer] : nil;
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    if (!encoder) return RT_GPU_OFF;
    p.encoder = encoder;

    id<MTLBuffer> __strong *up = c->_uploads;
    __unsafe_unretained id<MTLBuffer> in[INPUTS] = {up[LUMA], up[BLUE], up[RED], sizes[4] ? nil : up[COEFFICIENTS], up[PRIOR]};
    run(&p, MATTE, in, r[B_MATTE], pitches[0] / 4, height);
    in[5] = r[B_MATTE];
    run(&p, CELLS, in, r[B_CELLS], sizes[5], sizes[6]);
    run_cells(&p, WEIGH, r[B_CELLS], nil, nil, r[B_WEIGHTED_A]);
    id<MTLBuffer> weighted = blur(&p, r[B_WEIGHTED_A], r[B_WEIGHTED_A], r[B_WEIGHTED_B], sizes[7], sizes[8]);
    id<MTLBuffer> plain = blur(&p, r[B_CELLS], r[B_PLAIN_A], r[B_PLAIN_B], sizes[7], sizes[8]);
    id<MTLBuffer> wrap = picture ? blur(&p, r[B_CELLS], r[B_WRAP_A], r[B_WRAP_B], sizes[9], sizes[10]) : nil;
    run_cells(&p, ESTIMATE, weighted, plain, wrap, r[B_ESTIMATES]);
    for (uint32_t i = 0; i < 3; i++) {
        p.params.chroma = i > 0;
        p.params.channel = i;
        const __unsafe_unretained id<MTLBuffer> all[INPUTS] = {up[LUMA], up[BLUE], up[RED], [5] = r[B_MATTE], [6] = r[B_ESTIMATES], [9] = picture ? c->_planes[i] : nil, [10] = picture ? c->_soft[i] : nil};
        run(&p, COMPOSE, all, r[B_OUT_LUMA + i], pitches[i] / 4, heights[i]);
    }
    [encoder endEncoding];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [commands addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        (void)finished;
        dispatch_semaphore_signal(done);
    }];
    [commands commit];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)sizes[11] * 1000000))) {
        // The GPU still works on these buffers, the command keeps them: the next frame gets new ones.
        for (int i = 0; i < UPLOADS; i++) c->_uploads[i] = nil;
        for (int i = 0; i < RESULTS; i++) c->_results[i] = nil;
        return RT_GPU_TIMEOUT;
    }
    if (commands.status != MTLCommandBufferStatusCompleted) return RT_GPU_OFF;
    for (int i = 0; i < 3; i++) {
        const uint8_t *from = r[B_OUT_LUMA + i].contents;
        if (pitches[i] == widths[i]) memcpy(planes[i], from, lengths[i]);
        else for (size_t row = 0; row < heights[i]; row++) memcpy(planes[i] + row * widths[i], from + row * pitches[i], widths[i]);
    }
    return RT_GPU_DONE;
}

int32_t rt_media_gpu_compose(uint64_t handle, uint64_t picture, const uint32_t *sizes, size_t sizes_len, const float *numbers, size_t numbers_len,
                             const float *coefficients, size_t coefficients_len, const float *prior, size_t prior_len,
                             const uint8_t *back_y, size_t back_y_len, const uint8_t *back_u, size_t back_u_len, const uint8_t *back_v, size_t back_v_len,
                             const float *soft_y, size_t soft_y_len, const float *soft_u, size_t soft_u_len, const float *soft_v, size_t soft_v_len,
                             uint8_t *y, size_t y_len, uint8_t *u, size_t u_len, uint8_t *v, size_t v_len) {
    if (!handle || sizes_len != 12 || numbers_len != 9) return RT_GPU_OFF;
    @autoreleasepool {
        GpuCompositor *c = of(handle);
        const int32_t answer = compose(c, picture, sizes, numbers, coefficients, coefficients_len, prior, prior_len, (const uint8_t *const[3]){back_y, back_u, back_v},
                                       (const size_t[3]){back_y_len, back_u_len, back_v_len}, (const float *const[3]){soft_y, soft_u, soft_v}, (const size_t[3]){soft_y_len, soft_u_len, soft_v_len},
                                       (uint8_t *const[3]){y, u, v}, (const size_t[3]){y_len, u_len, v_len});
        if (answer == RT_GPU_OFF) pf_set(&c->_gpu->_state, 2);
        return answer;
    }
}
