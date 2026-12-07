#pragma once

// Length-prefixed frame codec for the control channel. See docs/protocol.md.
//
// Frame layout: 4-byte big-endian payload length, followed by the payload
// (UTF-8 JSON). The receiver is incremental and emits complete frames only.

#include "errors.hpp"
#include "protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace conf {

// Encode a payload as a 4-byte big-endian length prefix + payload.
// Throws ProtocolError if payload exceeds kMaxFrameSize.
std::string encode_frame(std::string_view payload);

// Incremental frame reader. Feed received bytes; complete frames are appended
// to `out` as payload strings (without the length prefix).
class FrameReader {
 public:
  explicit FrameReader(std::size_t max_frame_size = kMaxFrameSize);

  // Appends `data` to the internal buffer and extracts any complete frames.
  // Throws ProtocolError if a declared frame length exceeds max_frame_size.
  void consume(std::string_view data, std::vector<std::string>& out);

  bool idle() const { return buf_.empty(); }
  std::size_t buffered() const { return buf_.size(); }

 private:
  std::string buf_;
  std::size_t max_frame_size_;
};

}  // namespace conf
