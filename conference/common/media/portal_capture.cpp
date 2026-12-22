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

#include "portal_capture.hpp"

#ifndef _WIN32

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include <cstdio>
#include <string>
#include <unistd.h>

namespace conf::media {

namespace {

constexpr const char* kPortalBus = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kScreenCast = "org.freedesktop.portal.ScreenCast";
constexpr const char* kRequest = "org.freedesktop.portal.Request";
constexpr int kTimeoutMs = 30000;

// What a Request.Response signal carries: the reply code, the results, and the
// PipeWire fd from the message's Unix fd list.
struct Reply {
  std::string request_path;
  bool done = false;
  bool timed_out = false;
  guint32 code = 2;      // 0 = success, 1 = cancelled, 2 = other
  GVariant* results = nullptr;  // owned
  int fd = -1;           // dup'd PipeWire fd (-1 = none)

  ~Reply() {
    if (results) g_variant_unref(results);
    if (fd >= 0) ::close(fd);
  }
};

// Filter: capture the Request.Response for `request_path` (its fd list holds
// the PipeWire fd). Pass the message through either way.
GDBusMessage* reply_filter(GDBusConnection*, GDBusMessage* msg,
                           gboolean incoming, gpointer data) {
  if (!incoming) return msg;
  auto* reply = static_cast<Reply*>(data);
  if (g_strcmp0(g_dbus_message_get_interface(msg), kRequest) != 0) return msg;
  if (g_strcmp0(g_dbus_message_get_member(msg), "Response") != 0) return msg;
  if (g_strcmp0(g_dbus_message_get_path(msg), reply->request_path.c_str()) != 0)
    return msg;

  GVariant* body = g_dbus_message_get_body(msg);
  if (body) {
    g_variant_get(body, "(u@a{sv})", &reply->code, &reply->results);
  }
  if (GUnixFDList* fds = g_dbus_message_get_unix_fd_list(msg)) {
    GError* err = nullptr;
    const int fd = g_unix_fd_list_get(fds, 0, &err);
    if (fd >= 0) reply->fd = fd;
    else if (err) g_error_free(err);
  }
  reply->done = true;
  return msg;
}

gboolean timeout_cb(gpointer data) {
  auto* reply = static_cast<Reply*>(data);
  if (!reply->done) {
    reply->done = true;
    reply->timed_out = true;
  }
  return G_SOURCE_REMOVE;
}

// Block the calling (GLib) thread until the reply arrives or kTimeoutMs.
bool wait_reply(Reply& reply) {
  GSource* t = g_timeout_source_new(kTimeoutMs);
  g_source_set_callback(t, timeout_cb, &reply, nullptr);
  g_source_attach(t, nullptr);  // the thread-default context (GstRuntime's)
  g_source_unref(t);
  while (!reply.done) g_main_context_iteration(nullptr, TRUE);
  return !reply.timed_out;
}

GVariant* portal_call(GDBusConnection* bus, const char* method,
                      GVariant* params, const GVariantType* reply_type) {
  GError* err = nullptr;
  GVariant* r = g_dbus_connection_call_sync(
      bus, kPortalBus, kPortalPath, kScreenCast, method, params, reply_type,
      G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
  if (!r) {
    if (err) {
      g_printerr("portal %s: %s\n", method, err->message);
      g_error_free(err);
    }
    return nullptr;
  }
  return r;
}

guint32 node_id_from_results(GVariant* results) {
  if (!results) return 0;
  GVariant* streams =
      g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
  if (!streams) return 0;
  GVariantIter iter;
  g_variant_iter_init(&iter, streams);
  GVariant* stream = g_variant_iter_next_value(&iter);
  g_variant_unref(streams);
  if (!stream) return 0;
  guint32 id = 0;
  GVariant* props = nullptr;
  g_variant_get(stream, "(u@a{sv})", &id, &props);
  if (props) g_variant_unref(props);
  g_variant_unref(stream);
  return id;
}

// Wait for the Response of a request object; returns the request path (empty
// on failure). `code`/`fd`/`results` are filled via the filter.
std::string call_and_wait(GDBusConnection* bus, const char* method,
                          GVariant* params, guint32* code_out, int* fd_out,
                          GVariant** results_out) {
  GVariant* r = portal_call(bus, method, params, G_VARIANT_TYPE("(o)"));
  if (!r) return {};
  const char* p = nullptr;
  g_variant_get(r, "(&o)", &p);
  std::string req = p ? p : "";
  g_variant_unref(r);
  if (req.empty()) return {};

  Reply reply;
  reply.request_path = req;
  const guint fid =
      g_dbus_connection_add_filter(bus, reply_filter, &reply, nullptr);
  const bool ok = wait_reply(reply);
  g_dbus_connection_remove_filter(bus, fid);
  if (!ok) return {};  // timed out

  *code_out = reply.code;
  *fd_out = reply.fd;
  *results_out = reply.results;
  reply.fd = -1;         // stolen
  reply.results = nullptr;  // stolen
  return req;
}

}  // namespace

bool is_wayland_session() { return g_getenv("WAYLAND_DISPLAY") != nullptr; }

GstElement* make_wayland_screen_source() {
  GError* err = nullptr;
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!bus) {
    if (err) {
      g_printerr("portal: no session bus: %s\n", err->message);
      g_error_free(err);
    }
    return nullptr;
  }

  // 1. CreateSession -> session object path.
  std::string session;
  {
    GVariant* r = portal_call(bus, "CreateSession",
                              g_variant_new("(a{sv})",
                                            g_variant_new_array(
                                                G_VARIANT_TYPE("{sv}"),
                                                nullptr, 0)),
                              G_VARIANT_TYPE("(o)"));
    if (!r) { g_object_unref(bus); return nullptr; }
    const char* p = nullptr;
    g_variant_get(r, "(&o)", &p);
    session = p ? p : "";
    g_variant_unref(r);
  }
  if (session.empty()) { g_object_unref(bus); return nullptr; }

  // 2. SelectSources (type MONITOR) and wait for the user to approve.
  guint32 code = 0;
  {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "types", g_variant_new_uint32(1));
    g_variant_builder_add(&b, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    GVariant* opts = g_variant_builder_end(&b);
    int fd = -1;
    GVariant* results = nullptr;
    const std::string req = call_and_wait(
        bus, "SelectSources", g_variant_new("(o@a{sv})", session.c_str(), opts),
        &code, &fd, &results);
    if (results) g_variant_unref(results);
    if (fd >= 0) ::close(fd);
    if (req.empty() || code != 0) {
      g_printerr("portal: screen selection %s\n",
                 req.empty() ? "timed out" : (code == 1 ? "cancelled" : "failed"));
      g_object_unref(bus);
      return nullptr;
    }
  }

  // 3. Start the cast; the Response carries the stream + the PipeWire fd.
  guint32 node_id = 0;
  int pw_fd = -1;
  {
    int fd = -1;
    GVariant* results = nullptr;
    const std::string req = call_and_wait(
        bus, "Start",
        g_variant_new("(os@a{sv})", session.c_str(), "",
                      g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)),
        &code, &fd, &results);
    if (req.empty() || code != 0) {
      g_printerr("portal: screen cast %s\n",
                 req.empty() ? "timed out" : (code == 1 ? "cancelled" : "failed"));
      if (results) g_variant_unref(results);
      if (fd >= 0) ::close(fd);
      g_object_unref(bus);
      return nullptr;
    }
    node_id = node_id_from_results(results);
    pw_fd = fd;
    if (results) g_variant_unref(results);
  }
  g_object_unref(bus);

  if (node_id == 0 || pw_fd < 0) {
    g_printerr("portal: no PipeWire stream (node %u, fd %d)\n", node_id, pw_fd);
    if (pw_fd >= 0) ::close(pw_fd);
    return nullptr;
  }

  GstElement* src = gst_element_factory_make("pipewiresrc", nullptr);
  if (!src) {
    g_printerr("portal: pipewiresrc is not available\n");
    ::close(pw_fd);
    return nullptr;
  }
  const std::string path = std::to_string(node_id);
  g_object_set(src, "fd", pw_fd, "path", path.c_str(), "do-timestamp", TRUE,
               nullptr);
  return src;
}

}  // namespace conf::media

#else  // _WIN32

// No Wayland portal on Windows.
namespace conf::media {
bool is_wayland_session() { return false; }
GstElement* make_wayland_screen_source() { return nullptr; }
}  // namespace conf::media

#endif
