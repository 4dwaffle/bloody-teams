// Shadows `include/livekit/webrtc.h` of LiveKit's webrtc-sys, which pulls in the whole cxx bridge.
// The encoder factory only needs the list of encoder backends from it.
#pragma once

#include "rust/cxx.h"

namespace livekit_ffi {

enum class VideoEncoderBackend : int {
  Auto = 0,
  Software = 1,
  Hardware = 2,
  Nvenc = 3,
  Vaapi = 4,
  VideoToolbox = 5,
  PreEncoded = 6,
};

rust::Vec<VideoEncoderBackend> video_encoder_backend_list();

}  // namespace livekit_ffi
