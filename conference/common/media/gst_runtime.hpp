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

// A dedicated GLib main context + thread. GStreamer's webrtcbin and its signal
// callbacks run here; work from other threads (Asio control, etc.) is marshaled
// onto this thread via invoke()/post().

#include <glib.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>

typedef struct _GstElement GstElement;

namespace conf::media {

class GstRuntime {
 public:
  GstRuntime();
  ~GstRuntime();

  GstRuntime(const GstRuntime&) = delete;
  GstRuntime& operator=(const GstRuntime&) = delete;

  // Run `fn` on the GLib thread and block until it completes. Safe to call from
  // the GLib thread itself (runs inline).
  void invoke(std::function<void()> fn);

  // Post `fn` to the GLib thread without blocking.
  void post(std::function<void()> fn);

  // Stop `pipeline` (state NULL) and drop the caller's reference on a thread
  // of its own. Stopping waits for every streaming thread of the pipeline;
  // one that is stuck (e.g. waiting on a peer that stopped answering) must
  // not stall the GLib thread, which all peers share. A teardown that is still
  // running after retire_warn() is logged ("[media] teardown of <name> still
  // running after N s"), again every retire_warn().
  void retire(GstElement* pipeline);

  // Teardowns started by retire() that have not finished yet.
  std::size_t retiring() const;

  // Warning threshold for retire() (default 5 s; tests use less).
  void set_retire_warn(std::chrono::milliseconds warn);

  GMainContext* context() const { return context_; }

  struct RetireState;  // shared with the teardown threads

 private:
  GMainContext* context_ = nullptr;
  std::shared_ptr<RetireState> retire_;
  GSource* watchdog_ = nullptr;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace conf::media
