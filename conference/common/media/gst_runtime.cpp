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

#include <future>
#include <memory>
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

GstRuntime::GstRuntime() {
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
}

GstRuntime::~GstRuntime() {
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

}  // namespace conf::media
