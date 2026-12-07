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

#include "frame.hpp"

namespace conf {

std::string encode_frame(std::string_view payload) {
  if (payload.size() > kMaxFrameSize)
    throw ProtocolError("frame too large: " + std::to_string(payload.size()));
  std::string out;
  out.reserve(4 + payload.size());
  std::uint32_t len = static_cast<std::uint32_t>(payload.size());
  out.push_back(static_cast<char>((len >> 24) & 0xff));
  out.push_back(static_cast<char>((len >> 16) & 0xff));
  out.push_back(static_cast<char>((len >> 8) & 0xff));
  out.push_back(static_cast<char>(len & 0xff));
  out.append(payload.data(), payload.size());
  return out;
}

FrameReader::FrameReader(std::size_t max_frame_size)
    : max_frame_size_(max_frame_size) {}

void FrameReader::consume(std::string_view data, std::vector<std::string>& out) {
  buf_.append(data.data(), data.size());
  for (;;) {
    if (buf_.size() < 4) return;
    std::uint32_t len =
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[0])) << 24) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[1])) << 16) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[2])) << 8) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[3])));
    if (len > max_frame_size_)
      throw ProtocolError("frame exceeds max size: " + std::to_string(len));
    if (buf_.size() < 4 + len) return;
    out.emplace_back(buf_.data() + 4, len);
    buf_.erase(0, 4 + len);
  }
}

}  // namespace conf
