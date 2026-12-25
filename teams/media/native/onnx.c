// Runs one-input, one-output float models with ONNX Runtime.
//
// An onnxruntime.dll beside the program wins, and otherwise the one Windows ships since version 1809 serves, so there is no
// second engine. third_party/onnxruntime_c_api.h is the unchanged header of ONNX Runtime 1.17.3
// (MIT, github.com/microsoft/onnxruntime); newer libraries still answer for its version.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#include "third_party/onnxruntime_c_api.h"

typedef const OrtApiBase *(ORT_API_CALL *BaseFn)(void);
typedef OrtStatus *(ORT_API_CALL *DmlFn)(OrtSessionOptions *options, int device);

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static const OrtApi *g_api;
static OrtEnv *g_env;
static OrtMemoryInfo *g_memory;
static DmlFn g_dml;

static BOOL CALLBACK load_library(PINIT_ONCE once, PVOID parameter, PVOID *context) {
  (void)once, (void)parameter, (void)context;
  HMODULE module = LoadLibraryExW(L"onnxruntime.dll", NULL, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
  if (!module) module = LoadLibraryExW(L"onnxruntime.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) return TRUE;
  const BaseFn base = (BaseFn)(void *)GetProcAddress(module, "OrtGetApiBase");
  const OrtApi *api = base ? base()->GetApi(ORT_API_VERSION) : NULL;
  if (!api) return TRUE;
  OrtStatus *status = api->CreateEnv(ORT_LOGGING_LEVEL_FATAL, "segmentation", &g_env);
  if (!status) status = api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &g_memory);
  if (status) {
    api->ReleaseStatus(status);
    return TRUE;
  }
  g_dml = (DmlFn)(void *)GetProcAddress(module, "OrtSessionOptionsAppendExecutionProvider_DML");
  g_api = api;
  return TRUE;
}
static const OrtApi *runtime(void) {
  InitOnceExecuteOnce(&g_once, load_library, NULL, NULL);
  return g_api;
}

typedef struct Session {
  OrtSession *session;
  char *input;
  char *output;
  int64_t shape[4];
} Session;

int32_t rt_media_onnx_available(void) { return runtime() != NULL; }
int32_t rt_media_onnx_gpu(void) { return runtime() && g_dml; }

// Copies the message of a failed call and frees it. True when `status` was a failure.
static int failed(OrtStatus *status, uint8_t *message, size_t cap) {
  if (!status) return 0;
  const char *text = g_api->GetErrorMessage(status);
  if (cap) {
    const size_t len = strlen(text) < cap - 1 ? strlen(text) : cap - 1;
    memcpy(message, text, len);
    message[len] = 0;
  }
  g_api->ReleaseStatus(status);
  return 1;
}

static void close_session(Session *s) {
  if (!s) return;
  if (s->session) g_api->ReleaseSession(s->session);
  free(s->input);
  free(s->output);
  free(s);
}

static int copy_name(OrtStatus *status, char *from, OrtAllocator *allocator, char **to, uint8_t *message, size_t cap) {
  if (failed(status, message, cap)) return 0;
  const size_t len = strlen(from) + 1;
  *to = malloc(len);
  if (*to) memcpy(*to, from, len);
  failed(g_api->AllocatorFree(allocator, from), NULL, 0);
  return *to != NULL;
}

// `threads` 0 runs the model on the GPU with DirectML. Returns 0 and a message on failure.
uint64_t rt_media_onnx_open(const uint8_t *model, size_t model_len, uint32_t threads, uint32_t width, uint32_t height,
                            uint8_t *message, size_t cap) {
  if (cap) message[0] = 0;
  const OrtApi *api = runtime();
  if (!api) return 0;
  Session *s = calloc(1, sizeof(Session));
  if (!s) return 0;
  s->shape[0] = 1, s->shape[1] = 3, s->shape[2] = height, s->shape[3] = width;
  OrtSessionOptions *options = NULL;
  OrtAllocator *allocator = NULL;
  int ok = !failed(api->CreateSessionOptions(&options), message, cap) &&
           !failed(api->SetSessionGraphOptimizationLevel(options, ORT_ENABLE_ALL), message, cap) &&
           !failed(api->GetAllocatorWithDefaultOptions(&allocator), message, cap);
  if (ok && threads) {
    ok = !failed(api->SetIntraOpNumThreads(options, (int)threads), message, cap);
  } else if (ok) {
    // DirectML takes neither parallel execution nor memory patterns.
    ok = g_dml && !failed(api->SetSessionExecutionMode(options, ORT_SEQUENTIAL), message, cap) &&
         !failed(api->DisableMemPattern(options), message, cap) && !failed(g_dml(options, 0), message, cap);
  }
  // The MediaPipe model says IR version 10, which only added data types it does not use, and ONNX
  // Runtime 1.17 refuses anything above 9. The version is the first field of the file.
  uint8_t *lowered = NULL;
  if (ok && model_len > 2 && model[0] == 0x08 && model[1] == 10 && (lowered = malloc(model_len))) {
    memcpy(lowered, model, model_len);
    lowered[1] = 9;
    model = lowered;
  }
  ok = ok && !failed(api->CreateSessionFromArray(g_env, model, model_len, options, &s->session), message, cap);
  free(lowered);
  if (options) api->ReleaseSessionOptions(options);
  if (ok) {
    char *name = NULL;
    OrtStatus *status = api->SessionGetInputName(s->session, 0, allocator, &name);
    ok = copy_name(status, name, allocator, &s->input, message, cap);
    if (ok) {
      status = api->SessionGetOutputName(s->session, 0, allocator, &name);
      ok = copy_name(status, name, allocator, &s->output, message, cap);
    }
  }
  if (ok) return (uint64_t)(uintptr_t)s;
  close_session(s);
  return 0;
}

// Returns the number of values, or 0 and a message.
uint64_t rt_media_onnx_run(uint64_t session, const float *input, size_t input_len, float *output, size_t output_cap,
                           uint8_t *message, size_t cap) {
  Session *s = (Session *)(uintptr_t)session;
  if (cap) message[0] = 0;
  if (input_len != (size_t)(3 * s->shape[2] * s->shape[3])) return 0;
  OrtValue *in = NULL, *out = NULL;
  OrtTensorTypeAndShapeInfo *info = NULL;
  size_t count = 0;
  float *values = NULL;
  // ONNX Runtime takes the input through a mutable pointer and does not write to it.
  if (!failed(g_api->CreateTensorWithDataAsOrtValue(g_memory, (void *)(uintptr_t)input, input_len * sizeof(float),
                                                    s->shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in),
              message, cap) &&
      !failed(g_api->Run(s->session, NULL, (const char *const *)&s->input, (const OrtValue *const *)&in, 1,
                         (const char *const *)&s->output, 1, &out),
              message, cap) &&
      !failed(g_api->GetTensorTypeAndShape(out, &info), message, cap) &&
      !failed(g_api->GetTensorShapeElementCount(info, &count), message, cap) &&
      !failed(g_api->GetTensorMutableData(out, (void **)&values), message, cap) && count <= output_cap) {
    memcpy(output, values, count * sizeof(float));
  } else {
    count = 0;
  }
  if (info) g_api->ReleaseTensorTypeAndShapeInfo(info);
  if (out) g_api->ReleaseValue(out);
  if (in) g_api->ReleaseValue(in);
  return count;
}

void rt_media_onnx_close(uint64_t session) { close_session((Session *)(uintptr_t)session); }
