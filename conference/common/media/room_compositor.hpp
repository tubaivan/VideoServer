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

#pragma once

// Per-room video: the "room view" every participant receives.
//
// One pipeline per room composes the inputs into a single picture, encodes it
// once (VP8) and hands the encoded frames to every viewer's send appsrc
// (WebRtcPeer::add_encoded_video_sender). Like PcmMixer for audio, so a room
// costs one encode no matter how many people watch.
//
//   black background (live) -------------+
//   presenter's screen (appsrc, scaled) --+--> compositor -> vp8enc -> viewers
//
// Layout:
//   nobody presenting: the cameras that are on, in a grid (1, 2x1, 2x2, 3x2,
//     3x3, ...), each 16:9 in its cell, the participant's name at the bottom;
//   someone presenting: the screen on top (1024x576) and the cameras in a
//     strip below (up to 256x144 each).
// Cameras that are off (or never sent) are not shown.

#include <gst/gst.h>

#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace conf::media {

class RoomCompositor {
 public:
  static constexpr int kWidth = 1280;
  static constexpr int kHeight = 720;
  static constexpr int kFps = 10;

  RoomCompositor();
  ~RoomCompositor();
  RoomCompositor(const RoomCompositor&) = delete;
  RoomCompositor& operator=(const RoomCompositor&) = delete;

  // A viewer's send appsrc (caps video/x-vp8 kWidth x kHeight @ kFps). It gets
  // the latest keyframe at once (picture + caps before negotiation), then
  // every encoded frame. Remove it before the appsrc's pipeline is destroyed.
  void add_viewer(const std::string& id, GstElement* appsrc);
  void remove_viewer(const std::string& id);

  // A decoded screen frame (I420, any size) from participant `id`. Only the
  // current presenter's frames are shown.
  void on_screen_frame(const std::string& id, GstSample* sample);

  // Camera inputs (one per participant, in join order). A camera is shown
  // only while on. Remove before the participant's peer is destroyed.
  void add_camera(const std::string& id, const std::string& name);
  void remove_camera(const std::string& id);
  void set_camera_on(const std::string& id, bool on);
  void set_name(const std::string& id, const std::string& name);
  // A decoded camera frame (I420, any size) from participant `id`.
  void on_camera_frame(const std::string& id, GstSample* sample);
  std::size_t cameras_shown() const;

  // Who is presenting ("" = nobody).
  void set_presenter(const std::string& id);
  std::string presenter() const;

  std::size_t viewer_count() const;
  // Encoded frames produced so far (for tests / logs).
  long long frames_encoded() const;

 private:
  static GstFlowReturn s_on_encoded(GstElement* sink, gpointer self);
  void on_encoded(GstSample* sample);
  void show_screen(bool visible);

  struct Camera {
    std::string id;
    bool on = false;
    GstElement* src = nullptr;       // appsrc
    GstElement* overlay = nullptr;   // textoverlay (name)
    GstPad* pad = nullptr;           // compositor sink pad
    std::vector<GstElement*> branch;
    GstCaps* caps = nullptr;
  };
  Camera* find_camera_locked(const std::string& id);
  void relayout_locked();             // caller holds mutex_
  void remove_branch(Camera& c);      // caller must NOT hold mutex_

  GstElement* pipeline_ = nullptr;
  GstElement* screen_src_ = nullptr;   // appsrc for the presenter's frames
  GstPad* screen_pad_ = nullptr;       // its compositor sink pad
  GstElement* encoder_ = nullptr;

  mutable std::mutex mutex_;
  std::map<std::string, GstElement*> viewers_;  // id -> appsrc (ref held)
  GstBuffer* last_keyframe_ = nullptr;
  GstCaps* screen_caps_ = nullptr;     // caps last set on screen_src_
  std::string presenter_;
  GstElement* comp_ = nullptr;         // the compositor
  std::vector<Camera> cameras_;        // join order
  long long encoded_ = 0;
};

}  // namespace conf::media
