// The model files, embedded in the program.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const uint8_t kDeepFilter[] = {
#embed "models/deep_filter/DeepFilterNet3_onnx.tar.gz"
};
static const uint8_t kMediaPipe[] = {
#embed "models/selfie_segmentation_landscape.onnx"
};
static const uint8_t kPpHumanSeg[] = {
#embed "models/pp_humansegv2_portrait.onnx"
};

// Copies model `which` when it fits and returns its size.
uint64_t rt_media_model(int32_t which, uint8_t *out, size_t cap) {
  const uint8_t *data = which == 0 ? kDeepFilter : which == 1 ? kMediaPipe : kPpHumanSeg;
  const size_t len = which == 0 ? sizeof(kDeepFilter) : which == 1 ? sizeof(kMediaPipe) : sizeof(kPpHumanSeg);
  if (len <= cap) memcpy(out, data, len);
  return len;
}
