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

#include "chat_client.hpp"

#include "socket_compat.hpp"
#include "tls.hpp"

#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <strophe.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

namespace conf {

namespace {

constexpr const char* kNsMuc = "http://jabber.org/protocol/muc";
constexpr const char* kNsMucUser = "http://jabber.org/protocol/muc#user";
constexpr const char* kNsDelay = "urn:xmpp:delay";
constexpr const char* kNsStanzas = "urn:ietf:params:xml:ns:xmpp-stanzas";
constexpr const char* kNsMucOwner = "http://jabber.org/protocol/muc#owner";
constexpr const char* kNsData = "jabber:x:data";
constexpr int kHistoryStanzas = 50;
constexpr int kReconnectSeconds = 3;

std::once_flag g_init_once;

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// "room@muc/nick" -> ("room@muc", "nick").
std::pair<std::string, std::string> split_jid(const char* jid) {
  std::string s = jid ? jid : "";
  std::size_t slash = s.find('/');
  if (slash == std::string::npos) return {s, ""};
  return {s.substr(0, slash), s.substr(slash + 1)};
}

std::string text_of(xmpp_ctx_t* ctx, xmpp_stanza_t* st) {
  if (!st) return {};
  char* t = xmpp_stanza_get_text(st);
  if (!t) return {};
  std::string s = t;
  xmpp_free(ctx, t);
  return s;
}

bool has_status(xmpp_stanza_t* x, const char* code) {
  if (!x) return false;
  for (xmpp_stanza_t* c = xmpp_stanza_get_children(x); c;
       c = xmpp_stanza_get_next(c)) {
    const char* name = xmpp_stanza_get_name(c);
    const char* v = xmpp_stanza_get_attribute(c, "code");
    if (name && v && std::string(name) == "status" && std::string(v) == code)
      return true;
  }
  return false;
}

}  // namespace

std::string spki_sha256_hex_from_pem_data(const std::string& pem) {
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (!bio) return {};
  X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (!cert) return {};
  std::string pin;
  try {
    pin = spki_sha256_hex(cert);
  } catch (...) {
    pin.clear();
  }
  X509_free(cert);
  return pin;
}

// State of one connection attempt; lives on the chat thread only.
struct ChatClient::Impl {
  ChatClient* self = nullptr;
  xmpp_ctx_t* ctx = nullptr;
  xmpp_conn_t* conn = nullptr;
  bool connected = false;
  bool done = false;           // disconnected / failed
  std::string detail;          // why it ended
  std::string pin_error;       // certificate pin mismatch (fail closed)

  std::string room;            // current room (bare name) when joined/joining
  std::string room_jid;        // room@muc
  std::string nick;            // nick requested / confirmed in the room
  int nick_attempt = 1;
  bool joined = false;
  std::map<std::string, bool> occupants;
  std::function<void()> on_connected_fn;

  const std::string& self_pin() const { return self->settings_.pin; }
  void on_connected() {
    if (on_connected_fn) on_connected_fn();
  }

  std::string room_jid_for(const std::string& r) const {
    return r + "@" + self->settings_.muc;
  }

  void send(xmpp_stanza_t* st) {
    xmpp_send(conn, st);
    xmpp_stanza_release(st);
  }

  void report_occupants() {
    if (!self->cb_.on_occupants) return;
    std::vector<std::string> nicks;
    for (const auto& [n, present] : occupants)
      if (present) nicks.push_back(n);
    self->cb_.on_occupants(room, nicks);
  }

  void send_join() {
    xmpp_stanza_t* p = xmpp_presence_new(ctx);
    xmpp_stanza_set_to(p, (room_jid + "/" + nick).c_str());
    xmpp_stanza_t* x = xmpp_stanza_new(ctx);
    xmpp_stanza_set_name(x, "x");
    xmpp_stanza_set_ns(x, kNsMuc);
    xmpp_stanza_t* h = xmpp_stanza_new(ctx);
    xmpp_stanza_set_name(h, "history");
    xmpp_stanza_set_attribute(h, "maxstanzas",
                              std::to_string(kHistoryStanzas).c_str());
    xmpp_stanza_add_child(x, h);
    xmpp_stanza_release(h);
    xmpp_stanza_add_child(p, x);
    xmpp_stanza_release(x);
    send(p);
  }

  void join(const std::string& r) {
    if (joined || !room_jid.empty()) leave();
    room = r;
    room_jid = room_jid_for(r);
    nick = self->settings_.nick.empty() ? "guest" : self->settings_.nick;
    nick_attempt = 1;
    joined = false;
    occupants.clear();
    send_join();
  }

  void leave() {
    if (room_jid.empty()) return;
    xmpp_stanza_t* p = xmpp_presence_new(ctx);
    xmpp_stanza_set_to(p, (room_jid + "/" + nick).c_str());
    xmpp_stanza_set_type(p, "unavailable");
    send(p);
    const std::string old = room;
    const bool was_joined = joined;
    room.clear();
    room_jid.clear();
    joined = false;
    occupants.clear();
    if (was_joined && self->cb_.on_left) self->cb_.on_left(old);
  }

  void change_nick(const std::string& n) {
    if (n.empty()) return;
    if (room_jid.empty()) return;  // used on the next join
    nick = n;
    nick_attempt = 1;
    xmpp_stanza_t* p = xmpp_presence_new(ctx);
    xmpp_stanza_set_to(p, (room_jid + "/" + nick).c_str());
    send(p);
  }

  void send_message(const std::string& to, const char* type,
                    const std::string& body, bool muc_private) {
    xmpp_stanza_t* m = xmpp_message_new(ctx, type, to.c_str(), nullptr);
    xmpp_message_set_body(m, body.c_str());
    if (muc_private) {
      xmpp_stanza_t* x = xmpp_stanza_new(ctx);
      xmpp_stanza_set_name(x, "x");
      xmpp_stanza_set_ns(x, kNsMucUser);
      xmpp_stanza_add_child(m, x);
      xmpp_stanza_release(x);
    }
    send(m);
  }

  // --- incoming --------------------------------------------------------------

  void on_presence(xmpp_stanza_t* st) {
    auto [bare, from_nick] = split_jid(xmpp_stanza_get_from(st));
    if (room_jid.empty() || bare != room_jid || from_nick.empty()) return;
    const char* type = xmpp_stanza_get_type(st);
    const std::string t = type ? type : "";
    xmpp_stanza_t* x = xmpp_stanza_get_child_by_name_and_ns(st, "x", kNsMucUser);

    if (t == "error") {
      xmpp_stanza_t* err = xmpp_stanza_get_child_by_name(st, "error");
      const bool conflict =
          err && xmpp_stanza_get_child_by_name_and_ns(err, "conflict",
                                                       kNsStanzas);
      if (conflict && !joined && nick_attempt < 20) {
        // Nick taken: try "name (2)", "name (3)", ...
        ++nick_attempt;
        const std::string base =
            self->settings_.nick.empty() ? "guest" : self->settings_.nick;
        nick = base + " (" + std::to_string(nick_attempt) + ")";
        send_join();
        return;
      }
      if (self->cb_.on_error)
        self->cb_.on_error("cannot join chat room " + room + ": " +
                           (conflict ? "nickname in use" : "error"));
      if (!joined) {
        room.clear();
        room_jid.clear();
      }
      return;
    }

    const bool is_self = has_status(x, "110") || from_nick == nick;
    if (t == "unavailable") {
      if (is_self && !has_status(x, "303")) {  // 303 = nick change
        const std::string old = room;
        room.clear();
        room_jid.clear();
        joined = false;
        occupants.clear();
        if (self->cb_.on_left) self->cb_.on_left(old);
        return;
      }
      occupants.erase(from_nick);
      if (joined) report_occupants();
      return;
    }

    occupants[from_nick] = true;
    if (is_self && has_status(x, "201")) {
      // We created the room: accept the default configuration ("instant
      // room", XEP-0045 10.1.2) so it is not left locked for others.
      xmpp_stanza_t* iq = xmpp_iq_new(ctx, "set", "instant1");
      xmpp_stanza_set_to(iq, room_jid.c_str());
      xmpp_stanza_t* q = xmpp_stanza_new(ctx);
      xmpp_stanza_set_name(q, "query");
      xmpp_stanza_set_ns(q, kNsMucOwner);
      xmpp_stanza_t* form = xmpp_stanza_new(ctx);
      xmpp_stanza_set_name(form, "x");
      xmpp_stanza_set_ns(form, kNsData);
      xmpp_stanza_set_type(form, "submit");
      xmpp_stanza_add_child(q, form);
      xmpp_stanza_release(form);
      xmpp_stanza_add_child(iq, q);
      xmpp_stanza_release(q);
      send(iq);
    }
    if (is_self) {
      nick = from_nick;  // the service may have changed it (status 210)
      if (!joined) {
        joined = true;
        if (self->cb_.on_joined) self->cb_.on_joined(room, nick);
      }
    }
    if (joined) report_occupants();
  }

  void on_message(xmpp_stanza_t* st) {
    const char* type_c = xmpp_stanza_get_type(st);
    const std::string type = type_c ? type_c : "normal";
    auto [bare, from_nick] = split_jid(xmpp_stanza_get_from(st));
    if (room_jid.empty() || bare != room_jid) return;

    if (type == "error") {
      if (self->cb_.on_error) self->cb_.on_error("message not delivered");
      return;
    }
    xmpp_stanza_t* body_st = xmpp_stanza_get_child_by_name(st, "body");
    if (!body_st) return;  // subject, chat states, ...
    ChatMessage m;
    m.room = room;
    m.body = text_of(ctx, body_st);
    m.from = from_nick;
    if (xmpp_stanza_t* d =
            xmpp_stanza_get_child_by_name_and_ns(st, "delay", kNsDelay)) {
      const char* stamp = xmpp_stanza_get_attribute(d, "stamp");
      m.stamp = stamp ? stamp : "";
      m.history = true;
    }
    if (type == "groupchat") {
      if (from_nick.empty()) return;  // room status messages
      m.self = from_nick == nick;
    } else {
      if (from_nick.empty()) return;
      m.is_private = true;
      m.to = nick;
    }
    if (self->cb_.on_message) self->cb_.on_message(m);
  }
};

namespace {

thread_local ChatClient::Impl* t_impl = nullptr;

int certfail_handler(const xmpp_tlscert_t* cert, const char* const /*err*/) {
  ChatClient::Impl* impl = t_impl;
  if (!impl) return 0;
  const char* pem = xmpp_tlscert_get_pem(cert);
  const std::string got = pem ? spki_sha256_hex_from_pem_data(pem) : "";
  const std::string want = lower(normalize_pin(impl->self_pin()));
  if (!got.empty() && got == want) return 1;
  impl->pin_error = "chat server certificate does not match the pinned key";
  return 0;
}

int presence_handler(xmpp_conn_t*, xmpp_stanza_t* st, void* ud) {
  static_cast<ChatClient::Impl*>(ud)->on_presence(st);
  return 1;
}

int message_handler(xmpp_conn_t*, xmpp_stanza_t* st, void* ud) {
  static_cast<ChatClient::Impl*>(ud)->on_message(st);
  return 1;
}

void conn_handler(xmpp_conn_t* conn, xmpp_conn_event_t status, int error,
                  xmpp_stream_error_t* stream_error, void* ud) {
  auto* impl = static_cast<ChatClient::Impl*>(ud);
  if (status == XMPP_CONN_CONNECT) {
    // Fail closed even if the chain happened to verify: the key must match.
    xmpp_tlscert_t* cert = xmpp_conn_get_peer_cert(conn);
    const char* pem = cert ? xmpp_tlscert_get_pem(cert) : nullptr;
    const std::string got = pem ? spki_sha256_hex_from_pem_data(pem) : "";
    if (cert) xmpp_tlscert_free(cert);
    if (got.empty() || got != lower(normalize_pin(impl->self_pin()))) {
      impl->pin_error = "chat server certificate does not match the pinned key";
      xmpp_disconnect(conn);
      return;
    }
    impl->connected = true;
    xmpp_handler_add(conn, presence_handler, nullptr, "presence", nullptr, impl);
    xmpp_handler_add(conn, message_handler, nullptr, "message", nullptr, impl);
    xmpp_stanza_t* pres = xmpp_presence_new(impl->ctx);
    impl->send(pres);
    impl->on_connected();
    return;
  }
  // Disconnected or failed.
  impl->connected = false;
  impl->done = true;
  if (!impl->pin_error.empty()) {
    impl->detail = impl->pin_error;
  } else if (stream_error && stream_error->text) {
    impl->detail = std::string("stream error: ") + stream_error->text;
  } else if (error != 0) {
    impl->detail = std::string("connection failed: ") + net::socket_error_string(error);
  } else {
    impl->detail = "disconnected";
  }
}

}  // namespace

// --- ChatClient --------------------------------------------------------------

ChatClient::ChatClient() {
  std::call_once(g_init_once, [] { xmpp_initialize(); });
}

ChatClient::~ChatClient() { stop(); }

void ChatClient::start(ChatSettings settings, Callbacks callbacks) {
  stop();
  settings_ = std::move(settings);
  cb_ = std::move(callbacks);
  {
    std::lock_guard<std::mutex> lk(mutex_);
    // Keep a pending join (the room may be chosen before chat is up).
    std::deque<Command> keep;
    for (auto& c : commands_)
      if (c.kind == Command::Join || c.kind == Command::Leave) keep.push_back(c);
    commands_ = std::move(keep);
  }
  running_.store(true);
  thread_ = std::thread([this] { run(); });
}

void ChatClient::stop() {
  running_.store(false);
  if (thread_.joinable()) thread_.join();
  connected_.store(false);
}

void ChatClient::post(Command c) {
  std::lock_guard<std::mutex> lk(mutex_);
  commands_.push_back(std::move(c));
}

void ChatClient::join_room(const std::string& room) {
  post({Command::Join, room, {}});
}
void ChatClient::leave_room() { post({Command::Leave, {}, {}}); }
void ChatClient::send_room(const std::string& body) {
  if (!body.empty()) post({Command::Room, body, {}});
}
void ChatClient::send_private(const std::string& nick, const std::string& body) {
  if (!nick.empty() && !body.empty()) post({Command::Private, nick, body});
}
void ChatClient::set_nick(const std::string& nick) {
  post({Command::Nick, nick, {}});
}

void ChatClient::run() {
  std::string wanted_room;  // remembered across reconnects
  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& c : commands_) {
      if (c.kind == Command::Join) wanted_room = c.a;
      if (c.kind == Command::Leave) wanted_room.clear();
    }
    commands_.clear();
  }

  xmpp_log_t* log = std::getenv("CONF_CHAT_DEBUG")
                        ? xmpp_get_default_logger(XMPP_LEVEL_DEBUG)
                        : nullptr;

  while (running_.load()) {
    Impl impl;
    impl.self = this;
    impl.ctx = xmpp_ctx_new(nullptr, log);
    impl.conn = xmpp_conn_new(impl.ctx);
    t_impl = &impl;
    impl.on_connected_fn = [&] {
      connected_.store(true);
      if (cb_.on_state) cb_.on_state(true, "connected");
      if (!wanted_room.empty()) impl.join(wanted_room);
    };

    xmpp_conn_set_flags(impl.conn, XMPP_CONN_FLAG_MANDATORY_TLS);
    xmpp_conn_set_jid(impl.conn, settings_.domain.c_str());  // anonymous
    xmpp_conn_set_certfail_handler(impl.conn, certfail_handler);
    // TCP keepalive. libstrophe >= 0.12 (its pkg-config defines
    // LIBXMPP_VERSION_*) has sockopt callbacks; older ones (e.g. 0.11 on
    // Ubuntu 22.04) only the now-deprecated xmpp_conn_set_keepalive.
#if defined(LIBXMPP_VERSION_MAJOR) && \
    (LIBXMPP_VERSION_MAJOR > 0 || LIBXMPP_VERSION_MINOR >= 12)
    xmpp_conn_set_sockopt_callback(impl.conn, xmpp_sockopt_cb_keepalive);
#else
    xmpp_conn_set_keepalive(impl.conn, 60, 30);
#endif

    const int rc = xmpp_connect_client(
        impl.conn, settings_.host.empty() ? nullptr : settings_.host.c_str(),
        settings_.port, conn_handler, &impl);
    if (rc != XMPP_EOK) {
      impl.done = true;
      impl.detail = "cannot start connection to " + settings_.host;
    }

    while (running_.load() && !impl.done) {
      xmpp_run_once(impl.ctx, 100);
      std::deque<Command> cmds;
      {
        std::lock_guard<std::mutex> lk(mutex_);
        cmds.swap(commands_);
      }
      for (auto& c : cmds) {
        switch (c.kind) {
          case Command::Join:
            wanted_room = c.a;
            if (impl.connected && c.a != impl.room) impl.join(c.a);
            break;
          case Command::Leave:
            wanted_room.clear();
            if (impl.connected) impl.leave();
            break;
          case Command::Nick:
            settings_.nick = c.a;
            if (impl.connected) impl.change_nick(c.a);
            break;
          case Command::Room:
            if (impl.connected && impl.joined)
              impl.send_message(impl.room_jid, "groupchat", c.a, false);
            else if (cb_.on_error)
              cb_.on_error("not in a chat room");
            break;
          case Command::Private:
            if (impl.connected && impl.joined)
              impl.send_message(impl.room_jid + "/" + c.a, "chat", c.b, true);
            else if (cb_.on_error)
              cb_.on_error("not in a chat room");
            break;
        }
        if (c.kind == Command::Private && impl.connected && impl.joined &&
            cb_.on_message) {
          ChatMessage m;
          m.room = impl.room;
          m.from = impl.nick;
          m.to = c.a;
          m.body = c.b;
          m.is_private = true;
          m.outgoing = true;
          cb_.on_message(m);
        }
      }
    }

    const bool was_connected = impl.connected;
    if (impl.connected) {
      // Clean shutdown: leave the room, close the stream.
      if (!impl.room_jid.empty()) impl.leave();
      xmpp_disconnect(impl.conn);
      for (int i = 0; i < 20 && !impl.done; ++i) xmpp_run_once(impl.ctx, 50);
    }
    t_impl = nullptr;
    xmpp_conn_release(impl.conn);
    xmpp_ctx_free(impl.ctx);
    connected_.store(false);
    if (cb_.on_state)
      cb_.on_state(false, running_.load() ? impl.detail : "stopped");
    (void)was_connected;

    // Retry after a pause (unless stopped).
    for (int i = 0; i < kReconnectSeconds * 10 && running_.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace conf
