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

// Unit tests for frame.hpp: length-prefix encoding and the incremental
// FrameReader (partial input, multiple frames, and size bounds).
#include "frame.hpp"
#include "test_support.hpp"

#include <string>
#include <string_view>
#include <vector>

int main() {
  using namespace conf;
  using namespace test_support;

  // encode_frame: empty payload
  {
    std::string f = encode_frame("");
    CHECK_EQ(f.size(), 4u);
    CHECK_EQ(static_cast<unsigned char>(f[0]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[1]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[2]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[3]), 0u);
  }

  // encode_frame: small payload -> big-endian length + bytes
  {
    std::string f = encode_frame("hello");
    CHECK_EQ(f.size(), 9u);
    CHECK_EQ(static_cast<unsigned char>(f[0]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[1]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[2]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[3]), 5u);
    CHECK_EQ(f.substr(4), "hello");
  }

  // encode_frame: 256 bytes -> prefix 00 00 01 00
  {
    std::string payload(256, 'x');
    std::string f = encode_frame(payload);
    CHECK_EQ(f.size(), 260u);
    CHECK_EQ(static_cast<unsigned char>(f[0]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[1]), 0u);
    CHECK_EQ(static_cast<unsigned char>(f[2]), 1u);
    CHECK_EQ(static_cast<unsigned char>(f[3]), 0u);
  }

  // encode_frame: oversize -> throws
  CHECK_THROWS_AS(encode_frame(std::string(kMaxFrameSize + 1, 'x')),
                  ProtocolError);

  // FrameReader: one frame in one shot
  {
    FrameReader r;
    std::vector<std::string> out;
    r.consume(encode_frame("abc"), out);
    CHECK_EQ(out.size(), 1u);
    CHECK_EQ(out[0], "abc");
    CHECK(r.idle());
  }

  // FrameReader: byte-by-byte feed
  {
    FrameReader r;
    std::vector<std::string> out;
    std::string f = encode_frame("hello world");
    for (char c : f) r.consume(std::string_view(&c, 1), out);
    CHECK_EQ(out.size(), 1u);
    CHECK_EQ(out[0], "hello world");
    CHECK(r.idle());
  }

  // FrameReader: two frames concatenated
  {
    FrameReader r;
    std::vector<std::string> out;
    std::string f = encode_frame("one") + encode_frame("two");
    r.consume(f, out);
    CHECK_EQ(out.size(), 2u);
    CHECK_EQ(out[0], "one");
    CHECK_EQ(out[1], "two");
  }

  // FrameReader: split across header and payload
  {
    FrameReader r;
    std::vector<std::string> out;
    std::string f = encode_frame("payload123");
    r.consume(std::string_view(f).substr(0, 2), out);  // partial header
    CHECK_EQ(out.size(), 0u);
    CHECK(!r.idle());
    r.consume(std::string_view(f).substr(2, 4), out);  // header + partial body
    CHECK_EQ(out.size(), 0u);
    r.consume(std::string_view(f).substr(6), out);     // rest
    CHECK_EQ(out.size(), 1u);
    CHECK_EQ(out[0], "payload123");
    CHECK(r.idle());
  }

  // FrameReader: empty consume yields nothing
  {
    FrameReader r;
    std::vector<std::string> out;
    r.consume("", out);
    CHECK_EQ(out.size(), 0u);
    CHECK(r.idle());
  }

  // FrameReader: declared length exceeds custom max -> throws
  {
    FrameReader r(16);
    std::vector<std::string> out;
    std::string header;
    header.push_back('\0');
    header.push_back('\0');
    header.push_back('\0');
    header.push_back(static_cast<char>(32));  // length 32 > max 16
    CHECK_THROWS_AS(r.consume(header, out), ProtocolError);
  }

  // FrameReader: exact max accepted, max+1 rejected
  {
    FrameReader r(16);
    std::vector<std::string> out;
    r.consume(encode_frame(std::string(16, 'y')), out);  // 16 <= 16
    CHECK_EQ(out.size(), 1u);

    FrameReader r2(16);
    std::vector<std::string> out2;
    std::string h;
    h.push_back('\0');
    h.push_back('\0');
    h.push_back('\0');
    h.push_back(static_cast<char>(17));  // length 17 > max 16
    CHECK_THROWS_AS(r2.consume(h, out2), ProtocolError);
  }

  // ProtocolError carries a message and derives from std::runtime_error
  {
    ProtocolError e("boom");
    CHECK(std::string(e.what()) == "boom");
    std::runtime_error& base = e;
    CHECK(std::string(base.what()) == "boom");
  }

  return finish();
}
