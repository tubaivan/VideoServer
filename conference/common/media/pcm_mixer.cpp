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

#include "pcm_mixer.hpp"

#include <gst/app/gstappsrc.h>

#include <algorithm>
#include <cstring>

namespace conf::media {

PcmMixer::PcmMixer(bool echo, std::size_t delay_frames)
    : PcmMixer(echo, delay_frames, ManualClock{}) {
  clock_ = std::thread([this] { run_clock(); });
}

PcmMixer::PcmMixer(bool echo, std::size_t delay_frames, ManualClock)
    : echo_(echo), echo_delay_frames_(delay_frames) {
  scratch_.resize(kFrame);
  out_.resize(kFrame);
}

PcmMixer::~PcmMixer() {
  stop_.store(true, std::memory_order_release);
  if (clock_.joinable()) clock_.join();
}

void PcmMixer::run_clock() {
  using Clock = std::chrono::steady_clock;
  constexpr auto kPeriod = std::chrono::milliseconds(20);
  auto next = Clock::now() + kPeriod;
  while (!stop_.load(std::memory_order_acquire)) {
    std::this_thread::sleep_until(next);
    tick();
    next += kPeriod;
    // Far behind (the machine stalled): resynchronize instead of bursting.
    if (Clock::now() - next > 5 * kPeriod) next = Clock::now() + kPeriod;
  }
}

void PcmMixer::add_participant(const std::string& id, GstElement* appsrc) {
  std::lock_guard<std::mutex> lk(mutex_);
  Participant p;
  p.appsrc = appsrc;
  p.frame.assign(kFrame, 0);
  participants_[id] = std::move(p);
}

void PcmMixer::remove_participant(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  participants_.erase(id);
}

void PcmMixer::set_muted(const std::string& id, bool muted) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = participants_.find(id);
  if (it != participants_.end()) it->second.muted = muted;
}

std::size_t PcmMixer::participant_count() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return participants_.size();
}

void PcmMixer::on_pcm(const std::string& id, GstSample* sample) {
  GstBuffer* buf = gst_sample_get_buffer(sample);
  GstMapInfo map;
  if (!buf || !gst_buffer_map(buf, &map, GST_MAP_READ)) return;
  const std::int16_t* pcm = reinterpret_cast<const std::int16_t*>(map.data);
  const std::size_t n = map.size / 2;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = participants_.find(id);
    if (it != participants_.end()) {
      Participant& p = it->second;
      p.receiving = true;
      p.in.insert(p.in.end(), pcm, pcm + n);
      // A sender whose clock runs fast (or a burst after a stall): keep the
      // delay bounded by dropping the oldest audio.
      while (p.in.size() > kHigh * kFrame) p.in.erase(p.in.begin(), p.in.begin() + kFrame);
    }
  }
  gst_buffer_unmap(buf, &map);
}

void PcmMixer::take_frame(Participant& p) {
  if (!p.primed && p.in.size() >= kPrefill * kFrame) p.primed = true;
  if (p.primed && p.in.size() >= kFrame) {
    std::copy(p.in.begin(), p.in.begin() + kFrame, p.frame.begin());
    p.in.erase(p.in.begin(), p.in.begin() + kFrame);
    p.contributed = !p.muted;
    if (p.muted) std::fill(p.frame.begin(), p.frame.end(), 0);
  } else {
    p.primed = false;  // underrun: silence until the reserve is back
    std::fill(p.frame.begin(), p.frame.end(), 0);
    p.contributed = false;
  }
}

void PcmMixer::push(GstElement* appsrc, const std::int16_t* pcm) {
  GstBuffer* out = gst_buffer_new_allocate(nullptr, kFrame * 2, nullptr);
  gst_buffer_fill(out, 0, pcm, kFrame * 2);
  // No PTS: the recipient's appsrc (do-timestamp) stamps it with its own
  // pipeline's running time (each participant's pipeline has its own origin).
  GST_BUFFER_PTS(out) = GST_CLOCK_TIME_NONE;
  GST_BUFFER_DURATION(out) = kFrame * GST_SECOND / 48000;
  gst_app_src_push_buffer(GST_APP_SRC(appsrc), out);
}

void PcmMixer::tick() {
  std::lock_guard<std::mutex> lk(mutex_);
  for (auto& [id, p] : participants_) take_frame(p);

  if (echo_) {
    // Each participant hears their own frames back after the delay.
    for (auto& [id, p] : participants_) {
      if (!p.receiving) continue;
      p.echo_queue.push_back(p.frame);
      if (p.echo_queue.size() <= echo_delay_frames_) {
        push(p.appsrc, silence_.data());
        continue;
      }
      push(p.appsrc, p.echo_queue.front().data());
      p.echo_queue.pop_front();
    }
    return;
  }

  // Mix-minus: the sum once, then each recipient's own frame subtracted.
  std::fill(scratch_.begin(), scratch_.end(), 0);
  for (const auto& [id, p] : participants_)
    if (p.contributed)
      for (std::size_t i = 0; i < kFrame; ++i) scratch_[i] += p.frame[i];
  for (const auto& [id, p] : participants_) {
    if (!p.receiving) continue;
    for (std::size_t i = 0; i < kFrame; ++i) {
      std::int32_t v = scratch_[i] - (p.contributed ? p.frame[i] : 0);
      if (v > 32767) v = 32767;
      else if (v < -32768) v = -32768;
      out_[i] = static_cast<std::int16_t>(v);
    }
    push(p.appsrc, out_.data());
  }
}

}  // namespace conf::media
