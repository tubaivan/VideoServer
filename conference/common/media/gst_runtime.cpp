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

#include "gst_runtime.hpp"
#include "dtls_policy.hpp"

#include <gst/gst.h>

#include <condition_variable>
#include <cstdio>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace conf::media {

namespace {

struct InvokeData {
  std::function<void()> fn;
  std::shared_ptr<std::promise<void>> promise;
};

gboolean invoke_trampoline(gpointer data) {
  auto* d = static_cast<InvokeData*>(data);
  d->fn();
  if (d->promise) d->promise->set_value();
  return G_SOURCE_REMOVE;
}

void invoke_data_free(gpointer data) {
  delete static_cast<InvokeData*>(data);
}

}  // namespace

// Teardowns in flight (retire()). Shared with the teardown threads, which may
// outlive the runtime if a teardown never finishes.
struct GstRuntime::RetireState {
  struct Entry {
    std::string name;
    std::chrono::steady_clock::time_point start;
    std::chrono::steady_clock::time_point next_warn;
  };
  mutable std::mutex m;
  std::condition_variable cv;
  std::map<unsigned long long, Entry> running;
  unsigned long long next_id = 0;
  std::chrono::milliseconds warn{5000};
};

namespace {

using Clock = std::chrono::steady_clock;

long long secs(Clock::duration d) {
  return std::chrono::duration_cast<std::chrono::seconds>(d).count();
}

// Every second on the GLib thread: report teardowns that take too long.
gboolean retire_watchdog(gpointer data) {
  auto* st = static_cast<GstRuntime::RetireState*>(data);
  std::lock_guard<std::mutex> lk(st->m);
  const auto now = Clock::now();
  for (auto& [id, e] : st->running) {
    if (now < e.next_warn) continue;
    std::fprintf(stderr,
                 "[media] teardown of %s still running after %lld s (a "
                 "streaming thread is stuck; gdb: thread apply all bt)\n",
                 e.name.c_str(), secs(now - e.start));
    e.next_warn = now + st->warn;
  }
  return G_SOURCE_CONTINUE;
}

}  // namespace

GstRuntime::GstRuntime() : retire_(std::make_shared<RetireState>()) {
  // Media DTLS without elliptic curves; throws if the hook is not active.
  dtls_policy::install();
  gst_init(nullptr, nullptr);
  context_ = g_main_context_new();
  thread_ = std::thread([this] {
    g_main_context_push_thread_default(context_);
    // Drive the context with an explicit stop flag + g_main_context_iteration
    // rather than g_main_loop_run/quit: g_main_loop_quit is a no-op if it races
    // with g_main_loop_run's startup (before it sets is_running), which made a
    // quickly-created-then-destroyed runtime's thread loop forever. This form
    // is race-free: the flag is checked before every block, and wakeup() only
    // returns the (already-stopped) thread to the check.
    while (!stop_.load(std::memory_order_acquire)) {
      g_main_context_iteration(context_, TRUE);
    }
    g_main_context_pop_thread_default(context_);
  });
  watchdog_ = g_timeout_source_new(1000);
  g_source_set_callback(watchdog_, retire_watchdog, retire_.get(), nullptr);
  g_source_attach(watchdog_, context_);
}

GstRuntime::~GstRuntime() {
  // Let started teardowns finish (bounded: a stuck one is left behind; its
  // thread only touches the shared RetireState).
  {
    std::unique_lock<std::mutex> lk(retire_->m);
    if (!retire_->cv.wait_for(lk, std::chrono::seconds(10),
                              [&] { return retire_->running.empty(); })) {
      for (const auto& [id, e] : retire_->running)
        std::fprintf(stderr, "[media] shutdown: teardown of %s did not finish\n",
                     e.name.c_str());
    }
  }
  g_source_destroy(watchdog_);
  g_source_unref(watchdog_);
  stop_.store(true, std::memory_order_release);
  g_main_context_wakeup(context_);
  if (thread_.joinable()) thread_.join();
  g_main_context_unref(context_);
}

void GstRuntime::invoke(std::function<void()> fn) {
  // Already on the GLib thread (e.g. a signal handler): run inline, otherwise
  // posting-and-waiting would deadlock (the GLib thread can't process the
  // source while it is blocked in this call).
  if (g_main_context_is_owner(context_)) {
    fn();
    return;
  }
  // Shutting down (the GLib thread is gone or going): nobody would run the
  // source. Happens when ~GstRuntime drops a not-yet-run post() that holds
  // the last reference to a peer.
  if (stop_.load(std::memory_order_acquire) && !thread_.joinable()) {
    fn();
    return;
  }

  auto promise = std::make_shared<std::promise<void>>();
  auto future = promise->get_future();
  auto* d = new InvokeData{std::move(fn), std::move(promise)};

  GSource* src = g_idle_source_new();
  g_source_set_callback(src, invoke_trampoline, d, invoke_data_free);
  g_source_attach(src, context_);
  g_source_unref(src);

  future.wait();
}

void GstRuntime::post(std::function<void()> fn) {
  auto* d = new InvokeData{std::move(fn), nullptr};
  GSource* src = g_idle_source_new();
  g_source_set_callback(src, invoke_trampoline, d, invoke_data_free);
  g_source_attach(src, context_);
  g_source_unref(src);
}

void GstRuntime::retire(GstElement* pipeline) {
  if (!pipeline) return;
  unsigned long long id;
  {
    std::lock_guard<std::mutex> lk(retire_->m);
    id = retire_->next_id++;
    gchar* name = gst_object_get_name(GST_OBJECT(pipeline));
    const auto now = Clock::now();
    retire_->running[id] = {name ? name : "pipeline", now, now + retire_->warn};
    g_free(name);
  }
  std::thread([st = retire_, id, pipeline] {
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    std::lock_guard<std::mutex> lk(st->m);
    auto it = st->running.find(id);
    if (it != st->running.end()) {
      const auto took = Clock::now() - it->second.start;
      if (took >= st->warn)
        std::fprintf(stderr, "[media] teardown of %s finished after %lld s\n",
                     it->second.name.c_str(), secs(took));
      st->running.erase(it);
    }
    st->cv.notify_all();
  }).detach();
}

std::size_t GstRuntime::retiring() const {
  std::lock_guard<std::mutex> lk(retire_->m);
  return retire_->running.size();
}

void GstRuntime::set_retire_warn(std::chrono::milliseconds warn) {
  std::lock_guard<std::mutex> lk(retire_->m);
  retire_->warn = warn;
}

}  // namespace conf::media
