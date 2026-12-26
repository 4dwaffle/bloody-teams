// Tracks, audio and video sources and streams, frames, audio processing, desktop capture.
//
// Adapted from audio_track.cpp, video_track.cpp, video_frame_buffer.cpp, apm.cpp and
// desktop_capturer.cpp in the src folder of LiveKit's webrtc-sys.
#include "media.h"

#include <algorithm>
#include <optional>

#include "api/audio/audio_frame.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/environment/environment_factory.h"
#include "api/video/i420_buffer.h"
#include "api/video/nv12_buffer.h"
#include "api/video/video_frame.h"
#include "audio/remix_resample.h"
#include "common_audio/resampler/include/push_resampler.h"
#include "libyuv.h"
#include "livekit/global_task_queue.h"
#include "media/base/adapted_video_track_source.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_capturer.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "pc/local_audio_source.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "rtc_base/time_utils.h"
#include "rtc_base/timestamp_aligner.h"
#ifdef WEBRTC_MAC
#include "livekit/sck_window_capturer.h"
#endif
#ifdef WEBRTC_USE_PIPEWIRE
#include <glib.h>
#endif

namespace rt {
namespace {

using webrtc::scoped_refptr;

// ---- frames ----

// A frame is a libwebrtc buffer or, from desktop capture, tightly packed BGRA pixels.
struct Frame final : Object {
  scoped_refptr<webrtc::VideoFrameBuffer> buffer;
  std::vector<uint8_t> bgra;
  uint32_t width = 0;
  uint32_t height = 0;

  scoped_refptr<webrtc::I420BufferInterface> ToI420() const {
    if (buffer) return buffer->ToI420();
    auto to = webrtc::I420Buffer::Create(width, height);
    if (libyuv::ARGBToI420(bgra.data(), width * 4, to->MutableDataY(), to->StrideY(), to->MutableDataU(),
                           to->StrideU(), to->MutableDataV(), to->StrideV(), width, height) != 0)
      return nullptr;
    return to;
  }
  RtFrameInfo Info() const {
    RtFrameInfo info{};
    info.width = width;
    info.height = height;
    info.type = buffer ? static_cast<int32_t>(buffer->type()) : RT_FRAME_BGRA;
    return info;
  }
};

std::shared_ptr<Frame> MakeFrame(scoped_refptr<webrtc::VideoFrameBuffer> buffer) {
  auto frame = std::make_shared<Frame>();
  frame->width = buffer->width();
  frame->height = buffer->height();
  frame->buffer = std::move(buffer);
  return frame;
}

// Larger than any camera or monitor; keeps width * height * 4 far from an overflow.
constexpr uint32_t kMaxSide = 16384;
bool SaneSize(uint32_t width, uint32_t height) {
  return width && height && width <= kMaxSide && height <= kMaxSide;
}

bool PlaneFits(size_t len, uint32_t stride, uint32_t width, uint32_t height) {
  return stride >= width && stride <= kMaxSide * 4 && len >= size_t{stride} * (height - 1) + width;
}

// ---- audio ----

class AudioSource : public webrtc::LocalAudioSource {
 public:
  AudioSource(webrtc::AudioOptions options, uint32_t rate, uint32_t channels, uint32_t queue_ms)
      : options_(std::move(options)), rate_(rate), channels_(channels) {
    if (!queue_ms) return;
    const size_t ten_ms = rate / 100 * channels;
    silence_.assign(ten_ms, 0);
    queue_samples_ = queue_ms / 10 * ten_ms;
    buffer_.reserve(queue_samples_ * 2);
    queue_ = livekit_ffi::GetGlobalTaskQueueFactory()->CreateTaskQueue("AudioSourceCapture",
                                                                       webrtc::TaskQueueFactory::Priority::NORMAL);
    webrtc::RepeatingTaskHandle::Start(
        queue_.get(),
        [this, ten_ms] {
          {
            std::lock_guard lock(mutex_);
            // Always a 10 ms frame, silence when the buffer is empty, to avoid playout underruns.
            const bool filled = buffer_.size() >= ten_ms;
            for (auto* sink : sinks_)
              sink->OnData(filled ? buffer_.data() : silence_.data(), 16, rate_, channels_, ten_ms / channels_);
            if (filled) buffer_.erase(buffer_.begin(), buffer_.begin() + ten_ms);
          }
          drained_.notify_all();
          return webrtc::TimeDelta::Millis(10);
        },
        webrtc::TaskQueueBase::DelayPrecision::kHigh);
  }

  int32_t Capture(const int16_t* data, size_t len, uint32_t rate, uint32_t channels) {
    if (rate != rate_ || channels != channels_ || len % channels_) return RT_REFUSED;
    std::lock_guard lock(mutex_);
    if (queue_samples_) {
      if (buffer_.size() > queue_samples_ || buffer_.size() + len > queue_samples_ * 2) return RT_REFUSED;
      buffer_.insert(buffer_.end(), data, data + len);
      return RT_OK;
    }
    // Direct capture: exactly 10 ms.
    if (len / channels_ != rate_ / 100) return RT_REFUSED;
    for (auto* sink : sinks_) sink->OnData(data, 16, rate_, channels_, len / channels_);
    return RT_OK;
  }

  // Waits until the queue is at its nominal size again.
  int32_t Wait(int32_t timeout_ms) {
    std::unique_lock lock(mutex_);
    return drained_.wait_for(lock, std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms),
                             [this] { return buffer_.size() <= queue_samples_; })
               ? RT_OK
               : RT_TIMEOUT;
  }
  void Clear() {
    std::lock_guard lock(mutex_);
    buffer_.clear();
  }

  SourceState state() const override { return SourceState::kLive; }
  bool remote() const override { return false; }
  const webrtc::AudioOptions options() const override { return options_; }
  void AddSink(webrtc::AudioTrackSinkInterface* sink) override {
    std::lock_guard lock(mutex_);
    sinks_.push_back(sink);
  }
  void RemoveSink(webrtc::AudioTrackSinkInterface* sink) override {
    std::lock_guard lock(mutex_);
    sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
  }
  // Read by the external_audio_source patch of this libwebrtc build: no device audio for this source.
  bool is_external_source() const { return true; }

 private:
  const webrtc::AudioOptions options_;
  const uint32_t rate_;
  const uint32_t channels_;
  size_t queue_samples_ = 0;
  mutable std::mutex mutex_;
  std::condition_variable drained_;
  std::vector<webrtc::AudioTrackSinkInterface*> sinks_;
  std::vector<int16_t> buffer_;
  std::vector<int16_t> silence_;
  // Last, so it goes first: destroying the queue waits for the task that uses the rest.
  std::unique_ptr<webrtc::TaskQueueBase, webrtc::TaskQueueDeleter> queue_;
};

struct AudioSourceObject final : Object {
  explicit AudioSourceObject(scoped_refptr<AudioSource> s) : source(std::move(s)) {}
  scoped_refptr<AudioSource> source;
};

struct AudioChunk {
  RtAudioInfo info{};
  std::vector<int16_t> samples;
};

struct AudioStream final : Object, webrtc::AudioTrackSinkInterface {
  AudioStream(std::shared_ptr<Track> t, uint32_t rate, uint32_t channels, uint32_t capacity)
      : track(std::move(t)), queue(capacity), rate_(rate), channels_(channels) {
    frame_.sample_rate_hz_ = rate;
    frame_.num_channels_ = channels;
    frame_.samples_per_channel_ = webrtc::SampleRateToDefaultChannelSize(rate);
    Audio()->AddSink(this);
  }
  ~AudioStream() override { Detach(); }
  void Closing() override {
    queue.Close();
    Detach();
  }
  webrtc::AudioTrackInterface* Audio() const { return static_cast<webrtc::AudioTrackInterface*>(track->track.get()); }
  void Detach() {
    if (attached_.exchange(false)) Audio()->RemoveSink(this);
  }
  void OnData(const void* audio, int bits, int rate, size_t channels, size_t frames) override {
    if (bits != 16) return;
    const auto* data = static_cast<const int16_t*>(audio);
    AudioChunk chunk;
    if (static_cast<uint32_t>(rate) != rate_ || channels != channels_) {
      webrtc::InterleavedView<const int16_t> source(data, frames, channels);
      webrtc::voe::RemixAndResample(source, rate, &resampler_, &frame_);
      chunk.info = {static_cast<uint32_t>(frame_.sample_rate_hz()), static_cast<uint32_t>(frame_.num_channels()),
                    static_cast<uint32_t>(frame_.samples_per_channel()), 0};
      chunk.samples.assign(frame_.data(), frame_.data() + frame_.num_channels() * frame_.samples_per_channel());
    } else {
      chunk.info = {rate_, channels_, static_cast<uint32_t>(frames), 0};
      chunk.samples.assign(data, data + frames * channels);
    }
    queue.Push(std::move(chunk));
  }

  std::shared_ptr<Track> track;
  FrameQueue<AudioChunk> queue;

 private:
  const uint32_t rate_;
  const uint32_t channels_;
  std::atomic<bool> attached_{true};
  webrtc::AudioFrame frame_;
  webrtc::PushResampler<int16_t> resampler_;
};

// ---- video ----

class VideoSource : public webrtc::AdaptedVideoTrackSource {
 public:
  explicit VideoSource(bool screencast) : AdaptedVideoTrackSource(4), screencast_(screencast) {}
  bool is_screencast() const override { return screencast_; }
  std::optional<bool> needs_denoising() const override { return false; }
  SourceState state() const override { return SourceState::kLive; }
  bool remote() const override { return false; }

  // False when the adapter dropped the frame to lower the rate or size.
  bool Capture(scoped_refptr<webrtc::VideoFrameBuffer> buffer, webrtc::VideoRotation rotation, int64_t timestamp_us) {
    std::lock_guard lock(mutex_);
    const int64_t aligned = aligner_.TranslateTimestamp(timestamp_us, webrtc::TimeMicros());
    int width, height, crop_width, crop_height, crop_x, crop_y;
    if (!AdaptFrame(buffer->width(), buffer->height(), aligned, &width, &height, &crop_width, &crop_height, &crop_x,
                    &crop_y))
      return false;
    if (width != buffer->width() || height != buffer->height())
      buffer = buffer->CropAndScale(crop_x, crop_y, crop_width, crop_height, width, height);
    // For I420 the base class rotates by itself.
    if (apply_rotation() && rotation != webrtc::kVideoRotation_0) buffer = buffer->ToI420();
    OnFrame(webrtc::VideoFrame::Builder()
                .set_video_frame_buffer(buffer)
                .set_rotation(rotation)
                .set_timestamp_us(aligned)
                .build());
    return true;
  }

 private:
  const bool screencast_;
  std::mutex mutex_;
  webrtc::TimestampAligner aligner_;
};

int64_t WallClockMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

struct VideoSourceObject final : Object {
  VideoSourceObject(uint32_t width, uint32_t height, bool screencast, bool keepalive)
      : source(webrtc::make_ref_counted<VideoSource>(screencast)) {
    if (!keepalive) return;
    // Black frames at 10 fps until the first real one, so the encoder and the receiver start.
    auto black = webrtc::I420Buffer::Create(width, height);
    webrtc::I420Buffer::SetBlack(black.get());
    queue = livekit_ffi::GetGlobalTaskQueueFactory()->CreateTaskQueue("VideoKeepalive",
                                                                      webrtc::TaskQueueFactory::Priority::NORMAL);
    webrtc::RepeatingTaskHandle::Start(queue.get(), [this, black] {
      if (captured.load(std::memory_order_relaxed)) return webrtc::TimeDelta::PlusInfinity();
      source->Capture(black, webrtc::kVideoRotation_0, WallClockMicros());
      return webrtc::TimeDelta::Millis(100);
    });
  }
  scoped_refptr<VideoSource> source;
  std::atomic<bool> captured{false};
  std::unique_ptr<webrtc::TaskQueueBase, webrtc::TaskQueueDeleter> queue;
};

struct VideoStream final : Object, webrtc::VideoSinkInterface<webrtc::VideoFrame> {
  VideoStream(std::shared_ptr<Track> t, uint32_t capacity) : track(std::move(t)), queue(capacity) {
    Video()->AddOrUpdateSink(this, webrtc::VideoSinkWants());
  }
  ~VideoStream() override { Detach(); }
  void Closing() override {
    queue.Close();
    Detach();
  }
  webrtc::VideoTrackInterface* Video() const { return static_cast<webrtc::VideoTrackInterface*>(track->track.get()); }
  void Detach() {
    if (attached.exchange(false)) Video()->RemoveSink(this);
  }
  void OnFrame(const webrtc::VideoFrame& frame) override { queue.Push(std::make_shared<webrtc::VideoFrame>(frame)); }

  std::shared_ptr<Track> track;
  FrameQueue<std::shared_ptr<webrtc::VideoFrame>> queue;
  std::atomic<bool> attached{true};
};

// ---- audio processing and desktop ----

struct Apm final : Object {
  explicit Apm(const webrtc::AudioProcessing::Config& config)
      : apm(webrtc::BuiltinAudioProcessingBuilder().Build(webrtc::CreateEnvironment())) {
    apm->ApplyConfig(config);
    apm->Initialize();
  }
  scoped_refptr<webrtc::AudioProcessing> apm;
};

#ifdef WEBRTC_USE_PIPEWIRE
// The desktop portal answers through the main context of the thread that asks. A capturer has one of its own, so it
// does not depend on a loop of the program and never takes work from it.
struct MainContext {
  GMainContext* context = g_main_context_new();
  ~MainContext() { g_main_context_unref(context); }
  void Turn() {
    while (g_main_context_iteration(context, FALSE)) {}
  }
  struct Use {
    GMainContext* context;
    explicit Use(MainContext& of) : context(of.context) { g_main_context_push_thread_default(context); }
    ~Use() { g_main_context_pop_thread_default(context); }
  };
};
#else
struct MainContext {
  void Turn() {}
  struct Use {
    explicit Use(MainContext&) {}
    ~Use() {}
  };
};
#endif

struct Desktop final : Object, webrtc::DesktopCapturer::Callback, webrtc::DelegatedSourceListController::Observer {
  MainContext context;
  std::unique_ptr<webrtc::DesktopCapturer> capturer;
  // The dialog of the system that picks the source, when there is one that reports by itself.
  webrtc::DelegatedSourceListController* picker = nullptr;
  int32_t picked = RT_OK;
  bool delivered = false;
#ifdef WEBRTC_MAC
  livekit_ffi::SckWindowCapturer* window = nullptr;
#endif
  bool started = false;
  int32_t result = RT_CAPTURE_NOTHING;
  std::shared_ptr<Frame> frame;
  int32_t left = 0;
  int32_t top = 0;

  ~Desktop() override {
    MainContext::Use use(context);
    if (picker) picker->Observe(nullptr);
    capturer = nullptr;
    context.Turn();
  }

  void OnSelection() override { picked = RT_OK; }
  void OnCancelled() override { picked = RT_CAPTURE_STOPPED; }
  void OnError() override { picked = RT_CAPTURE_FAILED; }

  // Why there is no frame, as far as the system says it.
  int32_t Reason(webrtc::DesktopCapturer::Result outcome) const {
#ifdef WEBRTC_MAC
    using livekit_ffi::SckCaptureStatus;
    if (window) {
      switch (window->last_status()) {
        case SckCaptureStatus::kPickerCancelled:
        case SckCaptureStatus::kStoppedByUser: return RT_CAPTURE_STOPPED;
        case SckCaptureStatus::kStartFailed:
        case SckCaptureStatus::kInterrupted: return RT_CAPTURE_FAILED;
        case SckCaptureStatus::kWindowGone: return RT_CAPTURE_PERMANENT;
        case SckCaptureStatus::kActive: break;
      }
    }
#endif
    if (outcome == webrtc::DesktopCapturer::Result::ERROR_TEMPORARY) return RT_CAPTURE_TEMPORARY;
#ifdef WEBRTC_MAC
    // The picker for screens tells a cancel only by ending before the first picture.
    return delivered ? RT_CAPTURE_FAILED : RT_CAPTURE_STOPPED;
#else
    // The portal does not say why a running share ends; mostly the user stopped it in the desktop.
    if (picker) return delivered ? RT_CAPTURE_STOPPED : RT_CAPTURE_FAILED;
    return RT_CAPTURE_PERMANENT;
#endif
  }

  void OnCaptureResult(webrtc::DesktopCapturer::Result outcome, std::unique_ptr<webrtc::DesktopFrame> from) override {
    frame = nullptr;
    if (outcome != webrtc::DesktopCapturer::Result::SUCCESS || !from) {
      result = Reason(outcome);
      return;
    }
    const int width = from->size().width(), height = from->size().height();
    if (width <= 0 || height <= 0) {
      result = RT_CAPTURE_TEMPORARY;
      return;
    }
    auto copy = std::make_shared<Frame>();
    copy->width = width;
    copy->height = height;
    copy->bgra.resize(size_t(width) * height * 4);
    libyuv::ARGBCopy(from->data(), from->stride(), copy->bgra.data(), width * 4, width, height);
    left = from->rect().left();
    top = from->rect().top();
    frame = std::move(copy);
    delivered = true;
    result = RT_OK;
  }
};

webrtc::VideoTrackInterface* AsVideo(const Track& track) {
  return track.track->kind() == webrtc::MediaStreamTrackInterface::kVideoKind
             ? static_cast<webrtc::VideoTrackInterface*>(track.track.get())
             : nullptr;
}

}  // namespace

int32_t track_get(uint64_t t, int32_t what) {
  auto track = Get<Track>(t);
  if (!track) return RT_BAD_HANDLE;
  auto* video = AsVideo(*track);
  switch (what) {
    case RT_TRACK_KIND: return video != nullptr;
    case RT_TRACK_ENABLED: return track->track->enabled();
    case RT_TRACK_STATE: return static_cast<int32_t>(track->track->state());
    case RT_TRACK_SHOULD_RECEIVE: return video ? video->should_receive() : RT_REFUSED;
    case RT_TRACK_CONTENT_HINT: return video ? static_cast<int32_t>(video->content_hint()) : RT_REFUSED;
    default: return RT_REFUSED;
  }
}

int32_t track_set(uint64_t t, int32_t what, int32_t value) {
  auto track = Get<Track>(t);
  if (!track) return RT_BAD_HANDLE;
  if (what == RT_TRACK_ENABLED) {
    track->track->set_enabled(value != 0);
    return RT_OK;
  }
  auto* video = AsVideo(*track);
  if (!video) return RT_REFUSED;
  switch (what) {
    case RT_TRACK_SHOULD_RECEIVE: video->set_should_receive(value != 0); return RT_OK;
    case RT_TRACK_CONTENT_HINT:
      video->set_content_hint(static_cast<webrtc::VideoTrackInterface::ContentHint>(value));
      return RT_OK;
    default: return RT_REFUSED;
  }
}

uint64_t audio_source_new(int32_t echo, int32_t noise, int32_t gain, uint32_t sample_rate, uint32_t channels,
                          uint32_t queue_ms) {
  if (sample_rate < 8000 || sample_rate > 192000 || !channels || channels > 8 || queue_ms % 10 || queue_ms > 10000)
    return 0;
  webrtc::AudioOptions options;
  options.echo_cancellation = echo != 0;
  options.noise_suppression = noise != 0;
  options.auto_gain_control = gain != 0;
  return Put(std::make_shared<AudioSourceObject>(
      webrtc::make_ref_counted<AudioSource>(std::move(options), sample_rate, channels, queue_ms)));
}

int32_t audio_source_capture(uint64_t s, const int16_t* data, size_t data_len, uint32_t sample_rate,
                             uint32_t channels) {
  auto source = Get<AudioSourceObject>(s);
  return source ? source->source->Capture(data, data_len, sample_rate, channels) : RT_BAD_HANDLE;
}
int32_t audio_source_wait(uint64_t s, int32_t timeout_ms) {
  auto source = Get<AudioSourceObject>(s);
  return source ? source->source->Wait(timeout_ms) : RT_BAD_HANDLE;
}
int32_t audio_source_clear(uint64_t s) {
  auto source = Get<AudioSourceObject>(s);
  if (!source) return RT_BAD_HANDLE;
  source->source->Clear();
  return RT_OK;
}

uint64_t audio_track_new(uint64_t f, RT_STR(label), uint64_t source) {
  auto factory = Get<Factory>(f);
  auto from = Get<AudioSourceObject>(source);
  if (!factory || !from) return 0;
  return PutTrack(f, factory->runtime, factory->factory->CreateAudioTrack(Text(label, label_len), from->source.get()));
}

uint64_t device_audio_track_new(uint64_t f, RT_STR(label), int32_t noise, int32_t gain) {
  auto factory = Get<Factory>(f);
  if (!factory) return 0;
  webrtc::AudioOptions options;
  options.echo_cancellation = true;
  options.auto_gain_control = gain != 0;
  options.noise_suppression = noise != 0;
  auto source = factory->factory->CreateAudioSource(options);
  if (!source) return 0;
  return PutTrack(f, factory->runtime, factory->factory->CreateAudioTrack(Text(label, label_len), source.get()));
}

uint64_t audio_stream_new(uint64_t t, uint32_t sample_rate, uint32_t channels, uint32_t queue) {
  auto track = Get<Track>(t);
  if (!track || AsVideo(*track) || sample_rate < 8000 || sample_rate > 192000 || !channels || channels > 2) return 0;
  return Put(std::make_shared<AudioStream>(std::move(track), sample_rate, channels, queue), t);
}

int32_t audio_stream_read(uint64_t s, int32_t timeout_ms, int16_t* out, size_t cap, RtAudioInfo* info) {
  auto stream = Get<AudioStream>(s);
  if (!stream) return RT_BAD_HANDLE;
  AudioChunk chunk;
  uint32_t dropped = 0;
  const int32_t result = stream->queue.Next(timeout_ms, &chunk, &dropped);
  if (result != RT_OK) return result;
  if (chunk.samples.size() > cap) return RT_REFUSED;
  std::memcpy(out, chunk.samples.data(), chunk.samples.size() * sizeof(int16_t));
  *info = chunk.info;
  info->dropped_frames = dropped;
  return static_cast<int32_t>(chunk.samples.size());
}

uint64_t video_source_new(uint32_t width, uint32_t height, int32_t screencast, int32_t keepalive) {
  if (!SaneSize(width, height)) return 0;
  return Put(std::make_shared<VideoSourceObject>(width, height, screencast != 0, keepalive != 0));
}

int32_t video_source_capture(uint64_t s, uint64_t frame, int32_t rotation, int64_t timestamp_us) {
  auto source = Get<VideoSourceObject>(s);
  auto picture = Get<Frame>(frame);
  if (!source || !picture) return RT_BAD_HANDLE;
  if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) return RT_REFUSED;
  scoped_refptr<webrtc::VideoFrameBuffer> buffer = picture->buffer;
  if (!buffer) buffer = picture->ToI420();
  if (!buffer) return RT_REFUSED;
  source->captured.store(true, std::memory_order_relaxed);
  return source->source->Capture(std::move(buffer), static_cast<webrtc::VideoRotation>(rotation),
                                 timestamp_us ? timestamp_us : WallClockMicros());
}

uint64_t video_track_new(uint64_t f, RT_STR(label), uint64_t source) {
  auto factory = Get<Factory>(f);
  auto from = Get<VideoSourceObject>(source);
  if (!factory || !from) return 0;
  return PutTrack(f, factory->runtime, factory->factory->CreateVideoTrack(from->source, Text(label, label_len)));
}

uint64_t video_stream_new(uint64_t t, uint32_t queue) {
  auto track = Get<Track>(t);
  if (!track || !AsVideo(*track)) return 0;
  return Put(std::make_shared<VideoStream>(std::move(track), queue), t);
}

int32_t video_stream_next(uint64_t s, int32_t timeout_ms, uint64_t* frame, RtFrameInfo* info) {
  auto stream = Get<VideoStream>(s);
  if (!stream) return RT_BAD_HANDLE;
  std::shared_ptr<webrtc::VideoFrame> next;
  uint32_t dropped = 0;
  const int32_t result = stream->queue.Next(timeout_ms, &next, &dropped);
  if (result != RT_OK) return result;
  auto made = MakeFrame(next->video_frame_buffer());
  *info = made->Info();
  info->rotation = next->rotation();
  info->timestamp_us = next->timestamp_us();
  *frame = Put(std::move(made));
  return RT_OK;
}

uint64_t frame_from_i420(uint32_t width, uint32_t height, const uint8_t* y, size_t y_len, uint32_t stride_y,
                         const uint8_t* u, size_t u_len, uint32_t stride_u, const uint8_t* v, size_t v_len,
                         uint32_t stride_v) {
  if (!SaneSize(width, height)) return 0;
  const uint32_t cw = (width + 1) / 2, ch = (height + 1) / 2;
  if (!PlaneFits(y_len, stride_y, width, height) || !PlaneFits(u_len, stride_u, cw, ch) ||
      !PlaneFits(v_len, stride_v, cw, ch))
    return 0;
  return Put(MakeFrame(webrtc::I420Buffer::Copy(width, height, y, stride_y, u, stride_u, v, stride_v)));
}

int32_t frame_info(uint64_t b, RtFrameInfo* info) {
  auto frame = Get<Frame>(b);
  if (!frame) return RT_BAD_HANDLE;
  *info = frame->Info();
  return RT_OK;
}

uint64_t frame_scale(uint64_t b, uint32_t width, uint32_t height) {
  auto frame = Get<Frame>(b);
  if (!frame || !SaneSize(width, height)) return 0;
  if (frame->buffer) return Put(MakeFrame(frame->buffer->Scale(width, height)));
  auto to = std::make_shared<Frame>();
  to->width = width;
  to->height = height;
  to->bgra.resize(size_t(width) * height * 4);
  if (libyuv::ARGBScale(frame->bgra.data(), frame->width * 4, frame->width, frame->height, to->bgra.data(), width * 4,
                        width, height, libyuv::kFilterBox) != 0)
    return 0;
  return Put(std::move(to));
}

int32_t frame_read_i420(uint64_t b, uint8_t* y, size_t y_len, uint8_t* u, size_t u_len, uint8_t* v, size_t v_len) {
  auto frame = Get<Frame>(b);
  if (!frame) return RT_BAD_HANDLE;
  const size_t w = frame->width, h = frame->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
  if (y_len < w * h || u_len < cw * ch || v_len < cw * ch) return RT_REFUSED;
  auto i420 = frame->ToI420();
  if (!i420) return RT_REFUSED;
  libyuv::I420Copy(i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(), i420->DataV(), i420->StrideV(), y,
                   int(w), u, int(cw), v, int(cw), int(w), int(h));
  return RT_OK;
}

int32_t frame_read_bgra(uint64_t b, uint8_t* out, size_t cap, uint32_t stride, int32_t rgba) {
  auto frame = Get<Frame>(b);
  if (!frame) return RT_BAD_HANDLE;
  const int w = frame->width, h = frame->height;
  if (stride < uint32_t(w) * 4 || stride > kMaxSide * 8 || cap < size_t(stride) * (h - 1) + size_t(w) * 4)
    return RT_REFUSED;
  int result;
  if (!frame->buffer) {
    result = (rgba ? libyuv::ARGBToABGR : libyuv::ARGBCopy)(frame->bgra.data(), w * 4, out, stride, w, h);
  } else if (frame->buffer->type() == webrtc::VideoFrameBuffer::Type::kNV12) {
    const auto* nv12 = frame->buffer->GetNV12();
    result = (rgba ? libyuv::NV12ToABGR : libyuv::NV12ToARGB)(nv12->DataY(), nv12->StrideY(), nv12->DataUV(),
                                                               nv12->StrideUV(), out, stride, w, h);
  } else {
    auto i420 = frame->ToI420();
    if (!i420) return RT_REFUSED;
    result = (rgba ? libyuv::I420ToABGR : libyuv::I420ToARGB)(i420->DataY(), i420->StrideY(), i420->DataU(),
                                                               i420->StrideU(), i420->DataV(), i420->StrideV(), out,
                                                               stride, w, h);
  }
  return result == 0 ? RT_OK : RT_REFUSED;
}

uint64_t apm_new(int32_t echo, int32_t gain, int32_t high_pass, int32_t noise) {
  // AudioProcessingConfig::ToWebrtcConfig() in include/livekit/apm.h of LiveKit's webrtc-sys.
  webrtc::AudioProcessing::Config config;
  config.echo_canceller.enabled = echo != 0;
  config.gain_controller2.enabled = gain != 0;
  config.high_pass_filter.enabled = high_pass != 0;
  config.noise_suppression.enabled = noise != 0;
  return Put(std::make_shared<Apm>(config));
}

uint64_t gain_apm_new(int32_t adaptive, float initial_gain_db, float fixed_gain_db, float max_change_db_per_second,
                      float max_noise_dbfs) {
  webrtc::AudioProcessing::Config config;
  config.gain_controller2.enabled = true;
  config.gain_controller2.adaptive_digital.enabled = adaptive != 0;
  config.gain_controller2.adaptive_digital.initial_gain_db = initial_gain_db;
  config.gain_controller2.adaptive_digital.max_gain_change_db_per_second = max_change_db_per_second;
  config.gain_controller2.adaptive_digital.max_output_noise_level_dbfs = max_noise_dbfs;
  config.gain_controller2.fixed_digital.gain_db = fixed_gain_db;
  return Put(std::make_shared<Apm>(config));
}

int32_t apm_process(uint64_t a, int32_t reverse, int16_t* data, size_t data_len, uint32_t sample_rate,
                    uint32_t channels) {
  auto apm = Get<Apm>(a);
  if (!apm) return RT_BAD_HANDLE;
  // libwebrtc reads and writes exactly 10 ms, whatever the caller passes.
  if (!channels || data_len != size_t(sample_rate / 100) * channels) return RT_REFUSED;
  const webrtc::StreamConfig config(sample_rate, channels);
  const int result = reverse ? apm->apm->ProcessReverseStream(data, config, config, data)
                             : apm->apm->ProcessStream(data, config, config, data);
  return result == 0 ? RT_OK : RT_REFUSED;
}

int32_t apm_set_delay(uint64_t a, int32_t delay_ms) {
  auto apm = Get<Apm>(a);
  if (!apm) return RT_BAD_HANDLE;
  return apm->apm->set_stream_delay_ms(delay_ms) == 0 ? RT_OK : RT_REFUSED;
}

uint64_t desktop_new(int32_t window, int32_t cursor) {
  auto options = webrtc::DesktopCaptureOptions::CreateDefault();
  options.set_prefer_cursor_embedded(cursor != 0);
  auto desktop = std::make_shared<Desktop>();
  MainContext::Use use(desktop->context);
#if defined(_WIN32)
  if (window) {
    options.set_allow_wgc_window_capturer(true);
    // desktop_capture_options.h: enumerating our own windows can deadlock with their message loop.
    options.set_enumerate_current_process_windows(false);
  } else {
    options.set_allow_wgc_screen_capturer(true);
  }
  options.set_allow_directx_capturer(true);
#elif defined(WEBRTC_MAC)
  options.set_allow_sck_capturer(true);
  options.set_allow_sck_system_picker(true);
  if (window) {
    auto capturer = livekit_ffi::CreateSckWindowCapturer(options);
    desktop->window = capturer.get();
    desktop->capturer = std::move(capturer);
    return Put(std::move(desktop));
  }
#elif defined(WEBRTC_USE_PIPEWIRE)
  options.set_allow_pipewire(true);
#endif
  desktop->capturer = window ? webrtc::DesktopCapturer::CreateWindowCapturer(options)
                             : webrtc::DesktopCapturer::CreateScreenCapturer(options);
  if (!desktop->capturer) return 0;
  desktop->picker = desktop->capturer->GetDelegatedSourceListController();
  if (desktop->picker) desktop->picker->Observe(desktop.get());
  return Put(std::move(desktop));
}

int32_t desktop_sources(uint64_t d, uint64_t* out) {
  auto desktop = Get<Desktop>(d);
  if (!desktop) return RT_BAD_HANDLE;
  MainContext::Use use(desktop->context);
  webrtc::DesktopCapturer::SourceList list;
  if (!desktop->capturer->GetSourceList(&list)) list.clear();
  std::string json = "[";
  for (const auto& source : list) {
    if (json.size() > 1) json += ',';
    json += "{\"id\":" + std::to_string(static_cast<uint64_t>(source.id)) + ",\"title\":" + Quoted(source.title) +
            ",\"display_id\":" + std::to_string(source.display_id) + "}";
  }
  *out = PutBlob(json + "]");
  return RT_OK;
}

int32_t desktop_select(uint64_t d, uint64_t source) {
  auto desktop = Get<Desktop>(d);
  if (!desktop) return RT_BAD_HANDLE;
  return desktop->capturer->SelectSource(static_cast<webrtc::DesktopCapturer::SourceId>(source)) ? RT_OK : RT_REFUSED;
}

int32_t desktop_start(uint64_t d, uint32_t max_fps) {
  auto desktop = Get<Desktop>(d);
  if (!desktop) return RT_BAD_HANDLE;
  MainContext::Use use(desktop->context);
  if (max_fps) desktop->capturer->SetMaxFrameRate(max_fps);
  if (!desktop->started) {
    desktop->capturer->Start(desktop.get());
    if (desktop->picker) desktop->picker->EnsureVisible();
  }
  desktop->started = true;
  return RT_OK;
}

int32_t desktop_capture(uint64_t d, uint64_t* frame, RtFrameInfo* info) {
  auto desktop = Get<Desktop>(d);
  if (!desktop) return RT_BAD_HANDLE;
  if (!desktop->started) return RT_REFUSED;
  MainContext::Use use(desktop->context);
  desktop->context.Turn();
  if (desktop->picked != RT_OK) return desktop->picked;
  desktop->result = RT_CAPTURE_NOTHING;
  desktop->capturer->CaptureFrame();
  if (desktop->result != RT_OK) return desktop->result;
  *info = desktop->frame->Info();
  info->left = desktop->left;
  info->top = desktop->top;
  *frame = Put(std::exchange(desktop->frame, nullptr));
  return RT_OK;
}

uint64_t live_objects(void) { return LiveObjects(); }
int32_t release(uint64_t h) { return Release(h) ? RT_OK : RT_BAD_HANDLE; }
uint64_t blob_len(uint64_t h) {
  auto blob = Get<Blob>(h);
  return blob ? blob->bytes.size() : 0;
}
uint64_t blob_read(uint64_t h, uint8_t* out, size_t cap) {
  auto blob = Get<Blob>(h);
  if (!blob) return 0;
  const size_t n = std::min(cap, blob->bytes.size());
  if (n) std::memcpy(out, blob->bytes.data(), n);
  return n;
}

}  // namespace rt

#ifdef _WIN32
#define RT_EXPORT __declspec(dllexport)
#else
#define RT_EXPORT __attribute__((visibility("default")))
#endif

extern "C" RT_EXPORT const RtMediaTable* rt_media_webrtc_table(uint32_t abi, uint64_t size) {
  static const RtMediaTable table = {
#define X(ret, name, params, args) rt::name,
      RT_MEDIA_FUNCTIONS(X)
#undef X
  };
  return abi == RT_MEDIA_ABI && size == sizeof(table) ? &table : nullptr;
}
