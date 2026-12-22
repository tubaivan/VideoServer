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

// Regression test: removing a camera while its frames stream must not
// deadlock the room compositor. Seen on the server: a participant with the
// camera on switched rooms; remove_camera held the compositor lock while
// stopping the camera branch, which waits for the branch's streaming thread,
// blocked in the compositor's sink pad until the aggregator takes its buffer
// — and the aggregator's thread was waiting for that lock in on_encoded. The
// room's video stopped for everyone and the connection never got its new
// media (no create_media after room.join).
#include "media/gst_runtime.hpp"
#include "media/room_compositor.hpp"
#include "test_support.hpp"

#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

using conf::media::RoomCompositor;
using namespace std::chrono_literals;

namespace {

GstSample* make_frame() {
  const int w = 640, h = 360;
  const gsize size = static_cast<gsize>(w) * h * 3 / 2;
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, size, nullptr);
  GstMapInfo m;
  gst_buffer_map(buf, &m, GST_MAP_WRITE);
  std::memset(m.data, 0x80, size);
  gst_buffer_unmap(buf, &m);
  GstCaps* caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, w,
      "height", G_TYPE_INT, h, "framerate", GST_TYPE_FRACTION, 30, 1, nullptr);
  GstSample* s = gst_sample_new(buf, caps, nullptr, nullptr);
  gst_buffer_unref(buf);
  gst_caps_unref(caps);
  return s;
}

}  // namespace

int main() {
  using namespace test_support;
  conf::media::GstRuntime rt;  // gst_init

  // A hang is the failure: report it and exit instead of waiting for ctest.
  std::atomic<bool> finished{false};
  std::thread watchdog([&] {
    for (int i = 0; i < 600 && !finished; ++i) std::this_thread::sleep_for(100ms);
    if (!finished) {
      std::fprintf(stderr, "FAIL: remove_camera deadlocked the compositor\n");
      std::fflush(stderr);
      std::_Exit(1);
    }
  });

  {
    RoomCompositor comp;
    // A viewer that drains (as a connected client does).
    GstElement* view = gst_parse_launch(
        "appsrc name=v is-live=true format=time ! fakesink sync=false", nullptr);
    GstElement* vsrc = gst_bin_get_by_name(GST_BIN(view), "v");
    gst_element_set_state(view, GST_STATE_PLAYING);
    comp.add_viewer("viewer", vsrc);

    GstSample* frame = make_frame();
    for (int round = 0; round < 40; ++round) {
      const std::string id = "cam" + std::to_string(round);
      comp.add_camera(id, "Camera");
      comp.set_camera_on(id, true);
      // Frames faster than the room view's rate, as from a real camera, so
      // the branch is usually blocked in the compositor's sink pad.
      std::atomic<bool> feeding{true};
      std::thread feeder([&] {
        while (feeding) {
          comp.on_camera_frame(id, frame);
          std::this_thread::sleep_for(5ms);
        }
      });
      std::this_thread::sleep_for(150ms);
      comp.remove_camera(id);  // the frames are still coming
      feeding = false;
      feeder.join();
    }
    gst_sample_unref(frame);

    // The compositor still runs.
    const long long before = comp.frames_encoded();
    std::this_thread::sleep_for(800ms);
    CHECK(comp.frames_encoded() > before);
    CHECK_EQ(comp.cameras_shown(), 0u);

    comp.remove_viewer("viewer");
    gst_element_set_state(view, GST_STATE_NULL);
    gst_object_unref(vsrc);
    gst_object_unref(view);
  }
  finished = true;
  watchdog.join();
  return finish();
}
