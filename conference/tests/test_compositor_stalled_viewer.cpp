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

// Regression test: removing a viewer must not deadlock while the compositor's
// push to that viewer is blocked. A viewer whose appsrc has a full queue (its
// pipeline is stalled — e.g. the client dropped) blocks gst_app_src_push_buffer.
// on_encoded must not hold the compositor lock during that push, or the room
// can never tear the viewer down (and every later join hangs).
#include "media/gst_runtime.hpp"
#include "media/room_compositor.hpp"
#include "test_support.hpp"

#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>

using conf::media::RoomCompositor;
using namespace std::chrono_literals;

namespace {

bool wait_for(const std::function<bool()>& pred,
              std::chrono::milliseconds timeout = 10s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(20ms);
  }
  return pred();
}

// A viewer that never drains its appsrc: left in NULL state (no streaming
// task), so once its queue limit is reached gst_app_src_push_buffer blocks.
// drain() brings it to PLAYING so a blocked push can complete.
struct StalledViewer {
  GstElement* pipeline = nullptr;
  GstElement* src = nullptr;

  StalledViewer() {
    pipeline = gst_pipeline_new(nullptr);
    src = gst_element_factory_make("appsrc", nullptr);
    GstElement* sink = gst_element_factory_make("fakesink", nullptr);
    GstCaps* caps = gst_caps_new_empty_simple("video/x-vp8");
    // block=TRUE makes gst_app_src_push_buffer block once the queue is full
    // (the real room-view appsrc keeps max-bytes but not block, yet the
    // compositor must not hold its lock during a possibly-blocking push).
    g_object_set(src, "caps", caps, "block", TRUE, nullptr);
    gst_caps_unref(caps);
    gst_bin_add_many(GST_BIN(pipeline), src, sink, nullptr);
    gst_element_link(src, sink);
    // max-bytes left at 0 (unlimited) so add_viewer's keyframe goes through;
    // the queue limit is applied after registration via small_queue().
  }

  void small_queue() {
    g_object_set(src, "max-bytes", G_GUINT64_CONSTANT(1), nullptr);
  }

  void drain() { gst_element_set_state(pipeline, GST_STATE_PLAYING); }

  ~StalledViewer() {
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
  }
};

}  // namespace

int main() {
  using namespace test_support;
  conf::media::GstRuntime rt;  // gst_init

  {
    RoomCompositor comp;
    StalledViewer stalled;
    comp.add_viewer("stalled", stalled.src);

    // Wait until the compositor is definitely encoding (the queue is still
    // unlimited, so the mutex is free and this read cannot deadlock).
    CHECK(wait_for([&] { return comp.frames_encoded() >= 2; }, 5s));

    // Cap the queue to one byte: the compositor's next push blocks (nothing
    // drains the stalled appsrc), exactly like a dropped client's full queue.
    stalled.small_queue();
    std::this_thread::sleep_for(500ms);

    std::atomic<bool> removed{false};
    std::thread t([&] {
      comp.remove_viewer("stalled");
      removed.store(true, std::memory_order_release);
    });

    // Removing the stalled viewer must finish promptly, not wait behind the
    // blocked push (regression: on_encoded held the lock while pushing).
    CHECK(wait_for([&] { return removed.load(std::memory_order_acquire); }, 2s));

    // Unblock the in-flight push and confirm the compositor resumes encoding.
    stalled.drain();
    t.join();

    const long long before = comp.frames_encoded();
    CHECK(wait_for([&] { return comp.frames_encoded() > before + 3; }, 5s));
    CHECK_EQ(comp.viewer_count(), 0u);
  }

  return finish();
}
