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

// GstRuntime::retire: a pipeline whose streaming thread is stuck (here: a
// probe that sleeps 3 s) takes that long to stop. retire() must return at
// once, the GLib thread must stay free for other peers, and the teardown must
// still complete (and be reported while it runs).
#include "media/gst_runtime.hpp"
#include "test_support.hpp"

#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <thread>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

std::atomic<bool> g_stall{false};
std::atomic<bool> g_in_probe{false};

GstPadProbeReturn stall_probe(GstPad*, GstPadProbeInfo*, gpointer) {
  if (g_stall.exchange(false)) {
    g_in_probe = true;
    std::this_thread::sleep_for(3s);  // a streaming thread that hangs
  }
  return GST_PAD_PROBE_OK;
}

long long ms_since(Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t)
      .count();
}

}  // namespace

int main() {
  using namespace test_support;
  conf::media::GstRuntime rt;
  rt.set_retire_warn(1000ms);

  GstElement* pipeline = gst_parse_launch(
      "videotestsrc is-live=true ! video/x-raw,width=64,height=48 ! "
      "fakesink name=sink sync=false",
      nullptr);
  CHECK(pipeline != nullptr);
  GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
  GstPad* pad = gst_element_get_static_pad(sink, "sink");
  gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, stall_probe, nullptr,
                    nullptr);
  gst_object_unref(pad);
  gst_object_unref(sink);
  gst_element_set_state(pipeline, GST_STATE_PLAYING);
  gst_element_get_state(pipeline, nullptr, nullptr, 5 * GST_SECOND);

  g_stall = true;
  const auto t_wait = Clock::now();
  while (!g_in_probe && ms_since(t_wait) < 5000) std::this_thread::sleep_for(10ms);
  CHECK(g_in_probe.load());

  // retire returns at once and the GLib thread stays responsive.
  auto t0 = Clock::now();
  rt.retire(pipeline);
  CHECK(ms_since(t0) < 200);
  CHECK_EQ(rt.retiring(), 1u);
  t0 = Clock::now();
  rt.invoke([] {});
  CHECK(ms_since(t0) < 200);

  // The teardown finishes once the streaming thread returns (~3 s).
  t0 = Clock::now();
  while (rt.retiring() != 0 && ms_since(t0) < 8000)
    std::this_thread::sleep_for(20ms);
  CHECK_EQ(rt.retiring(), 0u);
  CHECK(ms_since(t_wait) >= 2000);  // it really was stuck

  return finish();
}
