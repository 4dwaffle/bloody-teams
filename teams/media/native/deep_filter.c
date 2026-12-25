// DeepFilterNet3, one 10 ms frame at a time.
//
// ONNX Runtime cannot run the three ONNX graphs as streaming models: they start their recurrent
// state at zero inside. So the layers are written out here and read their weights from the model
// files. The signal path follows the deep_filter library of DeepFilterNet
// (github.com/Rikorose/DeepFilterNet), for one channel.
//
// The model runs inside WebRTC's capture callback, on a thread Blood does not own. That is why it
// is C and allocates nothing after df_open and df_fork.
#include "deep_filter.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { FFT = 960, HOP = 480, BINS = FFT / 2 + 1, ERB = 32, DF = 96, ORDER = 5, CH = 64, GRU = 256, EMB = 512 };
enum { LOOKAHEAD = 2, Y_FRAMES = ORDER + LOOKAHEAD, X_FRAMES = ORDER };

typedef struct {
  float re, im;
} Complex;

typedef struct {
  const float *weight;  // [CH][1][1][3], one filter per channel
  const float *point;   // [CH][CH][1][1]
  const float *bias;    // [CH]
} Separable;

typedef struct {
  float input[GRU][3 * GRU];      // column by column, so a frame is a sum of columns
  float recurrent[GRU][3 * GRU];
  float bias_input[3 * GRU];
  float bias_recurrent[3 * GRU];
} Gru;

typedef struct {
  long references;
  uint8_t *files[3];  // the weights point into these copies
  // encoder
  const float *erb0_w, *erb0_b;
  Separable erb1, erb2, erb3, df1;
  const float *df0_w;
  const float *df0_point, *df0_b;
  const float *df_fc, *emb_in, *emb_out;
  Gru emb_gru;
  const float *snr_w, *snr_b;
  // gain decoder
  const float *erb_in, *erb_out;
  Gru erb_gru[2];
  const float *skip_w[4], *skip_b[4];  // conv3p, conv2p, conv1p, conv0p
  Separable up3, up2, up1;
  const float *mask_w, *mask_b;
  // filter decoder
  const float *df_in, *df_skip, *df_out;
  Gru df_gru[2];
  const float *path_w, *path_point, *path_b;
  // signal path
  int bands[ERB];
  float window[FFT];
  Complex roots[FFT];
} Weights;

struct DfModel {
  Weights *weights;
  float limit;  // share of the noisy signal mixed back, < 0: none
  float min_db, max_erb_db, max_df_db;
  int skipped;
  float analysis[FFT - HOP];
  float synthesis[FFT - HOP];
  float erb_mean[ERB];
  float unit_mean[DF];
  Complex spec_y[Y_FRAMES][BINS];  // oldest first
  Complex spec_x[X_FRAMES][BINS];
  float erb_past[2][ERB];
  float cplx_past[2][2][DF];
  float emb_h[GRU];
  float erb_h[2][GRU];
  float df_h[2][GRU];
  float c0_past[ORDER - 1][CH][DF];
  // scratch, meaningless between frames
  float e0[CH][32], e1[CH][16], e2[CH][8], e3[CH][8], c0[CH][DF], c1[CH][DF / 2];
  float emb[EMB];
  float deep[CH][DF];
};

// ---- the model files ----

typedef struct {
  const uint8_t *at, *end;
} Span;

static int varint(Span *s, uint64_t *out) {
  uint64_t value = 0;
  for (int shift = 0; shift < 64 && s->at < s->end; shift += 7) {
    const uint8_t byte = *s->at++;
    value |= (uint64_t)(byte & 127) << shift;
    if (!(byte & 128)) {
      *out = value;
      return 1;
    }
  }
  return 0;
}

// One protobuf field: its number, and its bytes for a length-delimited one. 0 at the end or on garbage.
static int field(Span *s, uint32_t *number, Span *body, uint64_t *value) {
  uint64_t key, n;
  if (s->at >= s->end || !varint(s, &key)) return 0;
  *number = (uint32_t)(key >> 3);
  body->at = body->end = NULL;
  switch (key & 7) {
    case 0: return varint(s, value);
    case 1: n = 8; break;
    case 2:
      if (!varint(s, &n)) return 0;
      break;
    case 5: n = 4; break;
    default: return 0;
  }
  if (n > (uint64_t)(s->end - s->at)) return 0;
  body->at = s->at;
  body->end = s->at += n;
  return 1;
}

static int is_name(Span s, const char *name) {
  const size_t n = strlen(name);
  return (size_t)(s.end - s.at) == n && !memcmp(s.at, name, n);
}

// The raw floats of a TensorProto with exactly `count` values.
static const float *tensor_floats(Span tensor, size_t count) {
  uint32_t number;
  uint64_t value = 0;
  Span body, data = {NULL, NULL};
  while (field(&tensor, &number, &body, &value)) {
    if (number == 9) data = body;
  }
  return data.at && (size_t)(data.end - data.at) == count * sizeof(float) ? (const float *)(const void *)data.at : NULL;
}

// The weight called `name`: an initializer of the graph or the value of a Constant node.
static const float *find(Span model, const char *name, size_t count) {
  uint32_t number;
  uint64_t value;
  Span graph, item, part;
  while (field(&model, &number, &graph, &value)) {
    if (number != 7) continue;  // ModelProto.graph
    while (field(&graph, &number, &item, &value)) {
      if (number == 5) {  // GraphProto.initializer
        Span tensor = item;
        while (field(&tensor, &number, &part, &value))
          if (number == 8 && is_name(part, name)) return tensor_floats(item, count);
      } else if (number == 1) {  // GraphProto.node
        Span node = item, attribute = {NULL, NULL};
        int named = 0;
        while (field(&node, &number, &part, &value)) {
          if (number == 2 && is_name(part, name)) named = 1;  // NodeProto.output
          if (number == 5) attribute = part;
        }
        if (!named) continue;
        while (field(&attribute, &number, &part, &value))
          if (number == 5) return tensor_floats(part, count);  // AttributeProto.t
      }
    }
    return NULL;
  }
  return NULL;
}

static int load_gru(Gru *to, Span model, const char *w, const char *r, const char *b) {
  const float *input = find(model, w, 3 * GRU * GRU);
  const float *recurrent = find(model, r, 3 * GRU * GRU);
  const float *bias = find(model, b, 6 * GRU);
  if (!input || !recurrent || !bias) return 0;
  for (int row = 0; row < 3 * GRU; ++row) {
    for (int column = 0; column < GRU; ++column) {
      to->input[column][row] = input[row * GRU + column];
      to->recurrent[column][row] = recurrent[row * GRU + column];
    }
    to->bias_input[row] = bias[row];
    to->bias_recurrent[row] = bias[3 * GRU + row];
  }
  return 1;
}

static int load_separable(Separable *to, Span model, const char *weight, const char *point, const char *bias) {
  to->weight = find(model, weight, CH * 3);
  to->point = find(model, point, CH * CH);
  to->bias = find(model, bias, CH);
  return to->weight && to->point && to->bias;
}

static float to_erb(float hz) { return 9.265f * log1pf(hz / (24.7f * 9.265f)); }
static float from_erb(float erb) { return 24.7f * 9.265f * (expf(erb / 9.265f) - 1.f); }

// Bins per band, at least two each.
static void erb_bands(int *bands) {
  const float width = 48000.f / FFT, low = to_erb(0), step = (to_erb(24000) - low) / ERB;
  int previous = 0, over = 0, sum = 0;
  for (int i = 1; i <= ERB; ++i) {
    const int bin = (int)roundf(from_erb(low + (float)i * step) / width);
    int count = bin - previous - over;
    if (count < 2) {
      over = 2 - count;
      count = 2;
    } else {
      over = 0;
    }
    bands[i - 1] = count;
    previous = bin;
    sum += count;
  }
  bands[ERB - 1] += BINS - sum;
}

static void release_weights(Weights *w) {
  if (__atomic_sub_fetch(&w->references, 1, __ATOMIC_ACQ_REL)) return;
  for (int i = 0; i < 3; ++i) free(w->files[i]);
  free(w);
}

static Weights *load_weights(const uint8_t *const data[3], const size_t len[3]) {
  Weights *w = calloc(1, sizeof(Weights));
  if (!w) return NULL;
  w->references = 1;
  Span file[3];
  for (int i = 0; i < 3; ++i) {
    // Protobuf aligns nothing; x86 and ARM64 read such floats, and the copy outlives the caller's.
    w->files[i] = malloc(len[i] ? len[i] : 1);
    if (!w->files[i]) {
      release_weights(w);
      return NULL;
    }
    memcpy(w->files[i], data[i], len[i]);
    file[i] = (Span){w->files[i], w->files[i] + len[i]};
  }
  const Span enc = file[0], erb = file[1], df = file[2];
  static const char *const skip_names[4][2] = {{"onnx::Conv_288", "onnx::Conv_289"},
                                               {"onnx::Conv_294", "onnx::Conv_295"},
                                               {"onnx::Conv_300", "onnx::Conv_301"},
                                               {"onnx::Conv_306", "onnx::Conv_307"}};
  int ok = 1;
#define GET(to, model, name, count) ok &= (w->to = find(model, name, count)) != NULL
  GET(erb0_w, enc, "onnx::Conv_282", CH * 9);
  GET(erb0_b, enc, "onnx::Conv_283", CH);
  ok &= load_separable(&w->erb1, enc, "erb_conv1.0.weight", "onnx::Conv_285", "onnx::Conv_286");
  ok &= load_separable(&w->erb2, enc, "erb_conv2.0.weight", "onnx::Conv_288", "onnx::Conv_289");
  ok &= load_separable(&w->erb3, enc, "erb_conv3.0.weight", "onnx::Conv_291", "onnx::Conv_292");
  GET(df0_w, enc, "df_conv0.1.weight", CH * 9);
  GET(df0_point, enc, "onnx::Conv_294", CH * CH);
  GET(df0_b, enc, "onnx::Conv_295", CH);
  ok &= load_separable(&w->df1, enc, "df_conv1.0.weight", "onnx::Conv_297", "onnx::Conv_298");
  GET(df_fc, enc, "df_fc_emb.0.weight", 32 * 96 * 16);
  GET(emb_in, enc, "emb_gru.linear_in.0.weight", 16 * 32 * 16);
  GET(emb_out, enc, "emb_gru.linear_out.0.weight", 16 * 16 * 32);
  ok &= load_gru(&w->emb_gru, enc, "/emb_gru/Constant_3_output_0", "/emb_gru/Constant_4_output_0",
                 "/emb_gru/Constant_5_output_0");
  GET(snr_w, enc, "onnx::MatMul_337", EMB);
  GET(snr_b, enc, "lsnr_fc.0.bias", 1);
  GET(erb_in, erb, "emb_gru.linear_in.0.weight", 16 * 32 * 16);
  GET(erb_out, erb, "emb_gru.linear_out.0.weight", 16 * 16 * 32);
  ok &= load_gru(&w->erb_gru[0], erb, "/emb_gru/Constant_3_output_0", "/emb_gru/Constant_4_output_0",
                 "/emb_gru/Constant_5_output_0");
  ok &= load_gru(&w->erb_gru[1], erb, "/emb_gru/Constant_9_output_0", "/emb_gru/Constant_10_output_0",
                 "/emb_gru/Constant_11_output_0");
  for (int i = 0; i < 4; ++i) {
    GET(skip_w[i], erb, skip_names[i][0], CH);
    GET(skip_b[i], erb, skip_names[i][1], CH);
  }
  ok &= load_separable(&w->up3, erb, "convt3.0.weight", "onnx::Conv_291", "onnx::Conv_292");
  ok &= load_separable(&w->up2, erb, "convt2.0.weight", "onnx::Conv_297", "onnx::Conv_298");
  ok &= load_separable(&w->up1, erb, "convt1.0.weight", "onnx::Conv_303", "onnx::Conv_304");
  GET(mask_w, erb, "onnx::Conv_309", CH * 3);
  GET(mask_b, erb, "onnx::Conv_310", 1);
  GET(df_in, df, "df_gru.linear_in.0.weight", 8 * 64 * 32);
  ok &= load_gru(&w->df_gru[0], df, "onnx::GRU_291", "onnx::GRU_292", "onnx::GRU_293");
  ok &= load_gru(&w->df_gru[1], df, "onnx::GRU_311", "onnx::GRU_312", "onnx::GRU_313");
  GET(df_skip, df, "df_skip.weight", 16 * 32 * 16);
  GET(df_out, df, "df_out.0.weight", 16 * 16 * 60);
  GET(path_w, df, "df_convp.1.weight", 10 * 32 * 5);
  GET(path_point, df, "onnx::Conv_268", 100);
  GET(path_b, df, "onnx::Conv_269", 10);
#undef GET
  if (!ok) {
    release_weights(w);
    return NULL;
  }
  erb_bands(w->bands);
  const double pi = 3.14159265358979323846;
  for (int i = 0; i < FFT; ++i) {
    const double s = sin(0.5 * pi * (i + 0.5) / (FFT / 2));
    w->window[i] = (float)sin(0.5 * pi * s * s);
    w->roots[i] = (Complex){(float)cos(2 * pi * i / FFT), (float)-sin(2 * pi * i / FFT)};
  }
  return w;
}

// ---- layers ----

static float sigmoid(float x) { return 1.f / (1.f + expf(-x)); }
static void relu(float *x, int n) {
  for (int i = 0; i < n; ++i) x[i] = x[i] > 0 ? x[i] : 0;
}
static void add_scaled(float *restrict to, const float *restrict from, float scale, int n) {
  for (int i = 0; i < n; ++i) to[i] += from[i] * scale;
}

// Einsum btgi,gih->btgh: a dense layer per group.
static void grouped(const float *in, const float *w, int groups, int inputs, int outputs, float *out) {
  memset(out, 0, sizeof(float) * (size_t)(groups * outputs));
  for (int g = 0; g < groups; ++g)
    for (int i = 0; i < inputs; ++i)
      add_scaled(out + g * outputs, w + (g * inputs + i) * outputs, in[g * inputs + i], outputs);
}

// ONNX GRU with linear_before_reset; the gates are stored update, reset, hidden.
static void gru(const Gru *g, const float *x, float *h) {
  float from_input[3 * GRU], from_state[3 * GRU];
  memcpy(from_input, g->bias_input, sizeof(from_input));
  memcpy(from_state, g->bias_recurrent, sizeof(from_state));
  for (int i = 0; i < GRU; ++i) {
    if (x[i] != 0) add_scaled(from_input, g->input[i], x[i], 3 * GRU);
    add_scaled(from_state, g->recurrent[i], h[i], 3 * GRU);
  }
  for (int i = 0; i < GRU; ++i) {
    const float update = sigmoid(from_input[i] + from_state[i]);
    const float reset = sigmoid(from_input[GRU + i] + from_state[GRU + i]);
    const float fresh = tanhf(from_input[2 * GRU + i] + reset * from_state[2 * GRU + i]);
    h[i] = (1.f - update) * fresh + update * h[i];
  }
}

// 1x1 convolution over all channels and a ReLU. Both sides are [CH][width].
static void pointwise(const float *in, const float *w, const float *bias, int width, float *out) {
  for (int c = 0; c < CH; ++c) {
    float *to = out + c * width;
    for (int f = 0; f < width; ++f) to[f] = bias[c];
    for (int i = 0; i < CH; ++i) add_scaled(to, in + i * width, w[c * CH + i], width);
  }
  relu(out, CH * width);
}

// Per channel three taps over frequency, then a 1x1 convolution.
static void separable(const float *in, const Separable *s, int width, int stride, float *out) {
  float mid[CH * DF];
  const int outputs = width / stride;
  for (int c = 0; c < CH; ++c) {
    const float *x = in + c * width, *w = s->weight + c * 3;
    for (int f = 0; f < outputs; ++f) {
      const int at = f * stride;
      mid[c * outputs + f] = w[1] * x[at] + (at ? w[0] * x[at - 1] : 0) + (at + 1 < width ? w[2] * x[at + 1] : 0);
    }
  }
  pointwise(mid, s->point, s->bias, outputs, out);
}

// The transposed form, which doubles the width.
static void separable_up(const float *in, const Separable *s, int width, float *out) {
  float mid[CH * 32];
  memset(mid, 0, sizeof(float) * (size_t)(CH * width * 2));
  for (int c = 0; c < CH; ++c) {
    const float *w = s->weight + c * 3;
    for (int f = 0; f < width; ++f) {
      const float x = in[c * width + f];
      for (int k = 0; k < 3; ++k) {
        const int to = f * 2 + k - 1;
        if (to >= 0 && to < width * 2) mid[c * width * 2 + to] += x * w[k];
      }
    }
  }
  pointwise(mid, s->point, s->bias, width * 2, out);
}

// Adds the encoder's features through a scale and offset per channel.
static void add_skip(float *to, const float *from, const float *w, const float *b, int width) {
  for (int c = 0; c < CH; ++c)
    for (int f = 0; f < width; ++f) {
      const float x = from[c * width + f] * w[c] + b[c];
      if (x > 0) to[c * width + f] += x;
    }
}

// ---- the three networks ----

static float encode(DfModel *m, const float *erb, float cplx[2][DF]) {
  const Weights *w = m->weights;
  const float *erb_rows[3] = {m->erb_past[0], m->erb_past[1], erb};
  for (int c = 0; c < CH; ++c)
    for (int f = 0; f < ERB; ++f) {
      float sum = w->erb0_b[c];
      for (int t = 0; t < 3; ++t)
        for (int k = 0; k < 3; ++k) {
          const int at = f + k - 1;
          if (at >= 0 && at < ERB) sum += w->erb0_w[c * 9 + t * 3 + k] * erb_rows[t][at];
        }
      m->e0[c][f] = sum > 0 ? sum : 0;
    }
  separable(m->e0[0], &w->erb1, 32, 2, m->e1[0]);
  separable(m->e1[0], &w->erb2, 16, 2, m->e2[0]);
  separable(m->e2[0], &w->erb3, 8, 1, m->e3[0]);

  float (*deep)[DF] = m->deep;
  for (int c = 0; c < CH; ++c) {
    const int part = c >= CH / 2;  // the first half sees the real part, the second the imaginary one
    const float *rows[3] = {m->cplx_past[0][part], m->cplx_past[1][part], cplx[part]};
    for (int f = 0; f < DF; ++f) {
      float sum = 0;
      for (int t = 0; t < 3; ++t)
        for (int k = 0; k < 3; ++k) {
          const int at = f + k - 1;
          if (at >= 0 && at < DF) sum += w->df0_w[c * 9 + t * 3 + k] * rows[t][at];
        }
      deep[c][f] = sum;
    }
  }
  pointwise(deep[0], w->df0_point, w->df0_b, DF, m->c0[0]);
  separable(m->c0[0], &w->df1, DF, 2, m->c1[0]);
  memcpy(m->erb_past[0], m->erb_past[1], sizeof(m->erb_past[0]));
  memcpy(m->erb_past[1], erb, sizeof(m->erb_past[1]));
  memcpy(m->cplx_past[0], m->cplx_past[1], sizeof(m->cplx_past[0]));
  memcpy(m->cplx_past[1], cplx, sizeof(m->cplx_past[1]));

  float flat[CH * DF / 2], joined[EMB], hidden[GRU];
  for (int f = 0; f < DF / 2; ++f)
    for (int c = 0; c < CH; ++c) flat[f * CH + c] = m->c1[c][f];
  grouped(flat, w->df_fc, 32, 96, 16, joined);
  relu(joined, EMB);
  for (int f = 0; f < 8; ++f)
    for (int c = 0; c < CH; ++c) joined[f * CH + c] += m->e3[c][f];
  grouped(joined, w->emb_in, 16, 32, 16, hidden);
  relu(hidden, GRU);
  gru(&w->emb_gru, hidden, m->emb_h);
  grouped(m->emb_h, w->emb_out, 16, 16, 32, m->emb);
  relu(m->emb, EMB);
  float snr = w->snr_b[0];
  for (int i = 0; i < EMB; ++i) snr += m->emb[i] * w->snr_w[i];
  return sigmoid(snr) * 50.f - 15.f;
}

static void decode_gains(DfModel *m, float *gains) {
  const Weights *w = m->weights;
  float hidden[GRU], wide[EMB], a[CH * 32], b[CH * 32];
  grouped(m->emb, w->erb_in, 16, 32, 16, hidden);
  relu(hidden, GRU);
  gru(&w->erb_gru[0], hidden, m->erb_h[0]);
  gru(&w->erb_gru[1], m->erb_h[0], m->erb_h[1]);
  grouped(m->erb_h[1], w->erb_out, 16, 16, 32, wide);
  relu(wide, EMB);
  for (int f = 0; f < 8; ++f)
    for (int c = 0; c < CH; ++c) a[c * 8 + f] = wide[f * CH + c];
  add_skip(a, m->e3[0], w->skip_w[0], w->skip_b[0], 8);
  separable(a, &w->up3, 8, 1, b);
  add_skip(b, m->e2[0], w->skip_w[1], w->skip_b[1], 8);
  separable_up(b, &w->up2, 8, a);
  add_skip(a, m->e1[0], w->skip_w[2], w->skip_b[2], 16);
  separable_up(a, &w->up1, 16, b);
  add_skip(b, m->e0[0], w->skip_w[3], w->skip_b[3], 32);
  for (int f = 0; f < ERB; ++f) {
    float sum = w->mask_b[0];
    for (int c = 0; c < CH; ++c)
      for (int k = 0; k < 3; ++k) {
        const int at = f + k - 1;
        if (at >= 0 && at < ERB) sum += w->mask_w[c * 3 + k] * b[c * 32 + at];
      }
    gains[f] = sigmoid(sum);
  }
}

static void decode_filter(DfModel *m, Complex coefs[DF][ORDER]) {
  const Weights *w = m->weights;
  float hidden[GRU], skip[GRU], out[DF * ORDER * 2], path[ORDER * 2][DF], mixed[ORDER * 2][DF];
  grouped(m->emb, w->df_in, 8, 64, 32, hidden);
  relu(hidden, GRU);
  gru(&w->df_gru[0], hidden, m->df_h[0]);
  gru(&w->df_gru[1], m->df_h[0], m->df_h[1]);
  grouped(m->emb, w->df_skip, 16, 32, 16, skip);
  for (int i = 0; i < GRU; ++i) skip[i] += m->df_h[1][i];
  grouped(skip, w->df_out, 16, 16, 60, out);
  for (int i = 0; i < DF * ORDER * 2; ++i) out[i] = tanhf(out[i]);

  memset(path, 0, sizeof(path));
  for (int o = 0; o < ORDER * 2; ++o)
    for (int i = 0; i < CH / 2; ++i)
      for (int t = 0; t < ORDER; ++t) {
        const int channel = i + (o >= ORDER ? CH / 2 : 0);
        const float *from = t == ORDER - 1 ? m->c0[channel] : m->c0_past[t][channel];
        add_scaled(path[o], from, w->path_w[(o * CH / 2 + i) * ORDER + t], DF);
      }
  memmove(m->c0_past[0], m->c0_past[1], sizeof(m->c0_past[0]) * (ORDER - 2));
  memcpy(m->c0_past[ORDER - 2], m->c0, sizeof(m->c0));
  for (int o = 0; o < ORDER * 2; ++o) {
    for (int f = 0; f < DF; ++f) mixed[o][f] = w->path_b[o];
    for (int i = 0; i < ORDER * 2; ++i) add_scaled(mixed[o], path[i], w->path_point[o * ORDER * 2 + i], DF);
    relu(mixed[o], DF);
  }
  for (int f = 0; f < DF; ++f)
    for (int n = 0; n < ORDER; ++n) {
      coefs[f][n].re = out[(f * ORDER + n) * 2] + mixed[n * 2][f];
      coefs[f][n].im = out[(f * ORDER + n) * 2 + 1] + mixed[n * 2 + 1][f];
    }
}

// ---- signal path ----

// Forward transform in place, 960 = 4 4 4 3 5. Stockham order, so nothing has to be reordered.
static void fft(const Complex *roots, Complex *data) {
  static const int factors[] = {4, 4, 4, 3, 5};
  Complex other[FFT];
  Complex *from = data, *to = other;
  int m = 1;
  for (int pass = 0; pass < 5; ++pass) {
    const int p = factors[pass], groups = FFT / (m * p);
    for (int g = 0; g < groups; ++g)
      for (int q = 0; q < p; ++q)
        for (int k = 0; k < m; ++k) {
          float re = 0, im = 0;
          const int turn = (k + q * m) * groups;
          for (int j = 0; j < p; ++j) {
            const Complex x = from[(g + j * groups) * m + k], w = roots[turn * j % FFT];
            re += x.re * w.re - x.im * w.im;
            im += x.re * w.im + x.im * w.re;
          }
          to[(g * p + q) * m + k] = (Complex){re, im};
        }
    Complex *swap = from;
    from = to;
    to = swap;
    m *= p;
  }
  if (from != data) memcpy(data, from, sizeof(other));
}

static void analyse(DfModel *m, const float *input, Complex *spec) {
  const Weights *w = m->weights;
  Complex buffer[FFT];
  for (int i = 0; i < HOP; ++i) {
    buffer[i] = (Complex){m->analysis[i] * w->window[i], 0};
    buffer[HOP + i] = (Complex){input[i] * w->window[HOP + i], 0};
  }
  memcpy(m->analysis, input, sizeof(m->analysis));
  fft(w->roots, buffer);
  const float norm = 2.f * HOP / ((float)FFT * FFT);
  for (int i = 0; i < BINS; ++i) spec[i] = (Complex){buffer[i].re * norm, buffer[i].im * norm};
}

static void synthesise(DfModel *m, const Complex *spec, float *output) {
  const Weights *w = m->weights;
  Complex buffer[FFT];
  // inverse(x) = conj(forward(conj(x))), and the result is real. The first and last bin have no
  // imaginary part in the spectrum of a real signal; realfft drops what the filter put there.
  for (int i = 0; i < BINS; ++i) buffer[i] = (Complex){spec[i].re, i && i < FFT / 2 ? -spec[i].im : 0};
  for (int i = BINS; i < FFT; ++i) buffer[i] = (Complex){spec[FFT - i].re, spec[FFT - i].im};
  fft(w->roots, buffer);
  for (int i = 0; i < HOP; ++i) {
    output[i] = buffer[i].re * w->window[i] + m->synthesis[i];
    m->synthesis[i] = buffer[HOP + i].re * w->window[HOP + i];
  }
}

static const float kAlpha = 0.99f;  // calc_norm_alpha(48000, 480, 1)

static float process_frame(DfModel *m, const float *input, float *output) {
  const Weights *w = m->weights;
  float energy = 0;
  for (int i = 0; i < HOP; ++i) energy += input[i] * input[i];
  m->skipped = energy / HOP < 1e-7f ? m->skipped + 1 : 0;
  if (m->skipped > 5) {
    memset(output, 0, sizeof(float) * HOP);
    return -15.f;
  }
  memmove(m->spec_y[0], m->spec_y[1], sizeof(m->spec_y[0]) * (Y_FRAMES - 1));
  memmove(m->spec_x[0], m->spec_x[1], sizeof(m->spec_x[0]) * (X_FRAMES - 1));
  Complex *now = m->spec_y[Y_FRAMES - 1];
  analyse(m, input, now);
  memcpy(m->spec_x[X_FRAMES - 1], now, sizeof(m->spec_x[0]));
  if (m->limit == 1.f) {
    memcpy(output, input, sizeof(float) * HOP);
    return 35.f;
  }

  float erb[ERB], cplx[2][DF];
  for (int b = 0, at = 0; b < ERB; at += w->bands[b++]) {
    float sum = 0;
    for (int i = at; i < at + w->bands[b]; ++i) sum += now[i].re * now[i].re + now[i].im * now[i].im;
    const float db = log10f(sum / (float)w->bands[b] + 1e-10f) * 10.f;
    m->erb_mean[b] = db * (1.f - kAlpha) + m->erb_mean[b] * kAlpha;
    erb[b] = (db - m->erb_mean[b]) / 40.f;
  }
  for (int f = 0; f < DF; ++f) {
    const float size = sqrtf(now[f].re * now[f].re + now[f].im * now[f].im);
    m->unit_mean[f] = size * (1.f - kAlpha) + m->unit_mean[f] * kAlpha;
    const float scale = 1.f / sqrtf(m->unit_mean[f]);
    cplx[0][f] = now[f].re * scale;
    cplx[1][f] = now[f].im * scale;
  }

  const float snr = encode(m, erb, cplx);
  const int only_noise = snr < m->min_db;
  const int use_gains = !only_noise && snr <= m->max_erb_db;
  const int use_filter = use_gains && snr <= m->max_df_db;
  Complex *stage = m->spec_y[ORDER - 1];
  if (use_gains || only_noise) {
    float gains[ERB] = {0};
    if (use_gains) decode_gains(m, gains);
    for (int b = 0, at = 0; b < ERB; at += w->bands[b++])
      for (int i = at; i < at + w->bands[b]; ++i) {
        stage[i].re *= gains[b];
        stage[i].im *= gains[b];
      }
    m->skipped = 0;
  } else {
    m->skipped += 1;
  }
  Complex enhanced[BINS];
  memcpy(enhanced, stage, sizeof(enhanced));
  if (use_filter) {
    Complex coefs[DF][ORDER];
    decode_filter(m, coefs);
    for (int f = 0; f < DF; ++f) {
      float re = 0, im = 0;
      for (int n = 0; n < ORDER; ++n) {
        const Complex s = m->spec_x[n][f], c = coefs[f][n];
        re += s.re * c.re - s.im * c.im;
        im += s.re * c.im + s.im * c.re;
      }
      enhanced[f] = (Complex){re, im};
    }
  }
  if (m->limit >= 0) {
    const Complex *noisy = m->spec_x[X_FRAMES - LOOKAHEAD - 1];
    for (int i = 0; i < BINS; ++i) {
      enhanced[i].re = enhanced[i].re * (1.f - m->limit) + noisy[i].re * m->limit;
      enhanced[i].im = enhanced[i].im * (1.f - m->limit) + noisy[i].im * m->limit;
    }
  }
  synthesise(m, enhanced, output);
  return snr;
}

// ---- surface ----

DfModel *df_open(const uint8_t *enc, size_t enc_len, const uint8_t *erb_dec, size_t erb_dec_len, const uint8_t *df_dec,
                 size_t df_dec_len) {
  const uint8_t *const data[3] = {enc, erb_dec, df_dec};
  const size_t len[3] = {enc_len, erb_dec_len, df_dec_len};
  Weights *weights = load_weights(data, len);
  if (!weights) return NULL;
  DfModel *m = calloc(1, sizeof(DfModel));
  if (!m) {
    release_weights(weights);
    return NULL;
  }
  m->weights = weights;
  m->limit = -1;
  m->min_db = -10, m->max_erb_db = 30, m->max_df_db = 20;
  for (int i = 0; i < ERB; ++i) m->erb_mean[i] = -60.f + (float)i * (-30.f / (ERB - 1));
  for (int i = 0; i < DF; ++i) m->unit_mean[i] = 0.001f + (float)i * ((0.0001f - 0.001f) / (DF - 1));
  return m;
}

DfModel *df_fork(const DfModel *m) {
  DfModel *copy = malloc(sizeof(DfModel));
  if (!copy) return NULL;
  memcpy(copy, m, sizeof(DfModel));
  __atomic_add_fetch(&copy->weights->references, 1, __ATOMIC_RELAXED);
  return copy;
}

void df_close(DfModel *m) {
  if (!m) return;
  release_weights(m->weights);
  free(m);
}

void df_limits(DfModel *m, float attenuation_db, float min_db, float max_erb_db, float max_df_db) {
  const float limit = fabsf(attenuation_db);
  m->limit = limit >= 100 ? -1 : limit < 0.01f ? 1 : powf(10.f, -limit / 20.f);
  m->min_db = min_db;
  m->max_erb_db = max_erb_db;
  m->max_df_db = max_df_db;
}

float df_process(DfModel *m, const float *input, float *output) { return process_frame(m, input, output); }
