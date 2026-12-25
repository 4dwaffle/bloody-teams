#include <atomic>
#include <chrono>
#include <cstdio>
#include <unordered_map>

#include "shim.h"

namespace rt {
namespace {

struct Entry {
  std::shared_ptr<Object> object;
  uint64_t parent;
  const void* key;
};

std::mutex g_mutex;
std::unordered_map<uint64_t, Entry>& Table() {
  // Never destroyed: libwebrtc threads may still be running while the process exits.
  static auto* table = new std::unordered_map<uint64_t, Entry>();
  return *table;
}
std::unordered_map<const void*, uint64_t>& Keys() {
  static auto* keys = new std::unordered_map<const void*, uint64_t>();
  return *keys;
}
uint64_t g_next = 1;

}  // namespace

uint64_t Put(std::shared_ptr<Object> object, uint64_t parent, const void* key) {
  if (!object) return 0;
  std::lock_guard lock(g_mutex);
  if (key) {
    auto found = Keys().find(key);
    if (found != Keys().end()) return found->second;
  }
  // The parent was released while this child was being made, for example a data channel that
  // arrives during close: nobody would release it any more.
  if (parent && !Table().count(parent)) return 0;
  const uint64_t handle = g_next++;
  Table().emplace(handle, Entry{std::move(object), parent, key});
  if (key) Keys()[key] = handle;
  return handle;
}

uint64_t Existing(const void* key) {
  std::lock_guard lock(g_mutex);
  auto found = Keys().find(key);
  return found == Keys().end() ? 0 : found->second;
}

std::shared_ptr<Object> Find(uint64_t handle) {
  std::lock_guard lock(g_mutex);
  auto found = Table().find(handle);
  return found == Table().end() ? nullptr : found->second.object;
}

bool Release(uint64_t handle) {
  std::shared_ptr<Object> object;
  {
    std::lock_guard lock(g_mutex);
    auto found = Table().find(handle);
    if (found == Table().end()) return false;
    object = std::move(found->second.object);
    if (found->second.key) Keys().erase(found->second.key);
    Table().erase(found);
  }
  // Destructors call into libwebrtc and block on its threads, which may be in Put: no lock here.
  object->Closing();
  std::vector<uint64_t> children;
  {
    std::lock_guard lock(g_mutex);
    for (const auto& [child, entry] : Table()) {
      if (entry.parent == handle) children.push_back(child);
    }
  }
  for (uint64_t child : children) Release(child);
  return true;
}

uint64_t LiveObjects() {
  std::lock_guard lock(g_mutex);
  return Table().size();
}

void EventQueue::Push(PendingEvent event) {
  {
    std::lock_guard lock(mutex_);
    if (closed_) return;
    if (limit_ && events_.size() >= limit_) events_.pop_front();
    events_.push_back(std::move(event));
  }
  ready_.notify_one();
}

int32_t EventQueue::Next(int32_t timeout_ms, RtEvent* out) {
  PendingEvent event;
  {
    std::unique_lock lock(mutex_);
    ready_.wait_for(lock, std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms),
                    [this] { return closed_ || !events_.empty(); });
    if (events_.empty()) return closed_ ? RT_CLOSED : RT_TIMEOUT;
    event = std::move(events_.front());
    events_.pop_front();
  }
  out->kind = event.kind;
  out->value = event.value;
  out->handle = event.handle;
  out->blob = event.has_data ? PutBlob(std::move(event.data)) : 0;
  return RT_OK;
}

void EventQueue::CloseQueue() {
  {
    std::lock_guard lock(mutex_);
    closed_ = true;
  }
  ready_.notify_all();
}

std::vector<std::string> Lines(const uint8_t* data, size_t len) {
  std::vector<std::string> lines;
  std::string text = Text(data, len);
  for (size_t at = 0; at < text.size();) {
    size_t end = text.find('\n', at);
    if (end == std::string::npos) end = text.size();
    lines.push_back(text.substr(at, end - at));
    at = end + 1;
  }
  return lines;
}

std::string Quoted(const std::string& text) {
  std::string out = "\"";
  const auto* s = reinterpret_cast<const unsigned char*>(text.data());
  const size_t n = text.size();
  for (size_t i = 0; i < n;) {
    const unsigned char c = s[i];
    if (c < 0x80) {
      if (c == '"' || c == '\\') {
        out += '\\';
        out += static_cast<char>(c);
      } else if (c < 0x20) {
        char escaped[8];
        std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
        out += escaped;
      } else {
        out += static_cast<char>(c);
      }
      ++i;
      continue;
    }
    const size_t want = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
    bool valid = want && c < 0xF5 && i + want <= n;
    for (size_t k = 1; valid && k < want; ++k) valid = (s[i + k] & 0xC0) == 0x80;
    if (valid && want == 3) valid = !(c == 0xE0 && s[i + 1] < 0xA0) && !(c == 0xED && s[i + 1] >= 0xA0);
    if (valid && want == 4) valid = !(c == 0xF0 && s[i + 1] < 0x90) && !(c == 0xF4 && s[i + 1] >= 0x90);
    if (valid) {
      out.append(text, i, want);
      i += want;
    } else {
      out += "\xEF\xBF\xBD";
      ++i;
    }
  }
  return out + "\"";
}

}  // namespace rt
