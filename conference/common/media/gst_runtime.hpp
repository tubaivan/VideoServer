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
#include <functional>
#include <thread>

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

  GMainContext* context() const { return context_; }

 private:
  GMainContext* context_ = nullptr;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace conf::media
