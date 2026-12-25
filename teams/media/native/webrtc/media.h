// Types shared by peers.cpp and media.cpp.
#pragma once

#include <atomic>
#include <chrono>
#include <cstring>

#include "api/environment/environment.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "livekit/adm_proxy.h"
#include "rtc_base/thread.h"
#include "shim.h"

namespace rt {

// The three libwebrtc threads. Everything made by a factory keeps them alive.
struct Runtime {
  Runtime();
  ~Runtime();
  std::unique_ptr<webrtc::Thread> network;
  std::unique_ptr<webrtc::Thread> worker;
  std::unique_ptr<webrtc::Thread> signaling;
};

struct Factory final : Object {
  explicit Factory(bool zero_playout_delay);
  ~Factory() override;
  std::shared_ptr<Runtime> runtime;
  webrtc::Environment env;
  webrtc::scoped_refptr<livekit_ffi::AdmProxy> adm;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;
};

struct Track final : Object {
  std::shared_ptr<Runtime> runtime;
  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track;
};

inline uint64_t PutTrack(uint64_t parent, std::shared_ptr<Runtime> runtime,
                         webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> native) {
  const void* key = native.get();
  auto track = std::make_shared<Track>();
  track->runtime = std::move(runtime);
  track->track = std::move(native);
  return Put(std::move(track), parent, key);
}

// Every function of the C table, defined in peers.cpp, media.cpp and camera_tuning.cpp.
#define X(ret, name, params, args) ret name params;
RT_MEDIA_FUNCTIONS(X)
#undef X

}  // namespace rt
