// Shared pieces of the shim: the handle table, blobs and event queues.
#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "rt_media_api.h"

namespace rt {

struct Object {
  virtual ~Object() = default;
  // Runs once, on the releasing thread, before the object leaves the table's ownership.
  virtual void Closing() {}
};

struct Blob final : Object {
  explicit Blob(std::string b) : bytes(std::move(b)) {}
  std::string bytes;
};

// Handles are unique for the life of the process. `parent` is released together with its children;
// `key` (a libwebrtc pointer) makes a second lookup of the same object give the same handle.
uint64_t Put(std::shared_ptr<Object> object, uint64_t parent = 0, const void* key = nullptr);
uint64_t Existing(const void* key);
std::shared_ptr<Object> Find(uint64_t handle);
bool Release(uint64_t handle);
uint64_t LiveObjects();

template <typename T>
std::shared_ptr<T> Get(uint64_t handle) {
  return std::dynamic_pointer_cast<T>(Find(handle));
}

inline uint64_t PutBlob(std::string bytes) { return Put(std::make_shared<Blob>(std::move(bytes))); }

struct PendingEvent {
  int32_t kind = 0;
  int32_t value = 0;
  uint64_t handle = 0;
  bool has_data = false;
  std::string data;
};

struct EventQueue : Object {
  explicit EventQueue(size_t limit = 0) : limit_(limit) {}
  void Push(PendingEvent event);
  int32_t Next(int32_t timeout_ms, RtEvent* out);
  void CloseQueue();

 private:
  const size_t limit_;  // 0: unbounded. A full queue drops its oldest event.
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<PendingEvent> events_;
  bool closed_ = false;
};

// Bounded queue of media frames, the rules of NativeAudioStream and NativeVideoStream: a full
// queue drops the oldest frame, capacity 0 keeps everything, closing discards what is left.
template <typename T>
class FrameQueue {
 public:
  explicit FrameQueue(size_t capacity) : capacity_(capacity) {}

  void Push(T frame) {
    {
      std::lock_guard lock(mutex_);
      if (closed_) return;
      if (capacity_ && frames_.size() >= capacity_) {
        frames_.pop_front();
        ++dropped_;
      }
      frames_.push_back(std::move(frame));
    }
    ready_.notify_one();
  }

  int32_t Next(int32_t timeout_ms, T* out, uint32_t* dropped) {
    std::unique_lock lock(mutex_);
    ready_.wait_for(lock, std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms),
                    [this] { return closed_ || !frames_.empty(); });
    *dropped = dropped_;
    if (closed_) return RT_CLOSED;
    if (frames_.empty()) return RT_TIMEOUT;
    *out = std::move(frames_.front());
    frames_.pop_front();
    return RT_OK;
  }

  void Close() {
    std::deque<T> rest;
    {
      std::lock_guard lock(mutex_);
      closed_ = true;
      rest.swap(frames_);
    }
    ready_.notify_all();
  }

 private:
  const size_t capacity_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<T> frames_;
  uint32_t dropped_ = 0;
  bool closed_ = false;
};

inline std::string Text(const uint8_t* data, size_t len) {
  return len ? std::string(reinterpret_cast<const char*>(data), len) : std::string();
}

std::vector<std::string> Lines(const uint8_t* data, size_t len);

// `text` as a JSON string with its quotes. Invalid UTF-8 becomes U+FFFD, as String::lossy did.
std::string Quoted(const std::string& text);

}  // namespace rt
