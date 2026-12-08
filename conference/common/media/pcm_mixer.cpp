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

namespace {
constexpr auto kMixPeriod = std::chrono::milliseconds(20);
}

void PcmMixer::add_participant(const std::string& id, GstElement* appsrc) {
  std::lock_guard<std::mutex> lk(mutex_);
  Participant p;
  p.appsrc = appsrc;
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
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = participants_.find(id);
  if (it == participants_.end()) return;

  GstBuffer* buf = gst_sample_get_buffer(sample);
  GstMapInfo map;
  if (!gst_buffer_map(buf, &map, GST_MAP_READ)) return;

  const std::int16_t* pcm = reinterpret_cast<const std::int16_t*>(map.data);
  std::size_t n = map.size / 2;
  GstClockTime pts = GST_BUFFER_PTS(buf);

  if (echo_) {
    echo_frame(it->second, pcm, n);
    gst_buffer_unmap(buf, &map);
    return;
  }

  // Store this participant's latest frame.
  Participant& p = it->second;
  p.latest.assign(pcm, pcm + n);
  p.has_data = true;
  gst_buffer_unmap(buf, &map);

  // Coalesce to the frame period: a full round of mixes is emitted at most
  // once per ~20 ms. Without this, every incoming frame re-mixed and pushed
  // N-1 buffers, so each participant's send chain re-encoded N-1 times per
  // round (O(N^2) total). Wall-clock throttling is robust to the slightly
  // different PTS origins of separate client pipelines.
  auto now = std::chrono::steady_clock::now();
  if (emitted_ && now - last_emit_ < kMixPeriod) return;
  last_emit_ = now;
  emitted_ = true;

  emit_mixes(n, pts);
}

void PcmMixer::echo_frame(Participant& p, const std::int16_t* pcm,
                          std::size_t n) {
  // Queue this frame (silence while muted); once the queue holds the delay,
  // send the oldest frame back to the same participant. One frame in, one
  // out, so the delay stays constant.
  if (p.muted)
    p.echo_queue.emplace_back(n, 0);
  else
    p.echo_queue.emplace_back(pcm, pcm + n);
  // Until the delay has filled, send silence so the stream flows from the
  // start (the send chain needs steady data).
  if (p.echo_queue.size() <= echo_delay_frames_) {
    GstBuffer* out = gst_buffer_new_allocate(nullptr, n * 2, nullptr);
    gst_buffer_memset(out, 0, 0, n * 2);
    GST_BUFFER_PTS(out) = GST_CLOCK_TIME_NONE;
    if (n > 0) GST_BUFFER_DURATION(out) = n * GST_SECOND / 48000;
    gst_app_src_push_buffer(GST_APP_SRC(p.appsrc), out);
    return;
  }
  while (p.echo_queue.size() > echo_delay_frames_) {
    const std::vector<std::int16_t>& f = p.echo_queue.front();
    GstBuffer* out = gst_buffer_new_allocate(nullptr, f.size() * 2, nullptr);
    gst_buffer_fill(out, 0, f.data(), f.size() * 2);
    GST_BUFFER_PTS(out) = GST_CLOCK_TIME_NONE;  // recipient appsrc stamps it
    if (!f.empty()) GST_BUFFER_DURATION(out) = f.size() * GST_SECOND / 48000;
    gst_app_src_push_buffer(GST_APP_SRC(p.appsrc), out);
    p.echo_queue.pop_front();
  }
}

void PcmMixer::emit_mixes(std::size_t n, GstClockTime pts) {
  // Sum of all non-muted participants with data, computed once. A muted
  // participant contributes silence to everyone else's mix.
  scratch_.assign(n, 0);
  for (const auto& [id, p] : participants_) {
    if (!p.has_data || p.muted) continue;
    std::size_t k = std::min(p.latest.size(), n);
    for (std::size_t i = 0; i < k; ++i) scratch_[i] += p.latest[i];
  }

  // Push one mix to each participant (everyone hears everyone else's
  // non-muted audio). The recipient's own contribution is subtracted only if
  // it was actually added (i.e. they are unmuted with data).
  for (const auto& [id, p] : participants_) {
    std::size_t k =
        (p.has_data && !p.muted) ? std::min(p.latest.size(), n) : 0;
    GstBuffer* out = gst_buffer_new_allocate(nullptr, n * 2, nullptr);
    GstMapInfo om;
    if (gst_buffer_map(out, &om, GST_MAP_WRITE)) {
      std::int16_t* dst = reinterpret_cast<std::int16_t*>(om.data);
      for (std::size_t i = 0; i < n; ++i) {
        std::int32_t v = scratch_[i] - (i < k ? p.latest[i] : 0);
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        dst[i] = static_cast<std::int16_t>(v);
      }
      gst_buffer_unmap(out, &om);
    }
    // No PTS: the recipient's appsrc (do-timestamp) stamps it with its own
    // pipeline's running time. `pts` comes from whichever participant's frame
    // triggered this round, and each participant's pipeline has its own time
    // origin (its join time), so copying it made the mixed stream jump back
    // and forth by the difference in join times: playback then stalled or
    // lagged by up to that much (observed: ~1 minute), or dropped audio.
    (void)pts;
    GST_BUFFER_PTS(out) = GST_CLOCK_TIME_NONE;
    if (n > 0) GST_BUFFER_DURATION(out) = n * GST_SECOND / 48000;
    gst_app_src_push_buffer(GST_APP_SRC(p.appsrc), out);
  }
}

}  // namespace conf::media
