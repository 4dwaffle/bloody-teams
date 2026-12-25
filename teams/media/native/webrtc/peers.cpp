// Factory, peer connections, data channels, transceivers, senders and receivers.
//
// Adapted from peer_connection_factory.cpp, peer_connection.cpp, jsep.cpp, data_channel.cpp,
// rtp_*.cpp and webrtc.cpp in the src folder of LiveKit's webrtc-sys. Their work on libwebrtc is
// unchanged; callbacks became events the caller polls, and the asynchronous SDP calls wait for their result.
#include <algorithm>
#include <csignal>
#include <map>
#include <optional>

#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/data_channel_interface.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/field_trials_view.h"
#include "api/jsep.h"
#include "api/peer_connection_interface.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "api/rtp_transceiver_interface.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtc_stats_report.h"
#include "livekit/video_decoder_factory.h"
#include "livekit/video_encoder_factory.h"
#include "livekit/webrtc.h"
#include "media.h"
#include "modules/audio_processing/audio_buffer.h"
#include "rtc_base/event.h"
#include "rtc_base/logging.h"
#include "rtc_base/ssl_adapter.h"
#ifdef WEBRTC_MAC
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace rt {
namespace {

using webrtc::PeerConnectionInterface;
using webrtc::scoped_refptr;

// Far above any real negotiation. A wedged signaling thread must not
// hold a Blood task that can no longer be cancelled.
constexpr webrtc::TimeDelta kSdpTimeout = webrtc::TimeDelta::Seconds(30);

int32_t Fail(uint64_t* out, const webrtc::RTCError& error) {
  *out = PutBlob(error.message());
  const auto type = static_cast<int32_t>(error.type());
  return type > 0 ? type : static_cast<int32_t>(webrtc::RTCErrorType::INTERNAL_ERROR);
}

int32_t FailText(uint64_t* out, const char* message) {
  *out = PutBlob(message);
  return static_cast<int32_t>(webrtc::RTCErrorType::INTERNAL_ERROR);
}

constexpr char kForcePlayoutDelayValue[] = "min_ms:0,max_ms:0";

class ZeroPlayoutDelayFieldTrials final : public webrtc::FieldTrialsView {
 public:
  std::string Lookup(absl::string_view key) const override {
    return key == "WebRTC-ForcePlayoutDelay" ? kForcePlayoutDelayValue : "";
  }
  std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
    return std::make_unique<ZeroPlayoutDelayFieldTrials>();
  }
};

std::atomic<RtCaptureHook> g_capture_hook{nullptr};

// Gain control and noise suppression on the device track, behind the echo canceller.
class CapturePostProcessor final : public webrtc::CustomProcessing {
 public:
  void Initialize(int, int) override {}
  void Process(webrtc::AudioBuffer* audio) override {
    const RtCaptureHook hook = g_capture_hook.load(std::memory_order_acquire);
    if (!hook) return;
    for (size_t channel = 0; channel < audio->num_channels(); ++channel) {
      hook(static_cast<uint32_t>(channel), audio->channels()[channel], audio->num_frames());
    }
  }
  std::string ToString() const override { return "livekit_capture_post_processor"; }
  void SetRuntimeSetting(webrtc::AudioProcessing::RuntimeSetting) override {}
};

struct Channel final : EventQueue, webrtc::DataChannelObserver {
  Channel(std::shared_ptr<Runtime> rt, scoped_refptr<webrtc::DataChannelInterface> dc)
      : runtime(std::move(rt)), channel(std::move(dc)) {
    channel->RegisterObserver(this);
  }
  ~Channel() override { Detach(); }
  void Closing() override {
    CloseQueue();
    Detach();
  }
  void Detach() {
    if (attached.exchange(false)) channel->UnregisterObserver();
  }
  void OnStateChange() override { Push({RT_CHANNEL_STATE, static_cast<int32_t>(channel->state())}); }
  void OnMessage(const webrtc::DataBuffer& buffer) override {
    Push({RT_CHANNEL_MESSAGE, buffer.binary ? 1 : 0, 0, true,
          std::string(buffer.data.cdata<char>(), buffer.data.size())});
  }
  void OnBufferedAmountChange(uint64_t sent) override {
    Push({RT_CHANNEL_BUFFERED, static_cast<int32_t>(std::min<uint64_t>(sent, INT32_MAX))});
  }

  std::atomic<bool> attached{true};
  std::shared_ptr<Runtime> runtime;
  scoped_refptr<webrtc::DataChannelInterface> channel;
};

struct Peer final : EventQueue, webrtc::PeerConnectionObserver {
  explicit Peer(std::shared_ptr<Runtime> rt) : runtime(std::move(rt)) {}
  ~Peer() override {
    if (pc) pc->Close();
    pc = nullptr;
  }
  void Closing() override {
    CloseQueue();
    if (pc) pc->Close();
  }

  void OnSignalingChange(PeerConnectionInterface::SignalingState state) override {
    Push({RT_PEER_SIGNALING, static_cast<int32_t>(state)});
  }
  void OnDataChannel(scoped_refptr<webrtc::DataChannelInterface> dc) override {
    // Registered here, on the signaling thread, so no message can come before the observer.
    const void* key = dc.get();
    const uint64_t handle = Put(std::make_shared<Channel>(runtime, std::move(dc)), id, key);
    if (handle) Push({RT_PEER_DATA_CHANNEL, 0, handle});
  }
  void OnNegotiationNeededEvent(uint32_t) override { Push({RT_PEER_NEGOTIATION_NEEDED}); }
  void OnIceConnectionChange(PeerConnectionInterface::IceConnectionState state) override {
    Push({RT_PEER_ICE_CONNECTION, static_cast<int32_t>(state)});
  }
  void OnConnectionChange(PeerConnectionInterface::PeerConnectionState state) override {
    Push({RT_PEER_CONNECTION, static_cast<int32_t>(state)});
  }
  void OnIceGatheringChange(PeerConnectionInterface::IceGatheringState state) override {
    Push({RT_PEER_ICE_GATHERING, static_cast<int32_t>(state)});
  }
  void OnIceCandidate(const webrtc::IceCandidate* candidate) override {
    std::string text;
    candidate->ToString(&text);
    // The mid, then the candidate line: neither holds a line feed.
    Push({RT_PEER_ICE_CANDIDATE, candidate->sdp_mline_index(), 0, true, candidate->sdp_mid() + "\n" + text});
  }
  void OnIceCandidateError(const std::string& address, int port, const std::string& url, int code,
                           const std::string& text) override {
    Push({RT_PEER_ICE_CANDIDATE_ERROR, code, 0, true,
          address + "\n" + std::to_string(port) + "\n" + url + "\n" + text});
  }
  void OnTrack(scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) override;
  void OnRemoveTrack(scoped_refptr<webrtc::RtpReceiverInterface> receiver) override;

  uint64_t id = 0;
  std::shared_ptr<Runtime> runtime;
  scoped_refptr<PeerConnectionInterface> pc;
};

struct PeerPart : Object {
  uint64_t peer = 0;
  std::shared_ptr<Runtime> runtime;
};
struct Sender final : PeerPart {
  scoped_refptr<webrtc::RtpSenderInterface> native;
};
struct Receiver final : PeerPart {
  scoped_refptr<webrtc::RtpReceiverInterface> native;
};
struct Transceiver final : PeerPart {
  scoped_refptr<webrtc::RtpTransceiverInterface> native;
};

template <typename Part, typename Native>
uint64_t PutPart(uint64_t peer, const std::shared_ptr<Runtime>& runtime, scoped_refptr<Native> native) {
  if (!native) return 0;
  const void* key = native.get();
  auto part = std::make_shared<Part>();
  part->peer = peer;
  part->runtime = runtime;
  part->native = std::move(native);
  return Put(std::move(part), peer, key);
}

void Peer::OnTrack(scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
  const uint64_t handle = PutPart<Transceiver>(id, runtime, std::move(transceiver));
  if (handle) Push({RT_PEER_TRACK, 0, handle});
}
void Peer::OnRemoveTrack(scoped_refptr<webrtc::RtpReceiverInterface> receiver) {
  const uint64_t handle = PutPart<Receiver>(id, runtime, std::move(receiver));
  if (handle) Push({RT_PEER_REMOVE_TRACK, 0, handle});
}

class CreateSdp : public webrtc::CreateSessionDescriptionObserver {
 public:
  void OnSuccess(webrtc::SessionDescriptionInterface* desc) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> owned(desc);
    owned->ToString(&sdp);
    done.Set();
  }
  void OnFailure(webrtc::RTCError failure) override {
    error = std::move(failure);
    done.Set();
  }
  webrtc::Event done;
  webrtc::RTCError error = webrtc::RTCError::OK();
  std::string sdp;
};

// The outcome of an asynchronous call. Shared, so a late result after a timeout stays harmless.
struct Outcome {
  webrtc::Event done;
  webrtc::RTCError error = webrtc::RTCError::OK();
  void Finish(webrtc::RTCError result) {
    error = std::move(result);
    done.Set();
  }
  int32_t Await(uint64_t* out) {
    if (!done.Wait(kSdpTimeout)) return FailText(out, "no answer from the signaling thread");
    return error.ok() ? RT_OK : Fail(out, error);
  }
};
class SetLocal : public webrtc::SetLocalDescriptionObserverInterface {
 public:
  explicit SetLocal(std::shared_ptr<Outcome> o) : outcome(std::move(o)) {}
  void OnSetLocalDescriptionComplete(webrtc::RTCError error) override { outcome->Finish(std::move(error)); }
  std::shared_ptr<Outcome> outcome;
};
class SetRemote : public webrtc::SetRemoteDescriptionObserverInterface {
 public:
  explicit SetRemote(std::shared_ptr<Outcome> o) : outcome(std::move(o)) {}
  void OnSetRemoteDescriptionComplete(webrtc::RTCError error) override { outcome->Finish(std::move(error)); }
  std::shared_ptr<Outcome> outcome;
};

class Stats : public webrtc::RTCStatsCollectorCallback {
 public:
  void OnStatsDelivered(const scoped_refptr<const webrtc::RTCStatsReport>& report) override {
    json = report->ToJson();
    done.Set();
  }
  webrtc::Event done;
  std::string json;
};

// One server per line: user name, credential, then its URLs, separated by tabs.
std::vector<PeerConnectionInterface::IceServer> Servers(const uint8_t* data, size_t len) {
  std::vector<PeerConnectionInterface::IceServer> servers;
  for (const std::string& line : Lines(data, len)) {
    std::vector<std::string> cells;
    for (size_t at = 0;;) {
      const size_t end = line.find('\t', at);
      cells.push_back(line.substr(at, end == std::string::npos ? end : end - at));
      if (end == std::string::npos) break;
      at = end + 1;
    }
    if (cells.size() < 3) continue;
    PeerConnectionInterface::IceServer server;
    server.username = cells[0];
    server.password = cells[1];
    server.urls.assign(cells.begin() + 2, cells.end());
    servers.push_back(std::move(server));
  }
  return servers;
}

template <size_t N>
void CopyText(char (&to)[N], const std::string& from) {
  std::memset(to, 0, N);
  std::memcpy(to, from.data(), std::min(from.size(), N - 1));
}
template <size_t N>
std::string ReadText(const char (&from)[N]) {
  return std::string(from, strnlen(from, N));
}

webrtc::RtpEncodingParameters ToNative(const RtEncoding& from) {
  webrtc::RtpEncodingParameters to;
  to.rid = ReadText(from.rid);
  if (from.has_ssrc) to.ssrc = from.ssrc;
  to.active = from.active != 0;
  if (from.max_framerate >= 0) to.max_framerate = from.max_framerate;
  if (from.max_bitrate_bps >= 0)
    to.max_bitrate_bps = static_cast<int>(std::min<int64_t>(from.max_bitrate_bps, INT32_MAX));
  if (from.scale_resolution_down_by >= 0) to.scale_resolution_down_by = from.scale_resolution_down_by;
  if (from.scalability_mode[0]) to.scalability_mode = ReadText(from.scalability_mode);
  to.network_priority = static_cast<webrtc::Priority>(from.network_priority);
  return to;
}

RtEncoding FromNative(const webrtc::RtpEncodingParameters& from) {
  RtEncoding to{};
  CopyText(to.rid, from.rid);
  CopyText(to.scalability_mode, from.scalability_mode.value_or(""));
  to.max_framerate = from.max_framerate.value_or(-1);
  to.scale_resolution_down_by = from.scale_resolution_down_by.value_or(-1);
  to.max_bitrate_bps = from.max_bitrate_bps.value_or(-1);
  to.active = from.active;
  to.network_priority = static_cast<int32_t>(from.network_priority);
  to.has_ssrc = from.ssrc.has_value();
  to.ssrc = from.ssrc.value_or(0);
  return to;
}

std::string CapabilitiesJson(const webrtc::RtpCapabilities& caps) {
  std::string out = "{\"codecs\":[";
  for (size_t i = 0; i < caps.codecs.size(); ++i) {
    const auto& codec = caps.codecs[i];
    if (i) out += ',';
    out += "{\"index\":" + std::to_string(i) + ",\"mime_type\":" + Quoted(codec.mime_type());
    if (codec.clock_rate) out += ",\"clock_rate\":" + std::to_string(*codec.clock_rate);
    if (codec.num_channels) out += ",\"channels\":" + std::to_string(*codec.num_channels);
    if (!codec.parameters.empty()) {
      std::string fmtp;
      for (const auto& [key, value] : codec.parameters) {
        if (!fmtp.empty()) fmtp += ';';
        fmtp += key + "=" + value;
      }
      out += ",\"sdp_fmtp_line\":" + Quoted(fmtp);
    }
    out += '}';
  }
  out += "],\"header_extensions\":[";
  for (size_t i = 0; i < caps.header_extensions.size(); ++i) {
    const auto& ext = caps.header_extensions[i];
    if (i) out += ',';
    out += "{\"uri\":" + Quoted(ext.uri) + ",\"direction\":" + std::to_string(static_cast<int>(ext.direction)) + "}";
  }
  return out + "]}";
}

constexpr char kBackendParameter[] = "x-livekit-video-encoder-backend";
constexpr const char* kBackendNames[] = {"auto",         "software",  "hardware", "nvenc", "vaapi",
                                         "videotoolbox", "preencoded"};

// rtp_sender.cpp: the preferred backend is a hard requirement for this sender, so a broken or
// not creatable encoder asks for the preferred one instead of giving up.
class FixedVideoEncoderSelector final : public webrtc::VideoEncoderFactory::EncoderSelectorInterface {
 public:
  explicit FixedVideoEncoderSelector(std::string backend) : backend_(std::move(backend)) {}
  void OnCurrentEncoder(const webrtc::SdpVideoFormat& format) override {
    current_ = format;
    auto it = format.parameters.find(kBackendParameter);
    requested_ = it != format.parameters.end() && it->second == backend_;
  }
  std::optional<webrtc::SdpVideoFormat> OnAvailableBitrate(const webrtc::DataRate&) override { return Select(); }
  std::optional<webrtc::SdpVideoFormat> OnResolutionChange(const webrtc::RenderResolution&) override {
    return Select();
  }
  std::optional<webrtc::SdpVideoFormat> OnEncoderBroken() override {
    if (!current_) return std::nullopt;
    requested_ = true;
    return Tagged();
  }

 private:
  std::optional<webrtc::SdpVideoFormat> Select() {
    if (requested_ || !current_) return std::nullopt;
    requested_ = true;
    return Tagged();
  }
  webrtc::SdpVideoFormat Tagged() const {
    webrtc::SdpVideoFormat tagged = *current_;
    tagged.parameters[kBackendParameter] = backend_;
    return tagged;
  }
  const std::string backend_;
  bool requested_ = false;
  std::optional<webrtc::SdpVideoFormat> current_;
};

std::mutex g_ssl_mutex;
uint32_t g_ssl_users = 0;

struct Log final : EventQueue, webrtc::LogSink {
  Log() : EventQueue(2000) { webrtc::LogMessage::AddLogToStream(this, webrtc::LS_INFO); }
  ~Log() override { Detach(); }
  void Closing() override {
    CloseQueue();
    Detach();
  }
  void Detach() {
    if (attached.exchange(false)) webrtc::LogMessage::RemoveLogToStream(this);
  }
  void OnLogMessage(const std::string& message, webrtc::LoggingSeverity severity) override {
    std::string line = message;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    Push({RT_LOG_LINE, static_cast<int32_t>(severity), 0, true, std::move(line)});
  }
  void OnLogMessage(const std::string&) override {}
  std::atomic<bool> attached{true};
};

#ifdef WEBRTC_MAC
std::string DeviceUid(AudioObjectID device) {
  const AudioObjectPropertyAddress address = {kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain};
  CFStringRef uid = nullptr;
  UInt32 size = sizeof(uid);
  char text[512] = {0};
  if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &uid) != noErr || !uid) return text;
  if (!CFStringGetCString(uid, text, sizeof(text), kCFStringEncodingUTF8)) text[0] = 0;
  CFRelease(uid);
  return text;
}
#endif

bool DeviceName(livekit_ffi::AdmProxy& adm, bool recording, uint16_t index, std::string* name, std::string* guid) {
  char n[webrtc::kAdmMaxDeviceNameSize] = {0};
  char g[webrtc::kAdmMaxGuidSize] = {0};
  const int32_t result = recording ? adm.RecordingDeviceName(index, n, g) : adm.PlayoutDeviceName(index, n, g);
  *name = n;
  *guid = g;
#ifdef WEBRTC_MAC
  // The guid here is the number of the device, which another one can have after a restart.
  if (const AudioObjectID device = static_cast<AudioObjectID>(std::strtoul(g, nullptr, 10))) *guid = DeviceUid(device);
#endif
  return result == 0;
}

}  // namespace

Runtime::Runtime() {
  {
    std::lock_guard lock(g_ssl_mutex);
    if (g_ssl_users++ == 0) {
      // Without this libwebrtc writes its log straight to stderr.
      webrtc::LogMessage::SetLogToStderr(false);
      webrtc::LogMessage::LogToDebug(webrtc::LS_NONE);
      RTC_CHECK(webrtc::InitializeSSL()) << "Failed to InitializeSSL()";
#ifdef _WIN32
      WSADATA data;
      WSAStartup(MAKEWORD(1, 0), &data);
#else
      // A peer that closes its socket must not end the program.
      struct sigaction pipe;
      if (sigaction(SIGPIPE, nullptr, &pipe) == 0 && pipe.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
#endif
    }
  }
  network = webrtc::Thread::CreateWithSocketServer();
  network->SetName("network_thread", &network);
  network->Start();
  worker = webrtc::Thread::Create();
  worker->SetName("worker_thread", &worker);
  worker->Start();
  signaling = webrtc::Thread::Create();
  signaling->SetName("signaling_thread", &signaling);
  signaling->Start();
}

Runtime::~Runtime() {
  worker->Stop();
  signaling->Stop();
  network->Stop();
  std::lock_guard lock(g_ssl_mutex);
  if (--g_ssl_users == 0) {
    RTC_CHECK(webrtc::CleanupSSL()) << "Failed to CleanupSSL()";
#ifdef _WIN32
    WSACleanup();
#endif
  }
}

Factory::Factory(bool zero_playout_delay)
    : runtime(std::make_shared<Runtime>()),
      env(zero_playout_delay ? webrtc::CreateEnvironment(std::make_unique<ZeroPlayoutDelayFieldTrials>())
                             : webrtc::CreateEnvironment()) {
  webrtc::PeerConnectionFactoryDependencies deps;
  deps.network_thread = runtime->network.get();
  deps.worker_thread = runtime->worker.get();
  deps.signaling_thread = runtime->signaling.get();
  deps.socket_factory = runtime->network->socketserver();
  deps.event_log_factory = std::make_unique<webrtc::RtcEventLogFactory>();
  deps.env = env;
  adm = runtime->worker->BlockingCall(
      [&] { return webrtc::make_ref_counted<livekit_ffi::AdmProxy>(env, runtime->worker.get()); });
  deps.adm = adm;
  deps.video_encoder_factory = std::make_unique<livekit_ffi::VideoEncoderFactory>();
  deps.video_decoder_factory = std::make_unique<livekit_ffi::VideoDecoderFactory>();
  deps.audio_encoder_factory = webrtc::CreateBuiltinAudioEncoderFactory();
  deps.audio_decoder_factory = webrtc::CreateBuiltinAudioDecoderFactory();
  auto processing = std::make_unique<webrtc::BuiltinAudioProcessingBuilder>();
  processing->SetCapturePostProcessing(std::make_unique<CapturePostProcessor>());
  deps.audio_processing_builder = std::move(processing);
  webrtc::EnableMedia(deps);
  factory = webrtc::CreateModularPeerConnectionFactory(std::move(deps));
}

Factory::~Factory() {
  factory = nullptr;
  runtime->worker->BlockingCall([this] { adm = nullptr; });
}

uint64_t log_open(void) { return Put(std::make_shared<Log>()); }

int32_t next_event(uint64_t h, int32_t timeout_ms, RtEvent* event) {
  auto queue = Get<EventQueue>(h);
  return queue ? queue->Next(timeout_ms, event) : RT_BAD_HANDLE;
}

uint64_t factory_new(int32_t zero_playout_delay) {
  auto made = std::make_shared<Factory>(zero_playout_delay != 0);
  return made->factory ? Put(std::move(made)) : 0;
}

int32_t factory_capabilities(uint64_t f, int32_t media, int32_t sender, uint64_t* out) {
  auto factory = Get<Factory>(f);
  if (!factory) return RT_BAD_HANDLE;
  const auto kind = static_cast<webrtc::MediaType>(media);
  *out = PutBlob(CapabilitiesJson(sender ? factory->factory->GetRtpSenderCapabilities(kind)
                                         : factory->factory->GetRtpReceiverCapabilities(kind)));
  return RT_OK;
}

int32_t adm(uint64_t f, int32_t op, int32_t arg) {
  auto factory = Get<Factory>(f);
  if (!factory) return RT_BAD_HANDLE;
  livekit_ffi::AdmProxy& adm = *factory->adm;
  switch (op) {
    case RT_ADM_ACQUIRE: return adm.AcquirePlatformAdm();
    case RT_ADM_RELEASE: adm.ReleasePlatformAdm(); return 0;
    case RT_ADM_REF_COUNT: return adm.platform_adm_ref_count();
    case RT_ADM_DEVICES: return arg ? adm.RecordingDevices() : adm.PlayoutDevices();
    case RT_ADM_SET_PLAYOUT: return adm.SetPlayoutDevice(static_cast<uint16_t>(arg)) == 0;
    case RT_ADM_SET_RECORDING: return adm.SetRecordingDevice(static_cast<uint16_t>(arg)) == 0;
    case RT_ADM_STOP: return (arg ? adm.StopRecording() : adm.StopPlayout()) == 0;
    case RT_ADM_INIT: return (arg ? adm.InitRecording() : adm.InitPlayout()) == 0;
    case RT_ADM_START: return (arg ? adm.StartRecording() : adm.StartPlayout()) == 0;
    case RT_ADM_INITIALIZED: return arg ? adm.RecordingIsInitialized() : adm.PlayoutIsInitialized();
    case RT_ADM_RUNNING: return arg ? adm.Recording() : adm.Playing();
    case RT_ADM_RECORDING_ENABLED: return adm.recording_enabled();
    case RT_ADM_ENABLE_RECORDING: adm.set_recording_enabled(arg != 0); return 0;
    case RT_ADM_PLAYOUT_ENABLED: return adm.playout_enabled();
    case RT_ADM_ENABLE_PLAYOUT: adm.set_playout_enabled(arg != 0); return 0;
    default: return RT_REFUSED;
  }
}

int32_t adm_device(uint64_t f, int32_t recording, int32_t index, int32_t guid, uint64_t* out) {
  auto factory = Get<Factory>(f);
  if (!factory) return RT_BAD_HANDLE;
  std::string name, id;
  DeviceName(*factory->adm, recording != 0, static_cast<uint16_t>(index), &name, &id);
  *out = PutBlob(guid ? id : name);
  return RT_OK;
}

int32_t adm_set_device_by_guid(uint64_t f, int32_t recording, RT_STR(guid)) {
  auto factory = Get<Factory>(f);
  if (!factory) return RT_BAD_HANDLE;
  livekit_ffi::AdmProxy& adm = *factory->adm;
  const std::string wanted = Text(guid, guid_len);
  const int16_t count = recording ? adm.RecordingDevices() : adm.PlayoutDevices();
  if (count <= 0) return 0;
  // No match: the default device, index 0, as audio_device_controller.cpp does.
  uint16_t pick = 0;
  for (int16_t i = 0; i < count; ++i) {
    std::string name, id;
    if (DeviceName(adm, recording != 0, i, &name, &id) && id == wanted) {
      pick = i;
      break;
    }
  }
  return (recording ? adm.SetRecordingDevice(pick) : adm.SetPlayoutDevice(pick)) == 0;
}

int32_t peer_new(uint64_t f, int32_t gather_continually, int32_t relay_only, RT_STR(servers), uint64_t* out) {
  auto factory = Get<Factory>(f);
  if (!factory) return RT_BAD_HANDLE;
  PeerConnectionInterface::RTCConfiguration config;
  config.servers = Servers(servers, servers_len);
  config.continual_gathering_policy =
      gather_continually ? PeerConnectionInterface::GATHER_CONTINUALLY : PeerConnectionInterface::GATHER_ONCE;
  config.type = relay_only ? PeerConnectionInterface::kRelay : PeerConnectionInterface::kAll;
  auto peer = std::make_shared<Peer>(factory->runtime);
  // The handle exists before the connection: its first events already need it as a parent.
  peer->id = Put(peer, f);
  if (!peer->id) return RT_CLOSED;
  auto made = factory->factory->CreatePeerConnectionOrError(config, webrtc::PeerConnectionDependencies(peer.get()));
  if (!made.ok()) {
    Release(peer->id);
    return Fail(out, made.error());
  }
  peer->pc = made.MoveValue();
  *out = peer->id;
  return RT_OK;
}

#define PEER(p)             \
  auto peer = Get<Peer>(p); \
  if (!peer || !peer->pc) return RT_BAD_HANDLE

int32_t peer_set_servers(uint64_t p, RT_STR(servers), uint64_t* out) {
  PEER(p);
  auto config = peer->pc->GetConfiguration();
  config.servers = Servers(servers, servers_len);
  auto error = peer->pc->SetConfiguration(config);
  return error.ok() ? RT_OK : Fail(out, error);
}

int32_t peer_create_sdp(uint64_t p, int32_t answer, int32_t ice_restart, int32_t receive_audio,
                        int32_t receive_video, uint64_t* out) {
  PEER(p);
  PeerConnectionInterface::RTCOfferAnswerOptions options;
  options.ice_restart = ice_restart != 0;
  options.offer_to_receive_audio = receive_audio;
  options.offer_to_receive_video = receive_video;
  auto observer = webrtc::make_ref_counted<CreateSdp>();
  if (answer) {
    peer->pc->CreateAnswer(observer.get(), options);
  } else {
    peer->pc->CreateOffer(observer.get(), options);
  }
  if (!observer->done.Wait(kSdpTimeout)) return FailText(out, "no answer from the signaling thread");
  if (!observer->error.ok()) return Fail(out, observer->error);
  *out = PutBlob(observer->sdp);
  return RT_OK;
}

int32_t peer_set_description(uint64_t p, int32_t remote, int32_t type, RT_STR(sdp), uint64_t* out) {
  PEER(p);
  if (type < 0 || type > static_cast<int32_t>(webrtc::SdpType::kRollback)) return RT_REFUSED;
  webrtc::SdpParseError parse;
  auto desc = webrtc::CreateSessionDescription(static_cast<webrtc::SdpType>(type), Text(sdp, sdp_len), &parse);
  if (!desc) {
    *out = PutBlob(parse.line + ": " + parse.description);
    return static_cast<int32_t>(webrtc::RTCErrorType::SYNTAX_ERROR);
  }
  auto outcome = std::make_shared<Outcome>();
  if (remote) {
    peer->pc->SetRemoteDescription(std::move(desc), webrtc::make_ref_counted<SetRemote>(outcome));
  } else {
    peer->pc->SetLocalDescription(std::move(desc), webrtc::make_ref_counted<SetLocal>(outcome));
  }
  return outcome->Await(out);
}

int32_t peer_description(uint64_t p, int32_t which, int32_t* type, uint64_t* out) {
  PEER(p);
  // The description objects belong to the signaling thread; read them there.
  bool found = false;
  std::string text;
  peer->runtime->signaling->BlockingCall([&] {
    const webrtc::SessionDescriptionInterface* desc = nullptr;
    switch (which) {
      case RT_SDP_LOCAL: desc = peer->pc->local_description(); break;
      case RT_SDP_REMOTE: desc = peer->pc->remote_description(); break;
      case RT_SDP_CURRENT_LOCAL: desc = peer->pc->current_local_description(); break;
      case RT_SDP_CURRENT_REMOTE: desc = peer->pc->current_remote_description(); break;
      case RT_SDP_PENDING_LOCAL: desc = peer->pc->pending_local_description(); break;
      case RT_SDP_PENDING_REMOTE: desc = peer->pc->pending_remote_description(); break;
    }
    if (!desc) return;
    found = true;
    *type = static_cast<int32_t>(desc->GetType());
    desc->ToString(&text);
  });
  if (!found) return RT_REFUSED;
  *out = PutBlob(std::move(text));
  return RT_OK;
}

int32_t peer_add_ice_candidate(uint64_t p, RT_STR(mid), int32_t line, RT_STR(candidate), uint64_t* out) {
  PEER(p);
  webrtc::SdpParseError parse;
  std::unique_ptr<webrtc::IceCandidate> parsed(
      webrtc::CreateIceCandidate(Text(mid, mid_len), line, Text(candidate, candidate_len), &parse));
  if (!parsed) {
    *out = PutBlob(parse.line + ": " + parse.description);
    return static_cast<int32_t>(webrtc::RTCErrorType::SYNTAX_ERROR);
  }
  auto outcome = std::make_shared<Outcome>();
  peer->pc->AddIceCandidate(std::move(parsed),
                            [outcome](webrtc::RTCError error) { outcome->Finish(std::move(error)); });
  return outcome->Await(out);
}

int32_t peer_state(uint64_t p, int32_t which) {
  PEER(p);
  switch (which) {
    case RT_PEER_SIGNALING: return static_cast<int32_t>(peer->pc->signaling_state());
    case RT_PEER_CONNECTION: return static_cast<int32_t>(peer->pc->peer_connection_state());
    case RT_PEER_ICE_CONNECTION: return static_cast<int32_t>(peer->pc->ice_connection_state());
    case RT_PEER_ICE_GATHERING: return static_cast<int32_t>(peer->pc->ice_gathering_state());
    default: return RT_REFUSED;
  }
}

int32_t peer_restart_ice(uint64_t p) {
  PEER(p);
  peer->pc->RestartIce();
  return RT_OK;
}

int32_t peer_close(uint64_t p) {
  PEER(p);
  peer->pc->Close();
  return RT_OK;
}

int32_t peer_stats(uint64_t p, uint64_t* out) {
  PEER(p);
  auto collector = webrtc::make_ref_counted<Stats>();
  peer->pc->GetStats(collector.get());
  if (!collector->done.Wait(kSdpTimeout)) return RT_TIMEOUT;
  *out = PutBlob(std::move(collector->json));
  return RT_OK;
}

int32_t peer_create_data_channel(uint64_t p, RT_STR(label), RT_STR(protocol), int32_t ordered, int32_t negotiated,
                                 int32_t id, int32_t max_retransmits, int32_t max_retransmit_time, uint64_t* out) {
  PEER(p);
  webrtc::DataChannelInit init;
  init.ordered = ordered != 0;
  init.negotiated = negotiated != 0;
  init.id = id;
  init.protocol = Text(protocol, protocol_len);
  if (max_retransmits >= 0) init.maxRetransmits = max_retransmits;
  if (max_retransmit_time >= 0) init.maxRetransmitTime = max_retransmit_time;
  auto made = peer->pc->CreateDataChannelOrError(Text(label, label_len), &init);
  if (!made.ok()) return Fail(out, made.error());
  auto channel = made.MoveValue();
  const void* key = channel.get();
  *out = Put(std::make_shared<Channel>(peer->runtime, std::move(channel)), p, key);
  return *out ? RT_OK : RT_CLOSED;
}

int32_t peer_add_track(uint64_t p, uint64_t track, RT_STR(stream_ids), uint64_t* out) {
  PEER(p);
  auto media = Get<Track>(track);
  if (!media) return RT_BAD_HANDLE;
  auto made = peer->pc->AddTrack(media->track, Lines(stream_ids, stream_ids_len));
  if (!made.ok()) return Fail(out, made.error());
  *out = PutPart<Sender>(p, peer->runtime, made.MoveValue());
  return *out ? RT_OK : RT_CLOSED;
}

int32_t peer_remove_track(uint64_t p, uint64_t sender, uint64_t* out) {
  PEER(p);
  auto part = Get<Sender>(sender);
  if (!part) return RT_BAD_HANDLE;
  auto error = peer->pc->RemoveTrackOrError(part->native);
  return error.ok() ? RT_OK : Fail(out, error);
}

int32_t peer_add_transceiver(uint64_t p, uint64_t track, int32_t media, int32_t direction, RT_STR(stream_ids),
                             const RtEncoding* encodings, size_t encodings_len, uint64_t* out) {
  PEER(p);
  webrtc::RtpTransceiverInit init;
  init.direction = static_cast<webrtc::RtpTransceiverDirection>(direction);
  init.stream_ids = Lines(stream_ids, stream_ids_len);
  for (size_t i = 0; i < encodings_len; ++i) init.send_encodings.push_back(ToNative(encodings[i]));
  std::shared_ptr<Track> with;
  if (track && !(with = Get<Track>(track))) return RT_BAD_HANDLE;
  auto made = with ? peer->pc->AddTransceiver(with->track, init)
                   : peer->pc->AddTransceiver(static_cast<webrtc::MediaType>(media), init);
  if (!made.ok()) return Fail(out, made.error());
  *out = PutPart<Transceiver>(p, peer->runtime, made.MoveValue());
  return *out ? RT_OK : RT_CLOSED;
}

int32_t peer_list(uint64_t p, int32_t what, uint64_t* out, size_t cap) {
  PEER(p);
  std::vector<uint64_t> handles;
  switch (what) {
    case RT_LIST_TRANSCEIVERS:
      for (auto& t : peer->pc->GetTransceivers()) handles.push_back(PutPart<Transceiver>(p, peer->runtime, t));
      break;
    case RT_LIST_SENDERS:
      for (auto& s : peer->pc->GetSenders()) handles.push_back(PutPart<Sender>(p, peer->runtime, s));
      break;
    case RT_LIST_RECEIVERS:
      for (auto& r : peer->pc->GetReceivers()) handles.push_back(PutPart<Receiver>(p, peer->runtime, r));
      break;
    default: return RT_REFUSED;
  }
  for (size_t i = 0; i < handles.size() && i < cap; ++i) out[i] = handles[i];
  return static_cast<int32_t>(handles.size());
}

int32_t channel_info(uint64_t c, int32_t what, uint64_t* out) {
  auto channel = Get<Channel>(c);
  if (!channel) return RT_BAD_HANDLE;
  switch (what) {
    case RT_CHANNEL_GET_STATE: return static_cast<int32_t>(channel->channel->state());
    // -1 until the channel has its number, so it goes through `out`.
    case RT_CHANNEL_GET_ID: *out = static_cast<uint64_t>(static_cast<int64_t>(channel->channel->id())); return RT_OK;
    case RT_CHANNEL_GET_LABEL: *out = PutBlob(channel->channel->label()); return RT_OK;
    case RT_CHANNEL_GET_PROTOCOL: *out = PutBlob(channel->channel->protocol()); return RT_OK;
    default: return RT_REFUSED;
  }
}

uint64_t channel_buffered(uint64_t c) {
  auto channel = Get<Channel>(c);
  return channel ? channel->channel->buffered_amount() : 0;
}

int32_t channel_send(uint64_t c, RT_STR(data), int32_t binary) {
  auto channel = Get<Channel>(c);
  if (!channel) return RT_BAD_HANDLE;
  const webrtc::DataBuffer buffer(webrtc::CopyOnWriteBuffer(data, data_len), binary != 0);
  return channel->channel->Send(buffer) ? RT_OK : RT_REFUSED;
}

int32_t channel_close(uint64_t c) {
  auto channel = Get<Channel>(c);
  if (!channel) return RT_BAD_HANDLE;
  channel->channel->Close();
  return RT_OK;
}

int32_t transceiver_get(uint64_t t, int32_t what) {
  auto part = Get<Transceiver>(t);
  if (!part) return RT_BAD_HANDLE;
  switch (what) {
    case RT_TRANSCEIVER_MEDIA: return static_cast<int32_t>(part->native->media_type());
    case RT_TRANSCEIVER_DIRECTION: return static_cast<int32_t>(part->native->direction());
    case RT_TRANSCEIVER_CURRENT_DIRECTION: {
      auto direction = part->native->current_direction();
      return direction ? static_cast<int32_t>(*direction) : RT_REFUSED;
    }
    case RT_TRANSCEIVER_STOPPED: return part->native->stopped();
    default: return RT_REFUSED;
  }
}

int32_t transceiver_mid(uint64_t t, uint64_t* out) {
  auto part = Get<Transceiver>(t);
  if (!part) return RT_BAD_HANDLE;
  auto mid = part->native->mid();
  if (!mid) return RT_REFUSED;
  *out = PutBlob(*mid);
  return RT_OK;
}

uint64_t transceiver_part(uint64_t t, int32_t receiver) {
  auto part = Get<Transceiver>(t);
  if (!part) return 0;
  return receiver ? PutPart<Receiver>(part->peer, part->runtime, part->native->receiver())
                  : PutPart<Sender>(part->peer, part->runtime, part->native->sender());
}

int32_t transceiver_set_direction(uint64_t t, int32_t direction, uint64_t* out) {
  auto part = Get<Transceiver>(t);
  if (!part) return RT_BAD_HANDLE;
  auto error = part->native->SetDirectionWithError(static_cast<webrtc::RtpTransceiverDirection>(direction));
  return error.ok() ? RT_OK : Fail(out, error);
}

int32_t transceiver_stop(uint64_t t, uint64_t* out) {
  auto part = Get<Transceiver>(t);
  if (!part) return RT_BAD_HANDLE;
  auto error = part->native->StopStandard();
  return error.ok() ? RT_OK : Fail(out, error);
}

int32_t transceiver_set_codecs(uint64_t t, uint64_t f, const uint32_t* picks, size_t picks_len, uint64_t* out) {
  auto part = Get<Transceiver>(t);
  auto factory = Get<Factory>(f);
  if (!part || !factory) return RT_BAD_HANDLE;
  // A pick is an index into the capabilities of this media type; the top bit means the receiving
  // ones. libwebrtc accepts only codecs it offers itself, so nothing is lost by not sending text.
  const auto media = part->native->media_type();
  const auto sending = factory->factory->GetRtpSenderCapabilities(media).codecs;
  const auto receiving = factory->factory->GetRtpReceiverCapabilities(media).codecs;
  std::vector<webrtc::RtpCodecCapability> codecs;
  for (size_t i = 0; i < picks_len; ++i) {
    const auto& from = picks[i] & 0x80000000u ? receiving : sending;
    const uint32_t index = picks[i] & 0x7fffffffu;
    if (index >= from.size()) return FailText(out, "codec index out of range");
    codecs.push_back(from[index]);
  }
  auto error = part->native->SetCodecPreferences(codecs);
  return error.ok() ? RT_OK : Fail(out, error);
}

uint64_t endpoint_track(uint64_t h) {
  auto of = Find(h);
  if (auto sender = std::dynamic_pointer_cast<Sender>(of)) {
    auto track = sender->native->track();
    return track ? PutTrack(sender->peer, sender->runtime, std::move(track)) : 0;
  }
  if (auto receiver = std::dynamic_pointer_cast<Receiver>(of)) {
    auto track = receiver->native->track();
    return track ? PutTrack(receiver->peer, receiver->runtime, std::move(track)) : 0;
  }
  return 0;
}

int32_t endpoint_id(uint64_t h, int32_t what, uint64_t* out) {
  auto of = Find(h);
  std::string id;
  std::vector<std::string> streams;
  if (auto sender = std::dynamic_pointer_cast<Sender>(of)) {
    id = sender->native->id();
    streams = sender->native->stream_ids();
  } else if (auto receiver = std::dynamic_pointer_cast<Receiver>(of)) {
    id = receiver->native->id();
    streams = receiver->native->stream_ids();
  } else if (auto track = std::dynamic_pointer_cast<Track>(of)) {
    id = track->track->id();
  } else {
    return RT_BAD_HANDLE;
  }
  if (what == RT_ID_STREAMS) {
    id.clear();
    for (const auto& stream : streams) id += (id.empty() ? "" : "\n") + stream;
  }
  *out = PutBlob(std::move(id));
  return RT_OK;
}

int32_t sender_set_track(uint64_t s, uint64_t track) {
  auto part = Get<Sender>(s);
  if (!part) return RT_BAD_HANDLE;
  std::shared_ptr<Track> media;
  if (track && !(media = Get<Track>(track))) return RT_BAD_HANDLE;
  // No track clears the sender (clear_lines on a peer switch).
  return part->native->SetTrack(media ? media->track.get() : nullptr) ? RT_OK : RT_REFUSED;
}

int32_t sender_encodings(uint64_t s, RtEncoding* out, size_t cap, int32_t* degradation) {
  auto part = Get<Sender>(s);
  if (!part) return RT_BAD_HANDLE;
  const auto params = part->native->GetParameters();
  *degradation = params.degradation_preference ? static_cast<int32_t>(*params.degradation_preference) : -1;
  for (size_t i = 0; i < params.encodings.size() && i < cap; ++i) out[i] = FromNative(params.encodings[i]);
  return static_cast<int32_t>(params.encodings.size());
}

int32_t sender_set_encodings(uint64_t s, const RtEncoding* encodings, size_t encodings_len, int32_t degradation,
                             uint64_t* out) {
  auto part = Get<Sender>(s);
  if (!part) return RT_BAD_HANDLE;
  // Parameters carry the id of the GetParameters call they came from, so they are read again here
  // and only the fields Teams changes are replaced.
  auto params = part->native->GetParameters();
  if (params.encodings.size() != encodings_len) return FailText(out, "the number of encodings changed");
  for (size_t i = 0; i < encodings_len; ++i) {
    const auto wanted = ToNative(encodings[i]);
    auto& to = params.encodings[i];
    to.active = wanted.active;
    to.max_framerate = wanted.max_framerate;
    to.max_bitrate_bps = wanted.max_bitrate_bps;
    to.scale_resolution_down_by = wanted.scale_resolution_down_by;
    to.scalability_mode = wanted.scalability_mode;
    to.network_priority = wanted.network_priority;
  }
  if (degradation >= 0) params.degradation_preference = static_cast<webrtc::DegradationPreference>(degradation);
  auto error = part->native->SetParameters(params);
  return error.ok() ? RT_OK : Fail(out, error);
}

int32_t sender_key_frame(uint64_t s, RT_STR(rids), uint64_t* out) {
  auto part = Get<Sender>(s);
  if (!part) return RT_BAD_HANDLE;
  auto error = part->native->GenerateKeyFrame(Lines(rids, rids_len));
  return error.ok() ? RT_OK : Fail(out, error);
}

int32_t sender_set_backend(uint64_t s, int32_t backend) {
  auto part = Get<Sender>(s);
  if (!part) return RT_BAD_HANDLE;
  if (backend < 0 || backend >= static_cast<int32_t>(std::size(kBackendNames)) ||
      part->native->media_type() != webrtc::MediaType::VIDEO)
    return RT_REFUSED;
  std::unique_ptr<webrtc::VideoEncoderFactory::EncoderSelectorInterface> selector;
  if (backend) selector = std::make_unique<FixedVideoEncoderSelector>(kBackendNames[backend]);
  part->native->SetEncoderSelector(std::move(selector));
  return RT_OK;
}

int32_t receiver_sources(uint64_t r, RtRtpSource* out, size_t cap) {
  auto part = Get<Receiver>(r);
  if (!part) return RT_BAD_HANDLE;
  const auto sources = part->native->GetSources();
  for (size_t i = 0; i < sources.size() && i < cap; ++i) {
    auto level = sources[i].audio_level();
    out[i] = RtRtpSource{sources[i].source_id(), sources[i].source_type() == webrtc::RtpSourceType::CSRC,
                         level ? static_cast<int32_t>(*level) : -1, 0, sources[i].timestamp().ms()};
  }
  return static_cast<int32_t>(sources.size());
}

int32_t receiver_set_minimum_delay(uint64_t r, double seconds) {
  auto part = Get<Receiver>(r);
  if (!part) return RT_BAD_HANDLE;
  part->native->SetJitterBufferMinimumDelay(seconds < 0 ? std::nullopt : std::optional<double>(seconds));
  return RT_OK;
}

int32_t set_capture_hook(RtCaptureHook hook) {
  g_capture_hook.store(hook, std::memory_order_release);
  return RT_OK;
}

}  // namespace rt
