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

// Cameras end to end through the real server: two clients send test cameras
// (m-line 3); the room view shows the cameras that are on, in a grid.
#include "test_media_setup.hpp"

#include <gst/video/video.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace conf;
using namespace test_media;
using namespace std::chrono_literals;

namespace {

constexpr int W = media::RoomCompositor::kWidth;
constexpr int H = media::RoomCompositor::kHeight;

// Keeps the last room-view frame's Y plane for region checks.
struct View {
  std::mutex mu;
  std::vector<guint8> y;
  std::atomic<long long> frames{0};

  media::WebRtcPeer::VideoBufferFn fn() {
    return [this](GstSample* s) {
      GstVideoInfo info;
      if (!gst_video_info_from_caps(&info, gst_sample_get_caps(s))) return;
      GstVideoFrame f;
      if (!gst_video_frame_map(&f, &info, gst_sample_get_buffer(s), GST_MAP_READ))
        return;
      if (GST_VIDEO_FRAME_WIDTH(&f) == W && GST_VIDEO_FRAME_HEIGHT(&f) == H) {
        const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0);
        const auto* p = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 0));
        std::lock_guard<std::mutex> lk(mu);
        y.resize(static_cast<std::size_t>(W) * H);
        for (int r = 0; r < H; ++r) std::memcpy(&y[r * W], p + r * stride, W);
      }
      gst_video_frame_unmap(&f);
      ++frames;
    };
  }
  double region(int x, int yy, int w, int h) {
    std::lock_guard<std::mutex> lk(mu);
    if (y.empty()) return -1;
    long long sum = 0, n = 0;
    for (int r = yy; r < yy + h; r += 2)
      for (int c = x; c < x + w; c += 2, ++n) sum += y[r * W + c];
    return n ? double(sum) / n : -1;
  }
};

bool wait_for(const std::function<bool()>& pred,
              std::chrono::milliseconds timeout = 15s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(50ms);
  }
  return pred();
}

Message camera_state(bool on) {
  Message m;
  m.type = MessageType::MediaState;
  m.payload = {{"camera", on}};
  return m;
}

}  // namespace

int main() {
  using namespace test_support;
  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  Certs ck = make_cert();
  const std::string pin = spki_sha256_hex(ck.cert);
  const char* crt = "test_camera_server.crt";
  const char* keyfile = "test_camera_server.key";
  const char* db_path = "test_camera.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  init_db(db_path, schema, {"general"});

  ServerSettings s;
  s.bind_ip = "127.0.0.1";
  s.control_port = 0;
  s.io_threads = 2;
  s.cert_path = crt;
  s.key_path = keyfile;
  ConferenceServer server(s, db_path);
  server.start();

  ClientConfig cfg;
  cfg.server_vpn_ip = "127.0.0.1";
  cfg.control_port = server.port();
  cfg.server_spki_sha256 = pin;
  cfg.client_cert_path = test_certs::shared_client().crt;
  cfg.client_key_path = test_certs::shared_client().key;

  View va, vb;
  auto setup = [](View& v, const char* source) {
    return [&v, source](ConferenceClient& c) {
      c.set_room_view_callback(v.fn());
      c.enable_camera_send();
      c.set_camera_source(source);
    };
  };
  MC a(cfg, "a", "silence", "general", setup(va, "test:white"));
  MC b(cfg, "b", "silence", "general", setup(vb, "test:smpte"));

  // 1. Cameras sending but not switched on: empty view.
  CHECK(wait_for([&] { return vb.frames > 5; }));
  std::this_thread::sleep_for(1s);
  CHECK(vb.region(0, 0, W, H) < 25);

  // 2. A switches on: A's camera fills everyone's view.
  a.send(camera_state(true));
  CHECK(wait_for([&] { return vb.region(100, 100, 1080, 400) > 200; }));

  // 3. B switches on: 2x1 grid (A left, B right), the same for both.
  b.send(camera_state(true));
  auto grid = [](View& v) {
    const double l = v.region(80, 220, 480, 200), r = v.region(720, 220, 480, 200);
    return l > 200 && r > 60 && r < 200;
  };
  CHECK(wait_for([&] { return grid(va) && grid(vb); }));
  std::printf("grid: left %.0f right %.0f\n", vb.region(80, 220, 480, 200),
              vb.region(720, 220, 480, 200));

  // 4. A switches its source off ("" = black) but leaves the camera "on":
  //    its cell goes dark; then turns the camera off: B alone fills the view.
  a.c->set_camera_source("");
  CHECK(wait_for([&] { return vb.region(80, 220, 480, 200) < 40; }));
  a.send(camera_state(false));
  CHECK(wait_for([&] {
    const double c = vb.region(100, 100, 1080, 400);
    return c > 60 && c < 200;  // B's bars fill the view
  }));

  // 5. A camera-only media.state must not unmute (fields are independent):
  //    nothing to assert on audio here beyond not crashing; covered by
  //    room_mute. B leaves: empty view for A.
  b.close();
  CHECK(wait_for([&] { return va.region(0, 0, W, H) < 25; }));

  a.close();
  server.stop();
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);
  return finish();
}
