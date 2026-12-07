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
