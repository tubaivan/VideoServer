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

// Integration test for the WebRtcPeer abstraction: two peers negotiate over a
// shared GstRuntime, DTLS-SRTP + ICE completes, and Opus flows from the offerer
// to the answerer (validating the M3 media path).
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

int main() {
  using namespace conf::media;
  using namespace test_support;

  GstRuntime rt;
  auto offerer = std::make_shared<WebRtcPeer>(rt);
  auto answerer = std::make_shared<WebRtcPeer>(rt);

  std::atomic<int> buffers{0};

  // Cross-wire SDP and ICE signaling between the two in-process peers.
  offerer->set_on_sdp([&](const std::string& type, const std::string& sdp) {
    answerer->set_remote_description(type, sdp);
  });
  answerer->set_on_sdp([&](const std::string& type, const std::string& sdp) {
    offerer->set_remote_description(type, sdp);
  });
  offerer->set_on_ice([&](int mline, const std::string& cand) {
    answerer->add_ice_candidate(mline, cand);
  });
  answerer->set_on_ice([&](int mline, const std::string& cand) {
    offerer->add_ice_candidate(mline, cand);
  });
  answerer->enable_audio_receive(
      [&](GstSample*) { buffers.fetch_add(1, std::memory_order_relaxed); });

  offerer->add_audio_source();
  offerer->create_offer();

  // Let negotiation + DTLS + media settle.
  std::this_thread::sleep_for(std::chrono::seconds(4));

  std::printf("answerer received %d audio buffers\n", buffers.load());
  CHECK(buffers.load() > 0);

  return finish();
}
