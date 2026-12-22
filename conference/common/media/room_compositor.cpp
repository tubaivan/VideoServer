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

#include "media/room_compositor.hpp"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace conf::media {

namespace {

std::string pipeline_description() {
  const std::string size = "width=" + std::to_string(RoomCompositor::kWidth) +
                           ",height=" + std::to_string(RoomCompositor::kHeight);
  const std::string raw = "video/x-raw,format=I420," + size +
                          ",pixel-aspect-ratio=1/1";
  const int bitrate = RoomCompositor::kWidth * RoomCompositor::kHeight *
                      RoomCompositor::kFps / 12;
  return
      // Output: compose -> encode once -> appsink (fanned out to viewers).
      "compositor name=comp background=black ! " + raw + ",framerate=" +
      std::to_string(RoomCompositor::kFps) + "/1 ! "
      "vp8enc name=enc deadline=1 cpu-used=8 threads=2 end-usage=cbr "
      "error-resilient=default target-bitrate=" + std::to_string(bitrate) +
      " keyframe-max-dist=" + std::to_string(RoomCompositor::kFps * 2) + " ! "
      "appsink name=out emit-signals=true sync=false max-buffers=8 drop=true "
      // Background: always running, so there is a picture (and a stream) even
      // when nobody presents.
      "videotestsrc is-live=true pattern=black ! " + raw + ",framerate=" +
      std::to_string(RoomCompositor::kFps) + "/1 ! comp.sink_0 "
      // Presenter's screen: any size in, fitted to the view (black borders).
      "appsrc name=screen is-live=true format=time do-timestamp=true ! "
      "queue leaky=downstream max-size-buffers=2 ! videoconvert ! "
      "videoscale add-borders=true ! " + raw + " ! comp.sink_1";
}

// A writable copy (shares the memory) without timestamps: the receiving
// appsrc (do-timestamp) stamps it with its own pipeline's running time.
GstBuffer* restamped(GstBuffer* b) {
  GstBuffer* c = gst_buffer_copy(b);
  GST_BUFFER_PTS(c) = GST_CLOCK_TIME_NONE;
  GST_BUFFER_DTS(c) = GST_CLOCK_TIME_NONE;
  return c;
}

}  // namespace

RoomCompositor::RoomCompositor() {
  GError* err = nullptr;
  pipeline_ = gst_parse_launch(pipeline_description().c_str(), &err);
  if (!pipeline_) {
    std::string msg = err ? err->message : "unknown error";
    if (err) g_error_free(err);
    throw std::runtime_error("room compositor: " + msg);
  }
  if (err) g_error_free(err);  // non-fatal warnings

  comp_ = gst_bin_get_by_name(GST_BIN(pipeline_), "comp");
  screen_pad_ = gst_element_get_static_pad(comp_, "sink_1");
  screen_src_ = gst_bin_get_by_name(GST_BIN(pipeline_), "screen");
  encoder_ = gst_bin_get_by_name(GST_BIN(pipeline_), "enc");
  if (screen_pad_) g_object_set(screen_pad_, "zorder", 1u, nullptr);
  show_screen(false);

  GstElement* out = gst_bin_get_by_name(GST_BIN(pipeline_), "out");
  g_signal_connect(out, "new-sample", G_CALLBACK(s_on_encoded), this);
  gst_object_unref(out);

  gst_element_set_state(pipeline_, GST_STATE_PLAYING);
}

RoomCompositor::~RoomCompositor() {
  // Stop streaming first: no callback runs after this.
  gst_element_set_state(pipeline_, GST_STATE_NULL);
  std::lock_guard<std::mutex> lk(mutex_);
  for (auto& [id, src] : viewers_) gst_object_unref(src);
  viewers_.clear();
  for (auto& c : cameras_) {
    if (c.pad) gst_object_unref(c.pad);
    if (c.src) gst_object_unref(c.src);
    if (c.overlay) gst_object_unref(c.overlay);
    if (c.caps) gst_caps_unref(c.caps);
  }
  cameras_.clear();
  if (comp_) gst_object_unref(comp_);
  if (last_keyframe_) gst_buffer_unref(last_keyframe_);
  if (screen_caps_) gst_caps_unref(screen_caps_);
  if (screen_pad_) gst_object_unref(screen_pad_);
  if (screen_src_) gst_object_unref(screen_src_);
  if (encoder_) gst_object_unref(encoder_);
  gst_object_unref(pipeline_);
}

void RoomCompositor::show_screen(bool visible) {
  if (screen_pad_)
    g_object_set(screen_pad_, "alpha", visible ? 1.0 : 0.0, nullptr);
}

void RoomCompositor::add_viewer(const std::string& id, GstElement* appsrc) {
  if (!appsrc) return;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = viewers_.find(id);
    if (it != viewers_.end()) gst_object_unref(it->second);
    viewers_[id] = GST_ELEMENT(gst_object_ref(appsrc));
    if (last_keyframe_)
      gst_app_src_push_buffer(GST_APP_SRC(appsrc), restamped(last_keyframe_));
  }
  // And a fresh keyframe soon, so the new viewer's picture is current.
  GstPad* src = gst_element_get_static_pad(encoder_, "src");
  gst_pad_send_event(src, gst_video_event_new_upstream_force_key_unit(
                              GST_CLOCK_TIME_NONE, TRUE, 0));
  gst_object_unref(src);
}

void RoomCompositor::remove_viewer(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = viewers_.find(id);
  if (it == viewers_.end()) return;
  gst_object_unref(it->second);
  viewers_.erase(it);
}

void RoomCompositor::on_screen_frame(const std::string& id, GstSample* sample) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (id.empty() || id != presenter_) return;  // only the presenter shows
    GstCaps* caps = gst_sample_get_caps(sample);
    if (caps && (!screen_caps_ || !gst_caps_is_equal(caps, screen_caps_))) {
      if (screen_caps_) gst_caps_unref(screen_caps_);
      screen_caps_ = gst_caps_copy(caps);
      gst_app_src_set_caps(GST_APP_SRC(screen_src_), screen_caps_);
    }
  }
  GstBuffer* buf = gst_sample_get_buffer(sample);
  if (buf) gst_app_src_push_buffer(GST_APP_SRC(screen_src_), restamped(buf));
}

void RoomCompositor::set_presenter(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  presenter_ = id;
  relayout_locked();
}

// --- cameras -------------------------------------------------------------------

RoomCompositor::Camera* RoomCompositor::find_camera_locked(const std::string& id) {
  for (auto& c : cameras_)
    if (c.id == id) return &c;
  return nullptr;
}

void RoomCompositor::add_camera(const std::string& id, const std::string& name) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (find_camera_locked(id)) return;
  }
  // Build and start the branch without the lock (see remove_camera: GStreamer
  // calls that may wait for streaming threads must not hold mutex_).
  Camera c;
  c.id = id;
  GstElement* src = gst_element_factory_make("appsrc", nullptr);
  GstElement* q = gst_element_factory_make("queue", nullptr);
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  GstElement* scale = gst_element_factory_make("videoscale", nullptr);
  GstElement* capf = gst_element_factory_make("capsfilter", nullptr);
  GstElement* text = gst_element_factory_make("textoverlay", nullptr);
  GstElement* conv2 = gst_element_factory_make("videoconvert", nullptr);
  if (!src || !q || !conv || !scale || !capf || !conv2) return;
  g_object_set(src, "is-live", TRUE, "format", GST_FORMAT_TIME,
               "do-timestamp", TRUE, nullptr);
  gst_util_set_object_arg(G_OBJECT(q), "leaky", "downstream");
  g_object_set(q, "max-size-buffers", 2u, nullptr);
  g_object_set(scale, "add-borders", TRUE, nullptr);
  GstCaps* caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, 640,
      "height", G_TYPE_INT, 360, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
      nullptr);
  g_object_set(capf, "caps", caps, nullptr);
  gst_caps_unref(caps);
  c.branch = {src, q, conv, scale, capf};
  if (text) {  // the name, bottom left (optional: needs the pango plugin)
    g_object_set(text, "text", name.c_str(), "font-desc", "Sans Bold 28",
                 "shaded-background", TRUE, nullptr);
    gst_util_set_object_arg(G_OBJECT(text), "valignment", "bottom");
    gst_util_set_object_arg(G_OBJECT(text), "halignment", "left");
    c.branch.push_back(text);
    c.overlay = GST_ELEMENT(gst_object_ref(text));
  }
  c.branch.push_back(conv2);
  for (GstElement* e : c.branch) gst_bin_add(GST_BIN(pipeline_), e);
  for (std::size_t i = 0; i + 1 < c.branch.size(); ++i)
    gst_element_link(c.branch[i], c.branch[i + 1]);
  c.pad = gst_element_request_pad_simple(comp_, "sink_%u");
  GstPad* out = gst_element_get_static_pad(conv2, "src");
  gst_pad_link(out, c.pad);
  gst_object_unref(out);
  g_object_set(c.pad, "alpha", 0.0, "zorder", 2u, nullptr);
  c.src = GST_ELEMENT(gst_object_ref(src));
  for (GstElement* e : c.branch) gst_element_sync_state_with_parent(e);
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!find_camera_locked(id)) {
      cameras_.push_back(std::move(c));
      relayout_locked();
      return;
    }
  }
  remove_branch(c);  // added meanwhile by another call: drop this one
}

void RoomCompositor::remove_branch(Camera& c) {
  for (GstElement* e : c.branch) gst_element_set_state(e, GST_STATE_NULL);
  GstPad* out = gst_element_get_static_pad(c.branch.back(), "src");
  gst_pad_unlink(out, c.pad);
  gst_object_unref(out);
  for (GstElement* e : c.branch) gst_bin_remove(GST_BIN(pipeline_), e);
  gst_element_release_request_pad(comp_, c.pad);
  gst_object_unref(c.pad);
  c.pad = nullptr;
  gst_object_unref(c.src);
  c.src = nullptr;
  if (c.overlay) gst_object_unref(c.overlay);
  c.overlay = nullptr;
  if (c.caps) gst_caps_unref(c.caps);
  c.caps = nullptr;
  c.branch.clear();
}

void RoomCompositor::remove_camera(const std::string& id) {
  // Take the camera out under the lock, stop its branch without it.
  // Stopping waits for the branch's streaming thread, which may be blocked in
  // the compositor's sink pad until the aggregator takes its buffer; the
  // aggregator's thread ends in on_encoded, which needs mutex_. Holding the
  // lock here deadlocked the room (tests/test_compositor_camera_teardown).
  Camera gone;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = std::find_if(cameras_.begin(), cameras_.end(),
                           [&](const Camera& c) { return c.id == id; });
    if (it == cameras_.end()) return;
    gone = std::move(*it);
    cameras_.erase(it);
    relayout_locked();
  }
  // on_camera_frame no longer finds it; a push already in flight holds its
  // own reference to the appsrc and gets FLUSHING.
  remove_branch(gone);
}

void RoomCompositor::set_camera_on(const std::string& id, bool on) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (Camera* c = find_camera_locked(id)) {
    c->on = on;
    relayout_locked();
  }
}

void RoomCompositor::set_name(const std::string& id, const std::string& name) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (Camera* c = find_camera_locked(id); c && c->overlay)
    g_object_set(c->overlay, "text", name.c_str(), nullptr);
}

void RoomCompositor::on_camera_frame(const std::string& id, GstSample* sample) {
  GstElement* src = nullptr;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    Camera* c = find_camera_locked(id);
    if (!c || !c->on) return;  // off: nothing shown, nothing pushed
    GstCaps* caps = gst_sample_get_caps(sample);
    if (caps && (!c->caps || !gst_caps_is_equal(caps, c->caps))) {
      if (c->caps) gst_caps_unref(c->caps);
      c->caps = gst_caps_copy(caps);
      gst_app_src_set_caps(GST_APP_SRC(c->src), c->caps);
    }
    src = GST_ELEMENT(gst_object_ref(c->src));
  }
  GstBuffer* buf = gst_sample_get_buffer(sample);
  if (buf) gst_app_src_push_buffer(GST_APP_SRC(src), restamped(buf));
  gst_object_unref(src);
}

std::size_t RoomCompositor::cameras_shown() const {
  std::lock_guard<std::mutex> lk(mutex_);
  std::size_t n = 0;
  for (const auto& c : cameras_) n += c.on ? 1 : 0;
  return n;
}

namespace {

struct Rect {
  int x, y, w, h;
};

// The largest 16:9 rectangle centered in `cell`.
Rect fit16x9(const Rect& cell) {
  int w = cell.w, h = cell.w * 9 / 16;
  if (h > cell.h) {
    h = cell.h;
    w = cell.h * 16 / 9;
  }
  return {cell.x + (cell.w - w) / 2, cell.y + (cell.h - h) / 2, w, h};
}

void place(GstPad* pad, const Rect& r, bool visible) {
  g_object_set(pad, "xpos", r.x, "ypos", r.y, "width", r.w, "height", r.h,
               "alpha", visible ? 1.0 : 0.0, nullptr);
}

}  // namespace

void RoomCompositor::relayout_locked() {
  std::vector<Camera*> shown;
  for (auto& c : cameras_)
    if (c.on) shown.push_back(&c);
  for (auto& c : cameras_)
    if (!c.on) place(c.pad, {0, 0, 16, 9}, false);
  const int n = static_cast<int>(shown.size());
  const bool presenting = !presenter_.empty();

  if (presenting) {
    // Screen on top, camera strip below (if any camera is on).
    const int strip = n > 0 ? kHeight / 5 : 0;  // 144
    place(screen_pad_, fit16x9({0, 0, kWidth, kHeight - strip}), true);
    if (n > 0) {
      const int tw = std::min(strip * 16 / 9, kWidth / n);
      const int x0 = (kWidth - tw * n) / 2;
      for (int i = 0; i < n; ++i)
        place(shown[i]->pad,
              fit16x9({x0 + i * tw, kHeight - strip, tw, strip}), true);
    }
    return;
  }
  place(screen_pad_, {0, 0, kWidth, kHeight}, false);
  if (n == 0) return;
  int cols = 1;
  while (cols * cols < n) ++cols;
  const int rows = (n + cols - 1) / cols;
  const int cw = kWidth / cols, ch = kHeight / rows;
  for (int i = 0; i < n; ++i) {
    const int r = i / cols, col = i % cols;
    // Center the last, incomplete row.
    const int in_row = (r == rows - 1) ? n - r * cols : cols;
    const int x0 = (kWidth - in_row * cw) / 2;
    place(shown[i]->pad, fit16x9({x0 + col * cw, r * ch, cw, ch}), true);
  }
}

std::string RoomCompositor::presenter() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return presenter_;
}

std::size_t RoomCompositor::viewer_count() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return viewers_.size();
}

long long RoomCompositor::frames_encoded() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return encoded_;
}

GstFlowReturn RoomCompositor::s_on_encoded(GstElement* sink, gpointer self) {
  GstSample* sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
  if (sample) {
    static_cast<RoomCompositor*>(self)->on_encoded(sample);
    gst_sample_unref(sample);
  }
  return GST_FLOW_OK;
}

void RoomCompositor::on_encoded(GstSample* sample) {
  GstBuffer* buf = gst_sample_get_buffer(sample);
  if (!buf) return;
  // Snapshot the viewers (each ref'd) under the lock, then push outside it.
  // gst_app_src_push_buffer can block on a viewer whose pipeline is stalled
  // (its appsrc has max-bytes set, e.g. after that client dropped), and
  // remove_viewer / remove_camera need the lock to tear down exactly that
  // viewer — holding it while pushing would deadlock the whole room.
  std::vector<GstElement*> targets;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    ++encoded_;
    if (!GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)) {
      if (last_keyframe_) gst_buffer_unref(last_keyframe_);
      last_keyframe_ = gst_buffer_ref(buf);
    }
    targets.reserve(viewers_.size());
    for (const auto& [id, src] : viewers_)
      targets.push_back(GST_ELEMENT(gst_object_ref(src)));
  }
  for (GstElement* src : targets) {
    gst_app_src_push_buffer(GST_APP_SRC(src), restamped(buf));
    gst_object_unref(src);
  }
}

}  // namespace conf::media
