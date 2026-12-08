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

// Per-room mix-minus PCM mixer (the architecture's "shared PCM mixing"). Each
// participant registers an appsrc (send target) and feeds decoded PCM frames;
// the mixer sums the OTHER participants' latest frames with a saturating clip
// and pushes the result to each participant's appsrc.
//
// Participants are keyed by a stable string id (the control session id), so
// they can be added/removed dynamically as rooms gain and lose members.
//
// Emission is coalesced to the audio frame period (~20 ms): a full round of
// mixes is pushed at most once per period, regardless of how many participants'
// frames arrive in that window. This keeps the mixer O(N) (one mix per
// participant per round) instead of O(N^2) (re-mixing on every incoming frame).

#include <gst/gst.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace conf::media {

class PcmMixer {
 public:
  PcmMixer() = default;

  // Echo (self-test) mode: instead of the mix-minus, each participant gets
  // their own audio back after `delay_frames` frames (100 x 20 ms = 2 s);
  // silence while muted. Participants do not hear each other.
  explicit PcmMixer(bool echo, std::size_t delay_frames = 100)
      : echo_(echo), echo_delay_frames_(delay_frames) {}

  bool echo() const { return echo_; }

  // Register a participant's appsrc (the send target), keyed by `id`.
  void add_participant(const std::string& id, GstElement* appsrc);

  // Remove a participant (no-op if unknown). Its appsrc stops receiving mixes.
  void remove_participant(const std::string& id);

  // Mute/unmute a participant. A muted participant's audio is excluded from
  // everyone else's mix (others hear silence from them), but they still receive
  // a mix (they hear everyone else). No-op if unknown.
  void set_muted(const std::string& id, bool muted);

  // Handle an incoming decoded PCM frame from participant `id` (S16LE mono
  // 48 kHz). Mixes the OTHER participants' latest frames and pushes each mix.
  void on_pcm(const std::string& id, GstSample* sample);

  std::size_t participant_count() const;

 private:
  // Emit one mix per participant from the current `latest` snapshots.
  void emit_mixes(std::size_t n, GstClockTime pts);

  struct Participant {
    GstElement* appsrc = nullptr;
    std::vector<std::int16_t> latest;
    bool has_data = false;
    bool muted = false;
    std::deque<std::vector<std::int16_t>> echo_queue;  // echo mode only
  };

  void echo_frame(Participant& p, const std::int16_t* pcm, std::size_t n);

  bool echo_ = false;
  std::size_t echo_delay_frames_ = 100;

  mutable std::mutex mutex_;
  std::map<std::string, Participant> participants_;
  std::vector<std::int32_t> scratch_;  // reused sum accumulator (avoids per-call alloc)

  std::chrono::steady_clock::time_point last_emit_{};
  bool emitted_ = false;
};

}  // namespace conf::media
