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
// participant registers an appsrc (send target) and feeds decoded PCM (S16LE
// mono 48 kHz, any packet size); every 20 ms the mixer takes one frame from
// each participant and pushes each one the sum of the OTHER participants,
// with a saturating clip.
//
// The mixer has its own clock (a thread, kFrame = 20 ms). It used to emit
// when frames arrived, at most once per 20 ms by the wall clock, keeping only
// each participant's latest frame. With jittery input (a browser, Wi-Fi) that
// lost frames arriving < 20 ms apart, repeated stale ones when none came,
// and sent fewer than 50 frames/s: choppy audio. Now each participant has a
// FIFO with a jitter reserve: consumption starts once kPrefill frames are
// buffered, an underrun gives silence for that participant until the reserve
// is refilled, and above kHigh frames (a sender whose clock runs fast) the
// oldest frame is dropped, so the delay stays bounded.
//
// Participants are keyed by a stable string id (the control session id), so
// they can be added/removed dynamically as rooms gain and lose members.

#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace conf::media {

class PcmMixer {
 public:
  static constexpr std::size_t kFrame = 960;     // 20 ms at 48 kHz
  static constexpr std::size_t kPrefill = 3;     // frames before consuming (60 ms)
  static constexpr std::size_t kHigh = 6;        // above: drop the oldest frame

  // Echo (self-test) mode: instead of the mix-minus, each participant gets
  // their own audio back after `delay_frames` frames (100 x 20 ms = 2 s);
  // silence while muted. Participants do not hear each other.
  explicit PcmMixer(bool echo = false, std::size_t delay_frames = 100);

  // Tests: no clock thread; call tick() for each 20 ms round.
  struct ManualClock {};
  PcmMixer(bool echo, std::size_t delay_frames, ManualClock);

  ~PcmMixer();
  PcmMixer(const PcmMixer&) = delete;
  PcmMixer& operator=(const PcmMixer&) = delete;

  bool echo() const { return echo_; }

  // Register a participant's appsrc (the send target), keyed by `id`. Once its
  // first audio arrives it gets a frame every 20 ms (silence if nothing to hear).
  void add_participant(const std::string& id, GstElement* appsrc);

  // Remove a participant (no-op if unknown). Its appsrc stops receiving mixes.
  void remove_participant(const std::string& id);

  // Mute/unmute a participant. A muted participant's audio is excluded from
  // everyone else's mix (others hear silence from them), but they still receive
  // a mix (they hear everyone else). No-op if unknown.
  void set_muted(const std::string& id, bool muted);

  // Queue decoded PCM from participant `id` (S16LE mono 48 kHz).
  void on_pcm(const std::string& id, GstSample* sample);

  // One 20 ms round: take a frame from every participant, push the mixes.
  // Called by the clock thread (or by tests with ManualClock).
  void tick();

  std::size_t participant_count() const;

 private:
  struct Participant {
    GstElement* appsrc = nullptr;
    std::deque<std::int16_t> in;   // queued input samples
    bool primed = false;           // consuming (reserve reached)
    // First audio arrived, i.e. its media is up: only then does it get
    // frames (pushed earlier, they would queue in the not-yet-playing appsrc
    // and become a permanent delay).
    bool receiving = false;
    bool muted = false;
    std::vector<std::int16_t> frame;  // this round's frame (zeros if none)
    bool contributed = false;         // frame is real, unmuted audio
    std::deque<std::vector<std::int16_t>> echo_queue;  // echo mode only
  };

  void take_frame(Participant& p);
  static void push(GstElement* appsrc, const std::int16_t* pcm);
  void run_clock();

  bool echo_ = false;
  std::size_t echo_delay_frames_ = 100;

  mutable std::mutex mutex_;
  std::map<std::string, Participant> participants_;
  std::vector<std::int32_t> scratch_;  // reused sum accumulator
  std::vector<std::int16_t> out_;      // reused output frame
  std::vector<std::int16_t> silence_ = std::vector<std::int16_t>(kFrame, 0);

  std::atomic<bool> stop_{false};
  std::thread clock_;
};

}  // namespace conf::media
