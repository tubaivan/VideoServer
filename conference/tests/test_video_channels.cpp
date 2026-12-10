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

// Video channels: the fixed m-line layout of a conference peer connection,
// negotiated once, with the client's video source switched afterwards without
// renegotiation.
//
//   server (offerer)                      client (answerer)
//   m0 audio      sendrecv  <---------->  audio
//   m1 room view  sendonly  ----------->  set_video_receiver(1)
//   m2 screen     recvonly  <-----------  add_video_sender(2): black -> test
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"
#include "test_support.hpp"

#include <gst/video/video.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

using namespace conf::media;
using namespace std::chrono_literals;

namespace {

struct FrameStats {
  std::atomic<long long> frames{0};
  std::atomic<int> width{0}, height{0};
  std::atomic<double> luma{-1};  // mean Y of the last frame (16 = black)

  WebRtcPeer::VideoBufferFn fn() {
    return [this](GstSample* s) {
      GstVideoInfo info;
      GstCaps* caps = gst_sample_get_caps(s);
      if (!caps || !gst_video_info_from_caps(&info, caps)) return;
      GstVideoFrame frame;
      if (!gst_video_frame_map(&frame, &info, gst_sample_get_buffer(s),
                               GST_MAP_READ))
        return;
      const int w = GST_VIDEO_FRAME_WIDTH(&frame);
      const int h = GST_VIDEO_FRAME_HEIGHT(&frame);
      const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
      const auto* y =
          static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0));
      long long sum = 0;
      for (int r = 0; r < h; r += 4)
        for (int c = 0; c < w; c += 4) sum += y[r * stride + c];
      const long long n = static_cast<long long>((h + 3) / 4) * ((w + 3) / 4);
      gst_video_frame_unmap(&frame);
      width = w;
      height = h;
      luma = n ? static_cast<double>(sum) / n : 0;
      ++frames;
    };
  }
};

bool wait_for(const std::function<bool()>& pred,
              std::chrono::milliseconds timeout = 10s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(50ms);
  }
  return pred();
}

}  // namespace

int main() {
  GstRuntime rt;
  auto server = std::make_shared<WebRtcPeer>(rt);
  auto client = std::make_shared<WebRtcPeer>(rt);

  FrameStats room_view;  // at the client, m-line 1
  FrameStats screen;     // at the server, m-line 2
  FrameStats camera;     // at the server, m-line 3
  std::atomic<int> offers{0}, answers{0};

  // Server, in m-line order: audio, room view (sent), screen (received).
  server->add_audio_source("silence");
  server->add_video_sender(WebRtcPeer::kMlineRoomView, 320, 240, 10);
  server->set_video_source(WebRtcPeer::kMlineRoomView, "test");
  server->add_video_receive_channel(WebRtcPeer::kMlineScreen, screen.fn());
  server->add_video_receive_channel(WebRtcPeer::kMlineCamera, camera.fn());

  // Client: audio, receive the room view, send the screen (placeholder).
  client->add_audio_source("silence");
  client->set_video_receiver(WebRtcPeer::kMlineRoomView, room_view.fn());
  client->attach_video_sender(WebRtcPeer::kMlineScreen, 320, 240, 10);
  client->attach_video_sender(WebRtcPeer::kMlineCamera, 320, 180, 20);

  const bool debug = std::getenv("VC_DEBUG") != nullptr;
  server->set_on_sdp([&](const std::string& t, const std::string& s) {
    if (debug) std::fprintf(stderr, "=== server %s\n%s\n", t.c_str(), s.c_str());
    if (t == "offer") ++offers;
    client->set_remote_description(t, s);
  });
  client->set_on_sdp([&](const std::string& t, const std::string& s) {
    if (debug) std::fprintf(stderr, "=== client %s\n%s\n", t.c_str(), s.c_str());
    if (t == "answer") ++answers;
    server->set_remote_description(t, s);
  });
  server->set_on_ice([&](int m, const std::string& c) { client->add_ice_candidate(m, c); });
  client->set_on_ice([&](int m, const std::string& c) { server->add_ice_candidate(m, c); });

  server->create_offer();

  // 1. Room view reaches the client; the black placeholder reaches the server.
  CHECK(wait_for([&] { return room_view.frames > 5; }));
  CHECK(wait_for([&] { return screen.frames > 5; }));
  std::printf("room view: %lld frames %dx%d luma %.1f\n", room_view.frames.load(),
              room_view.width.load(), room_view.height.load(), room_view.luma.load());
  std::printf("screen (placeholder): %lld frames %dx%d luma %.1f\n",
              screen.frames.load(), screen.width.load(), screen.height.load(),
              screen.luma.load());
  CHECK_EQ(screen.width.load(), 320);
  CHECK_EQ(screen.height.load(), 240);
  CHECK(screen.luma.load() < 25);       // black
  CHECK(room_view.luma.load() > 40);    // test pattern

  // 2. Switch the client's screen source: the server sees it, no renegotiation.
  client->set_video_source(WebRtcPeer::kMlineScreen, "test");
  CHECK(wait_for([&] { return screen.luma.load() > 40; }));
  std::printf("screen (test): luma %.1f\n", screen.luma.load());

  // 3. And back to the placeholder.
  client->set_video_source(WebRtcPeer::kMlineScreen, "");
  CHECK(wait_for([&] { return screen.luma.load() < 25; }));
  std::printf("screen (placeholder again): luma %.1f\n", screen.luma.load());

  // 4. Switching again still works (source branch removed and re-added).
  client->set_video_source(WebRtcPeer::kMlineScreen, "test");
  CHECK(wait_for([&] { return screen.luma.load() > 40; }));

  // 5. Camera m-line: placeholder, then RTP input (an external sender of a
  //    white picture), VP8 and H.264 — the server's camera channel sees it.
  //    (4:3 into 16:9 adds black side bars: mean luma ~180, not 235.)
  CHECK(wait_for([&] { return camera.frames > 5; }));
  CHECK_EQ(camera.width.load(), 320);
  CHECK_EQ(camera.height.load(), 180);
  CHECK(camera.luma.load() < 25);
  const int port = 30000 + (::getpid() % 10000) * 2;
  auto rtp_sender = [&](const std::string& enc_pay) {
    const std::string d =
        "videotestsrc is-live=true pattern=white ! "
        "video/x-raw,width=320,height=240,framerate=20/1 ! " + enc_pay +
        " ! udpsink host=127.0.0.1 port=" + std::to_string(port);
    GstElement* p = gst_parse_launch(d.c_str(), nullptr);
    if (p) gst_element_set_state(p, GST_STATE_PLAYING);
    return p;
  };
  auto stop = [](GstElement* p) {
    if (!p) return;
    gst_element_set_state(p, GST_STATE_NULL);
    gst_object_unref(p);
  };
  {
    GstElement* tx = rtp_sender("vp8enc deadline=1 ! rtpvp8pay pt=96");
    CHECK(tx != nullptr);
    client->set_video_source(WebRtcPeer::kMlineCamera,
                             "rtp:" + std::to_string(port) + ":vp8");
    CHECK(wait_for([&] { return camera.luma.load() > 150; }));
    std::printf("camera (rtp vp8): luma %.1f\n", camera.luma.load());
    client->set_video_source(WebRtcPeer::kMlineCamera, "");
    CHECK(wait_for([&] { return camera.luma.load() < 25; }));
    stop(tx);
  }
  if (GstElementFactory* f = gst_element_factory_find("x264enc")) {
    gst_object_unref(f);
    GstElement* tx = rtp_sender(
        "x264enc tune=zerolatency speed-preset=ultrafast key-int-max=20 ! "
        "rtph264pay pt=96 config-interval=1");
    CHECK(tx != nullptr);
    client->set_video_source(WebRtcPeer::kMlineCamera,
                             "rtp:" + std::to_string(port) + ":h264");
    CHECK(wait_for([&] { return camera.luma.load() > 150; }));
    std::printf("camera (rtp h264): luma %.1f\n", camera.luma.load());
    client->set_video_source(WebRtcPeer::kMlineCamera, "");
    stop(tx);
  } else {
    std::printf("x264enc not available: H.264 RTP input not tested\n");
  }

  // Source strings.
  CHECK(WebRtcPeer::is_valid_video_source("v4l2:/dev/video0"));
  CHECK(WebRtcPeer::is_valid_video_source("rtp:5004"));
  CHECK(WebRtcPeer::is_valid_video_source("rtp:5004:jpeg"));
  CHECK(!WebRtcPeer::is_valid_video_source("rtp:0"));
  CHECK(!WebRtcPeer::is_valid_video_source("rtp:5004:mpeg2"));
  CHECK(!WebRtcPeer::is_valid_video_source("v4l2:"));
  CHECK(!WebRtcPeer::is_valid_video_source("webcam"));

  CHECK_EQ(offers.load(), 1);   // negotiated exactly once
  CHECK_EQ(answers.load(), 1);

  client.reset();
  server.reset();
  return test_support::finish();
}
