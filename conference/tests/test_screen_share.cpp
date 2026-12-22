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

// Screen sharing end to end through the real server: two clients in a room,
// each receiving the room view (m-line 1) and offering a screen stream
// (m-line 2). Only the holder of the presenter lease is shown; releasing it,
// or leaving, brings the empty view back.
#include "test_media_setup.hpp"

#include <gst/video/video.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

using namespace conf;
using namespace test_media;
using namespace std::chrono_literals;

namespace {

struct View {
  std::atomic<long long> frames{0};
  std::atomic<int> w{0}, h{0};
  std::atomic<double> y{-1};

  media::WebRtcPeer::VideoBufferFn fn() {
    return [this](GstSample* s) {
      GstVideoInfo info;
      GstCaps* caps = gst_sample_get_caps(s);
      if (!caps || !gst_video_info_from_caps(&info, caps)) return;
      GstVideoFrame f;
      if (!gst_video_frame_map(&f, &info, gst_sample_get_buffer(s), GST_MAP_READ))
        return;
      const int fw = GST_VIDEO_FRAME_WIDTH(&f), fh = GST_VIDEO_FRAME_HEIGHT(&f);
      const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0);
      const auto* p = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 0));
      long long sum = 0, n = 0;
      for (int r = 0; r < fh; r += 8)
        for (int c = 0; c < fw; c += 8, ++n) sum += p[r * stride + c];
      gst_video_frame_unmap(&f);
      w = fw;
      h = fh;
      y = n ? double(sum) / n : -1;
      ++frames;
    };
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

Message screen_msg(MessageType t) {
  Message m;
  m.type = t;
  m.payload = {{"room", "general"}};
  return m;
}

}  // namespace

int main() {
  using namespace test_support;
  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  CHECK(!schema.empty());
  Certs ck = make_cert();
  const std::string pin = spki_sha256_hex(ck.cert);
  const char* crt = "test_screen_share_server.crt";
  const char* keyfile = "test_screen_share_server.key";
  const char* db_path = "test_screen_share.db";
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

  // A second, distinct client for B (different certificate -> different id),
  // so the presenter rule is exercised between two *clients*.
  test_certs::Identity id_b;
  test_certs::make_identity(id_b, "test_screen_share_b");
  {
    conf::SqliteDb db(db_path);
    conf::Statement st(db,
        "INSERT INTO clients (network, cert_pin, enabled) "
        "VALUES ('127.0.0.1/32', ?1, 1);");
    st.bind(1, id_b.pin);
    st.exec();
  }
  ClientConfig cfg_b = cfg;
  cfg_b.client_cert_path = id_b.crt;
  cfg_b.client_key_path = id_b.key;

  View va, vb;
  auto video = [](View& v) {
    return [&v](ConferenceClient& c) {
      c.set_room_view_callback(v.fn());
      c.enable_screen_send();
    };
  };
  auto a = std::make_unique<MC>(cfg, "a", "silence", "general", video(va));
  MC b(cfg_b, "b", "silence", "general", video(vb));

  // 1. Both get the room view: 1280x720, empty (black) while nobody presents.
  CHECK(wait_for([&] { return va.frames > 5 && vb.frames > 5; }));
  CHECK_EQ(vb.w.load(), 1280);
  CHECK_EQ(vb.h.load(), 720);
  CHECK(vb.y.load() < 25);
  std::printf("empty view: a %lld frames, b %lld frames, luma %.1f\n",
              va.frames.load(), vb.frames.load(), vb.y.load());

  // 2. A's screen source alone shows nothing: no lease yet.
  a->c->set_screen_source("test");
  std::this_thread::sleep_for(1500ms);
  CHECK(vb.y.load() < 25);

  // 3. A gets the lease: everyone sees A's screen.
  a->send(screen_msg(MessageType::ScreenRequest));
  CHECK(wait_for([&] { return a->screen_grants.load() == 1; }));
  CHECK(wait_for([&] { return vb.y.load() > 40 && va.y.load() > 40; }));
  std::printf("a presents: b luma %.1f\n", vb.y.load());

  // 4. B cannot take it while A holds it.
  b.send(screen_msg(MessageType::ScreenRequest));
  CHECK(wait_for([&] { return b.errors.load() == 1; }));
  CHECK_EQ(b.screen_grants.load(), 0);

  // 5. A releases: empty again.
  a->send(screen_msg(MessageType::ScreenRelease));
  CHECK(wait_for([&] { return vb.y.load() < 25; }));

  // 6. B presents; then A leaves -> B's screen still shown to B.
  b.c->set_screen_source("test");
  b.send(screen_msg(MessageType::ScreenRequest));
  CHECK(wait_for([&] { return b.screen_grants.load() == 1; }));
  CHECK(wait_for([&] { return va.y.load() > 40; }));

  // 7. The presenter disconnecting clears the view for the others.
  b.c->set_screen_source("");
  a->c->set_screen_source("");
  b.close();
  // (B was the presenter: A, still in the room, must see the empty view.)
  CHECK(wait_for([&] { return va.y.load() < 25; }));

  a.reset();
  server.stop();
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);
  return finish();
}
