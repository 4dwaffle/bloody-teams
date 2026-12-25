// Composes the camera's background on the GPU with Direct3D 11 compute shaders.
//
// One device serves every camera of the process. A camera opens a compositor with buffers of its own. The device and the
// shaders are made on a thread of their own; until they are there `rt_media_gpu_compose` answers RT_GPU_OPENING and the
// frame is composed on the CPU.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RT_GPU_DONE 0
#define RT_GPU_OPENING 1
#define RT_GPU_TIMEOUT 2
#define RT_GPU_OFF 3

// A frame the GPU has not finished by then goes to the CPU.
#define WAIT_MS 500
#define GROUP 8

// The ids have names of their own: other files of a program may define the same ones.
static const GUID id_device5 = {0x8ffde202, 0xa0e7, 0x45df, {0x9e, 0x01, 0xe8, 0x37, 0x80, 0x1b, 0x5e, 0xa0}};
static const GUID id_context4 = {0x917600da, 0xf58c, 0x4c33, {0x98, 0xd8, 0x3e, 0x15, 0xb3, 0x90, 0xfa, 0x24}};
static const GUID id_fence = {0xaffde9d1, 0x1df7, 0x4bb7, {0x8a, 0x34, 0x0f, 0x46, 0x25, 0x1d, 0xab, 0x80}};
static const GUID id_factory6 = {0xc1b6694f, 0xff09, 0x44a9, {0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17}};
static const GUID id_adapter1 = {0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05}};

// Planes are 8-bit samples, four to a uint, in rows of `pitch` bytes. The arithmetic follows teams.media.matte and
// teams.media.composite step by step, so that both paths give the same picture.
#define HLSL(...) #__VA_ARGS__
static const char SHADERS[] = HLSL(
cbuffer Params : register(b0) {
  uint width; uint height; uint luma_pitch; uint chroma_pitch;
  uint chroma_width; uint chroma_height; uint small_width; uint small_height;
  uint matting; uint cells_width; uint cells_height; uint radius;
  uint has_picture; uint chroma; uint channel; uint unused;
  float edge_low; float edge_high; float sure_person; float sure_background;
  float certainty_ramp; float chroma_weight; float regulariser; float wrap_strength;
  float min_foreground_alpha; float3 pad;
};
StructuredBuffer<uint> luma : register(t0);
StructuredBuffer<uint> blue : register(t1);
StructuredBuffer<uint> red : register(t2);
StructuredBuffer<float4> coefficients : register(t3);
StructuredBuffer<float> prior : register(t4);
StructuredBuffer<uint> matte : register(t5);
StructuredBuffer<float4> source : register(t6);
StructuredBuffer<float4> plain : register(t7);
StructuredBuffer<float4> wrap : register(t8);
StructuredBuffer<uint> backdrop : register(t9);
StructuredBuffer<float> soft : register(t10);
RWStructuredBuffer<uint> words : register(u0);
RWStructuredBuffer<float4> cells : register(u1);

uint byte_of(uint word, uint index) { return (word >> ((index & 3) * 8)) & 0xff; }

struct Point { uint first; uint second; float weight; };

Point axis(uint index, uint output, uint input) {
  float position = clamp((float(index) + 0.5) * float(input) / float(output) - 0.5, 0.0, float(input - 1));
  Point p;
  p.first = uint(floor(position));
  p.second = min(p.first + 1, input - 1);
  p.weight = position - float(p.first);
  return p;
}
uint to_byte(float value) { return min(uint(max(value + 0.5, 0.0)), 255u); }

float ramp(float value, float start) { return clamp((value - start) / certainty_ramp, 0.0, 1.0); }
float edge_curve(float value) {
  float t = clamp((value - edge_low) / (edge_high - edge_low), 0.0, 1.0);
  return t * t * (3.0 - 2.0 * t);
}

uint guided(uint column, uint row, Point down) {
  Point across = axis(column, width, small_width);
  uint top = down.first * small_width;
  uint bottom = down.second * small_width;
  float left_prior = prior[top + across.first] * (1.0 - down.weight) + prior[bottom + across.first] * down.weight;
  float right_prior = prior[top + across.second] * (1.0 - down.weight) + prior[bottom + across.second] * down.weight;
  float likely = left_prior * (1.0 - across.weight) + right_prior * across.weight;
  float lowest = ramp(likely, sure_person);
  float highest = ramp(likely, sure_background - certainty_ramp);
  uint result = 0;
  if (lowest >= 1.0) {
    result = 255;
  } else if (highest > 0.0) {
    float4 left = coefficients[top + across.first] * (1.0 - down.weight) + coefficients[bottom + across.first] * down.weight;
    float4 right = coefficients[top + across.second] * (1.0 - down.weight) + coefficients[bottom + across.second] * down.weight;
    float4 at = left * (1.0 - across.weight) + right * across.weight;
    uint y = row * luma_pitch + column;
    uint uv = (row / 2) * chroma_pitch + column / 2;
    float person = at.x * (float(byte_of(luma[y >> 2], y)) / 255.0)
      + at.y * ((float(byte_of(blue[uv >> 2], uv)) - 128.0) * chroma_weight / 255.0)
      + at.z * ((float(byte_of(red[uv >> 2], uv)) - 128.0) * chroma_weight / 255.0) + at.w;
    result = to_byte(min(max(edge_curve(person), lowest), highest) * 255.0);
  }
  return result;
}
uint upscaled(uint column, uint row, Point down) {
  Point across = axis(column, width, small_width);
  uint top = down.first * small_width;
  uint bottom = down.second * small_width;
  float left = prior[top + across.first] * (1.0 - down.weight) + prior[bottom + across.first] * down.weight;
  float right = prior[top + across.second] * (1.0 - down.weight) + prior[bottom + across.second] * down.weight;
  return to_byte((left * (1.0 - across.weight) + right * across.weight) * 255.0);
}
[numthreads(8, 8, 1)] void make_matte(uint3 id : SV_DispatchThreadID) {
  uint row = id.y;
  uint first = id.x * 4;
  if (row >= height || first >= luma_pitch) return;
  Point down = axis(row, height, small_height);
  uint word = 0;
  for (uint i = 0; i < 4; i++) {
    if (first + i < width) {
      uint alpha;
      if (matting == 0) alpha = guided(first + i, row, down); else alpha = upscaled(first + i, row, down);
      word |= alpha << (i * 8);
    }
  }
  words[(row * luma_pitch + first) >> 2] = word;
}

uint low_bytes(uint word, uint count) { return count >= 4 ? word : word & ((1u << (count * 8)) - 1); }
uint byte_sum(uint word) {
  uint pairs = (word & 0x00ff00ff) + ((word >> 8) & 0x00ff00ff);
  return (pairs & 0xffff) + (pairs >> 16);
}
[numthreads(8, 8, 1)] void make_cells(uint3 id : SV_DispatchThreadID) {
  uint column = id.x;
  uint row = id.y;
  if (column >= cells_width || row >= cells_height) return;
  uint columns = min(4u, width - column * 4);
  uint end = min(row * 4 + 4, height);
  uint person = 0;
  uint value = 0;
  for (uint y = row * 4; y < end; y++) {
    uint word = (y * luma_pitch + column * 4) >> 2;
    person += byte_sum(low_bytes(matte[word], columns));
    value += byte_sum(low_bytes(luma[word], columns));
  }
  uint chroma_columns = min(2u, chroma_width - column * 2);
  uint chroma_end = min(row * 2 + 2, chroma_height);
  uint blue_sum = 0;
  uint red_sum = 0;
  for (uint v = row * 2; v < chroma_end; v++) {
    uint index = v * chroma_pitch + column * 2;
    uint shift = (index & 3) * 8;
    blue_sum += byte_sum(low_bytes(blue[index >> 2] >> shift, chroma_columns));
    red_sum += byte_sum(low_bytes(red[index >> 2] >> shift, chroma_columns));
  }
  float luma_count = float((end - row * 4) * columns);
  float chroma_count = float((chroma_end - row * 2) * chroma_columns);
  cells[row * cells_width + column] = float4(float(person) / luma_count, float(value) / luma_count, float(blue_sum) / chroma_count, float(red_sum) / chroma_count);
}

[numthreads(8, 8, 1)] void weigh(uint3 id : SV_DispatchThreadID) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  float most = 0.0;
  for (uint y = id.y > 0 ? id.y - 1 : 0; y <= min(cells_height - 1, id.y + 1); y++)
    for (uint x = id.x > 0 ? id.x - 1 : 0; x <= min(cells_width - 1, id.x + 1); x++) most = max(most, source[y * cells_width + x].x);
  float background = 1.0 - most / 255.0;
  float weight = background * background;
  uint index = id.y * cells_width + id.x;
  cells[index] = float4(weight, source[index].yzw * weight);
}
[numthreads(8, 8, 1)] void blur_across(uint3 id : SV_DispatchThreadID) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  uint low = id.x > radius ? id.x - radius : 0;
  uint high = min(cells_width - 1, id.x + radius);
  float4 sum = 0.0;
  for (uint x = low; x <= high; x++) sum += source[id.y * cells_width + x];
  cells[id.y * cells_width + id.x] = sum / float(high - low + 1);
}
[numthreads(8, 8, 1)] void blur_down(uint3 id : SV_DispatchThreadID) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  uint low = id.y > radius ? id.y - radius : 0;
  uint high = min(cells_height - 1, id.y + radius);
  float4 sum = 0.0;
  for (uint y = low; y <= high; y++) sum += source[y * cells_width + id.x];
  cells[id.y * cells_width + id.x] = sum / float(high - low + 1);
}
[numthreads(8, 8, 1)] void estimate(uint3 id : SV_DispatchThreadID) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  uint index = id.y * cells_width + id.x;
  float4 weighted = source[index];
  float wide = has_picture != 0 ? wrap[index].x / 255.0 : 0.0;
  cells[index] = float4((weighted.yzw + regulariser * plain[index].yzw) / (weighted.x + regulariser), wide);
}

uint matte_at(uint column, uint row) {
  uint index = row * luma_pitch + column;
  return byte_of(matte[index >> 2], index);
}
uint alpha_at(uint column, uint row) {
  if (chroma == 0) return matte_at(column, row);
  uint below = min(row * 2 + 1, height - 1);
  uint right = min(column * 2 + 1, width - 1);
  return (matte_at(column * 2, row * 2) + matte_at(right, row * 2) + matte_at(column * 2, below) + matte_at(right, below) + 2) / 4;
}
struct Corners { uint a; uint b; uint c; uint d; float across; float down; };
float blend(float a, float b, float c, float d, Corners at) {
  float upper = a * (1.0 - at.down) + c * at.down;
  float lower = b * (1.0 - at.down) + d * at.down;
  return upper * (1.0 - at.across) + lower * at.across;
}
uint blended(uint value, uint alpha, uint column, uint row, uint plane_width, Point down) {
  if (alpha == 255 && has_picture == 0) return value;
  Point across = axis(column, plane_width, cells_width);
  Corners at;
  at.a = down.first * cells_width + across.first;
  at.b = down.first * cells_width + across.second;
  at.c = down.second * cells_width + across.first;
  at.d = down.second * cells_width + across.second;
  at.across = across.weight;
  at.down = down.weight;
  float4 a = source[at.a];
  float4 b = source[at.b];
  float4 c = source[at.c];
  float4 d = source[at.d];
  float person = float(alpha) / 255.0;
  float behind = blend(a[channel], b[channel], c[channel], d[channel], at);
  uint result;
  if (has_picture == 0) {
    result = to_byte(float(value) * person + behind * (1.0 - person));
  } else {
    float light = wrap_strength * (1.0 - blend(a.w, b.w, c.w, d.w, at));
    if (alpha == 255 && light < 0.001) {
      result = value;
    } else {
      uint index = row * plane_width + column;
      float picture = float(byte_of(backdrop[index >> 2], index));
      float front = float(value);
      if (person < 1.0) front = clamp((float(value) - (1.0 - person) * behind) / max(person, min_foreground_alpha), 0.0, 255.0);
      float wrapped = front + light * (blend(soft[at.a], soft[at.b], soft[at.c], soft[at.d], at) - front);
      result = uint(clamp(wrapped * person + picture * (1.0 - person) + 0.5, 0.0, 255.0));
    }
  }
  return result;
}
[numthreads(8, 8, 1)] void compose(uint3 id : SV_DispatchThreadID) {
  uint row = id.y;
  uint first = id.x * 4;
  uint pitch = chroma == 0 ? luma_pitch : chroma_pitch;
  uint plane_width = chroma == 0 ? width : chroma_width;
  uint plane_height = chroma == 0 ? height : chroma_height;
  if (row >= plane_height || first >= pitch) return;
  uint at = (row * pitch + first) >> 2;
  uint before = channel == 0 ? luma[at] : (channel == 1 ? blue[at] : red[at]);
  Point down = axis(row, plane_height, cells_height);
  uint word = 0;
  for (uint i = 0; i < 4; i++) {
    uint value = byte_of(before, i);
    if (first + i < plane_width) value = blended(value, alpha_at(first + i, row), first + i, row, plane_width, down);
    word |= value << (i * 8);
  }
  words[at] = word;
}
);

typedef struct {
  uint32_t width, height, luma_pitch, chroma_pitch, chroma_width, chroma_height, small_width, small_height;
  uint32_t matting, cells_width, cells_height, radius, has_picture, chroma, channel, unused;
  float edge_low, edge_high, sure_person, sure_background, certainty_ramp, chroma_weight, regulariser, wrap_strength;
  float min_foreground_alpha, pad[3];
} Params;

enum { MATTE, CELLS, WEIGH, ACROSS, DOWN, ESTIMATE, COMPOSE, SHADER_COUNT };
static const char *const ENTRIES[SHADER_COUNT] = {"make_matte", "make_cells", "weigh", "blur_across", "blur_down", "estimate", "compose"};

typedef struct {
  LONG users;
  volatile LONG state;  // 0 opening, 1 ready, 2 off
  SRWLOCK lock;         // the immediate context takes one thread at a time
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  ID3D11DeviceContext4 *context4;
  ID3D11Fence *fence;
  HANDLE done;
  UINT64 submitted;
  ID3D11ComputeShader *shaders[SHADER_COUNT];
  char adapter[256];
  char reason[256];
} Shared;

static SRWLOCK g_lock = SRWLOCK_INIT;
static Shared *g_shared;

typedef struct {
  ID3D11Buffer *buffer;
  ID3D11ShaderResourceView *read;
  ID3D11UnorderedAccessView *write;
  UINT bytes;
} Buffer;

enum { LUMA, BLUE, RED, COEFFICIENTS, PRIOR, UPLOADS };
enum { B_MATTE, B_CELLS, B_WEIGHTED_A, B_WEIGHTED_B, B_PLAIN_A, B_PLAIN_B, B_WRAP_A, B_WRAP_B, B_PART, B_ESTIMATES, B_OUT_LUMA, B_OUT_BLUE, B_OUT_RED, RESULTS };

typedef struct {
  Shared *gpu;
  Buffer uploads[UPLOADS];
  Buffer results[RESULTS];
  Buffer planes[3];
  Buffer soft[3];
  uint64_t picture;
  uint32_t picture_width, picture_height;
  ID3D11Buffer *params;
  ID3D11Buffer *readback;
  UINT readback_bytes;
} Compositor;

#define RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static void free_shared(Shared *s) {
  for (int i = 0; i < SHADER_COUNT; ++i) RELEASE(s->shaders[i]);
  RELEASE(s->fence);
  RELEASE(s->context4);
  RELEASE(s->context);
  RELEASE(s->device);
  if (s->done) CloseHandle(s->done);
  free(s);
}

static void let_go(Shared *s) {
  AcquireSRWLockExclusive(&g_lock);
  const int last = --s->users == 0;
  ReleaseSRWLockExclusive(&g_lock);
  if (last) free_shared(s);
}

static int give_up(Shared *s, const char *what, HRESULT hr) {
  snprintf(s->reason, sizeof s->reason, "%s: 0x%08lx", what, (unsigned long)hr);
  return 0;
}

// The adapter that takes the least power. A software renderer is slower than the CPU path.
static IDXGIAdapter1 *find_adapter(Shared *s) {
  HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  HRESULT(WINAPI * create)(UINT, REFIID, void **) = dxgi ? (void *)GetProcAddress(dxgi, "CreateDXGIFactory2") : NULL;
  IDXGIFactory6 *factory = NULL;
  if (!create || FAILED(create(0, &id_factory6, (void **)&factory))) return NULL;
  IDXGIAdapter1 *found = NULL;
  for (UINT i = 0; !found; ++i) {
    IDXGIAdapter1 *adapter = NULL;
    if (FAILED(IDXGIFactory6_EnumAdapterByGpuPreference(factory, i, DXGI_GPU_PREFERENCE_MINIMUM_POWER, &id_adapter1, (void **)&adapter))) break;
    DXGI_ADAPTER_DESC1 desc;
    if (SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
      WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, s->adapter, sizeof s->adapter - 1, NULL, NULL);
      found = adapter;
    } else {
      IDXGIAdapter1_Release(adapter);
    }
  }
  IDXGIFactory6_Release(factory);
  return found;
}

static int open_device(Shared *s) {
  wchar_t setting[8];
  if (GetEnvironmentVariableW(L"CALLING_GPU_EFFECTS", setting, 8) == 1 && setting[0] == L'0') {
    strcpy_s(s->reason, sizeof s->reason, "GPU effects are off");
    return 0;
  }
  HMODULE d3d11 = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  PFN_D3D11_CREATE_DEVICE create = d3d11 ? (PFN_D3D11_CREATE_DEVICE)(void *)GetProcAddress(d3d11, "D3D11CreateDevice") : NULL;
  pD3DCompile compile = compiler ? (pD3DCompile)(void *)GetProcAddress(compiler, "D3DCompile") : NULL;
  if (!create || !compile) return give_up(s, "Direct3D is missing", HRESULT_FROM_WIN32(GetLastError()));
  IDXGIAdapter1 *adapter = find_adapter(s);
  if (!adapter) return give_up(s, "no usable GPU", 0);
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = create((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, &level, 1, D3D11_SDK_VERSION, &s->device, NULL, &s->context);
  IDXGIAdapter1_Release(adapter);
  if (FAILED(hr)) return give_up(s, "device", hr);
  ID3D11Device5 *device5 = NULL;
  hr = ID3D11Device_QueryInterface(s->device, &id_device5, (void **)&device5);
  if (SUCCEEDED(hr)) hr = ID3D11Device5_CreateFence(device5, 0, D3D11_FENCE_FLAG_NONE, &id_fence, (void **)&s->fence);
  RELEASE(device5);
  if (SUCCEEDED(hr)) hr = ID3D11DeviceContext_QueryInterface(s->context, &id_context4, (void **)&s->context4);
  if (FAILED(hr)) return give_up(s, "fence", hr);
  s->done = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (!s->done) return give_up(s, "event", HRESULT_FROM_WIN32(GetLastError()));
  for (int i = 0; i < SHADER_COUNT; ++i) {
    ID3DBlob *code = NULL, *errors = NULL;
    hr = compile(SHADERS, sizeof SHADERS - 1, "gpu_effects", NULL, NULL, ENTRIES[i], "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, &errors);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateComputeShader(s->device, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, &s->shaders[i]);
    if (FAILED(hr)) {
      if (errors) snprintf(s->reason, sizeof s->reason, "%s: %.200s", ENTRIES[i], (const char *)ID3D10Blob_GetBufferPointer(errors));
      else give_up(s, ENTRIES[i], hr);
    }
    RELEASE(code);
    RELEASE(errors);
    if (FAILED(hr)) return 0;
  }
  return 1;
}

static DWORD WINAPI open_shared(void *data) {
  Shared *s = data;
  InterlockedExchange(&s->state, open_device(s) ? 1 : 2);
  let_go(s);
  return 0;
}

uint64_t rt_media_gpu_open(void) {
  Compositor *c = calloc(1, sizeof *c);
  if (!c) return 0;
  AcquireSRWLockExclusive(&g_lock);
  // The device stays for the life of the process. One that failed is made again for the next camera.
  Shared *old = NULL;
  if (!g_shared || (g_shared->state == 2 && g_shared->device)) {
    Shared *s = calloc(1, sizeof *s);
    HANDLE thread = NULL;
    if (s) {
      InitializeSRWLock(&s->lock);
      s->users = 2;  // the thread and g_shared
      thread = CreateThread(NULL, 0, open_shared, s, 0, NULL);
    }
    if (!thread) {
      ReleaseSRWLockExclusive(&g_lock);
      free(s);
      free(c);
      return 0;
    }
    CloseHandle(thread);
    old = g_shared;
    g_shared = s;
  }
  c->gpu = g_shared;
  c->gpu->users++;
  ReleaseSRWLockExclusive(&g_lock);
  if (old) let_go(old);
  return (uint64_t)(uintptr_t)c;
}

static void free_buffer(Buffer *b) {
  RELEASE(b->read);
  RELEASE(b->write);
  RELEASE(b->buffer);
  b->bytes = 0;
}

void rt_media_gpu_close(uint64_t handle) {
  Compositor *c = (Compositor *)(uintptr_t)handle;
  if (!c) return;
  for (int i = 0; i < UPLOADS; ++i) free_buffer(&c->uploads[i]);
  for (int i = 0; i < RESULTS; ++i) free_buffer(&c->results[i]);
  for (int i = 0; i < 3; ++i) {
    free_buffer(&c->planes[i]);
    free_buffer(&c->soft[i]);
  }
  RELEASE(c->params);
  RELEASE(c->readback);
  let_go(c->gpu);
  free(c);
}

// The name of the GPU, or why there is none. Empty while it is opened.
uint64_t rt_media_gpu_describe(uint64_t handle, uint8_t *out, size_t out_len) {
  const Compositor *c = (const Compositor *)(uintptr_t)handle;
  if (!c || c->gpu->state == 0) return 0;
  const char *text = c->gpu->state == 1 ? c->gpu->adapter : c->gpu->reason;
  const size_t n = min(strlen(text), out_len);
  memcpy(out, text, n);
  return n;
}

// A buffer of at least `bytes`, kept from the frame before when it is large enough.
static HRESULT fit(ID3D11Device *device, Buffer *b, UINT bytes, UINT stride, int upload) {
  if (bytes < stride) bytes = stride;
  if (b->bytes >= bytes) return S_OK;
  free_buffer(b);
  bytes = (bytes + stride - 1) / stride * stride;
  const D3D11_BUFFER_DESC desc = {
      .ByteWidth = bytes,
      .Usage = upload ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT,
      .BindFlags = D3D11_BIND_SHADER_RESOURCE | (upload ? 0 : D3D11_BIND_UNORDERED_ACCESS),
      .CPUAccessFlags = upload ? D3D11_CPU_ACCESS_WRITE : 0,
      .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
      .StructureByteStride = stride,
  };
  HRESULT hr = ID3D11Device_CreateBuffer(device, &desc, NULL, &b->buffer);
  if (SUCCEEDED(hr)) hr = ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)b->buffer, NULL, &b->read);
  if (SUCCEEDED(hr) && !upload) hr = ID3D11Device_CreateUnorderedAccessView(device, (ID3D11Resource *)b->buffer, NULL, &b->write);
  if (SUCCEEDED(hr)) b->bytes = bytes;
  else free_buffer(b);
  return hr;
}

// Writes `rows` rows of `width` bytes, `pitch` bytes apart on the GPU.
static HRESULT put(Shared *s, Buffer *b, const uint8_t *data, size_t width, size_t rows, size_t pitch, UINT stride) {
  HRESULT hr = fit(s->device, b, (UINT)(pitch * rows), stride, 1);
  if (FAILED(hr)) return hr;
  D3D11_MAPPED_SUBRESOURCE map;
  hr = ID3D11DeviceContext_Map(s->context, (ID3D11Resource *)b->buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
  if (FAILED(hr)) return hr;
  if (pitch == width) memcpy(map.pData, data, width * rows);
  else for (size_t y = 0; y < rows; ++y) memcpy((uint8_t *)map.pData + y * pitch, data + y * width, width);
  ID3D11DeviceContext_Unmap(s->context, (ID3D11Resource *)b->buffer, 0);
  return S_OK;
}

typedef struct {
  Compositor *c;
  Params params;
  HRESULT hr;
} Pass;

static ID3D11ShaderResourceView *seen(const Buffer *b) { return b ? b->read : NULL; }

static void run(Pass *p, int shader, ID3D11ShaderResourceView *const *inputs, const Buffer *output, int as_cells, UINT columns, UINT rows) {
  if (FAILED(p->hr)) return;
  Shared *s = p->c->gpu;
  D3D11_MAPPED_SUBRESOURCE map;
  p->hr = ID3D11DeviceContext_Map(s->context, (ID3D11Resource *)p->c->params, 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
  if (FAILED(p->hr)) return;
  memcpy(map.pData, &p->params, sizeof p->params);
  ID3D11DeviceContext_Unmap(s->context, (ID3D11Resource *)p->c->params, 0);
  // What the last pass wrote must not be bound for writing while this one reads it.
  ID3D11UnorderedAccessView *views[2] = {NULL, NULL};
  ID3D11DeviceContext_CSSetUnorderedAccessViews(s->context, 0, 2, views, NULL);
  ID3D11DeviceContext_CSSetShaderResources(s->context, 0, 11, inputs);
  views[as_cells] = output->write;
  ID3D11DeviceContext_CSSetUnorderedAccessViews(s->context, 0, 2, views, NULL);
  ID3D11DeviceContext_CSSetConstantBuffers(s->context, 0, 1, &p->c->params);
  ID3D11DeviceContext_CSSetShader(s->context, s->shaders[shader], NULL, 0);
  ID3D11DeviceContext_Dispatch(s->context, (columns + GROUP - 1) / GROUP, (rows + GROUP - 1) / GROUP, 1);
}

static void run_cells(Pass *p, int shader, const Buffer *source, const Buffer *plain, const Buffer *wrap, const Buffer *output) {
  ID3D11ShaderResourceView *in[11] = {[6] = seen(source), [7] = seen(plain), [8] = seen(wrap)};
  run(p, shader, in, output, 1, p->params.cells_width, p->params.cells_height);
}

// `passes` times the box blur of teams.media.composite.blurred. Gives back where the result is.
static const Buffer *blur(Pass *p, const Buffer *from, const Buffer *a, const Buffer *b, uint32_t radius, uint32_t passes) {
  p->params.radius = radius;
  for (uint32_t i = 0; i < passes; ++i) {
    const Buffer *to = from == a ? b : a;
    run_cells(p, ACROSS, from, NULL, NULL, &p->c->results[B_PART]);
    run_cells(p, DOWN, &p->c->results[B_PART], NULL, NULL, to);
    from = to;
  }
  return from;
}

static HRESULT copy_back(Compositor *c, const UINT sizes[3]) {
  Shared *s = c->gpu;
  const UINT total = sizes[0] + sizes[1] + sizes[2];
  if (c->readback_bytes < total) {
    RELEASE(c->readback);
    c->readback_bytes = 0;
    const D3D11_BUFFER_DESC desc = {.ByteWidth = total, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ};
    const HRESULT hr = ID3D11Device_CreateBuffer(s->device, &desc, NULL, &c->readback);
    if (FAILED(hr)) return hr;
    c->readback_bytes = total;
  }
  UINT offset = 0;
  for (int i = 0; i < 3; ++i) {
    const D3D11_BOX box = {0, 0, 0, sizes[i], 1, 1};
    ID3D11DeviceContext_CopySubresourceRegion(s->context, (ID3D11Resource *)c->readback, 0, offset, 0, 0, (ID3D11Resource *)c->results[B_OUT_LUMA + i].buffer, 0, &box);
    offset += sizes[i];
  }
  return S_OK;
}

// Waits for everything submitted so far. S_FALSE when `wait_ms` was not enough.
static HRESULT wait_for_gpu(Shared *s, DWORD wait_ms) {
  const UINT64 value = ++s->submitted;
  ResetEvent(s->done);
  HRESULT hr = ID3D11DeviceContext4_Signal(s->context4, s->fence, value);
  if (SUCCEEDED(hr)) hr = ID3D11Fence_SetEventOnCompletion(s->fence, value, s->done);
  if (FAILED(hr)) return hr;
  ID3D11DeviceContext_Flush(s->context);
  // A late event of an earlier frame may end the wait too soon.
  const ULONGLONG end = GetTickCount64() + wait_ms;
  while (ID3D11Fence_GetCompletedValue(s->fence) < value) {
    const ULONGLONG now = GetTickCount64();
    if (now >= end) return S_FALSE;
    WaitForSingleObject(s->done, (DWORD)(end - now));
  }
  return ID3D11Device_GetDeviceRemovedReason(s->device);
}

// `sizes`: width, height, small width and height, matting, cells width and height, radius and passes of the estimate,
// radius and passes of the light around the person, the wait in ms. `numbers`: the floats of Params in their order.
// `picture` is 0 for a blurred background, else the planes and their soft cells are read when it is a new number.
// The three planes have rows without padding and are only written when the answer is RT_GPU_DONE.
int32_t rt_media_gpu_compose(uint64_t handle, uint64_t picture, const uint32_t *sizes, size_t sizes_len, const float *numbers, size_t numbers_len,
                             const float *coefficients, size_t coefficients_len, const float *prior, size_t prior_len,
                             const uint8_t *back_y, size_t back_y_len, const uint8_t *back_u, size_t back_u_len, const uint8_t *back_v, size_t back_v_len,
                             const float *soft_y, size_t soft_y_len, const float *soft_u, size_t soft_u_len, const float *soft_v, size_t soft_v_len,
                             uint8_t *y, size_t y_len, uint8_t *u, size_t u_len, uint8_t *v, size_t v_len) {
  Compositor *c = (Compositor *)(uintptr_t)handle;
  if (!c || sizes_len != 12 || numbers_len != 9) return RT_GPU_OFF;
  Shared *s = c->gpu;
  const LONG state = s->state;
  if (state != 1) return state == 0 ? RT_GPU_OPENING : RT_GPU_OFF;
  const size_t width = sizes[0], height = sizes[1], chroma_width = (width + 1) / 2, chroma_height = (height + 1) / 2;
  const size_t cells = (size_t)sizes[5] * sizes[6], small_cells = (size_t)sizes[2] * sizes[3], chroma = chroma_width * chroma_height;
  if (!width || !height || width > 16384 || height > 16384 || !small_cells || sizes[5] != (width + 3) / 4 || sizes[6] != (height + 3) / 4) return RT_GPU_OFF;
  if (y_len != width * height || u_len != chroma || v_len != chroma || prior_len != small_cells || (!sizes[4] && coefficients_len != small_cells * 4)) return RT_GPU_OFF;
  if (picture && (back_y_len != y_len || back_u_len != chroma || back_v_len != chroma || soft_y_len != cells || soft_u_len != cells || soft_v_len != cells)) return RT_GPU_OFF;

  Pass p = {.c = c, .hr = S_OK};
  p.params = (Params){.width = (uint32_t)width, .height = (uint32_t)height, .luma_pitch = (uint32_t)(width + 3) / 4 * 4, .chroma_pitch = (uint32_t)(chroma_width + 3) / 4 * 4,
                      .chroma_width = (uint32_t)chroma_width, .chroma_height = (uint32_t)chroma_height, .small_width = sizes[2], .small_height = sizes[3],
                      .matting = sizes[4], .cells_width = sizes[5], .cells_height = sizes[6], .has_picture = picture != 0};
  memcpy(&p.params.edge_low, numbers, 9 * sizeof(float));
  const UINT pitches[3] = {p.params.luma_pitch, p.params.chroma_pitch, p.params.chroma_pitch};
  const size_t widths[3] = {width, chroma_width, chroma_width}, heights[3] = {height, chroma_height, chroma_height};
  const UINT plane_sizes[3] = {pitches[0] * (UINT)height, pitches[1] * (UINT)chroma_height, pitches[2] * (UINT)chroma_height};
  uint8_t *const planes[3] = {y, u, v};

  AcquireSRWLockExclusive(&s->lock);
  HRESULT hr = S_OK;
  if (!c->params) {
    const D3D11_BUFFER_DESC desc = {.ByteWidth = sizeof(Params), .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE};
    hr = ID3D11Device_CreateBuffer(s->device, &desc, NULL, &c->params);
  }
  for (int i = 0; i < 3 && SUCCEEDED(hr); ++i) hr = put(s, &c->uploads[LUMA + i], planes[i], widths[i], heights[i], pitches[i], 4);
  if (SUCCEEDED(hr)) hr = put(s, &c->uploads[PRIOR], (const uint8_t *)prior, prior_len * 4, 1, prior_len * 4, 4);
  if (SUCCEEDED(hr) && !sizes[4]) hr = put(s, &c->uploads[COEFFICIENTS], (const uint8_t *)coefficients, coefficients_len * 4, 1, coefficients_len * 4, 16);
  if (SUCCEEDED(hr) && picture && (c->picture != picture || c->picture_width != width || c->picture_height != height)) {
    const uint8_t *const back[3] = {back_y, back_u, back_v};
    const size_t lengths[3] = {back_y_len, back_u_len, back_v_len};
    const float *const soft[3] = {soft_y, soft_u, soft_v};
    c->picture = 0;
    for (int i = 0; i < 3 && SUCCEEDED(hr); ++i) {
      hr = put(s, &c->planes[i], back[i], lengths[i], 1, (lengths[i] + 3) / 4 * 4, 4);
      if (SUCCEEDED(hr)) hr = put(s, &c->soft[i], (const uint8_t *)soft[i], cells * 4, 1, cells * 4, 4);
    }
    if (SUCCEEDED(hr)) {
      c->picture = picture;
      c->picture_width = (uint32_t)width;
      c->picture_height = (uint32_t)height;
    }
  }
  Buffer *r = c->results;
  for (int i = 0; i < RESULTS && SUCCEEDED(hr); ++i) {
    if (!picture && (i == B_WRAP_A || i == B_WRAP_B)) continue;
    if (i == B_MATTE) hr = fit(s->device, &r[i], plane_sizes[0], 4, 0);
    else if (i >= B_OUT_LUMA) hr = fit(s->device, &r[i], plane_sizes[i - B_OUT_LUMA], 4, 0);
    else hr = fit(s->device, &r[i], (UINT)cells * 16, 16, 0);
  }
  p.hr = hr;
  if (SUCCEEDED(hr)) {
    Buffer *up = c->uploads;
    const UINT words = p.params.luma_pitch / 4;
    ID3D11ShaderResourceView *in[11] = {seen(&up[LUMA]), seen(&up[BLUE]), seen(&up[RED]), sizes[4] ? NULL : seen(&up[COEFFICIENTS]), seen(&up[PRIOR])};
    run(&p, MATTE, in, &r[B_MATTE], 0, words, (UINT)height);
    in[5] = seen(&r[B_MATTE]);
    run(&p, CELLS, in, &r[B_CELLS], 1, sizes[5], sizes[6]);
    run_cells(&p, WEIGH, &r[B_CELLS], NULL, NULL, &r[B_WEIGHTED_A]);
    const Buffer *weighted = blur(&p, &r[B_WEIGHTED_A], &r[B_WEIGHTED_A], &r[B_WEIGHTED_B], sizes[7], sizes[8]);
    const Buffer *plain = blur(&p, &r[B_CELLS], &r[B_PLAIN_A], &r[B_PLAIN_B], sizes[7], sizes[8]);
    const Buffer *wrap = picture ? blur(&p, &r[B_CELLS], &r[B_WRAP_A], &r[B_WRAP_B], sizes[9], sizes[10]) : NULL;
    run_cells(&p, ESTIMATE, weighted, plain, wrap, &r[B_ESTIMATES]);
    for (uint32_t i = 0; i < 3; ++i) {
      p.params.chroma = i > 0;
      p.params.channel = i;
      ID3D11ShaderResourceView *all[11] = {seen(&up[LUMA]), seen(&up[BLUE]), seen(&up[RED]), [5] = seen(&r[B_MATTE]), [6] = seen(&r[B_ESTIMATES]),
                                           [9] = picture ? seen(&c->planes[i]) : NULL, [10] = picture ? seen(&c->soft[i]) : NULL};
      run(&p, COMPOSE, all, &r[B_OUT_LUMA + i], 0, pitches[i] / 4, (UINT)heights[i]);
    }
    hr = p.hr;
    ID3D11DeviceContext_ClearState(s->context);
  }
  if (SUCCEEDED(hr)) hr = copy_back(c, plane_sizes);
  if (SUCCEEDED(hr)) hr = wait_for_gpu(s, sizes[11]);
  int32_t answer = RT_GPU_DONE;
  if (hr == S_FALSE) {
    // The copy of this frame may still be written: the next one gets a new buffer.
    RELEASE(c->readback);
    c->readback_bytes = 0;
    answer = RT_GPU_TIMEOUT;
  } else if (SUCCEEDED(hr)) {
    D3D11_MAPPED_SUBRESOURCE map;
    hr = ID3D11DeviceContext_Map(s->context, (ID3D11Resource *)c->readback, 0, D3D11_MAP_READ, 0, &map);
    if (SUCCEEDED(hr)) {
      const uint8_t *from = map.pData;
      for (int i = 0; i < 3; ++i) {
        if (pitches[i] == widths[i]) memcpy(planes[i], from, plane_sizes[i]);
        else for (size_t row = 0; row < heights[i]; ++row) memcpy(planes[i] + row * widths[i], from + row * pitches[i], widths[i]);
        from += plane_sizes[i];
      }
      ID3D11DeviceContext_Unmap(s->context, (ID3D11Resource *)c->readback, 0);
    }
  }
  if (FAILED(hr)) {
    give_up(s, "a GPU command failed", hr);
    InterlockedExchange(&s->state, 2);
    answer = RT_GPU_OFF;
  }
  ReleaseSRWLockExclusive(&s->lock);
  return answer;
}

// Nobody composes on this device anymore; the next camera opens a new one.
void rt_media_gpu_mark_failed(uint64_t handle) {
  Compositor *c = (Compositor *)(uintptr_t)handle;
  if (c) InterlockedExchange(&c->gpu->state, 2);
}
