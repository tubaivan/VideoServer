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

// RoomCompositor: the per-room view encoded once and fanned out to viewers.
// A viewer here is appsrc(VP8) -> vp8dec -> appsink; screen frames come from a
// videotestsrc pipeline.
#include "media/gst_runtime.hpp"
#include "media/room_compositor.hpp"
#include "test_support.hpp"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <vector>
#include <mutex>
#include <memory>
#include <cstring>
#include <thread>

using conf::media::RoomCompositor;
using namespace std::chrono_literals;

namespace {

bool wait_for(const std::function<bool()>& pred,
              std::chrono::milliseconds timeout = 10s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(50ms);
  }
  return pred();
}

// Mean luma of an I420 sample (sampled every 4th pixel); -1 on error.
double luma(GstSample* s, int* w = nullptr, int* h = nullptr) {
  GstVideoInfo info;
  GstCaps* caps = gst_sample_get_caps(s);
  if (!caps || !gst_video_info_from_caps(&info, caps)) return -1;
  GstVideoFrame f;
  if (!gst_video_frame_map(&f, &info, gst_sample_get_buffer(s), GST_MAP_READ))
    return -1;
  const int fw = GST_VIDEO_FRAME_WIDTH(&f), fh = GST_VIDEO_FRAME_HEIGHT(&f);
  const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0);
  const auto* y = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 0));
  long long sum = 0, n = 0;
  for (int r = 0; r < fh; r += 4)
    for (int c = 0; c < fw; c += 4, ++n) sum += y[r * stride + c];
  gst_video_frame_unmap(&f);
  if (w) *w = fw;
  if (h) *h = fh;
  return n ? double(sum) / n : -1;
}

// appsrc (what the server's peer would be) -> decode -> appsink.
struct Viewer {
  GstElement* pipeline = nullptr;
  GstElement* src = nullptr;
  std::mutex mu;
  std::vector<guint8> yplane;  // last frame's Y plane (stride = width)
  std::atomic<long long> frames{0};
  std::atomic<double> y{-1};
  std::atomic<int> w{0}, h{0};

  Viewer() {
    const std::string desc =
        "appsrc name=src is-live=true format=time do-timestamp=true "
        "caps=video/x-vp8,width=" + std::to_string(RoomCompositor::kWidth) +
        ",height=" + std::to_string(RoomCompositor::kHeight) + ",framerate=" +
        std::to_string(RoomCompositor::kFps) + "/1 ! vp8dec ! videoconvert ! "
        "video/x-raw,format=I420 ! appsink name=sink emit-signals=true sync=false";
    pipeline = gst_parse_launch(desc.c_str(), nullptr);
    src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    g_signal_connect(sink, "new-sample", G_CALLBACK(on_sample), this);
    gst_object_unref(sink);
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
  }
  static GstFlowReturn on_sample(GstElement* s, gpointer d) {
    auto* v = static_cast<Viewer*>(d);
    GstSample* smp = gst_app_sink_pull_sample(GST_APP_SINK(s));
    int w = 0, h = 0;
    v->y = luma(smp, &w, &h);
    v->w = w;
    v->h = h;
    v->keep_plane(smp);
    ++v->frames;
    gst_sample_unref(smp);
    return GST_FLOW_OK;
  }
  void keep_plane(GstSample* s) {
    GstVideoInfo info;
    if (!gst_video_info_from_caps(&info, gst_sample_get_caps(s))) return;
    GstVideoFrame f;
    if (!gst_video_frame_map(&f, &info, gst_sample_get_buffer(s), GST_MAP_READ))
      return;
    const int fw = GST_VIDEO_FRAME_WIDTH(&f), fh = GST_VIDEO_FRAME_HEIGHT(&f);
    const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0);
    const auto* y = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 0));
    std::lock_guard<std::mutex> lk(mu);
    yplane.resize(static_cast<std::size_t>(fw) * fh);
    for (int r = 0; r < fh; ++r)
      std::memcpy(&yplane[static_cast<std::size_t>(r) * fw], y + r * stride, fw);
    gst_video_frame_unmap(&f);
  }
  // Mean luma of a rectangle of the last frame (view coordinates).
  double region(int x, int y, int w, int h) {
    std::lock_guard<std::mutex> lk(mu);
    const int W = RoomCompositor::kWidth;
    if (yplane.size() < static_cast<std::size_t>(W) * RoomCompositor::kHeight)
      return -1;
    long long sum = 0, n = 0;
    for (int r = y; r < y + h; r += 2)
      for (int c = x; c < x + w; c += 2, ++n) sum += yplane[r * W + c];
    return n ? double(sum) / n : -1;
  }
  ~Viewer() {
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(pipeline);
  }
};

// A participant's decoded screen: a test pattern at 640x480 (not the view
// size, so scaling is exercised), delivered via callback.
struct Screen {
  GstElement* pipeline = nullptr;
  std::function<void(GstSample*)> fn;
  explicit Screen(std::function<void(GstSample*)> f,
                  const char* pattern = "smpte")
      : fn(std::move(f)) {
    const std::string d =
        std::string("videotestsrc is-live=true pattern=") + pattern +
        " ! video/x-raw,format=I420,width=640,height=480,framerate=10/1 ! "
        "appsink name=sink emit-signals=true sync=false";
    pipeline = gst_parse_launch(d.c_str(), nullptr);
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    g_signal_connect(sink, "new-sample", G_CALLBACK(on_sample), this);
    gst_object_unref(sink);
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
  }
  static GstFlowReturn on_sample(GstElement* s, gpointer d) {
    GstSample* smp = gst_app_sink_pull_sample(GST_APP_SINK(s));
    static_cast<Screen*>(d)->fn(smp);
    gst_sample_unref(smp);
    return GST_FLOW_OK;
  }
  ~Screen() {
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
  }
};

}  // namespace

int main() {
  conf::media::GstRuntime rt;  // gst_init
  {
    RoomCompositor comp;
    Viewer v1;
    comp.add_viewer("v1", v1.src);

    // 1. Nobody presents: v1 decodes the black background at the view size.
    CHECK(wait_for([&] { return v1.frames > 5; }));
    CHECK_EQ(v1.w.load(), RoomCompositor::kWidth);
    CHECK_EQ(v1.h.load(), RoomCompositor::kHeight);
    CHECK(v1.y.load() < 25);

    // 2. Frames from someone who is not the presenter are ignored.
    Screen alice([&](GstSample* s) { comp.on_screen_frame("alice", s); });
    std::this_thread::sleep_for(800ms);
    CHECK(v1.y.load() < 25);

    // 3. Alice presents: her screen fills the view.
    comp.set_presenter("alice");
    CHECK(wait_for([&] { return v1.y.load() > 40; }));
    std::printf("presenting: luma %.1f\n", v1.y.load());

    // 4. A second viewer joining now gets the picture at once (keyframe).
    Viewer v2;
    comp.add_viewer("v2", v2.src);
    CHECK(wait_for([&] { return v2.frames > 0 && v2.y.load() > 40; }, 3s));
    CHECK_EQ(comp.viewer_count(), 2u);

    // 5. Alice stops: black again; removed viewers get nothing more.
    comp.set_presenter("");
    CHECK(wait_for([&] { return v1.y.load() < 25; }));
    comp.remove_viewer("v2");
    const long long v2_frames = v2.frames.load();
    std::this_thread::sleep_for(500ms);
    CHECK(v2.frames.load() <= v2_frames + 2);  // in flight at most
    CHECK(comp.frames_encoded() > 10);

    // --- Cameras -------------------------------------------------------------
    // Camera frames come from test pipelines: "a" white, "b" smpte bars.
    auto camera = [&](const std::string& id, const char* pattern) {
      return std::make_unique<Screen>(
          [&comp, id](GstSample* s) { comp.on_camera_frame(id, s); }, pattern);
    };
    comp.add_camera("a", "Alice");
    comp.add_camera("b", "Bob");
    auto cam_a = camera("a", "white");
    auto cam_b = camera("b", "smpte");
    std::this_thread::sleep_for(500ms);
    CHECK_EQ(comp.cameras_shown(), 0u);
    CHECK(v1.y.load() < 25);  // both off: nothing shown

    // 6. One camera on: it fills the view.
    comp.set_camera_on("a", true);
    CHECK(wait_for([&] { return v1.region(100, 100, 1080, 400) > 200; }));

    // 7. Two cameras: 2x1 grid, each 640x360 centered vertically.
    comp.set_camera_on("b", true);
    CHECK(wait_for([&] {
      return v1.region(80, 220, 480, 200) > 200 &&   // left cell: white
             v1.region(720, 220, 480, 200) > 60 &&   // right cell: bars
             v1.region(720, 220, 480, 200) < 200 &&
             v1.region(0, 0, 1280, 150) < 25;        // above the cells: black
    }));
    std::printf("grid: left %.0f right %.0f top %.0f\n",
                v1.region(80, 220, 480, 200), v1.region(720, 220, 480, 200),
                v1.region(0, 0, 1280, 150));

    // 8. Presenting with cameras on: screen on top, cameras in a bottom strip.
    comp.set_presenter("alice");  // alice's screen (smpte) still running
    CHECK(wait_for([&] {
      return v1.region(400, 100, 480, 300) > 60 &&   // screen area
             v1.region(400, 600, 200, 100) > 60;     // strip with cameras
    }));
    comp.set_presenter("");

    // 9. Turning a camera off and removing cameras keeps the view running.
    comp.set_camera_on("b", false);
    CHECK(wait_for([&] { return v1.region(100, 100, 1080, 400) > 200; }));
    comp.remove_camera("a");
    comp.remove_camera("b");
    const long long before = comp.frames_encoded();
    CHECK(wait_for([&] { return comp.frames_encoded() > before + 5; }, 3s));
    CHECK_EQ(comp.cameras_shown(), 0u);
    cam_a.reset();
    cam_b.reset();
    comp.remove_viewer("v1");
  }
  return test_support::finish();
}
