// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Ivan Stoev
//
// This file is part of VideoServer.
//
// VideoServer is free software: you can redistribute it and/or modify it under
// the terms of the GNU General Public License as published by the Free Software
// Foundation, either version 3 of the License, or (at your option) any later
// version.
//
// VideoServer is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with
// VideoServer. If not, see <https://www.gnu.org/licenses/>.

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
