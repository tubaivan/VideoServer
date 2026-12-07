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

// M6 SFU spike: relay the presenter's VP8 RTP through the server (server-in's
// decrypted RTP -> server-out's send pad) without re-encoding. 4 peers:
// presenter (client) -> server-in (relay source) -> server-out (relay sink) ->
// viewer (client).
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

  // The two relay peers (server-in, server-out) share one pipeline so their RTP
  // pads have a common grandparent and can be linked (SFU relay).
  GstElement* shared = gst_pipeline_new(nullptr);

  auto presenter = std::make_shared<WebRtcPeer>(rt);
  auto server_in = std::make_shared<WebRtcPeer>(rt, shared);
  auto server_out = std::make_shared<WebRtcPeer>(rt, shared);
  auto viewer = std::make_shared<WebRtcPeer>(rt);

  presenter->add_video_source("test");  // videotestsrc -> VP8

  std::atomic<long long> frames{0};
  viewer->enable_video_receive([&](GstSample*) {
    frames.fetch_add(1, std::memory_order_relaxed);
  });

  // server-out: request a send-side RTP pad before the offer so the SDP includes
  // the video send direction.
  GstPad* relay_sink = server_out->request_rtp_sink();

  // server-in: hand the incoming (decrypted) RTP pad to the relay, which links
  // it to server-out's send pad.
  server_in->set_on_rtp_pad([relay_sink](GstPad* pad, const std::string& media) {
    if (media == "video") {
      if (gst_pad_link(pad, relay_sink) != GST_PAD_LINK_OK) {
        std::fprintf(stderr, "[sfu] relay link FAILED\n");
      }
    }
  });

  // Session 1: presenter <-> server-in.
  presenter->set_on_sdp([&](const std::string& t, const std::string& s) {
    server_in->set_remote_description(t, s);
  });
  server_in->set_on_sdp([&](const std::string& t, const std::string& s) {
    presenter->set_remote_description(t, s);
  });
  presenter->set_on_ice([&](int m, const std::string& c) {
    server_in->add_ice_candidate(m, c);
  });
  server_in->set_on_ice([&](int m, const std::string& c) {
    presenter->add_ice_candidate(m, c);
  });

  // Session 2: server-out <-> viewer.
  server_out->set_on_sdp([&](const std::string& t, const std::string& s) {
    viewer->set_remote_description(t, s);
  });
  viewer->set_on_sdp([&](const std::string& t, const std::string& s) {
    server_out->set_remote_description(t, s);
  });
  server_out->set_on_ice([&](int m, const std::string& c) {
    viewer->add_ice_candidate(m, c);
  });
  viewer->set_on_ice([&](int m, const std::string& c) {
    server_out->add_ice_candidate(m, c);
  });

  // The relay peers don't own the shared pipeline, so bring it to PLAYING
  // explicitly before negotiation.
  gst_element_set_state(shared, GST_STATE_PLAYING);

  presenter->create_offer();
  server_out->create_offer();

  std::this_thread::sleep_for(std::chrono::seconds(6));

  std::printf("viewer received %lld frames\n", frames.load());
  CHECK(frames.load() > 0);

  gst_element_set_state(shared, GST_STATE_NULL);
  gst_object_unref(shared);
  return finish();
}
