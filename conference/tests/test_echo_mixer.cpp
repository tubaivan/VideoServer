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

// Echo (self-test) room mixer: each participant gets only their own audio
// back, delayed by a fixed number of frames, with silence during warm-up and
// while muted. No WebRTC: each participant's "send" appsrc feeds an appsink.
#include "media/gst_runtime.hpp"
#include "media/pcm_mixer.hpp"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using conf::media::PcmMixer;

namespace {

int failures = 0;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
      ++failures;                                                   \
    }                                                               \
  } while (0)

constexpr std::size_t kSamples = 960;  // 20 ms at 48 kHz

struct Endpoint {
  GstElement* pipeline = nullptr;
  GstElement* src = nullptr;
  GstElement* sink = nullptr;
};

Endpoint make_endpoint() {
  Endpoint e;
  e.pipeline = gst_parse_launch(
      "appsrc name=src is-live=true format=time do-timestamp=true "
      "caps=audio/x-raw,format=S16LE,rate=48000,channels=1,layout=interleaved "
      "! appsink name=sink sync=false",
      nullptr);
  e.src = gst_bin_get_by_name(GST_BIN(e.pipeline), "src");
  e.sink = gst_bin_get_by_name(GST_BIN(e.pipeline), "sink");
  gst_element_set_state(e.pipeline, GST_STATE_PLAYING);
  return e;
}

void destroy(Endpoint& e) {
  gst_element_set_state(e.pipeline, GST_STATE_NULL);
  gst_object_unref(e.src);
  gst_object_unref(e.sink);
  gst_object_unref(e.pipeline);
}

// A 20 ms frame whose samples all equal `value`.
GstSample* frame(std::int16_t value) {
  std::vector<std::int16_t> pcm(kSamples, value);
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, kSamples * 2, nullptr);
  gst_buffer_fill(buf, 0, pcm.data(), kSamples * 2);
  GstSample* s = gst_sample_new(buf, nullptr, nullptr, nullptr);
  gst_buffer_unref(buf);
  return s;
}

void feed(PcmMixer& m, const std::string& id, std::int16_t value) {
  GstSample* s = frame(value);
  m.on_pcm(id, s);
  gst_sample_unref(s);
}

// First sample value of the next frame the participant receives (-1 if none).
int next_value(Endpoint& e) {
  GstSample* s =
      gst_app_sink_try_pull_sample(GST_APP_SINK(e.sink), 2 * GST_SECOND);
  if (!s) return -1;
  GstBuffer* b = gst_sample_get_buffer(s);
  std::int16_t v = -1;
  gst_buffer_extract(b, 0, &v, 2);
  CHECK(gst_buffer_get_size(b) == kSamples * 2);
  gst_sample_unref(s);
  return v;
}

}  // namespace

int main() {
  conf::media::GstRuntime rt;  // gst_init

  // Manual clock: tick() is one 20 ms round. Input is queued; a participant
  // is consumed once PcmMixer::kPrefill frames are buffered.
  PcmMixer mixer(/*echo=*/true, /*delay_frames=*/3, PcmMixer::ManualClock{});
  CHECK(mixer.echo());
  Endpoint a = make_endpoint();
  Endpoint b = make_endpoint();
  mixer.add_participant("a", a.src);
  mixer.add_participant("b", b.src);

  // A sends 1..6, B sends 100..105 (interleaved): each hears only itself,
  // after 3 frames of silence.
  for (int i = 0; i < 6; ++i) {
    feed(mixer, "a", static_cast<std::int16_t>(1 + i));
    feed(mixer, "b", static_cast<std::int16_t>(100 + i));
  }
  for (int i = 0; i < 6; ++i) mixer.tick();
  const int expect_a[] = {0, 0, 0, 1, 2, 3};
  const int expect_b[] = {0, 0, 0, 100, 101, 102};
  for (int i = 0; i < 6; ++i) {
    int va = next_value(a), vb = next_value(b);
    if (va != expect_a[i] || vb != expect_b[i])
      std::printf("frame %d: a=%d (want %d) b=%d (want %d)\n", i, va,
                  expect_a[i], vb, expect_b[i]);
    CHECK(va == expect_a[i]);
    CHECK(vb == expect_b[i]);
  }

  // Muted: what A says while muted comes back as silence (after the delay).
  mixer.set_muted("a", true);
  for (int i = 0; i < 3; ++i) feed(mixer, "a", 50);
  for (int i = 0; i < 3; ++i) mixer.tick();
  mixer.set_muted("a", false);
  for (int i = 0; i < 3; ++i) feed(mixer, "a", 60);
  for (int i = 0; i < 3; ++i) mixer.tick();
  const int expect_a2[] = {4, 5, 6, 0, 0, 0};
  for (int i = 0; i < 6; ++i) CHECK(next_value(a) == expect_a2[i]);

  // Jitter: frames arriving in bursts and gaps (2, 0, 1, 0, 3 ...) still come
  // out one per tick, in order, with no loss and no repeats once the reserve
  // is reached; an underrun gives silence, not a repeated frame.
  {
    PcmMixer m(/*echo=*/true, /*delay_frames=*/0, PcmMixer::ManualClock{});
    Endpoint e = make_endpoint();
    m.add_participant("j", e.src);
    const int burst[] = {2, 0, 1, 0, 3, 0, 1, 1, 0, 2};  // 10 frames in 10 ticks
    int sent = 0;
    for (int t = 0; t < 10; ++t) {
      for (int k = 0; k < burst[t]; ++k) feed(m, "j", static_cast<std::int16_t>(++sent));
      m.tick();
    }
    for (int t = 0; t < 4; ++t) m.tick();  // drain
    std::vector<int> got;
    for (int t = 0; t < 14; ++t) got.push_back(next_value(e));
    std::vector<int> audio;
    for (int v : got) if (v > 0) audio.push_back(v);
    // In order, each once; the reserve may cut the tail at an underrun.
    for (std::size_t i = 1; i < audio.size(); ++i) CHECK(audio[i] == audio[i - 1] + 1);
    CHECK(audio.size() >= 8);
    CHECK(!audio.empty() && audio.front() == 1);
    m.remove_participant("j");
    destroy(e);
  }

  // A sender running fast: the queue stays bounded (oldest frames dropped).
  {
    PcmMixer m(/*echo=*/true, /*delay_frames=*/0, PcmMixer::ManualClock{});
    Endpoint e = make_endpoint();
    m.add_participant("f", e.src);
    for (int i = 0; i < 50; ++i) feed(m, "f", static_cast<std::int16_t>(i + 1));
    m.tick();
    const int first = next_value(e);
    // Only the newest kHigh frames were kept: 50 - kHigh + 1.
    CHECK(first == 50 - static_cast<int>(PcmMixer::kHigh) + 1);
    m.remove_participant("f");
    destroy(e);
  }

  mixer.remove_participant("a");
  mixer.remove_participant("b");
  destroy(a);
  destroy(b);

  if (failures) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all echo mixer checks passed\n");
  return 0;
}
