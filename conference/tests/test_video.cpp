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

// M6 video spike: two in-process webrtcbin peers exchange a VP8 video stream
// (presenter sends videotestsrc, viewer decodes and counts frames). Verifies the
// video send/receive chains and offer/answer negotiation with a video m-line.
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

using namespace conf::media;
using namespace test_support;

int main() {
  GstRuntime rt;

  auto presenter = std::make_shared<WebRtcPeer>(rt);
  auto viewer = std::make_shared<WebRtcPeer>(rt);

  std::atomic<long long> frames{0};
  presenter->add_video_source("test");  // videotestsrc
  viewer->enable_video_receive([&](GstSample*) {
    frames.fetch_add(1, std::memory_order_relaxed);
  });

  // Wire SDP/ICE: presenter <-> viewer.
  presenter->set_on_sdp([&](const std::string& t, const std::string& s) {
    viewer->set_remote_description(t, s);
  });
  viewer->set_on_sdp([&](const std::string& t, const std::string& s) {
    presenter->set_remote_description(t, s);
  });
  presenter->set_on_ice([&](int m, const std::string& c) {
    viewer->add_ice_candidate(m, c);
  });
  viewer->set_on_ice([&](int m, const std::string& c) {
    presenter->add_ice_candidate(m, c);
  });

  presenter->create_offer();

  std::this_thread::sleep_for(std::chrono::seconds(6));

  std::printf("viewer received %lld frames\n", frames.load());
  CHECK(frames.load() > 0);

  return finish();
}
