// The compute shaders of the backgrounds, for Direct3D and Metal. What is written here means the same in both languages;
// each side puts the declarations of the parameters and buffers before it, and an ENTRY.
//
// Planes are 8-bit samples, four to a uint, in rows of `pitch` bytes. The arithmetic follows teams.media.matte and
// teams.media.composite step by step, so that both paths give the same picture.
#pragma once
#include <stdint.h>

#define GPU_GROUP 8
#define SHADER_TEXT(...) #__VA_ARGS__
// `width` to `min_foreground_alpha`, as in Params.
#define GPU_PARAMS_TEXT "uint width; uint height; uint luma_pitch; uint chroma_pitch;" \
  "uint chroma_width; uint chroma_height; uint small_width; uint small_height;" \
  "uint matting; uint cells_width; uint cells_height; uint radius;" \
  "uint has_picture; uint chroma; uint channel; uint unused;" \
  "float edge_low; float edge_high; float sure_person; float sure_background;" \
  "float certainty_ramp; float chroma_weight; float regulariser; float wrap_strength;" \
  "float min_foreground_alpha; float pad1; float pad2; float pad3;"

static const char GPU_SHADERS[] = SHADER_TEXT(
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
ENTRY(make_matte) {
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
ENTRY(make_cells) {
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

ENTRY(weigh) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  float most = 0.0;
  for (uint y = id.y > 0 ? id.y - 1 : 0; y <= min(cells_height - 1, id.y + 1); y++)
    for (uint x = id.x > 0 ? id.x - 1 : 0; x <= min(cells_width - 1, id.x + 1); x++) most = max(most, source[y * cells_width + x].x);
  float background = 1.0 - most / 255.0;
  float weight = background * background;
  uint index = id.y * cells_width + id.x;
  cells[index] = float4(weight, source[index].yzw * weight);
}
ENTRY(blur_across) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  uint low = id.x > radius ? id.x - radius : 0;
  uint high = min(cells_width - 1, id.x + radius);
  float4 sum = 0.0;
  for (uint x = low; x <= high; x++) sum += source[id.y * cells_width + x];
  cells[id.y * cells_width + id.x] = sum / float(high - low + 1);
}
ENTRY(blur_down) {
  if (id.x >= cells_width || id.y >= cells_height) return;
  uint low = id.y > radius ? id.y - radius : 0;
  uint high = min(cells_height - 1, id.y + radius);
  float4 sum = 0.0;
  for (uint y = low; y <= high; y++) sum += source[y * cells_width + id.x];
  cells[id.y * cells_width + id.x] = sum / float(high - low + 1);
}
ENTRY(estimate) {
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
ENTRY(compose) {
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

// The buffers of a frame: what is uploaded, and what the passes write.
enum { LUMA, BLUE, RED, COEFFICIENTS, PRIOR, UPLOADS };
enum { B_MATTE, B_CELLS, B_WEIGHTED_A, B_WEIGHTED_B, B_PLAIN_A, B_PLAIN_B, B_WRAP_A, B_WRAP_B, B_PART, B_ESTIMATES, B_OUT_LUMA, B_OUT_BLUE, B_OUT_RED, RESULTS };
