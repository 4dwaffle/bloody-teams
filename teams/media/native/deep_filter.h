// DeepFilterNet3 on 10 ms frames of 48 kHz mono sound, -1..1.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define DF_FRAME 480

typedef struct DfModel DfModel;

// The three ONNX files of DeepFilterNet3. NULL when a weight is missing or has another size.
DfModel *df_open(const uint8_t *enc, size_t enc_len, const uint8_t *erb_dec, size_t erb_dec_len, const uint8_t *df_dec,
                 size_t df_dec_len);
// A copy with its own state, so another channel goes on from here. The weights are shared.
DfModel *df_fork(const DfModel *model);
void df_close(DfModel *model);
// `attenuation_db` caps what is removed, from 100 on it is not capped. The others are local
// signal-to-noise ratios: below `min_db` only noise, above `max_erb_db` clean speech, above
// `max_df_db` the first stage is enough.
void df_limits(DfModel *model, float attenuation_db, float min_db, float max_erb_db, float max_df_db);
// Returns the local signal-to-noise ratio in dB. The output is three frames behind the input.
float df_process(DfModel *model, const float *input, float *output);
