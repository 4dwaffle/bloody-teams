// Gain control and noise suppression of the microphone.
//
// C, because the device track runs them inside WebRTC's capture callback, on a thread Blood does
// not own. The software chain (mic_chain.blood) uses the same functions. Which stages run is
// decided in noise_stage.blood.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "deep_filter.h"
#include "rt_media_api.h"

// Forwarded to rt_media_webrtc.dll by loader.c.
uint64_t rt_media_gain_apm_new(int32_t adaptive, float initial, float fixed, float change, float noise);
uint64_t rt_media_apm_new(int32_t echo, int32_t gain, int32_t high_pass, int32_t noise);
int32_t rt_media_apm_process(uint64_t apm, int32_t reverse, int16_t *data, size_t len, uint32_t rate, uint32_t channels);
int32_t rt_media_release(uint64_t handle);
int32_t rt_media_set_capture_hook(RtCaptureHook hook);

enum { MAX_CHANNELS = 8, MAX_FRAME = 480 };

// The sample rate of a 10 ms mono frame, for the rates WebRTC's audio processing takes.
static uint32_t frame_rate(size_t len) { return len == 80 || len == 160 || len == 320 || len == 480 ? (uint32_t)len * 100 : 0; }

static int16_t to_pcm(float x) {
  const float rounded = roundf(x);
  return (int16_t)(rounded < -32768.f ? -32768.f : rounded > 32767.f ? 32767.f : rounded);
}

// ---- gain ----

#define FIXED_GAIN_DB 4.f             // AGC2 alone settles speech about 4 dB below the level of AGC1
#define GAIN_CHANGE_DB_PER_SECOND 6.f
#define MAX_NOISE_DBFS -50.f          // WebRTC's own limit for lifting speech with noise behind it
#define MAX_NOISE_BEFORE_SUPPRESSION_DBFS -40.f
#define MAX_LEARNED_GAIN_DB 12.f      // the next call may use a louder microphone
#define SPEECH_FLOOR_DBFS -55.f
#define MIN_SPEECH_FRAMES 100

typedef struct Gain {
  uint64_t module;
  int before_noise;
  float current_db;
  float measured_sum;
  uint32_t measured_frames;
} Gain;

static volatile LONG g_learned_bits;  // a float; 0 is 0 dB, the start of the first call

float rt_media_gain_learned(void) {
  const LONG bits = InterlockedCompareExchange(&g_learned_bits, 0, 0);
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}
void rt_media_gain_set_learned(float db) {
  LONG bits;
  memcpy(&bits, &db, sizeof(bits));
  InterlockedExchange(&g_learned_bits, bits);
}

static void gain_start(Gain *g, float start_db, int before_noise) {
  g->module = rt_media_gain_apm_new(1, start_db, FIXED_GAIN_DB, GAIN_CHANGE_DB_PER_SECOND,
                                    before_noise ? MAX_NOISE_BEFORE_SUPPRESSION_DBFS : MAX_NOISE_DBFS);
  g->before_noise = before_noise;
  g->current_db = start_db;
  g->measured_sum = 0;
  g->measured_frames = 0;
}

static float frame_dbfs(const int16_t *frame, size_t len) {
  float sum = 0;
  for (size_t i = 0; i < len; ++i) sum += (float)frame[i] * (float)frame[i];
  return 10.f * log10f(sum / (float)(len ? len : 1) / (32768.f * 32768.f) + 1e-12f);
}

uint64_t rt_media_gain_new(float start_db, int32_t before_noise) {
  Gain *g = calloc(1, sizeof(Gain));
  if (g) gain_start(g, start_db, before_noise != 0);
  return (uint64_t)(uintptr_t)g;
}

// The adaptive part only: AGC2 adds the fixed gain again in the next call. False before a second of speech.
int32_t rt_media_gain_result(uint64_t gain, float *db) {
  const Gain *g = (const Gain *)(uintptr_t)gain;
  if (g->measured_frames < MIN_SPEECH_FRAMES) return 0;
  *db = g->measured_sum / (float)g->measured_frames - FIXED_GAIN_DB;
  return 1;
}

static void gain_end(Gain *g) {
  float db;
  if (rt_media_gain_result((uint64_t)(uintptr_t)g, &db))
    rt_media_gain_set_learned(db < 0 ? 0 : db > MAX_LEARNED_GAIN_DB ? MAX_LEARNED_GAIN_DB : db);
  if (g->module) rt_media_release(g->module);
}

void rt_media_gain_free(uint64_t gain) {
  Gain *g = (Gain *)(uintptr_t)gain;
  if (!g) return;
  gain_end(g);
  free(g);
}

// Follows the noise suppression switch during a call without losing the gain it has reached.
void rt_media_gain_set_before_noise(uint64_t gain, int32_t before_noise) {
  Gain *g = (Gain *)(uintptr_t)gain;
  if (g->before_noise == (before_noise != 0)) return;
  const float reached = g->current_db > 0 ? g->current_db : 0;
  gain_end(g);
  gain_start(g, reached, before_noise != 0);
}
int32_t rt_media_gain_before_noise(uint64_t gain) { return ((const Gain *)(uintptr_t)gain)->before_noise; }

// Tests set what a stage has measured so far.
void rt_media_gain_set_measured(uint64_t gain, uint32_t frames, float sum) {
  Gain *g = (Gain *)(uintptr_t)gain;
  g->measured_frames = frames;
  g->measured_sum = sum;
}

static void gain_process(Gain *g, int16_t *frame, size_t len) {
  const uint32_t rate = frame_rate(len);
  if (!rate) return;
  const float before = frame_dbfs(frame, len);
  if (rt_media_apm_process(g->module, 0, frame, len, rate, 1) != RT_OK || before <= SPEECH_FLOOR_DBFS) return;
  const float gain = frame_dbfs(frame, len) - before;
  g->current_db += (gain - FIXED_GAIN_DB - g->current_db) * 0.05f;
  g->measured_sum += gain;
  g->measured_frames += 1;
}
void rt_media_gain_process(uint64_t gain, int16_t *frame, size_t len) { gain_process((Gain *)(uintptr_t)gain, frame, len); }

// ---- noise ----

#define PCM_SCALE 32768.f
#define FRAME_BUDGET_US 6000
#define SLOW_FRAME_LIMIT 5

static SRWLOCK g_model_lock = SRWLOCK_INIT;
static DfModel *g_prototype;
static volatile LONG g_overloaded;

typedef struct Noise {
  DfModel *channels[MAX_CHANNELS];
  uint64_t fallback[MAX_CHANNELS];
  uint32_t slow_frames;
} Noise;

// The deep-filter CLI defaults; the library defaults (-10 dB floor) drop quiet sentences after a noisy start.
static void set_limits(DfModel *model, float attenuation_db) { df_limits(model, attenuation_db, -15.f, 35.f, 35.f); }

// A cold model that hears only noise for a few seconds drops the next sentence; a second of
// vowel-like sound first avoids that.
static void warm_up(DfModel *model) {
  const float tau = 6.28318530717958647692f, centers[3] = {700.f, 1200.f, 2600.f};
  float in[DF_FRAME], out[DF_FRAME];
  for (int frame = 0; frame < 100; ++frame) {
    const float pitch = 110.f + 40.f * sinf((float)frame * 0.07f);
    float formants[31];
    for (int h = 1; h <= 30; ++h) {
      formants[h] = 0.05f;
      for (int c = 0; c < 3; ++c) {
        const float x = (pitch * (float)h - centers[c]) / 150.f;
        formants[h] += expf(-x * x);
      }
    }
    for (int i = 0; i < DF_FRAME; ++i) {
      const float time = (float)(frame * DF_FRAME + i) / 48000.f;
      float sum = 0;
      for (int h = 1; h <= 30; ++h) sum += formants[h] * sinf(tau * pitch * (float)h * time);
      in[i] = sum * 0.03f;
    }
    df_process(model, in, out);
  }
}

// Builds DeepFilterNet3 away from the audio thread, in some tens of milliseconds. Frames get
// WebRTC's noise suppression until it is ready.
int32_t rt_media_noise_prepare(const uint8_t *enc, size_t enc_len, const uint8_t *erb, size_t erb_len, const uint8_t *df,
                               size_t df_len) {
  DfModel *model = df_open(enc, enc_len, erb, erb_len, df, df_len);
  if (!model) return RT_REFUSED;
  set_limits(model, 30.f);
  warm_up(model);
  AcquireSRWLockExclusive(&g_model_lock);
  DfModel *old = g_prototype;
  g_prototype = model;
  ReleaseSRWLockExclusive(&g_model_lock);
  df_close(old);
  return RT_OK;
}

static DfModel *ready_model(void) {
  AcquireSRWLockShared(&g_model_lock);
  DfModel *model = g_prototype ? df_fork(g_prototype) : NULL;
  ReleaseSRWLockShared(&g_model_lock);
  return model;
}
int32_t rt_media_noise_ready(void) {
  AcquireSRWLockShared(&g_model_lock);
  const int ready = g_prototype != NULL;
  ReleaseSRWLockShared(&g_model_lock);
  return ready;
}

uint64_t rt_media_noise_new(void) { return (uint64_t)(uintptr_t)calloc(1, sizeof(Noise)); }

// For tests: channel 0 has its model now, with another limit on what it removes.
int32_t rt_media_noise_limit(uint64_t noise, float attenuation_db) {
  Noise *n = (Noise *)(uintptr_t)noise;
  if (!n->channels[0]) n->channels[0] = ready_model();
  if (!n->channels[0]) return RT_REFUSED;
  set_limits(n->channels[0], attenuation_db);
  return RT_OK;
}

static void noise_end(Noise *n) {
  for (int i = 0; i < MAX_CHANNELS; ++i) {
    df_close(n->channels[i]);
    if (n->fallback[i]) rt_media_release(n->fallback[i]);
  }
}
void rt_media_noise_free(uint64_t noise) {
  Noise *n = (Noise *)(uintptr_t)noise;
  if (!n) return;
  noise_end(n);
  free(n);
}

// DeepFilterNet, for 48 kHz frames once it is loaded. False when the frame is unchanged.
static int noise_ml(Noise *n, uint32_t channel, float *samples, size_t len) {
  if (len != DF_FRAME || channel >= MAX_CHANNELS) return 0;
  if (!n->channels[channel]) n->channels[channel] = ready_model();
  if (!n->channels[channel]) return 0;
  float in[DF_FRAME], out[DF_FRAME];
  for (int i = 0; i < DF_FRAME; ++i) in[i] = samples[i] / PCM_SCALE;
  df_process(n->channels[channel], in, out);
  for (int i = 0; i < DF_FRAME; ++i) samples[i] = out[i] * PCM_SCALE;
  return 1;
}

// WebRTC's own noise suppression: for 16 kHz headsets, while DeepFilterNet loads and after an overload.
static void noise_fallback(Noise *n, uint32_t channel, float *samples, size_t len) {
  const uint32_t rate = frame_rate(len);
  if (!rate || channel >= MAX_CHANNELS) return;
  if (!n->fallback[channel]) n->fallback[channel] = rt_media_apm_new(0, 0, 0, 1);
  int16_t pcm[MAX_FRAME];
  for (size_t i = 0; i < len; ++i) pcm[i] = to_pcm(samples[i]);
  if (rt_media_apm_process(n->fallback[channel], 0, pcm, len, rate, 1) != RT_OK) return;
  for (size_t i = 0; i < len; ++i) samples[i] = pcm[i];
}

int32_t rt_media_noise_process(uint64_t noise, uint32_t channel, float *samples, size_t len) {
  return noise_ml((Noise *)(uintptr_t)noise, channel, samples, len);
}
void rt_media_noise_fallback(uint64_t noise, uint32_t channel, float *samples, size_t len) {
  noise_fallback((Noise *)(uintptr_t)noise, channel, samples, len);
}

int32_t rt_media_noise_overloaded(void) { return InterlockedCompareExchange(&g_overloaded, 0, 0) != 0; }
void rt_media_noise_set_overloaded(int32_t on) { InterlockedExchange(&g_overloaded, on != 0); }

// Reports when frames keep running over their budget, and remembers it until the last call is gone.
int32_t rt_media_noise_over_budget(uint64_t noise, uint64_t elapsed_us) {
  Noise *n = (Noise *)(uintptr_t)noise;
  n->slow_frames = elapsed_us > FRAME_BUDGET_US ? n->slow_frames + 1 : 0;
  if (n->slow_frames < SLOW_FRAME_LIMIT) return 0;
  rt_media_noise_set_overloaded(1);
  return 1;
}

static uint64_t micros(void) {
  LARGE_INTEGER now, frequency;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&frequency);
  return (uint64_t)(now.QuadPart / frequency.QuadPart * 1000000 + now.QuadPart % frequency.QuadPart * 1000000 / frequency.QuadPart);
}

// ---- the capture hook ----

#define WORK_GAIN 1
#define WORK_NOISE 2

// The gain runs first: DeepFilterNet drops the speech of a quiet microphone as noise.
typedef struct Stage {
  Gain gain[MAX_CHANNELS];
  int has_gain[MAX_CHANNELS];
  Noise noise;
} Stage;

uint64_t rt_media_stage_new(void) { return (uint64_t)(uintptr_t)calloc(1, sizeof(Stage)); }
// For tests: channel 0 starts at this gain.
void rt_media_stage_start_gain(uint64_t stage, float db, int32_t before_noise) {
  Stage *s = (Stage *)(uintptr_t)stage;
  gain_start(&s->gain[0], db, before_noise != 0);
  s->has_gain[0] = 1;
}
int32_t rt_media_stage_before_noise(uint64_t stage) { return ((const Stage *)(uintptr_t)stage)->gain[0].before_noise; }
static void stage_end(Stage *s) {
  for (int i = 0; i < MAX_CHANNELS; ++i)
    if (s->has_gain[i]) gain_end(&s->gain[i]);
  noise_end(&s->noise);
}
void rt_media_stage_free(uint64_t stage) {
  Stage *s = (Stage *)(uintptr_t)stage;
  if (!s) return;
  stage_end(s);
  free(s);
}

static void stage_process(Stage *s, uint32_t channel, float *samples, size_t len, uint32_t work, int overloaded) {
  if (channel >= MAX_CHANNELS || len > MAX_FRAME) return;
  if (work & WORK_GAIN) {
    const int before_noise = (work & WORK_NOISE) != 0;
    if (!s->has_gain[channel]) {
      gain_start(&s->gain[channel], rt_media_gain_learned(), before_noise);
      s->has_gain[channel] = 1;
    }
    rt_media_gain_set_before_noise((uint64_t)(uintptr_t)&s->gain[channel], before_noise);
    int16_t pcm[MAX_FRAME];
    for (size_t i = 0; i < len; ++i) pcm[i] = to_pcm(samples[i]);
    gain_process(&s->gain[channel], pcm, len);
    for (size_t i = 0; i < len; ++i) samples[i] = pcm[i];
  }
  if (!(work & WORK_NOISE)) return;
  const uint64_t started = micros();
  if (!overloaded && noise_ml(&s->noise, channel, samples, len)) {
    rt_media_noise_over_budget((uint64_t)(uintptr_t)&s->noise, micros() - started);
  } else {
    noise_fallback(&s->noise, channel, samples, len);
  }
}
void rt_media_stage_process(uint64_t stage, uint32_t channel, float *samples, size_t len, uint32_t work, int32_t overloaded) {
  stage_process((Stage *)(uintptr_t)stage, channel, samples, len, work, overloaded);
}

static SRWLOCK g_stage_lock = SRWLOCK_INIT;
static Stage g_stage;
static volatile LONG g_work;  // both stages in one value, so the audio thread never sees half of a change

static void capture_hook(uint32_t channel, float *samples, size_t len) {
  const LONG work = InterlockedCompareExchange(&g_work, 0, 0);
  // The audio thread never waits: a frame that meets a reset passes unchanged.
  if (!work || !TryAcquireSRWLockExclusive(&g_stage_lock)) return;
  stage_process(&g_stage, channel, samples, len, (uint32_t)work, rt_media_noise_overloaded());
  ReleaseSRWLockExclusive(&g_stage_lock);
}

uint32_t rt_media_hook_work(void) { return (uint32_t)InterlockedCompareExchange(&g_work, 0, 0); }
void rt_media_hook_set_work(uint32_t work) {
  InterlockedExchange(&g_work, (LONG)(work & (WORK_GAIN | WORK_NOISE)));
  rt_media_set_capture_hook(work ? capture_hook : NULL);
}
// After the last call: the next one starts with fresh stages.
void rt_media_hook_reset(void) {
  rt_media_noise_set_overloaded(0);
  AcquireSRWLockExclusive(&g_stage_lock);
  stage_end(&g_stage);
  memset(&g_stage, 0, sizeof(g_stage));
  ReleaseSRWLockExclusive(&g_stage_lock);
}
