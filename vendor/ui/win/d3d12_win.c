// Owned D3D12 renderer for ui on Windows (pkg/ui/win/d3d12_win.c):
// - 1 shared ID3D12Device across windows, selected via IDXGIFactory6::EnumAdapterByGpuPreference
//   (DXGI_GPU_PREFERENCE_MINIMUM_POWER) + IDXGIAdapter1::GetDesc1 before D3D12CreateDevice
//   (zero Optimus dGPU wakes), with clean EnumWarpAdapter fallback for headless CI.
// - Tightly bounded descriptor heaps: 340-slot shader-visible SRV heap, 8-slot RTV heap,
//   2 static root-signature samplers (0 sampler heap).
// - Triple-buffered persistently mapped UPLOAD ring, 6 fixed instanced PSOs
//   (quad, vibrancy, tri, glyph, stroke, image) from offline-compiled signed DXIL bytecode
//   (0.0 ms runtime HLSL compile, 0 external DLLs).
// - Odd-width BGRA readback respecting D3D12_TEXTURE_DATA_PITCH_ALIGNMENT (256), compressed
//   PNG export, swapchain hooks (DirectComposition + HWND), and DXGI_ERROR_DEVICE_REMOVED recovery.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "ui_win.h"
#include "../ui_clips.h"
#include "shaders_dxil.inc"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RING_COUNT            3u
#define SWAPCHAIN_BUFFERS     3u
#define SWAPCHAIN_MAX_LATENCY 1u
#define FRAME_LATENCY_WAIT_MS 100u
#define MAX_QUADS          4096u
#define MAX_TRIS           4096u
#define MAX_GLYPHS         32768u
#define MAX_CLIPS          16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
#define MAX_STROKES        4096u
#define MAX_IMAGE_INSTS    1024u
#define MAX_IMAGES         1024u
#define MAX_IMAGE_DIM      16384u

// Shader-visible SRV descriptor heap layout (340 slots total, 0 sampler heap):
//   [0 .. 17]   : RING_COUNT(3) * 6 structured-buffer SRVs (t0..t5 per ring slot)
//   [18]        : glyph atlas R8_UNORM SRV (t6)
//   [19]        : dummy 1x1 transparent RGBA8 SRV (safe fallback for t7)
//   [20 .. 275] : MAX_IMAGES(256) uploaded image SRVs (t7)
//   [276 .. 339]: UI_MAX_EXTERNAL(64) external texture SRVs (t7)
#define SRV_RING_STRIDE    6u
#define SRV_SLOT_ATLAS     (RING_COUNT * SRV_RING_STRIDE)
#define SRV_SLOT_DUMMY     (SRV_SLOT_ATLAS + 1u)
#define SRV_SLOT_IMAGES    (SRV_SLOT_DUMMY + 1u)
#define SRV_SLOT_EXTERNALS (SRV_SLOT_IMAGES + MAX_IMAGES)
#define SRV_HEAP_CAP       (SRV_SLOT_EXTERNALS + UI_MAX_EXTERNAL)
#define RTV_HEAP_CAP       8u
#define RTV_SLOT_HEADLESS  3u

// 1280 = lcm(256, 80, 64, 32, 16), so every CBV address and StructuredBuffer FirstElement is exact.
#define RING_ALIGN         1280uLL

#define COM_RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1uLL) & ~(a - 1uLL);
}

static uint64_t align_up_any(uint64_t v, uint64_t a) {
    uint64_t rem = v % a;
    return rem == 0uLL ? v : (v + (a - rem));
}

static uint64_t now_us(void) {
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart <= 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER ctr = { 0 };
    if (!QueryPerformanceCounter(&ctr) || freq.QuadPart <= 0 || ctr.QuadPart <= 0) return 0uLL;
    uint64_t ticks = (uint64_t)ctr.QuadPart;
    uint64_t f = (uint64_t)freq.QuadPart;
    return (ticks / f) * 1000000uLL + ((ticks % f) * 1000000uLL) / f;
}

// -----------------------------------------------------------------------------
// Process-wide refcounted generation-based ID3D12Device + Root Signature + 6 PSOs
// -----------------------------------------------------------------------------
typedef struct UiWinShared {
    IDXGIFactory6       *factory;
    ID3D12Device        *device;
    ID3D12CommandQueue  *queue;
    ID3D12RootSignature *root_sig;
    ID3D12PipelineState *quad_pso;
    ID3D12PipelineState *vibrancy_pso;
    ID3D12PipelineState *tri_pso;
    ID3D12PipelineState *glyph_pso;
    ID3D12PipelineState *stroke_pso;
    ID3D12PipelineState *image_pso;
    bool                 is_warp;
    uint32_t             ref_count;  // Live UiGpu owners; guarded by g_dev_lock
    uint64_t             generation; // Monotonic generation ID (> 0)
} UiWinShared;

static SRWLOCK      g_dev_lock = SRWLOCK_INIT;
static UiWinShared *g_current[2] = { NULL, NULL }; // [0] = default (min-power HW -> WARP), [1] = forced WARP
static uint64_t     g_next_gen[2] = { 1uLL, 1uLL };
static bool         g_debug_layer_init = false;
static bool         g_debug_layer_on = false;

static void shared_destroy(UiWinShared *s) {
    if (!s) return;
    COM_RELEASE(s->image_pso);
    COM_RELEASE(s->stroke_pso);
    COM_RELEASE(s->glyph_pso);
    COM_RELEASE(s->tri_pso);
    COM_RELEASE(s->vibrancy_pso);
    COM_RELEASE(s->quad_pso);
    COM_RELEASE(s->root_sig);
    COM_RELEASE(s->queue);
    COM_RELEASE(s->device);
    COM_RELEASE(s->factory);
    free(s);
}

static ID3D12PipelineState *make_pso(
    ID3D12Device *dev, ID3D12RootSignature *rs,
    const uint8_t *vs, size_t vs_len,
    const uint8_t *ps, size_t ps_len,
    bool vibrancy_blend, bool dual_blend
) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
    memset(&d, 0, sizeof(d));
    d.pRootSignature = rs;
    d.VS = (D3D12_SHADER_BYTECODE){ .pShaderBytecode = vs, .BytecodeLength = vs_len };
    d.PS = (D3D12_SHADER_BYTECODE){ .pShaderBytecode = ps, .BytecodeLength = ps_len };
    d.BlendState.AlphaToCoverageEnable = FALSE;
    d.BlendState.IndependentBlendEnable = FALSE;
    D3D12_RENDER_TARGET_BLEND_DESC *rt = &d.BlendState.RenderTarget[0];
    rt->BlendEnable = TRUE;
    rt->LogicOpEnable = FALSE;
    rt->SrcBlend = vibrancy_blend ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
    // Letters cover each stripe of a pixel for itself: their coverage is the second output.
    rt->DestBlend = dual_blend ? D3D12_BLEND_INV_SRC1_COLOR : D3D12_BLEND_INV_SRC_ALPHA;
    rt->BlendOp = D3D12_BLEND_OP_ADD;
    rt->SrcBlendAlpha = vibrancy_blend ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
    rt->DestBlendAlpha = dual_blend ? D3D12_BLEND_INV_SRC1_ALPHA : D3D12_BLEND_INV_SRC_ALPHA;
    rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt->LogicOp = D3D12_LOGIC_OP_NOOP;
    rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = FALSE;
    d.RasterizerState.DepthClipEnable = FALSE;
    d.RasterizerState.MultisampleEnable = FALSE;
    d.RasterizerState.AntialiasedLineEnable = FALSE;
    d.DepthStencilState.DepthEnable = FALSE;
    d.DepthStencilState.StencilEnable = FALSE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1u;
    d.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM; // the shaders write sRGB
    d.SampleDesc.Count = 1u;
    d.SampleDesc.Quality = 0u;

    ID3D12PipelineState *pso = NULL;
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(dev, &d, &IID_ID3D12PipelineState, (void **)&pso);
    if (FAILED(hr)) {
        fprintf(stderr, "ui d3d12: CreateGraphicsPipelineState failed (0x%08lx)\n", (unsigned long)hr);
        return NULL;
    }
    return pso;
}

static bool shared_create_pipelines(UiWinShared *s) {
    D3D12_DESCRIPTOR_RANGE range_bufs = {
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        .NumDescriptors = 6u,
        .BaseShaderRegister = 0u, // t0..t5
        .RegisterSpace = 0u,
        .OffsetInDescriptorsFromTableStart = 0u,
    };
    D3D12_DESCRIPTOR_RANGE range_atlas = {
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        .NumDescriptors = 1u,
        .BaseShaderRegister = 6u, // t6
        .RegisterSpace = 0u,
        .OffsetInDescriptorsFromTableStart = 0u,
    };
    D3D12_DESCRIPTOR_RANGE range_img = {
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        .NumDescriptors = 1u,
        .BaseShaderRegister = 7u, // t7
        .RegisterSpace = 0u,
        .OffsetInDescriptorsFromTableStart = 0u,
    };

    D3D12_ROOT_PARAMETER params[5];
    memset(params, 0, sizeof(params));
    // [0] Root constants b1: base_instance, clip_count, image_flags, pad.
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 1u;
    params[0].Constants.RegisterSpace = 0u;
    params[0].Constants.Num32BitValues = 4u;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // [1] Root CBV b0: FrameUniforms.
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 0u;
    params[1].Descriptor.RegisterSpace = 0u;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // [2] Structured buffers table t0..t5 (per ring slot).
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1u;
    params[2].DescriptorTable.pDescriptorRanges = &range_bufs;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // [3] Glyph atlas SRV t6.
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 1u;
    params[3].DescriptorTable.pDescriptorRanges = &range_atlas;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // [4] Image texture SRV t7.
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable.NumDescriptorRanges = 1u;
    params[4].DescriptorTable.pDescriptorRanges = &range_img;
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    // 2 static samplers baked into root signature -> 0 sampler descriptor heap.
    D3D12_STATIC_SAMPLER_DESC samps[2];
    memset(samps, 0, sizeof(samps));
    // s0: nearest-neighbor clamp for crisp glyph atlas texels.
    samps[0].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samps[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samps[0].MaxLOD = D3D12_FLOAT32_MAX;
    samps[0].ShaderRegister = 0u;
    samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // s1: bilinear clamp for images.
    samps[1] = samps[0];
    samps[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samps[1].ShaderRegister = 1u;

    D3D12_ROOT_SIGNATURE_DESC rsd = {
        .NumParameters = 5u,
        .pParameters = params,
        .NumStaticSamplers = 2u,
        .pStaticSamplers = samps,
        .Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE,
    };
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr) || !blob) {
        if (err) {
            fprintf(stderr, "ui d3d12: root sig error: %s\n", (const char *)ID3D10Blob_GetBufferPointer(err));
            COM_RELEASE(err);
        }
        COM_RELEASE(blob);
        return false;
    }
    COM_RELEASE(err);
    hr = ID3D12Device_CreateRootSignature(
        s->device, 0u, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
        &IID_ID3D12RootSignature, (void **)&s->root_sig
    );
    COM_RELEASE(blob);
    if (FAILED(hr) || !s->root_sig) return false;

    // Build only the frame-1 PSOs eagerly; vibrancy, tri, and stroke are created on first use.
    s->quad_pso     = make_pso(s->device, s->root_sig, ui_dxil_quad_vs, sizeof(ui_dxil_quad_vs), ui_dxil_quad_fs, sizeof(ui_dxil_quad_fs), false, false);
    s->glyph_pso    = make_pso(s->device, s->root_sig, ui_dxil_glyph_vs, sizeof(ui_dxil_glyph_vs), ui_dxil_glyph_fs, sizeof(ui_dxil_glyph_fs), false, true);
    s->image_pso    = make_pso(s->device, s->root_sig, ui_dxil_image_vs, sizeof(ui_dxil_image_vs), ui_dxil_image_fs, sizeof(ui_dxil_image_fs), false, false);
    return s->quad_pso && s->glyph_pso && s->image_pso;
}

static ID3D12PipelineState *shared_vibrancy_pso(UiWinShared *s) {
    ID3D12PipelineState *known = __atomic_load_n(&s->vibrancy_pso, __ATOMIC_ACQUIRE);
    if (known) return known;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (!s->vibrancy_pso) {
        __atomic_store_n(&s->vibrancy_pso, make_pso(s->device, s->root_sig, ui_dxil_quad_vs, sizeof(ui_dxil_quad_vs), ui_dxil_vibrancy_fs, sizeof(ui_dxil_vibrancy_fs), true, false), __ATOMIC_RELEASE);
    }
    ID3D12PipelineState *p = s->vibrancy_pso;
    ReleaseSRWLockExclusive(&g_dev_lock);
    return p;
}

static ID3D12PipelineState *shared_tri_pso(UiWinShared *s) {
    ID3D12PipelineState *known = __atomic_load_n(&s->tri_pso, __ATOMIC_ACQUIRE);
    if (known) return known;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (!s->tri_pso) {
        __atomic_store_n(&s->tri_pso, make_pso(s->device, s->root_sig, ui_dxil_tri_vs, sizeof(ui_dxil_tri_vs), ui_dxil_tri_fs, sizeof(ui_dxil_tri_fs), false, false), __ATOMIC_RELEASE);
    }
    ID3D12PipelineState *p = s->tri_pso;
    ReleaseSRWLockExclusive(&g_dev_lock);
    return p;
}

static ID3D12PipelineState *shared_stroke_pso(UiWinShared *s) {
    ID3D12PipelineState *known = __atomic_load_n(&s->stroke_pso, __ATOMIC_ACQUIRE);
    if (known) return known;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (!s->stroke_pso) {
        __atomic_store_n(&s->stroke_pso, make_pso(s->device, s->root_sig, ui_dxil_stroke_vs, sizeof(ui_dxil_stroke_vs), ui_dxil_stroke_fs, sizeof(ui_dxil_stroke_fs), false, false), __ATOMIC_RELEASE);
    }
    ID3D12PipelineState *p = s->stroke_pso;
    ReleaseSRWLockExclusive(&g_dev_lock);
    return p;
}

static bool env_is_one(const char *name) {
    char buf[8];
    DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)sizeof(buf));
    return n > 0u && n < (DWORD)sizeof(buf) && buf[0] == '1';
}

static UiWinShared *shared_create_new(bool prefer_warp, uint64_t generation) {
    UiWinShared *s = calloc(1u, sizeof(UiWinShared));
    if (!s) return NULL;
    s->generation = generation;
    s->ref_count = 1u;
    // EnableDebugLayer is process-global and must only be called ONCE (calling it while another
    // ID3D12Device is live triggers device removal in D3D12 SDK Layers).
    if (!g_debug_layer_init) {
        g_debug_layer_init = true;
        if (env_is_one("BLOOD_UI_D3D12_DEBUG")) {
            ID3D12Debug *dbg = NULL;
            if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&dbg)) && dbg) {
                ID3D12Debug_EnableDebugLayer(dbg);
                COM_RELEASE(dbg);
                g_debug_layer_on = true;
            }
        }
    }
    UINT dxgi_flags = g_debug_layer_on ? DXGI_CREATE_FACTORY_DEBUG : 0u;
    if (env_is_one("BLOOD_UI_FORCE_WARP")) prefer_warp = true;

    HRESULT hr = CreateDXGIFactory2(dxgi_flags, &IID_IDXGIFactory6, (void **)&s->factory);
    if (FAILED(hr) || !s->factory) {
        if (dxgi_flags != 0u) {
            hr = CreateDXGIFactory2(0u, &IID_IDXGIFactory6, (void **)&s->factory);
        }
        if (FAILED(hr) || !s->factory) {
            shared_destroy(s);
            return NULL;
        }
    }

    s->is_warp = false;
    if (!prefer_warp) {
        // Select minimum-power adapter and inspect GetDesc1 BEFORE D3D12CreateDevice so Optimus
        // dGPUs are never woken by enumeration or device creation.
        for (UINT idx = 0u;; idx++) {
            IDXGIAdapter1 *adapter = NULL;
            hr = IDXGIFactory6_EnumAdapterByGpuPreference(
                s->factory, idx, DXGI_GPU_PREFERENCE_MINIMUM_POWER,
                &IID_IDXGIAdapter1, (void **)&adapter
            );
            if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || !adapter) break;
            DXGI_ADAPTER_DESC1 desc;
            memset(&desc, 0, sizeof(desc));
            HRESULT hd = IDXGIAdapter1_GetDesc1(adapter, &desc);
            // Skip Microsoft Basic Render Driver (0x1414:0x008c) even when Windows omits
            // DXGI_ADAPTER_FLAG_SOFTWARE on a display-only primary proxy (whose ResizeBuffers
            // leaks 6 Event handles per resize), falling through to EnumWarpAdapter.
            bool is_basic_render = (desc.VendorId == 0x1414u && desc.DeviceId == 0x008cu);
            bool skip = FAILED(hd) || ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) || is_basic_render;
            if (!skip) {
                hr = D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&s->device);
                if (SUCCEEDED(hr) && s->device) {
                    COM_RELEASE(adapter);
                    break;
                }
                COM_RELEASE(s->device);
            }
            COM_RELEASE(adapter);
        }
    }

    if (!s->device) {
        // Headless CI / software fallback: WARP adapter via IDXGIFactory4::EnumWarpAdapter.
        IDXGIAdapter1 *warp = NULL;
        hr = IDXGIFactory6_EnumWarpAdapter(s->factory, &IID_IDXGIAdapter1, (void **)&warp);
        if (SUCCEEDED(hr) && warp) {
            hr = D3D12CreateDevice((IUnknown *)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&s->device);
            COM_RELEASE(warp);
        }
        if (FAILED(hr) || !s->device) {
            shared_destroy(s);
            return NULL;
        }
        s->is_warp = true;
    }

    D3D12_COMMAND_QUEUE_DESC qd = {
        .Type = D3D12_COMMAND_LIST_TYPE_DIRECT,
        .Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        .Flags = D3D12_COMMAND_QUEUE_FLAG_NONE,
        .NodeMask = 0u,
    };
    hr = ID3D12Device_CreateCommandQueue(s->device, &qd, &IID_ID3D12CommandQueue, (void **)&s->queue);
    if (FAILED(hr) || !s->queue || !shared_create_pipelines(s)) {
        shared_destroy(s);
        return NULL;
    }
    return s;
}

// The device that blood_ui_warm_up opened waits here with one reference, which the first window takes (bloody-teams patch).
static bool g_warm_ref = false;

static UiWinShared *shared_acquire(bool prefer_warp) {
    uint32_t idx = prefer_warp ? 1u : 0u;
    AcquireSRWLockExclusive(&g_dev_lock);
    UiWinShared *s = g_current[idx];
    if (!s) {
        uint64_t gen = g_next_gen[idx]++;
        s = shared_create_new(prefer_warp, gen);
        if (!s) {
            ReleaseSRWLockExclusive(&g_dev_lock);
            return NULL;
        }
        g_current[idx] = s;
    } else if (idx == 0u && g_warm_ref) {
        g_warm_ref = false;
    } else {
        s->ref_count++;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    return s;
}

// Opens the device and its pipelines while the program reads and lays out what it will show.
static volatile LONG g_warming;

bool ui_gpu_warming(void) {
    return InterlockedCompareExchange(&g_warming, 0, 0) != 0;
}

static DWORD WINAPI warm_up_main(void *unused) {
    (void)unused;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (!g_current[0]) {
        InterlockedExchange(&g_warming, 1);
        UiWinShared *s = shared_create_new(false, g_next_gen[0]++);
        InterlockedExchange(&g_warming, 0);
        if (s) {
            g_current[0] = s;
            g_warm_ref = true;
        }
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    return 0;
}

static DWORD WINAPI text_warm_up_main(void *unused) {
    (void)unused;
    ui_text_warm_up();
    return 0;
}

void blood_ui_warm_up(void) {
    HANDLE thread = CreateThread(NULL, 0, warm_up_main, NULL, 0, NULL);
    if (thread) CloseHandle(thread);
    HANDLE text_thread = CreateThread(NULL, 0, text_warm_up_main, NULL, 0, NULL);
    if (text_thread) CloseHandle(text_thread);
}

// Atomically acquires a shared generation strictly newer than 'stale_gen' (reusing one another
// window already created, or allocating a brand-new UiWinShared without mutating the old one).
static UiWinShared *shared_acquire_next(uint64_t stale_gen, bool prefer_warp) {
    uint32_t idx = prefer_warp ? 1u : 0u;
    AcquireSRWLockExclusive(&g_dev_lock);
    UiWinShared *cur = g_current[idx];
    if (cur && cur->generation > stale_gen) {
        cur->ref_count++;
        ReleaseSRWLockExclusive(&g_dev_lock);
        return cur;
    }
    uint64_t gen = g_next_gen[idx]++;
    UiWinShared *fresh = shared_create_new(prefer_warp, gen);
    if (fresh) {
        g_current[idx] = fresh;
    } else if (cur && cur->generation == stale_gen) {
        // Clear dead current slot so subsequent retry attempts allocate cleanly.
        g_current[idx] = NULL;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    return fresh;
}

static bool shared_has_newer_gen(uint64_t dev_gen, bool prefer_warp) {
    uint32_t idx = prefer_warp ? 1u : 0u;
    AcquireSRWLockShared(&g_dev_lock);
    bool newer = g_current[idx] && g_current[idx]->generation > dev_gen;
    ReleaseSRWLockShared(&g_dev_lock);
    return newer;
}

static void shared_release(UiWinShared *s, bool prefer_warp) {
    if (!s) return;
    uint32_t idx = prefer_warp ? 1u : 0u;
    bool destroy_now = false;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (s->ref_count > 0u) s->ref_count--;
    if (s->ref_count == 0u) {
        if (g_current[idx] == s) g_current[idx] = NULL;
        destroy_now = true;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    if (destroy_now) {
        shared_destroy(s);
    }
}

// -----------------------------------------------------------------------------
// Per-window D3D12 Renderer State
// -----------------------------------------------------------------------------
typedef struct TexSlot {
    ID3D12Resource *tex;
    uint32_t        w;
    uint32_t        h;
    bool            premul;
    // New pixels for the same texture wait in one of these until the next present copies them (bloody-teams patch).
    ID3D12Resource *stage[RING_COUNT];
    uint8_t        *stage_ptr[RING_COUNT];
    uint64_t        stage_fence[RING_COUNT];
    uint32_t        staged; // the buffer that waits, plus one
    bool            still;  // got its pixels once: its buffer goes as soon as the GPU has read it
    bool            pooled; // the pixels that wait lie in the shared buffer of the next frame, at `pool_at`
    uint64_t        pool_at;
} TexSlot;

// The pixels of new small pictures go to the GPU through one buffer for each frame on its way. To make a buffer and a texture for each
// took most of the time of a small picture, so textures of up to POOL_PIXELS are used again too.
#define POOL_BYTES  (2u * 1024u * 1024u)
#define POOL_PIXELS (128u * 128u)
typedef struct PoolBuf {
    ID3D12Resource *buf;
    uint8_t        *ptr;
    uint64_t        used;
    uint64_t        fence; // when the GPU has read it
} PoolBuf;

// Textures that were let go while the GPU may still draw with them (bloody-teams patch).
#define MAX_DEAD_IMAGES 64u
typedef struct DeadTex {
    TexSlot  slot;
    uint64_t fence;
} DeadTex;

// Structured buffers t0 to t5, in shader binding order.
static const uint32_t frame_stride[SRV_RING_STRIDE] = {
    sizeof(QuadInst), sizeof(TriInst), sizeof(GlyphInst), sizeof(ClipRect), sizeof(StrokeInst), sizeof(ImageInst)
};

typedef struct FrameUpload {
    ID3D12Resource *buf;
    uint8_t *ptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu;
    uint32_t capacity[SRV_RING_STRIDE];
    uint64_t offset[SRV_RING_STRIDE];
} FrameUpload;

struct UiGpu {
    UiWinShared                *shared;
    uint64_t                    dev_gen;
    UiWinSurface                surf;
    bool                        headless;
    uint32_t                    width_pt, height_pt;
    uint32_t                    px_w, px_h;
    float                       scale;
    uint32_t                    frame_ix;
    uint64_t                    device_removed_count;
    uint64_t                    next_recover_us;
    uint64_t                    recover_backoff_us;
    uint32_t                    healthy_presents;
    bool                        device_lost;
    uint64_t                    swapchain_gen;

    // Descriptor heaps (tightly bounded: 340 SRV + 8 RTV, 0 sampler heap).
    ID3D12DescriptorHeap       *srv_heap;
    ID3D12DescriptorHeap       *rtv_heap;
    uint32_t                    srv_inc;
    uint32_t                    rtv_inc;

    // Command submission & fence synchronization (event-driven, zero Sleep polling).
    ID3D12CommandAllocator     *allocs[RING_COUNT];
    ID3D12GraphicsCommandList  *cmd;
    ID3D12Fence                *fence;
    HANDLE                      fence_ev;
    uint64_t                    fence_next;
    uint64_t                    ring_fence[RING_COUNT];
    uint64_t                    atlas_fence;

    // Persistent triple-buffered UPLOAD ring + atlas upload buffer.
    FrameUpload                 ring[RING_COUNT];

    ID3D12Resource             *atlas_tex;
    ID3D12Resource             *atlas_upload;
    uint8_t                    *atlas_upload_ptr;
    uint32_t                    atlas_rows, atlas_upload_rows;
    ID3D12Resource             *dummy_tex;

    // Uploaded & external image slots.
    TexSlot                     images[MAX_IMAGES];
    TexSlot                     externals[UI_MAX_EXTERNAL];
    uint32_t                    staged_images; // how many images have new pixels waiting
    uint32_t                    still_images;  // how many of them keep a buffer they need no more after the copy
    uint64_t                    image_fence[MAX_IMAGES]; // until when the descriptor of a freed image may be in use
    DeadTex                     dead[MAX_DEAD_IMAGES];
    uint32_t                    dead_count;
    bool                        large_dead; // one of them is no small one, which is freed as soon as it can be
    PoolBuf                     pool[RING_COUNT];
    uint32_t                    pool_ix;

    // Render targets: headless offscreen target OR swapchain backbuffers.
    ID3D12Resource             *target_tex;
    bool                        capture; // a screenshot of the window was asked for
    D3D12_RESOURCE_STATES       target_state;
    ID3D12Resource             *readback_buf;
    uint64_t                    readback_cap;
    IDXGISwapChain3            *swapchain;
    HANDLE                      frame_waitable;
    bool                        swapchain_waitable;
    bool                        frame_latency_ready;
    ID3D12Resource             *sc_bufs[SWAPCHAIN_BUFFERS];

    // CPU staging buffers + DirectWrite text engine.
    UiText                     *text;
    QuadInst                   *quads;
    TriInst                    *tris;
    GlyphInst                  *glyphs;
    ClipRect                   *clips;
    StrokeInst                 *strokes;
    ImageInst                  *imgs;
    uint32_t                    prev_clip_count;
    uint32_t                    icon_run_prefix;
};

static D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu(UiGpu *g, uint32_t slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(g->srv_heap, &h);
    h.ptr += (SIZE_T)slot * (SIZE_T)g->srv_inc;
    return h;
}

static D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu(UiGpu *g, uint32_t slot) {
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(g->srv_heap, &h);
    h.ptr += (UINT64)slot * (UINT64)g->srv_inc;
    return h;
}

static D3D12_CPU_DESCRIPTOR_HANDLE rtv_cpu(UiGpu *g, uint32_t slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(g->rtv_heap, &h);
    h.ptr += (SIZE_T)slot * (SIZE_T)g->rtv_inc;
    return h;
}

uint64_t ui_gpu_pending_fence(UiGpu *g, uint64_t token) {
    if (!g || !g->fence || g->device_lost) return 0;
    if (!token) token = g->fence_next;
    return ID3D12Fence_GetCompletedValue(g->fence) < token ? token : 0;
}

// Presenting waits for the screen once three frames are on their way. A program that measures its own frames turns that off, or it
// measures the refresh rate.
static bool waits_for_screen(void) {
    static int known = 0;
    if (known == 0) known = GetEnvironmentVariableW(L"BLOOD_UI_NO_VSYNC", NULL, 0u) > 0u ? 2 : 1;
    return known == 1;
}

static void wait_fence_value(UiGpu *g, uint64_t val) {
    if (!g || !g->fence || val == 0uLL) return;
    uint64_t cur = ID3D12Fence_GetCompletedValue(g->fence);
    if (cur == UINT64_MAX || cur >= val) return;
    if (SUCCEEDED(ID3D12Fence_SetEventOnCompletion(g->fence, val, g->fence_ev))) {
        (void)WaitForSingleObject(g->fence_ev, INFINITE);
        return;
    }
    for (;;) {
        cur = ID3D12Fence_GetCompletedValue(g->fence);
        if (cur == UINT64_MAX || cur >= val) return;
        SwitchToThread();
    }
}

static void wait_gpu_idle(UiGpu *g) {
    if (!g || !g->shared || !g->shared->device || !g->shared->queue || !g->fence) return;
    // Never signal/wait on a removed device or a mismatched generation.
    if (g->dev_gen != g->shared->generation) return;
    if (ID3D12Device_GetDeviceRemovedReason(g->shared->device) != S_OK) return;
    uint64_t sig = ++g->fence_next;
    if (SUCCEEDED(ID3D12CommandQueue_Signal(g->shared->queue, g->fence, sig))) {
        wait_fence_value(g, sig);
    }
}

static void barrier_transition(
    ID3D12GraphicsCommandList *cmd, ID3D12Resource *res,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after
) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b;
    memset(&b, 0, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(cmd, 1u, &b);
}

static ID3D12Resource *create_buffer(
    ID3D12Device *dev, D3D12_HEAP_TYPE heap_type, uint64_t bytes, D3D12_RESOURCE_STATES init_state
) {
    D3D12_HEAP_PROPERTIES hp = {
        .Type = heap_type,
        .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
        .CreationNodeMask = 1u,
        .VisibleNodeMask = 1u,
    };
    D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Alignment = 0uLL,
        .Width = bytes,
        .Height = 1u,
        .DepthOrArraySize = 1u,
        .MipLevels = 1u,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc = { 1u, 0u },
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        .Flags = D3D12_RESOURCE_FLAG_NONE,
    };
    ID3D12Resource *res = NULL;
    HRESULT hr = ID3D12Device_CreateCommittedResource(
        dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, NULL, &IID_ID3D12Resource, (void **)&res
    );
    return SUCCEEDED(hr) ? res : NULL;
}

static ID3D12Resource *create_tex2d(
    ID3D12Device *dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init_state,
    const D3D12_CLEAR_VALUE *clear_val
) {
    D3D12_HEAP_PROPERTIES hp = {
        .Type = D3D12_HEAP_TYPE_DEFAULT,
        .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
        .CreationNodeMask = 1u,
        .VisibleNodeMask = 1u,
    };
    D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Alignment = 0uLL,
        .Width = w,
        .Height = h,
        .DepthOrArraySize = 1u,
        .MipLevels = 1u,
        .Format = fmt,
        .SampleDesc = { 1u, 0u },
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = flags,
    };
    ID3D12Resource *res = NULL;
    HRESULT hr = ID3D12Device_CreateCommittedResource(
        dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, clear_val, &IID_ID3D12Resource, (void **)&res
    );
    return SUCCEEDED(hr) ? res : NULL;
}

static void write_buf_srv(ID3D12Device *dev, ID3D12Resource *buf, uint64_t byte_off, uint32_t num_elems, uint32_t stride, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d;
    memset(&d, 0, sizeof(d));
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.FirstElement = byte_off / stride;
    d.Buffer.NumElements = num_elems;
    d.Buffer.StructureByteStride = stride;
    d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    ID3D12Device_CreateShaderResourceView(dev, buf, &d, dst);
}

static void write_tex_srv(ID3D12Device *dev, ID3D12Resource *tex, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d;
    memset(&d, 0, sizeof(d));
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1u;
    ID3D12Device_CreateShaderResourceView(dev, tex, &d, dst);
}

static void drop_targets(UiGpu *g) {
    for (uint32_t i = 0u; i < SWAPCHAIN_BUFFERS; i++) COM_RELEASE(g->sc_bufs[i]);
    COM_RELEASE(g->target_tex);
    COM_RELEASE(g->readback_buf);
    g->readback_cap = 0uLL;
    g->target_state = D3D12_RESOURCE_STATE_COMMON;
}

static void release_swapchain(UiGpu *g) {
    if (!g) return;
    if (g->frame_waitable) {
        CloseHandle(g->frame_waitable);
        g->frame_waitable = NULL;
    }
    g->swapchain_waitable = false;
    g->frame_latency_ready = false;
    COM_RELEASE(g->swapchain);
}

static HRESULT create_swapchain_with_flags(
    UiGpu *g, const DXGI_SWAP_CHAIN_DESC1 *scd, IDXGISwapChain1 **out_sc1
) {
    *out_sc1 = NULL;
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP) {
        return IDXGIFactory6_CreateSwapChainForComposition(
            g->shared->factory, (IUnknown *)g->shared->queue, scd, NULL, out_sc1
        );
    }
    if (g->surf.kind == UI_WIN_SURFACE_HWND && g->surf.hwnd) {
        return IDXGIFactory6_CreateSwapChainForHwnd(
            g->shared->factory, (IUnknown *)g->shared->queue, (HWND)g->surf.hwnd,
            scd, NULL, NULL, out_sc1
        );
    }
    return E_FAIL;
}

// Consumes one token from the DXGI frame-latency semaphore before starting an onscreen frame so
// waiting for VSync sleeps in the kernel instead of spin-waiting inside IDXGISwapChain3::Present.
// Bounded timeout ensures occluded, minimized, or unbound composition swapchains cannot hang.
static void wait_frame_latency(UiGpu *g, DWORD timeout_ms) {
    if (!g || !g->frame_waitable || g->frame_latency_ready) return;
    if (WaitForSingleObject(g->frame_waitable, timeout_ms) == WAIT_OBJECT_0) {
        g->frame_latency_ready = true;
    }
}

static bool configure_targets(UiGpu *g) {
    uint32_t pw = (uint32_t)lroundf((float)g->width_pt * g->scale);
    uint32_t ph = (uint32_t)lroundf((float)g->height_pt * g->scale);
    if (pw == 0u) pw = 1u;
    if (ph == 0u) ph = 1u;
    if (pw > MAX_IMAGE_DIM) pw = MAX_IMAGE_DIM;
    if (ph > MAX_IMAGE_DIM) ph = MAX_IMAGE_DIM;

    bool have_target = g->headless ? (g->target_tex != NULL) : (g->swapchain != NULL && g->sc_bufs[0] != NULL);
    if (have_target && g->px_w == pw && g->px_h == ph) return true;

    wait_gpu_idle(g);
    drop_targets(g);
    if (!g->shared || !g->shared->device) return false;
    g->px_w = pw;
    g->px_h = ph;

    ID3D12Device *dev = g->shared->device;
    D3D12_RENDER_TARGET_VIEW_DESC rtvd;
    memset(&rtvd, 0, sizeof(rtvd));
    rtvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

    if (g->headless) {
        D3D12_CLEAR_VALUE cv;
        memset(&cv, 0, sizeof(cv));
        cv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cv.Color[0] = 22.0f / 255.0f;
        cv.Color[1] = 22.0f / 255.0f;
        cv.Color[2] = 24.0f / 255.0f;
        cv.Color[3] = 1.0f;
        g->target_tex = create_tex2d(
            dev, pw, ph, DXGI_FORMAT_B8G8R8A8_TYPELESS,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv
        );
        if (!g->target_tex) return false;
        g->target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12Device_CreateRenderTargetView(dev, g->target_tex, &rtvd, rtv_cpu(g, RTV_SLOT_HEADLESS));
        return true;
    }

    // Swapchain path (DirectComposition or HWND).
    if (!g->swapchain) {
        DXGI_SWAP_CHAIN_DESC1 scd;
        memset(&scd, 0, sizeof(scd));
        scd.Width = pw;
        scd.Height = ph;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1u;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = SWAPCHAIN_BUFFERS;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = (g->surf.kind == UI_WIN_SURFACE_DCOMP)
            ? DXGI_ALPHA_MODE_PREMULTIPLIED
            : DXGI_ALPHA_MODE_IGNORE;

        if (g->surf.kind != UI_WIN_SURFACE_DCOMP && !(g->surf.kind == UI_WIN_SURFACE_HWND && g->surf.hwnd)) {
            return false;
        }
        scd.Flags = (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        bool waitable = true;
        IDXGISwapChain1 *sc1 = NULL;
        HRESULT hr = create_swapchain_with_flags(g, &scd, &sc1);
        if (FAILED(hr) || !sc1) {
            COM_RELEASE(sc1);
            scd.Flags = 0u;
            waitable = false;
            hr = create_swapchain_with_flags(g, &scd, &sc1);
        }
        if (FAILED(hr) || !sc1) { COM_RELEASE(sc1); return false; }
        hr = IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&g->swapchain);
        COM_RELEASE(sc1);
        if (FAILED(hr) || !g->swapchain) return false;
        // Record the creation flag even if querying the handle fails: DXGI requires ResizeBuffers
        // to pass the exact same DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT bit.
        g->swapchain_waitable = waitable;
        g->frame_latency_ready = false;
        if (waitable) {
            HRESULT lhr = IDXGISwapChain3_SetMaximumFrameLatency(g->swapchain, SWAPCHAIN_MAX_LATENCY);
            if (SUCCEEDED(lhr)) {
                HANDLE fh = IDXGISwapChain3_GetFrameLatencyWaitableObject(g->swapchain);
                if (fh != NULL && fh != INVALID_HANDLE_VALUE) {
                    g->frame_waitable = fh;
                }
            }
        }
        g->swapchain_gen++;
    } else {
        UINT sc_flags = g->swapchain_waitable ? (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;
        HRESULT hr = IDXGISwapChain3_ResizeBuffers(
            g->swapchain, SWAPCHAIN_BUFFERS, pw, ph, DXGI_FORMAT_B8G8R8A8_UNORM, sc_flags
        );
        if (FAILED(hr)) return false;
    }

    for (uint32_t i = 0u; i < SWAPCHAIN_BUFFERS; i++) {
        HRESULT hr = IDXGISwapChain3_GetBuffer(g->swapchain, i, &IID_ID3D12Resource, (void **)&g->sc_bufs[i]);
        if (FAILED(hr) || !g->sc_bufs[i]) return false;
        ID3D12Device_CreateRenderTargetView(dev, g->sc_bufs[i], &rtvd, rtv_cpu(g, i));
    }
    return true;
}

static bool upload_rgba_to_tex(
    UiGpu *g, const uint8_t *pixels, uint32_t w, uint32_t h, uint32_t src_row_bytes,
    DXGI_FORMAT tex_fmt, ID3D12Resource **out_tex
) {
    *out_tex = NULL;
    if (!g || !g->shared || !g->shared->device || !pixels || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        return false;
    }
    ID3D12Device *dev = g->shared->device;
    ID3D12Resource *tex = create_tex2d(dev, w, h, tex_fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
    if (!tex) return false;

    uint32_t aligned_pitch = (uint32_t)align_up((uint64_t)w * 4uLL, (uint64_t)D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    uint64_t stage_bytes = (uint64_t)aligned_pitch * (uint64_t)h;
    ID3D12Resource *stage = create_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, stage_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!stage) {
        COM_RELEASE(tex);
        return false;
    }

    uint8_t *mapped = NULL;
    D3D12_RANGE zero_r = { 0u, 0u };
    if (FAILED(ID3D12Resource_Map(stage, 0u, &zero_r, (void **)&mapped)) || !mapped) {
        COM_RELEASE(stage);
        COM_RELEASE(tex);
        return false;
    }
    uint32_t tight = w * 4u;
    for (uint32_t y = 0u; y < h; y++) {
        memcpy(mapped + (size_t)y * aligned_pitch, pixels + (size_t)y * src_row_bytes, tight);
    }
    ID3D12Resource_Unmap(stage, 0u, NULL);

    // Wait for GPU idle and execute a quick copy+transition using ring slot 0 allocator.
    wait_gpu_idle(g);
    ID3D12CommandAllocator *alloc = g->allocs[0];
    if (FAILED(ID3D12CommandAllocator_Reset(alloc)) || FAILED(ID3D12GraphicsCommandList_Reset(g->cmd, alloc, NULL))) {
        COM_RELEASE(stage);
        COM_RELEASE(tex);
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dst_loc = {
        .pResource = tex,
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        .SubresourceIndex = 0u,
    };
    D3D12_TEXTURE_COPY_LOCATION src_loc = {
        .pResource = stage,
        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = {
            .Offset = 0uLL,
            .Footprint = {
                .Format = tex_fmt,
                .Width = w,
                .Height = h,
                .Depth = 1u,
                .RowPitch = aligned_pitch,
            },
        },
    };
    ID3D12GraphicsCommandList_CopyTextureRegion(g->cmd, &dst_loc, 0u, 0u, 0u, &src_loc, NULL);
    barrier_transition(g->cmd, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (FAILED(ID3D12GraphicsCommandList_Close(g->cmd))) {
        COM_RELEASE(stage);
        COM_RELEASE(tex);
        return false;
    }
    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)g->cmd };
    ID3D12CommandQueue_ExecuteCommandLists(g->shared->queue, 1u, lists);
    wait_gpu_idle(g);
    COM_RELEASE(stage);
    *out_tex = tex;
    return true;
}

// Lets the texture and its staging buffers go. The GPU must be done with them.
static void drop_image(UiGpu *g, TexSlot *t) {
    if (t->staged != 0u && g->staged_images > 0u) g->staged_images--;
    if (t->still && g->still_images > 0u) g->still_images--;
    for (uint32_t i = 0u; i < RING_COUNT; i++) {
        if (t->stage[i] && t->stage_ptr[i]) ID3D12Resource_Unmap(t->stage[i], 0u, NULL);
        COM_RELEASE(t->stage[i]);
    }
    COM_RELEASE(t->tex);
    memset(t, 0, sizeof(*t));
}

// Frees what the GPU is done with: textures that were let go, and the buffers of still pictures.
static void sweep_images(UiGpu *g) {
    if ((g->dead_count <= MAX_DEAD_IMAGES / 2u && g->still_images == 0u && !g->large_dead) || !g->fence) return;
    uint64_t done = ID3D12Fence_GetCompletedValue(g->fence);
    uint32_t kept = 0u;
    for (uint32_t i = 0u; i < g->dead_count; i++) {
        // Small ones wait for the next picture of their size, unless there are many.
        bool keep = (uint64_t)g->dead[i].slot.w * g->dead[i].slot.h <= POOL_PIXELS && g->dead_count - i <= MAX_DEAD_IMAGES / 2u;
        if (g->dead[i].fence <= done && !keep) drop_image(g, &g->dead[i].slot);
        else {
            if (kept != i) g->dead[kept] = g->dead[i];
            kept++;
        }
    }
    g->dead_count = kept;
    g->large_dead = false;
    for (uint32_t i = 0u; i < kept; i++) if ((uint64_t)g->dead[i].slot.w * g->dead[i].slot.h > POOL_PIXELS) g->large_dead = true;
    for (uint32_t i = 0u; i < MAX_IMAGES && g->still_images > 0u; i++) {
        TexSlot *t = &g->images[i];
        if (!t->still || t->staged != 0u || t->stage_fence[0] > done) continue;
        if (t->stage[0] && t->stage_ptr[0]) ID3D12Resource_Unmap(t->stage[0], 0u, NULL);
        COM_RELEASE(t->stage[0]);
        t->stage_ptr[0] = NULL;
        t->still = false;
        g->still_images--;
    }
}

// Takes an image out of its slot without waiting for frames that still show it.
static void bury_image(UiGpu *g, uint32_t ix) {
    TexSlot *t = &g->images[ix];
    if (!t->tex) return;
    sweep_images(g);
    if (g->dead_count == MAX_DEAD_IMAGES) {
        wait_fence_value(g, g->dead[0].fence);
        sweep_images(g);
    }
    if (t->staged != 0u && g->staged_images > 0u) g->staged_images--;
    if (t->still && g->still_images > 0u) g->still_images--;
    t->staged = 0u;
    t->still = false;
    g->image_fence[ix] = g->fence_next;
    t->pooled = false;
    if (g->dead_count < MAX_DEAD_IMAGES) {
        g->dead[g->dead_count++] = (DeadTex){ .slot = *t, .fence = g->fence_next };
        if ((uint64_t)t->w * t->h > POOL_PIXELS) g->large_dead = true;
    }
    else {
        wait_gpu_idle(g);
        drop_image(g, t);
    }
    memset(t, 0, sizeof(*t));
}

// A free texture of this size whose last frame is through, with nothing else in it.
static ID3D12Resource *used_texture(UiGpu *g, uint32_t w, uint32_t h) {
    if ((uint64_t)w * h > POOL_PIXELS || g->dead_count == 0u) return NULL;
    uint64_t done = ID3D12Fence_GetCompletedValue(g->fence);
    for (uint32_t i = 0u; i < g->dead_count; i++) {
        TexSlot *t = &g->dead[i].slot;
        if (t->w != w || t->h != h || g->dead[i].fence > done) continue;
        ID3D12Resource *tex = t->tex;
        t->tex = NULL;
        drop_image(g, t);
        for (uint32_t k = i + 1u; k < g->dead_count; k++) g->dead[k - 1u] = g->dead[k];
        g->dead_count--;
        return tex;
    }
    return NULL;
}

// Puts the pixels of a new small picture into the buffer of the next frame. False when they do not fit or the buffer is in use.
static bool pool_image(UiGpu *g, TexSlot *t, const uint8_t *rgba) {
    if ((uint64_t)t->w * t->h > POOL_PIXELS) return false;
    PoolBuf *b = &g->pool[g->pool_ix];
    if (b->used == 0uLL && b->fence > ID3D12Fence_GetCompletedValue(g->fence)) return false;
    if (!b->buf) {
        b->buf = create_buffer(g->shared->device, D3D12_HEAP_TYPE_UPLOAD, POOL_BYTES, D3D12_RESOURCE_STATE_GENERIC_READ);
        D3D12_RANGE none = { 0u, 0u };
        if (!b->buf || FAILED(ID3D12Resource_Map(b->buf, 0u, &none, (void **)&b->ptr)) || !b->ptr) {
            COM_RELEASE(b->buf);
            b->ptr = NULL;
            return false;
        }
    }
    uint64_t pitch = align_up((uint64_t)t->w * 4uLL, (uint64_t)D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    uint64_t at = align_up(b->used, (uint64_t)D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (at + pitch * t->h > POOL_BYTES) return false;
    for (uint32_t y = 0u; y < t->h; y++) memcpy(b->ptr + at + (size_t)y * pitch, rgba + (size_t)y * t->w * 4u, (size_t)t->w * 4u);
    b->used = at + pitch * t->h;
    t->pooled = true;
    t->pool_at = at;
    t->staged = 1u;
    g->staged_images++;
    return true;
}

// Takes new pixels for a texture that keeps its size. A video changes its picture 30 times a second: a new texture and a
// wait for the GPU each time would stop the UI thread. The next present copies the pixels in its own command list.
static bool stage_image(UiGpu *g, TexSlot *t, const uint8_t *rgba) {
    uint32_t pitch = (uint32_t)align_up((uint64_t)t->w * 4uLL, (uint64_t)D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    if (t->pooled) {
        // Its first pixels were not drawn yet: the new ones take their place.
        uint8_t *to = g->pool[g->pool_ix].ptr + t->pool_at;
        for (uint32_t y = 0u; y < t->h; y++) memcpy(to + (size_t)y * pitch, rgba + (size_t)y * t->w * 4u, (size_t)t->w * 4u);
        return true;
    }
    // Pixels nobody has seen yet are replaced. Otherwise the buffer that was used longest ago.
    uint32_t at = t->staged != 0u ? t->staged - 1u : 0u;
    if (t->staged == 0u) {
        for (uint32_t i = 1u; i < RING_COUNT; i++) if (t->stage_fence[i] < t->stage_fence[at]) at = i;
        wait_fence_value(g, t->stage_fence[at]);
    }
    if (!t->stage[at]) {
        t->stage[at] = create_buffer(g->shared->device, D3D12_HEAP_TYPE_UPLOAD, (uint64_t)pitch * t->h, D3D12_RESOURCE_STATE_GENERIC_READ);
        D3D12_RANGE none = { 0u, 0u };
        if (!t->stage[at] || FAILED(ID3D12Resource_Map(t->stage[at], 0u, &none, (void **)&t->stage_ptr[at])) || !t->stage_ptr[at]) {
            COM_RELEASE(t->stage[at]);
            t->stage_ptr[at] = NULL;
            return false;
        }
    }
    size_t tight = (size_t)t->w * 4u;
    if (pitch == tight) memcpy(t->stage_ptr[at], rgba, tight * t->h);
    else for (uint32_t y = 0u; y < t->h; y++) memcpy(t->stage_ptr[at] + (size_t)y * pitch, rgba + (size_t)y * tight, tight);
    if (t->staged == 0u) g->staged_images++;
    t->staged = at + 1u;
    return true;
}

// Records the copies of all pixels that wait.
static void copy_staged_images(UiGpu *g) {
    for (uint32_t i = 0u, left = g->staged_images; i < MAX_IMAGES && left > 0u; i++) {
        TexSlot *t = &g->images[i];
        if (t->staged == 0u) continue;
        left--;
        D3D12_TEXTURE_COPY_LOCATION dst_loc = { .pResource = t->tex, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0u };
        D3D12_TEXTURE_COPY_LOCATION src_loc = {
            .pResource = t->pooled ? g->pool[g->pool_ix].buf : t->stage[t->staged - 1u],
            .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            .PlacedFootprint = {
                .Offset = t->pooled ? t->pool_at : 0uLL,
                .Footprint = {
                    .Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                    .Width = t->w,
                    .Height = t->h,
                    .Depth = 1u,
                    .RowPitch = (uint32_t)align_up((uint64_t)t->w * 4uLL, (uint64_t)D3D12_TEXTURE_DATA_PITCH_ALIGNMENT),
                },
            },
        };
        barrier_transition(g->cmd, t->tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList_CopyTextureRegion(g->cmd, &dst_loc, 0u, 0u, 0u, &src_loc, NULL);
        barrier_transition(g->cmd, t->tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
}

// The copies are on their way: a buffer is free again when the GPU passed `fence`.
static void note_staged_copied(UiGpu *g, uint64_t fence) {
    for (uint32_t i = 0u; i < MAX_IMAGES && g->staged_images > 0u; i++) {
        TexSlot *t = &g->images[i];
        if (t->staged == 0u) continue;
        if (t->pooled) t->pooled = false;
        else t->stage_fence[t->staged - 1u] = fence;
        t->staged = 0u;
        g->staged_images--;
    }
    if (g->pool[g->pool_ix].used > 0uLL) {
        g->pool[g->pool_ix].used = 0uLL;
        g->pool[g->pool_ix].fence = fence;
        g->pool_ix = (g->pool_ix + 1u) % RING_COUNT;
    }
}

static void drop_frame_upload(FrameUpload *slot) {
    if (slot->buf && slot->ptr) ID3D12Resource_Unmap(slot->buf, 0u, NULL);
    COM_RELEASE(slot->buf);
    memset(slot, 0, sizeof(*slot));
}

// Called after this slot's fence. Small windows need only a fraction of the instance limits.
// Keep each section's high-water mark so resizing one cannot shrink and regrow another.
static bool ensure_frame_upload(UiGpu *g, uint32_t ri, const uint32_t counts[SRV_RING_STRIDE]) {
    FrameUpload *slot = &g->ring[ri];
    bool grow = !slot->buf;
    for (uint32_t i = 0u; i < SRV_RING_STRIDE; i++) {
        if (counts[i] > slot->capacity[i]) grow = true;
    }
    if (!grow) return true;

    FrameUpload next = { 0 };
    uint64_t bytes = RING_ALIGN; // frame constants at offset zero
    for (uint32_t i = 0u; i < SRV_RING_STRIDE; i++) {
        uint32_t cap = slot->capacity[i] ? slot->capacity[i] : 64u;
        while (cap < counts[i]) cap *= 2u;
        next.capacity[i] = cap;
        next.offset[i] = bytes;
        bytes = align_up_any(bytes + (uint64_t)cap * frame_stride[i], RING_ALIGN);
    }
    ID3D12Device *dev = g->shared->device;
    next.buf = create_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!next.buf) return false;
    D3D12_RANGE none = { 0u, 0u };
    if (FAILED(ID3D12Resource_Map(next.buf, 0u, &none, (void **)&next.ptr)) || !next.ptr) {
        COM_RELEASE(next.buf);
        return false;
    }
    next.gpu = ID3D12Resource_GetGPUVirtualAddress(next.buf);
    for (uint32_t i = 0u; i < SRV_RING_STRIDE; i++) {
        write_buf_srv(dev, next.buf, next.offset[i], next.capacity[i], frame_stride[i], srv_cpu(g, ri * SRV_RING_STRIDE + i));
    }
    drop_frame_upload(slot);
    *slot = next;
    return true;
}

static void release_gpu_objects(UiGpu *g, bool skip_wait) {
    if (!skip_wait) wait_gpu_idle(g);
    drop_targets(g);
    release_swapchain(g);
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) drop_image(g, &g->images[i]);
    for (uint32_t i = 0u; i < g->dead_count; i++) drop_image(g, &g->dead[i].slot);
    g->dead_count = 0u;
    g->large_dead = false;
    for (uint32_t i = 0u; i < RING_COUNT; i++) {
        if (g->pool[i].buf && g->pool[i].ptr) ID3D12Resource_Unmap(g->pool[i].buf, 0u, NULL);
        COM_RELEASE(g->pool[i].buf);
    }
    memset(g->pool, 0, sizeof(g->pool));
    g->pool_ix = 0u;
    for (uint32_t i = 0u; i < UI_MAX_EXTERNAL; i++) {
        COM_RELEASE(g->externals[i].tex);
        memset(&g->externals[i], 0, sizeof(g->externals[i]));
    }
    COM_RELEASE(g->dummy_tex);
    if (g->atlas_upload && g->atlas_upload_ptr) {
        ID3D12Resource_Unmap(g->atlas_upload, 0u, NULL);
        g->atlas_upload_ptr = NULL;
    }
    COM_RELEASE(g->atlas_upload);
    g->atlas_upload_rows = 0u;
    COM_RELEASE(g->atlas_tex);
    g->atlas_rows = 0u;
    for (uint32_t i = 0u; i < RING_COUNT; i++) drop_frame_upload(&g->ring[i]);
    COM_RELEASE(g->cmd);
    for (uint32_t i = 0u; i < RING_COUNT; i++) COM_RELEASE(g->allocs[i]);
    COM_RELEASE(g->fence);
    COM_RELEASE(g->rtv_heap);
    COM_RELEASE(g->srv_heap);
}

// The previous copy has passed its fence before the buffer is replaced.
static bool ensure_atlas_upload(UiGpu *g, uint32_t rows) {
    if (rows <= g->atlas_upload_rows) return true;
    uint32_t capacity = 128u;
    while (capacity < rows) capacity *= 2u;
    ID3D12Resource *buf = create_buffer(g->shared->device, D3D12_HEAP_TYPE_UPLOAD,
        (uint64_t)capacity * UI_ATLAS_DIM, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!buf) return false;
    D3D12_RANGE none = { 0u, 0u };
    uint8_t *ptr = NULL;
    if (FAILED(ID3D12Resource_Map(buf, 0u, &none, (void **)&ptr)) || !ptr) {
        COM_RELEASE(buf);
        return false;
    }
    if (g->atlas_upload) ID3D12Resource_Unmap(g->atlas_upload, 0u, NULL);
    COM_RELEASE(g->atlas_upload);
    g->atlas_upload = buf;
    g->atlas_upload_ptr = ptr;
    g->atlas_upload_rows = capacity;
    return true;
}

// The CPU atlas doubles as shelves fill. Replace the shared descriptor only after
// earlier frames have finished sampling it, then upload even the unchanged shelves.
static bool ensure_atlas_texture(UiGpu *g) {
    uint32_t rows = ui_text_atlas_rows(g->text);
    if (rows == g->atlas_rows) return true;
    ID3D12Resource *tex = create_tex2d(g->shared->device, UI_ATLAS_DIM, rows, DXGI_FORMAT_R8_UNORM,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL);
    if (!tex) return false;
    if (g->atlas_tex) {
        wait_gpu_idle(g);
        COM_RELEASE(g->atlas_tex);
        ui_text_mark_all_dirty(g->text);
    }
    g->atlas_tex = tex;
    g->atlas_rows = rows;
    write_tex_srv(g->shared->device, tex, DXGI_FORMAT_R8_UNORM, srv_cpu(g, SRV_SLOT_ATLAS));
    return true;
}

// UVs are binary16 pairs. A nonzero coordinate is at least 1/2048, so it
// is normal. Adjust its exponent directly to avoid half-float runtime calls.
static void scale_atlas_y(blood_f16x2 *uv, uint16_t exponent) {
    uint16_t bits[2];
    memcpy(bits, uv, sizeof(bits));
    if (bits[1]) bits[1] += exponent;
    memcpy(uv, bits, sizeof(bits));
}

static bool create_gpu_objects(UiGpu *g) {
    ID3D12Device *dev = g->shared->device;
    g->dev_gen = g->shared->generation;

    // 1. Tightly bounded SRV heap (340 slots) & RTV heap (8 slots). 0 sampler heap!
    D3D12_DESCRIPTOR_HEAP_DESC srvd = {
        .Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        .NumDescriptors = SRV_HEAP_CAP,
        .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
        .NodeMask = 0u,
    };
    if (FAILED(ID3D12Device_CreateDescriptorHeap(dev, &srvd, &IID_ID3D12DescriptorHeap, (void **)&g->srv_heap))) return false;
    g->srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC rtvd = {
        .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
        .NumDescriptors = RTV_HEAP_CAP,
        .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
        .NodeMask = 0u,
    };
    if (FAILED(ID3D12Device_CreateDescriptorHeap(dev, &rtvd, &IID_ID3D12DescriptorHeap, (void **)&g->rtv_heap))) return false;
    g->rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    // 2. Fence + command allocators + graphics command list.
    if (FAILED(ID3D12Device_CreateFence(dev, 0uLL, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&g->fence))) return false;
    g->fence_next = 0uLL;
    g->atlas_fence = 0uLL;
    memset(g->image_fence, 0, sizeof(g->image_fence));
    memset(g->ring_fence, 0, sizeof(g->ring_fence));
    for (uint32_t i = 0u; i < RING_COUNT; i++) {
        if (FAILED(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&g->allocs[i]))) {
            return false;
        }
    }
    if (FAILED(ID3D12Device_CreateCommandList(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, g->allocs[0], NULL, &IID_ID3D12GraphicsCommandList, (void **)&g->cmd))) {
        return false;
    }
    (void)ID3D12GraphicsCommandList_Close(g->cmd);

    // 3. Frame upload slots are allocated on first use, once the instance counts are known.

    // 4. R8 glyph texture. The upload buffer grows with the largest dirty span.
    if (!ensure_atlas_texture(g)) return false;

    // 5. Dummy 1x1 transparent RGBA8 texture (bound when no image slot is selected).
    static const uint8_t zero_px[4] = { 0u, 0u, 0u, 0u };
    if (!upload_rgba_to_tex(g, zero_px, 1u, 1u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, &g->dummy_tex)) return false;
    write_tex_srv(dev, g->dummy_tex, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, srv_cpu(g, SRV_SLOT_DUMMY));

    return configure_targets(g);
}

// The arrays a frame is put together in, 2.2 MB. Nothing in them outlives ui_gpu_render, so a frame borrows a set and gives it back: there are as many
// sets as frames were ever put together at the same time, which is one for a program with one UI thread.
typedef struct FrameScratch {
    struct FrameScratch *next;
    StrokeInst *strokes; // only for frames whose strokes come unsorted
    QuadInst    quads[MAX_QUADS];
    TriInst     tris[MAX_TRIS];
    GlyphInst   glyphs[MAX_GLYPHS];
    ClipRect    clips[MAX_CLIPS];
    ImageInst   imgs[MAX_IMAGE_INSTS];
} FrameScratch;

static SRWLOCK       g_scratch_lock = SRWLOCK_INIT;
static FrameScratch *g_scratch = NULL;

static FrameScratch *borrow_scratch(void) {
    AcquireSRWLockExclusive(&g_scratch_lock);
    FrameScratch *t = g_scratch;
    if (t) g_scratch = t->next;
    ReleaseSRWLockExclusive(&g_scratch_lock);
    if (t) return t;
    t = _aligned_malloc(sizeof(*t), _Alignof(FrameScratch));
    if (t) memset(t, 0, sizeof(*t));
    return t;
}

static void return_scratch(FrameScratch **lent) {
    FrameScratch *t = *lent;
    if (!t) return;
    AcquireSRWLockExclusive(&g_scratch_lock);
    t->next = g_scratch;
    g_scratch = t;
    ReleaseSRWLockExclusive(&g_scratch_lock);
}

UiGpu *ui_gpu_prepare(const UiWinSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    UiGpu *g = calloc(1, sizeof(UiGpu));
    if (!g) return NULL;
    if (surf) g->surf = *surf;
    g->headless = (!surf || surf->kind == UI_WIN_SURFACE_HEADLESS);
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    g->scale = (isfinite(scale) && scale >= 0.5f) ? scale : 1.0f;

    g->fence_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g->text     = ui_text_create(g->scale);
    if (!g->fence_ev || !g->text) {
        ui_gpu_destroy(g);
        return NULL;
    }
    return g;
}

bool ui_gpu_start(UiGpu *g, UiWinSurfaceKind kind) {
    // A second attempt uses the HWND instead of DirectComposition. Keep the registered fonts.
    if (g->shared) release_gpu_objects(g, false);
    else g->shared = shared_acquire(g->surf.prefer_warp);
    g->surf.kind = kind;
    if (!g->shared) return false;
    if (create_gpu_objects(g)) return true;
    // Half of the objects are no renderer: a resize would use what is not there.
    release_gpu_objects(g, true);
    shared_release(g->shared, g->surf.prefer_warp);
    g->shared = NULL;
    return false;
}

UiGpu *ui_gpu_create(const UiWinSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    UiGpu *g = ui_gpu_prepare(surf, width_pt, height_pt, scale);
    if (g && !ui_gpu_start(g, g->surf.kind)) {
        ui_gpu_destroy(g);
        return NULL;
    }
    return g;
}

void ui_gpu_destroy(UiGpu *g) {
    if (!g) return;
    release_gpu_objects(g, false);
    if (g->shared) {
        shared_release(g->shared, g->surf.prefer_warp);
        g->shared = NULL;
    }
    if (g->fence_ev) {
        CloseHandle(g->fence_ev);
        g->fence_ev = NULL;
    }
    if (g->text) {
        ui_text_destroy(g->text);
        g->text = NULL;
    }
    free(g);
}

bool ui_gpu_resize(UiGpu *g, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!g) return false;
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    if (isfinite(scale) && scale >= 0.5f) {
        g->scale = scale;
        ui_text_set_scale(g->text, scale);
    }
    return !g->shared || configure_targets(g);
}

#define RECOVER_BACKOFF_MIN_US   50000uLL   // 50 ms
#define RECOVER_BACKOFF_MAX_US   2000000uLL // 2000 ms
#define RECOVER_HEALTHY_PRESENTS 4u

#ifdef UI_WIN_TEST
static bool g_test_force_recover_fail = false;
void ui_gpu_test_force_recover_fail(bool enable) { g_test_force_recover_fail = enable; }
#endif

static void note_recover_failed(UiGpu *g) {
    uint64_t next_bo = (g->recover_backoff_us == 0uLL)
        ? RECOVER_BACKOFF_MIN_US
        : g->recover_backoff_us * 2uLL;
    if (next_bo > RECOVER_BACKOFF_MAX_US) next_bo = RECOVER_BACKOFF_MAX_US;
    g->recover_backoff_us = next_bo;
    g->next_recover_us = now_us() + next_bo;
    g->healthy_presents = 0u;
}

bool ui_gpu_recover_device_removed(UiGpu *g) {
    if (!g) return false;
    g->device_removed_count++;
    g->healthy_presents = 0u;
    UiWinShared *old_shared = g->shared;
    uint64_t stale_gen = g->dev_gen;
    bool old_removed = !old_shared || !old_shared->device ||
                       ID3D12Device_GetDeviceRemovedReason(old_shared->device) != S_OK;

    // Release per-window objects while old_shared is still ref-held (skips fence wait if device is removed).
    release_gpu_objects(g, old_removed);

    // Acquire or create a brand-new refcounted generation without mutating old_shared for other windows.
    UiWinShared *fresh = NULL;
#ifdef UI_WIN_TEST
    if (!g_test_force_recover_fail) {
        fresh = shared_acquire_next(stale_gen, g->surf.prefer_warp);
    }
#else
    fresh = shared_acquire_next(stale_gen, g->surf.prefer_warp);
#endif
    g->shared = fresh;
    g->dev_gen = fresh ? fresh->generation : stale_gen;

    // Drop this window's ref on old_shared AFTER releasing its per-window resources.
    if (old_shared) {
        shared_release(old_shared, g->surf.prefer_warp);
    }
    if (!g->shared) {
        g->device_lost = true;
        note_recover_failed(g);
        return false;
    }

    if (!create_gpu_objects(g)) {
        release_gpu_objects(g, true);
        shared_release(g->shared, g->surf.prefer_warp);
        g->shared = NULL;
        g->device_lost = true;
        note_recover_failed(g);
        return false;
    }
    // Keep recover_backoff_us armed until RECOVER_HEALTHY_PRESENTS consecutive frames present
    // and signal cleanly so persistent immediate device removal backs off instead of spinning.
    g->device_lost = false;
    g->next_recover_us = 0uLL;
    g->healthy_presents = 0u;
    ui_text_mark_all_dirty(g->text);
    return true;
}

static bool check_device_ok(UiGpu *g) {
    if (!g) return false;
    bool need_recover = g->device_lost;
    if (!g->shared || !g->shared->device) {
        need_recover = true;
    } else {
        HRESULT reason = ID3D12Device_GetDeviceRemovedReason(g->shared->device);
        if (reason != S_OK || shared_has_newer_gen(g->dev_gen, g->surf.prefer_warp)) {
            need_recover = true;
        }
    }
    if (!need_recover) {
        return true;
    }
    uint64_t now = now_us();
    if (g->next_recover_us != 0uLL && now < g->next_recover_us) {
        return false;
    }
    return ui_gpu_recover_device_removed(g);
}

// -----------------------------------------------------------------------------
// Draw helpers (6 fixed instanced PSOs, DrawInstanced(6, count, 0, first))
// -----------------------------------------------------------------------------
static void set_draw_cb(ID3D12GraphicsCommandList *cmd, uint32_t base_inst, uint32_t clip_cnt, uint32_t img_flags) {
    uint32_t vals[4] = { base_inst, clip_cnt, img_flags, 0u };
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(cmd, 0u, 4u, vals, 0u);
}

static void draw_quads(UiGpu *g, ID3D12GraphicsCommandList *cmd, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    uint32_t i = first, end = first + count;
    while (i < end) {
        bool is_vib = (g->quads[i].kind == 1u);
        uint32_t j = i + 1u;
        while (j < end && (g->quads[j].kind == 1u) == is_vib) j++;
        ID3D12PipelineState *pso = is_vib ? shared_vibrancy_pso(g->shared) : g->shared->quad_pso;
        if (pso) {
            ID3D12GraphicsCommandList_SetPipelineState(cmd, pso);
            set_draw_cb(cmd, i, clip_cnt, 0u);
            ID3D12GraphicsCommandList_DrawInstanced(cmd, 6u, j - i, 0u, i);
        }
        i = j;
    }
}

static void draw_simple(
    ID3D12GraphicsCommandList *cmd, ID3D12PipelineState *pso,
    uint32_t first, uint32_t count, uint32_t clip_cnt
) {
    if (count == 0u || !pso) return;
    ID3D12GraphicsCommandList_SetPipelineState(cmd, pso);
    set_draw_cb(cmd, first, clip_cnt, 0u);
    ID3D12GraphicsCommandList_DrawInstanced(cmd, 6u, count, 0u, first);
}

static void draw_images(UiGpu *g, ID3D12GraphicsCommandList *cmd, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    if (count == 0u) return;
    ID3D12GraphicsCommandList_SetPipelineState(cmd, g->shared->image_pso);
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint32_t raw = g->imgs[i].image;
        uint32_t j = i + 1u;
        while (j < end && g->imgs[j].image == raw) j++;
        uint32_t srv_slot = UINT32_MAX;
        uint32_t img_flags = 0u;
        if ((raw & UI_IMAGE_EXTERNAL) != 0u) {
            uint32_t es = raw & ~UI_IMAGE_EXTERNAL;
            if (es >= 1u && es <= UI_MAX_EXTERNAL && g->externals[es - 1u].tex) {
                srv_slot = SRV_SLOT_EXTERNALS + (es - 1u);
                img_flags = g->externals[es - 1u].premul ? 1u : 0u;
            }
        } else if (raw >= 1u && raw <= MAX_IMAGES && g->images[raw - 1u].tex) {
            srv_slot = SRV_SLOT_IMAGES + (raw - 1u);
        }
        if (srv_slot != UINT32_MAX) {
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cmd, 4u, srv_gpu(g, srv_slot));
            set_draw_cb(cmd, i, clip_cnt, img_flags);
            ID3D12GraphicsCommandList_DrawInstanced(cmd, 6u, j - i, 0u, i);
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

typedef struct UiGlyphBand {
    uint32_t band;
    uint32_t first;
    uint32_t count;
} UiGlyphBand;

static uint32_t shape_layer_glyphs(
    UiText *text,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t max_band, const uint32_t run_mask[UI_BAND_MASK_WORDS],
    GlyphInst *glyphs, uint32_t start,
    ClipRect *clips, uint32_t *clip_count, uint32_t fb_cn,
    UiGlyphBand *out_bands, uint32_t *out_band_n
) {
    *out_band_n = 0u;
    if (max_band == 0u) {
        return ui_text_shape(
            text, runs, run_count, text_bytes, text_len, overlay,
            glyphs, start, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
        );
    }
    uint32_t cur = start;
    uint32_t bn = 0u;
    for (uint32_t b = ui_band_mask_next(run_mask, 0u); b <= max_band; b = ui_band_mask_next(run_mask, b + 1u)) {
        if (cur >= MAX_GLYPHS) break;
        uint32_t n = ui_text_shape_band(
            text, runs, run_count, text_bytes, text_len, overlay, b,
            glyphs, cur, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
        );
        if (n > 0u) {
            out_bands[bn++] = (UiGlyphBand){ .band = b, .first = cur, .count = n };
            cur += n;
        }
    }
    *out_band_n = bn;
    return cur - start;
}

static void draw_layer(
    UiGpu *g, ID3D12GraphicsCommandList *cmd,
    uint32_t max_band, const uint32_t mask[UI_BAND_MASK_WORDS],
    uint32_t q_first, uint32_t q_count,
    uint32_t t_first, uint32_t t_count,
    uint32_t i_first, uint32_t i_count,
    const StrokeInst *s_src, uint32_t s_first, uint32_t s_count,
    uint32_t ig_first, uint32_t ig_count,
    const UiGlyphBand *ig_bands, uint32_t ig_band_n,
    uint32_t g_first, uint32_t g_count,
    const UiGlyphBand *g_bands, uint32_t g_band_n,
    uint32_t clip_cnt
) {
    if (max_band == 0u) {
        draw_quads(g, cmd, q_first, q_count, clip_cnt);
        if (t_count > 0u) draw_simple(cmd, shared_tri_pso(g->shared), t_first, t_count, clip_cnt);
        draw_images(g, cmd, i_first, i_count, clip_cnt);
        if (s_count > 0u) draw_simple(cmd, shared_stroke_pso(g->shared), s_first, s_count, clip_cnt);
        draw_simple(cmd, g->shared->glyph_pso, ig_first, ig_count, clip_cnt);
        draw_simple(cmd, g->shared->glyph_pso, g_first, g_count, clip_cnt);
        return;
    }
    uint32_t qi = q_first, qe = q_first + q_count;
    uint32_t ti = t_first, te = t_first + t_count;
    uint32_t ii = i_first, ie = i_first + i_count;
    uint32_t si = s_first, se = s_first + s_count;
    uint32_t igi = 0u, gi = 0u;
    for (uint32_t b = ui_band_mask_next(mask, 0u); b <= max_band; b = ui_band_mask_next(mask, b + 1u)) {
        if (qi < qe && ui_draw_band(g->quads[qi].flags) == b) {
            uint32_t q_end = ui_quad_band_end(g->quads, qi, qe, b);
            draw_quads(g, cmd, qi, q_end - qi, clip_cnt);
            qi = q_end;
        }
        if (ti < te && ui_tri_band(&g->tris[ti]) == b) {
            uint32_t t_end = ui_tri_band_end(g->tris, ti, te, b);
            draw_simple(cmd, shared_tri_pso(g->shared), ti, t_end - ti, clip_cnt);
            ti = t_end;
        }
        if (ii < ie && ui_draw_band(g->imgs[ii].flags) == b) {
            uint32_t i_end = ui_image_band_end(g->imgs, ii, ie, b);
            draw_images(g, cmd, ii, i_end - ii, clip_cnt);
            ii = i_end;
        }
        if (si < se && ui_stroke_band(&s_src[si]) == b) {
            uint32_t s_end = ui_stroke_band_end(s_src, si, se, b);
            draw_simple(cmd, shared_stroke_pso(g->shared), si, s_end - si, clip_cnt);
            si = s_end;
        }
        if (igi < ig_band_n && ig_bands[igi].band == b) {
            draw_simple(cmd, g->shared->glyph_pso, ig_bands[igi].first, ig_bands[igi].count, clip_cnt);
            igi++;
        }
        if (gi < g_band_n && g_bands[gi].band == b) {
            draw_simple(cmd, g->shared->glyph_pso, g_bands[gi].first, g_bands[gi].count, clip_cnt);
            gi++;
        }
    }
}

void ui_gpu_set_icon_run_prefix(UiGpu *g, uint32_t count) {
    if (g) g->icon_run_prefix = count;
}

// The texture a headless window draws into; a window with a swap chain copies its frame there for a screenshot.
static void ensure_target(UiGpu *g) {
    if (g->target_tex || g->px_w == 0u || g->px_h == 0u) return;
    D3D12_CLEAR_VALUE cv;
    memset(&cv, 0, sizeof(cv));
    cv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    cv.Color[0] = 22.0f / 255.0f;
    cv.Color[1] = 22.0f / 255.0f;
    cv.Color[2] = 24.0f / 255.0f;
    cv.Color[3] = 1.0f;
    g->target_tex = create_tex2d(
        g->shared->device, g->px_w, g->px_h, DXGI_FORMAT_B8G8R8A8_TYPELESS,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv
    );
    if (g->target_tex) {
        D3D12_RENDER_TARGET_VIEW_DESC rtvd;
        memset(&rtvd, 0, sizeof(rtvd));
        rtvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g->target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12Device_CreateRenderTargetView(g->shared->device, g->target_tex, &rtvd, rtv_cpu(g, RTV_SLOT_HEADLESS));
    }
}

uint64_t ui_gpu_render(
    UiGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const TriInst *tris, uint32_t tri_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt,
    uint64_t flags
) {
    if (!g) return 0uLL;
    FrameScratch *scratch __attribute__((cleanup(return_scratch))) = borrow_scratch();
    if (!scratch) return 0uLL;
    g->quads = scratch->quads;
    g->tris = scratch->tris;
    g->glyphs = scratch->glyphs;
    g->clips = scratch->clips;
    g->imgs = scratch->imgs;
    g->strokes = scratch->strokes;
    uint32_t ic_prefix = g->icon_run_prefix;
    g->icon_run_prefix = 0u;
    if (ic_prefix > run_count) ic_prefix = run_count;
    if (!check_device_ok(g) || !configure_targets(g)) return 0uLL;
    bool use_offscreen = g->headless || ((flags & UI_PRESENT_OFFSCREEN) != 0u);
    if (!use_offscreen) {
        wait_frame_latency(g, FRAME_LATENCY_WAIT_MS);
    }
    ui_text_begin_frame(g->text);

    // 1. Partition quads (base then overlay, band-sorted), prepending opaque sidebar backing if requested.
    uint32_t qn = 0u;
    if (isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f) {
        QuadInst bg;
        memset(&bg, 0, sizeof(bg));
        bg.rect = (blood_f32x4){ 0.0f, 0.0f, sidebar_w_pt, (float)g->height_pt };
        bg.fill = ui_f16x4(ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(26u), 1.0f);
        g->quads[qn++] = bg;
    }
    // Copy frame clips into slots 0..fb_cn first (text shaping appends after fb_cn).
    uint32_t fb_cn = clips ? (clip_count < MAX_CLIPS ? clip_count : MAX_CLIPS) : 0u;
    if (fb_cn > 0u) memcpy(g->clips, clips, (size_t)fb_cn * sizeof(ClipRect));

    uint32_t base_mask[UI_BAND_MASK_WORDS], ov_mask[UI_BAND_MASK_WORDS];
    uint32_t part_base_m[UI_BAND_MASK_WORDS], part_ov_m[UI_BAND_MASK_WORDS];
    uint32_t part_base_q = 0u, base_q_max = 0u, ov_q = 0u, ov_q_max = 0u;
    uint32_t q_cap = (MAX_QUADS > qn) ? (MAX_QUADS - qn) : 0u;
    ui_partition_quads_banded(quads, quad_count, fb_cn, g->quads + qn, q_cap,
        &part_base_q, &base_q_max, base_mask, &ov_q, &ov_q_max, ov_mask);
    if (qn > 0u) ui_band_mask_set(base_mask, 0u);
    uint32_t base_q = qn + part_base_q;
    qn = base_q + ov_q;

    // 2. Partition images (base then overlay, band-sorted).
    uint32_t base_i = 0u, base_i_max = 0u, ov_i = 0u, ov_i_max = 0u;
    ui_partition_images_banded(images, image_count, fb_cn, g->imgs, MAX_IMAGE_INSTS,
        &base_i, &base_i_max, part_base_m, &ov_i, &ov_i_max, part_ov_m);
    ui_band_mask_or(base_mask, part_base_m);
    ui_band_mask_or(ov_mask, part_ov_m);
    uint32_t in_n = base_i + ov_i;

    // 3. Partition triangles (base then overlay, band-sorted, dropping out-of-range clip slots).
    uint32_t base_t = 0u, base_t_max = 0u, ov_t = 0u, ov_t_max = 0u;
    ui_partition_tris_banded(tris, tri_count, fb_cn, g->tris, MAX_TRIS,
        &base_t, &base_t_max, part_base_m, &ov_t, &ov_t_max, part_ov_m);
    ui_band_mask_or(base_mask, part_base_m);
    ui_band_mask_or(ov_mask, part_ov_m);
    uint32_t tn = base_t + ov_t;

    // 4. Partition strokes (fast direct path when base-before-overlay, valid clip slots, and
    // non-decreasing bands; otherwise lazy CPU buffer via ui_partition_strokes_banded).
    uint32_t sn = strokes ? (stroke_count < MAX_STROKES ? stroke_count : MAX_STROKES) : 0u;
    uint32_t base_s = 0u, base_s_max = 0u, ov_s = 0u, ov_s_max = 0u;
    bool strokes_sorted = true;
    if (sn > 0u) {
        strokes_sorted = strokes_direct_banded(strokes, sn, stroke_count, MAX_STROKES, fb_cn,
            &base_s, &base_s_max, part_base_m, &ov_s_max, part_ov_m);
        if (strokes_sorted) {
            ov_s = sn - base_s;
            ui_band_mask_or(base_mask, part_base_m);
            ui_band_mask_or(ov_mask, part_ov_m);
        } else {
            if (!g->strokes) g->strokes = scratch->strokes = calloc(MAX_STROKES, sizeof(StrokeInst));
            if (g->strokes) {
                ui_partition_strokes_banded(strokes, stroke_count, fb_cn, g->strokes, MAX_STROKES,
                    &base_s, &base_s_max, part_base_m, &ov_s, &ov_s_max, part_ov_m);
                ui_band_mask_or(base_mask, part_base_m);
                ui_band_mask_or(ov_mask, part_ov_m);
                sn = base_s + ov_s;
            } else {
                sn = 0u;
                base_s = 0u;
                ov_s = 0u;
            }
        }
    }

    // 5. Pre-scan text runs to populate per-layer band masks and compute max bands.
    uint32_t base_r_mask[UI_BAND_MASK_WORDS] = { 0 }, ov_r_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t base_r_max = 0u, ov_r_max = 0u;
    if (runs && text_bytes) {
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            if (tr->size_milli == 0u || tr->byte_len == 0u || tr->rgba[3] == 0u) continue;
            uint32_t rb = ui_run_band(tr);
            if ((tr->align & UI_RUN_OVERLAY) != 0u) {
                ui_band_mask_set(ov_r_mask, rb);
                if (rb > ov_r_max) ov_r_max = rb;
            } else {
                ui_band_mask_set(base_r_mask, rb);
                if (rb > base_r_max) base_r_max = rb;
            }
        }
        ui_band_mask_or(base_mask, base_r_mask);
        ui_band_mask_or(ov_mask, ov_r_mask);
    }

    uint32_t base_max_band = base_q_max;
    if (base_i_max > base_max_band) base_max_band = base_i_max;
    if (base_t_max > base_max_band) base_max_band = base_t_max;
    if (base_s_max > base_max_band) base_max_band = base_s_max;
    if (base_r_max > base_max_band) base_max_band = base_r_max;

    uint32_t ov_max_band = ov_q_max;
    if (ov_i_max > ov_max_band) ov_max_band = ov_i_max;
    if (ov_t_max > ov_max_band) ov_max_band = ov_t_max;
    if (ov_s_max > ov_max_band) ov_max_band = ov_s_max;
    if (ov_r_max > ov_max_band) ov_max_band = ov_r_max;

    // 6. Shape DirectWrite text runs into base + overlay glyphs (ascending by band when banded).
    uint32_t cn = fb_cn;
    UiGlyphBand base_g_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_g_bands[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_g_band_n = 0u, ov_g_band_n = 0u;
    const TextRun *caller_runs = runs ? (runs + ic_prefix) : NULL;
    uint32_t caller_rn = run_count - ic_prefix;
    uint32_t base_g = shape_layer_glyphs(
        g->text, caller_runs, caller_rn, text_bytes, text_len, false, base_max_band, base_r_mask,
        g->glyphs, 0u, g->clips, &cn, fb_cn, base_g_bands, &base_g_band_n
    );
    uint32_t ov_g = shape_layer_glyphs(
        g->text, caller_runs, caller_rn, text_bytes, text_len, true, ov_max_band, ov_r_mask,
        g->glyphs, base_g, g->clips, &cn, fb_cn, ov_g_bands, &ov_g_band_n
    );
    UiGlyphBand base_ig_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_ig_bands[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_ig_band_n = 0u, ov_ig_band_n = 0u;
    uint32_t base_ig = 0u, ov_ig = 0u;
    if (ic_prefix > 0u && runs) {
        base_ig = shape_layer_glyphs(
            g->text, runs, ic_prefix, text_bytes, text_len, false, base_max_band, base_r_mask,
            g->glyphs, base_g + ov_g, g->clips, &cn, fb_cn, base_ig_bands, &base_ig_band_n
        );
        ov_ig = shape_layer_glyphs(
            g->text, runs, ic_prefix, text_bytes, text_len, true, ov_max_band, ov_r_mask,
            g->glyphs, base_g + ov_g + base_ig, g->clips, &cn, fb_cn, ov_ig_bands, &ov_ig_band_n
        );
    }
    uint32_t gn = base_g + ov_g + base_ig + ov_ig;
    // Shaping can grow the atlas mid-frame. Normalize all vertical UVs to
    // the final height together. The ratio is always an exact power of two.
    if (!ensure_atlas_texture(g)) return 0uLL;
    if (g->atlas_rows < UI_ATLAS_DIM) {
        uint16_t exponent = 0;
        for (uint32_t h = g->atlas_rows; h < UI_ATLAS_DIM; h *= 2u) exponent += 1u << 10;
        for (uint32_t i = 0; i < gn; i++) {
            scale_atlas_y(&g->glyphs[i].uv_pos, exponent);
            scale_atlas_y(&g->glyphs[i].uv_size, exponent);
        }
    }
    uint32_t upload_cn = cn;
    if (cn < g->prev_clip_count) {
        memset(g->clips + cn, 0, (size_t)(g->prev_clip_count - cn) * sizeof(ClipRect));
        upload_cn = g->prev_clip_count;
    }
    g->prev_clip_count = cn;

    // Prefer a completed slot. Recording even a small frame makes the driver commit
    // memory for its allocator. Use another only while the GPU is still busy.
    uint64_t t0 = now_us();
    uint64_t completed = ID3D12Fence_GetCompletedValue(g->fence);
    uint32_t ri = 0u;
    for (uint32_t i = 1u; i < RING_COUNT && g->ring_fence[ri] > completed; i++) {
        if (g->ring_fence[i] < g->ring_fence[ri]) ri = i;
    }
    if (g->ring_fence[ri] > completed) wait_fence_value(g, g->ring_fence[ri]);

    // Copy frame data directly into the persistently mapped UPLOAD ring slot.
    const uint32_t counts[] = { qn, tn, gn, upload_cn, sn, in_n };
    if (!ensure_frame_upload(g, ri, counts)) return 0uLL;
    FrameUpload *slot = &g->ring[ri];
    FrameUniforms u = {
        .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
        .scale = g->scale,
        .frame_ix = g->frame_ix++,
    };
    memcpy(slot->ptr, &u, sizeof(u));
    const StrokeInst *s_src = strokes_sorted ? strokes : g->strokes;
    const void *sources[] = { g->quads, g->tris, g->glyphs, g->clips, s_src, g->imgs };
    for (uint32_t i = 0u; i < SRV_RING_STRIDE; i++) {
        if (counts[i]) memcpy(slot->ptr + slot->offset[i], sources[i], (size_t)counts[i] * frame_stride[i]);
    }

    // 8. Record D3D12 command list.
    ID3D12CommandAllocator *alloc = g->allocs[ri];
    if (FAILED(ID3D12CommandAllocator_Reset(alloc)) || FAILED(ID3D12GraphicsCommandList_Reset(g->cmd, alloc, NULL))) {
        return 0uLL;
    }

    // Choose & validate render target BEFORE consuming dirty atlas rows.
    if (use_offscreen || g->capture) ensure_target(g);
    ID3D12Resource *rt_res = NULL;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    if (use_offscreen) {
        if (!g->target_tex) {
            (void)ID3D12GraphicsCommandList_Close(g->cmd);
            return 0uLL;
        }
        rt_res = g->target_tex;
        rtv = rtv_cpu(g, RTV_SLOT_HEADLESS);
        barrier_transition(g->cmd, rt_res, g->target_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g->target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    } else {
        if (!g->swapchain) {
            (void)ID3D12GraphicsCommandList_Close(g->cmd);
            return 0uLL;
        }
        UINT bb = IDXGISwapChain3_GetCurrentBackBufferIndex(g->swapchain);
        if (bb >= SWAPCHAIN_BUFFERS || !g->sc_bufs[bb]) {
            (void)ID3D12GraphicsCommandList_Close(g->cmd);
            return 0uLL;
        }
        rt_res = g->sc_bufs[bb];
        rtv = rtv_cpu(g, bb);
        barrier_transition(g->cmd, rt_res, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }

    // Upload dirty glyph atlas rows (2048 is already a multiple of 256-byte row pitch).
    uint32_t dy0 = 0u, dy1 = 0u;
    bool atlas_dirty = ui_text_take_dirty(g->text, &dy0, &dy1);
    if (atlas_dirty && dy1 > dy0) {
        wait_fence_value(g, g->atlas_fence);
        uint32_t rows = dy1 - dy0;
        if (!ensure_atlas_upload(g, rows)) {
            ui_text_mark_dirty_range(g->text, dy0, dy1);
            (void)ID3D12GraphicsCommandList_Close(g->cmd);
            return 0uLL;
        }
        memcpy(g->atlas_upload_ptr, ui_text_atlas(g->text) + (size_t)dy0 * UI_ATLAS_DIM, (size_t)rows * UI_ATLAS_DIM);
        barrier_transition(g->cmd, g->atlas_tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst_loc = {
            .pResource = g->atlas_tex,
            .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            .SubresourceIndex = 0u,
        };
        D3D12_TEXTURE_COPY_LOCATION src_loc = {
            .pResource = g->atlas_upload,
            .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            .PlacedFootprint = {
                .Offset = 0u,
                .Footprint = {
                    .Format = DXGI_FORMAT_R8_UNORM,
                    .Width = UI_ATLAS_DIM,
                    .Height = rows,
                    .Depth = 1u,
                    .RowPitch = UI_ATLAS_DIM,
                },
            },
        };
        ID3D12GraphicsCommandList_CopyTextureRegion(g->cmd, &dst_loc, 0u, dy0, 0u, &src_loc, NULL);
        barrier_transition(g->cmd, g->atlas_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    if (g->staged_images > 0u) copy_staged_images(g);

    // Clear target: opaque dark backing in headless/HWND mode, transparent alpha=0 for DComp.
    float clear_rgba[4];
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP && !use_offscreen) {
        clear_rgba[0] = 0.0f; clear_rgba[1] = 0.0f; clear_rgba[2] = 0.0f; clear_rgba[3] = 0.0f;
    } else {
        clear_rgba[0] = 22.0f / 255.0f;
        clear_rgba[1] = 22.0f / 255.0f;
        clear_rgba[2] = 24.0f / 255.0f;
        clear_rgba[3] = 1.0f;
    }
    ID3D12GraphicsCommandList_OMSetRenderTargets(g->cmd, 1u, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_ClearRenderTargetView(g->cmd, rtv, clear_rgba, 0u, NULL);

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)g->px_w, (float)g->px_h, 0.0f, 1.0f };
    D3D12_RECT scissor = { 0, 0, (LONG)g->px_w, (LONG)g->px_h };
    ID3D12GraphicsCommandList_RSSetViewports(g->cmd, 1u, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(g->cmd, 1u, &scissor);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(g->cmd, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ID3D12DescriptorHeap *heaps[1] = { g->srv_heap };
    ID3D12GraphicsCommandList_SetDescriptorHeaps(g->cmd, 1u, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(g->cmd, g->shared->root_sig);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(g->cmd, 1u, slot->gpu);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(g->cmd, 2u, srv_gpu(g, ri * SRV_RING_STRIDE));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(g->cmd, 3u, srv_gpu(g, SRV_SLOT_ATLAS));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(g->cmd, 4u, srv_gpu(g, SRV_SLOT_DUMMY));

    // Base layer, then modal overlay layer: quads -> tris -> images -> strokes -> glyphs per band.
    draw_layer(
        g, g->cmd, base_max_band, base_mask,
        0u, base_q, 0u, base_t, 0u, base_i, s_src, 0u, base_s,
        base_g + ov_g, base_ig, base_ig_bands, base_ig_band_n,
        0u, base_g, base_g_bands, base_g_band_n, cn
    );
    draw_layer(
        g, g->cmd, ov_max_band, ov_mask,
        base_q, ov_q, base_t, ov_t, base_i, ov_i, s_src, base_s, ov_s,
        base_g + ov_g + base_ig, ov_ig, ov_ig_bands, ov_ig_band_n,
        base_g, ov_g, ov_g_bands, ov_g_band_n, cn
    );

    if (!use_offscreen && g->capture && g->target_tex) {
        barrier_transition(g->cmd, rt_res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier_transition(g->cmd, g->target_tex, g->target_state, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList_CopyResource(g->cmd, g->target_tex, rt_res);
        barrier_transition(g->cmd, g->target_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g->target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier_transition(g->cmd, rt_res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (!use_offscreen) {
        barrier_transition(g->cmd, rt_res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    }

    if (FAILED(ID3D12GraphicsCommandList_Close(g->cmd))) {
        if (atlas_dirty && dy1 > dy0) ui_text_mark_dirty_range(g->text, dy0, dy1);
        return 0uLL;
    }
    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)g->cmd };
    ID3D12CommandQueue_ExecuteCommandLists(g->shared->queue, 1u, lists);
    // The signal below has this value, and no other comes before it.
    note_staged_copied(g, g->fence_next + 1uLL);
    sweep_images(g);

    if (!use_offscreen && g->swapchain) {
        HRESULT phr = IDXGISwapChain3_Present(g->swapchain, waits_for_screen() ? 1u : 0u, 0u);
        if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
            g->frame_latency_ready = false;
            g->device_lost = true;
            note_recover_failed(g);
            return 0uLL;
        }
        if (SUCCEEDED(phr)) {
            g->frame_latency_ready = false;
        }
    }

    uint64_t sig = ++g->fence_next;
    HRESULT shr = ID3D12CommandQueue_Signal(g->shared->queue, g->fence, sig);
    if (shr == DXGI_ERROR_DEVICE_REMOVED || shr == DXGI_ERROR_DEVICE_RESET) {
        g->device_lost = true;
        note_recover_failed(g);
        return 0uLL;
    }
    g->ring_fence[ri] = sig;
    if (atlas_dirty) g->atlas_fence = sig;

    uint64_t t1 = now_us();
    if (g->headless) wait_fence_value(g, sig);
    if (g->recover_backoff_us != 0uLL) {
        g->healthy_presents++;
        if (g->healthy_presents >= RECOVER_HEALTHY_PRESENTS) {
            g->recover_backoff_us = 0uLL;
            g->next_recover_us = 0uLL;
            g->healthy_presents = 0u;
        }
    }
    return t1 >= t0 ? (t1 - t0) : 0uLL;
}

// -----------------------------------------------------------------------------
// Faces, Uploaded Images & External Textures
// -----------------------------------------------------------------------------
bool ui_gpu_register_face(UiGpu *g, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    return g ? ui_text_register_face(g->text, face, spec, spec_len, weight) : false;
}

uint32_t ui_gpu_upload_image(UiGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    if (!g || !rgba || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return 0u;
    uint64_t need = (uint64_t)w * (uint64_t)h * 4uLL;
    if (len < need) return 0u;
    uint32_t slot = 0u;
    if (image == 0u) {
        for (uint32_t i = 0u; i < MAX_IMAGES; i++) {
            if (!g->images[i].tex) { slot = i + 1u; break; }
        }
        if (slot == 0u) return 0u;
    } else if (image <= MAX_IMAGES) {
        slot = image;
    } else {
        return 0u;
    }

    TexSlot *known = &g->images[slot - 1u];
    if (known->tex && known->w == w && known->h == h && !g->device_lost && stage_image(g, known, rgba)) {
        // A second picture for the same texture: a video, which keeps its buffers.
        if (known->still) { known->still = false; g->still_images--; }
        return slot;
    }
    sweep_images(g);
    if (!g->device_lost && g->shared && g->shared->device) {
        ID3D12Resource *fresh = used_texture(g, w, h);
        if (!fresh) fresh = create_tex2d(g->shared->device, w, h, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL);
        if (fresh) {
            TexSlot made = { .tex = fresh, .w = w, .h = h, .premul = false };
            bool pooled = pool_image(g, &made, rgba);
            if (pooled || stage_image(g, &made, rgba)) {
                bury_image(g, slot - 1u);
                // Frames on their way may still read the descriptor of the picture that had this slot.
                wait_fence_value(g, g->image_fence[slot - 1u]);
                made.still = !pooled;
                if (made.still) g->still_images++;
                *known = made;
                write_tex_srv(g->shared->device, fresh, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, srv_cpu(g, SRV_SLOT_IMAGES + (slot - 1u)));
                return slot;
            }
            drop_image(g, &made);
        }
    }

    ID3D12Resource *tex = NULL;
    if (!upload_rgba_to_tex(g, rgba, w, h, w * 4u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, &tex)) return 0u;
    // upload_rgba_to_tex already synchronized the queue before returning.
    drop_image(g, known);
    g->images[slot - 1u] = (TexSlot){ .tex = tex, .w = w, .h = h, .premul = false };
    write_tex_srv(g->shared->device, tex, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, srv_cpu(g, SRV_SLOT_IMAGES + (slot - 1u)));
    return slot;
}

void ui_gpu_release_image(UiGpu *g, uint32_t image) {
    if (!g || image == 0u || image > MAX_IMAGES) return;
    bury_image(g, image - 1u);
}

bool ui_gpu_upload_external_pixels(
    UiGpu *g, uint32_t slot,
    const uint8_t *pixels, uint64_t pixels_len,
    uint32_t w, uint32_t h, uint32_t row_bytes, uint32_t order
) {
    if (!g || slot == 0u || slot > UI_MAX_EXTERNAL || !pixels || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        return false;
    }
    uint32_t rb = row_bytes >= w * 4u ? row_bytes : w * 4u;
    if ((uint64_t)rb * (uint64_t)h > pixels_len) return false;
    DXGI_FORMAT fmt = (order == PixelOrder_Bgra8) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    ID3D12Resource *tex = NULL;
    if (!upload_rgba_to_tex(g, pixels, w, h, rb, fmt, &tex)) return false;
    // upload_rgba_to_tex already synchronized the queue before returning.
    COM_RELEASE(g->externals[slot - 1u].tex);
    g->externals[slot - 1u] = (TexSlot){ .tex = tex, .w = w, .h = h, .premul = false };
    write_tex_srv(g->shared->device, tex, fmt, srv_cpu(g, SRV_SLOT_EXTERNALS + (slot - 1u)));
    return true;
}

bool ui_gpu_clear_external_texture(UiGpu *g, uint32_t slot) {
    if (!g || slot == 0u || slot > UI_MAX_EXTERNAL) return false;
    wait_gpu_idle(g);
    COM_RELEASE(g->externals[slot - 1u].tex);
    memset(&g->externals[slot - 1u], 0, sizeof(g->externals[slot - 1u]));
    return true;
}

// -----------------------------------------------------------------------------
// Odd-width BGRA Readback (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT = 256) & PNG
// -----------------------------------------------------------------------------
void ui_gpu_drop_offscreen(UiGpu *g) {
    if (!g || g->headless || !g->shared) return;
    wait_gpu_idle(g);
    COM_RELEASE(g->target_tex);
    COM_RELEASE(g->readback_buf);
    g->readback_cap = 0uLL;
}

uint64_t ui_gpu_read_pixels(UiGpu *g, uint8_t *dst, uint64_t dst_cap) {
    if (!g || g->px_w == 0u || g->px_h == 0u) return 0uLL;
    if (dst == NULL || dst_cap == 0uLL) {
        return ((uint64_t)g->px_w << 32) | (uint64_t)g->px_h;
    }
    if (!g->target_tex) return 0uLL;

    uint64_t tight_bpr = (uint64_t)g->px_w * 4uLL;
    if ((uint64_t)g->px_h > UINT64_MAX / tight_bpr) return 0uLL;
    uint64_t tight_total = tight_bpr * (uint64_t)g->px_h;
    if (dst_cap < tight_total || tight_total > (uint64_t)SIZE_MAX) return 0uLL;

    uint32_t aligned_bpr = (uint32_t)align_up(tight_bpr, (uint64_t)D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    uint64_t stage_total = (uint64_t)aligned_bpr * (uint64_t)g->px_h;
    if (stage_total > (uint64_t)SIZE_MAX) return 0uLL;

    if (!g->readback_buf || g->readback_cap < stage_total) {
        COM_RELEASE(g->readback_buf);
        g->readback_cap = 0uLL;
        g->readback_buf = create_buffer(g->shared->device, D3D12_HEAP_TYPE_READBACK, stage_total, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!g->readback_buf) return 0uLL;
        g->readback_cap = stage_total;
    }

    wait_gpu_idle(g);
    ID3D12CommandAllocator *alloc = g->allocs[0];
    if (FAILED(ID3D12CommandAllocator_Reset(alloc)) || FAILED(ID3D12GraphicsCommandList_Reset(g->cmd, alloc, NULL))) {
        return 0uLL;
    }
    barrier_transition(g->cmd, g->target_tex, g->target_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g->target_state = D3D12_RESOURCE_STATE_COPY_SOURCE;

    D3D12_TEXTURE_COPY_LOCATION src_loc = {
        .pResource = g->target_tex,
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        .SubresourceIndex = 0u,
    };
    D3D12_TEXTURE_COPY_LOCATION dst_loc = {
        .pResource = g->readback_buf,
        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = {
            .Offset = 0uLL,
            .Footprint = {
                .Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                .Width = g->px_w,
                .Height = g->px_h,
                .Depth = 1u,
                .RowPitch = aligned_bpr,
            },
        },
    };
    ID3D12GraphicsCommandList_CopyTextureRegion(g->cmd, &dst_loc, 0u, 0u, 0u, &src_loc, NULL);
    barrier_transition(g->cmd, g->target_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g->target_state = D3D12_RESOURCE_STATE_RENDER_TARGET;

    if (FAILED(ID3D12GraphicsCommandList_Close(g->cmd))) return 0uLL;
    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)g->cmd };
    ID3D12CommandQueue_ExecuteCommandLists(g->shared->queue, 1u, lists);
    wait_gpu_idle(g);

    const uint8_t *mapped = NULL;
    D3D12_RANGE read_r = { 0u, (SIZE_T)stage_total };
    if (FAILED(ID3D12Resource_Map(g->readback_buf, 0u, &read_r, (void **)&mapped)) || !mapped) return 0uLL;

    if ((uint64_t)aligned_bpr == tight_bpr) {
        memcpy(dst, mapped, (size_t)tight_total);
    } else {
        for (uint32_t y = 0u; y < g->px_h; y++) {
            memcpy(dst + (size_t)y * (size_t)tight_bpr, mapped + (size_t)y * aligned_bpr, (size_t)tight_bpr);
        }
    }
    D3D12_RANGE write_r = { 0u, 0u };
    ID3D12Resource_Unmap(g->readback_buf, 0u, &write_r);
    return tight_total;
}

static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    for (size_t i = 0u; i < n; i++) {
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
    memcpy(head + 4, type, 4u);
    uint32_t crc = crc32_of(crc32_of(0u, head + 4, 4u), data, len);
    uint8_t tail[4];
    put_be32(tail, crc);
    return fwrite(head, 1u, 8u, fp) == 8u && (len == 0u || fwrite(data, 1u, len, fp) == len) && fwrite(tail, 1u, 4u, fp) == 4u;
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

// Single-block RFC 1950/1951 fixed-Huffman LZ77 deflate; avoids loading WIC (which keeps DLL/COM
// handles open across the first call) and preserves zero extra SDK libs. Returns 0 if cap is hit.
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

static bool write_png_rgba(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || w == 0u || h == 0u || (size_t)w > (SIZE_MAX - 1u) / 4u) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wlen <= 0) return false;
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
    wchar_t *wpath = malloc((size_t)wlen * sizeof(wchar_t));
    if (!raw || !z || !wpath) { free(raw); free(z); free(wpath); return false; }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wlen) <= 0) {
        free(raw); free(z); free(wpath);
        return false;
    }
    // PNG Sub filter (1): turns flat UI fills and horizontal gradients into zero runs.
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * bpr;
        dst[0] = 1u;
        for (size_t x = 0u; x < bpr; x++) dst[1u + x] = (uint8_t)(src[x] - (x >= 4u ? src[x - 4u] : 0u));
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
    FILE *fp = NULL;
    (void)_wfopen_s(&fp, wpath, L"wb");
    free(wpath);
    bool ok = fp != NULL;
    if (ok) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        uint8_t ihdr[13];
        put_be32(ihdr, w);
        put_be32(ihdr + 4, h);
        ihdr[8] = 8u; ihdr[9] = 6u; ihdr[10] = 0u; ihdr[11] = 0u; ihdr[12] = 0u;
        static const uint8_t srgb_intent[1] = { 0u };
        ok = fwrite(sig, 1u, 8u, fp) == 8u && write_chunk(fp, "IHDR", ihdr, 13u) &&
             write_chunk(fp, "sRGB", srgb_intent, 1u) &&
             write_chunk(fp, "IDAT", z, (uint32_t)o) && write_chunk(fp, "IEND", NULL, 0u);
        ok = fclose(fp) == 0 && ok;
    }
    free(z);
    return ok;
}

bool ui_gpu_save_png(UiGpu *g, const char *path) {
    if (!g || !path) return false;
    if (!g->headless && !g->capture) {
        // The next frame leaves a copy.
        g->capture = true;
        return false;
    }
    if (!g->target_tex) return false;
    uint64_t dims = ui_gpu_read_pixels(g, NULL, 0uLL);
    uint32_t w = (uint32_t)(dims >> 32), h = (uint32_t)(dims & 0xFFFFFFFFuLL);
    if (w == 0u || h == 0u) return false;
    size_t total = (size_t)w * (size_t)h * 4u;
    uint8_t *px = malloc(total);
    if (!px) return false;
    bool ok = ui_gpu_read_pixels(g, px, total) == total;
    if (ok) {
        // BGRA -> RGBA in place.
        for (size_t i = 0u; i < total; i += 4u) {
            uint8_t b = px[i + 0u];
            px[i + 0u] = px[i + 2u];
            px[i + 2u] = b;
        }
        ok = write_png_rgba(path, px, w, h);
    }
    free(px);
    return ok;
}

UiText *ui_gpu_text(UiGpu *g) { return g ? g->text : NULL; }
void   *ui_gpu_swapchain(UiGpu *g) { return g ? (void *)g->swapchain : NULL; }
uint64_t ui_gpu_swapchain_gen(const UiGpu *g) { return g ? g->swapchain_gen : 0uLL; }

void *ui_gpu_frame_latency_handle(const UiGpu *g) {
    if (!g || g->device_lost || !g->swapchain_waitable || !g->frame_waitable || g->frame_latency_ready) {
        return NULL;
    }
    return (void *)g->frame_waitable;
}

void ui_gpu_note_frame_latency_ready(UiGpu *g) {
    if (!g || g->device_lost || !g->frame_waitable) return;
    g->frame_latency_ready = true;
}
bool    ui_gpu_is_warp(const UiGpu *g) { return g && g->shared && g->shared->is_warp; }
uint64_t ui_gpu_device_removed_count(const UiGpu *g) { return g ? g->device_removed_count : 0uLL; }
uint64_t ui_gpu_recover_backoff_us(const UiGpu *g) { return g ? g->recover_backoff_us : 0uLL; }

uint64_t ui_gpu_debug_error_count(const UiGpu *g) {
    if (!g || !g->shared || !g->shared->device) return 0uLL;
    ID3D12InfoQueue *iq = NULL;
    if (FAILED(ID3D12Device_QueryInterface(g->shared->device, &IID_ID3D12InfoQueue, (void **)&iq)) || !iq) {
        return 0uLL;
    }
    UINT64 n = ID3D12InfoQueue_GetNumStoredMessages(iq);
    uint64_t bad = 0uLL;
    for (UINT64 i = 0uLL; i < n; i++) {
        SIZE_T len = 0u;
        if (FAILED(ID3D12InfoQueue_GetMessage(iq, i, NULL, &len)) || len == 0u) continue;
        D3D12_MESSAGE *msg = malloc(len);
        if (!msg) continue;
        if (SUCCEEDED(ID3D12InfoQueue_GetMessage(iq, i, msg, &len))) {
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                bad++;
                fprintf(stderr, "d3d12_debug[%d]: %s\n", (int)msg->Severity, msg->pDescription ? msg->pDescription : "");
            }
        }
        free(msg);
    }
    ID3D12InfoQueue_ClearStoredMessages(iq);
    COM_RELEASE(iq);
    return bad;
}
