// Stands in for the header the Rust `cxx` crate generates. `video_encoder_factory.cpp` is compiled
// from `webrtc-sys` unchanged and only needs a vector type from it.
#pragma once

#include <string>
#include <vector>

namespace rust {
template <typename T>
using Vec = std::vector<T>;
using String = std::string;
}  // namespace rust
