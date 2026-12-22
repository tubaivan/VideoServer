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

#include "server.hpp"

#include "async_tls.hpp"
#include "logging.hpp"
#include "message.hpp"
#include "session.hpp"
#include "validation.hpp"
#include "version.hpp"
#include "media/webrtc_peer.hpp"

#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <gst/app/gstappsrc.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>

#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace conf {

namespace {

std::string make_session_id() {
  static std::atomic<std::uint64_t> seq{0};
  unsigned char rnd[8];
  if (RAND_bytes(rnd, sizeof(rnd)) != 1) {
    return "sess-" + std::to_string(++seq);
  }
  char hex[17] = {0};
  for (int i = 0; i < 8; ++i) {
    std::snprintf(hex + i * 2, 3, "%02x", rnd[i]);
  }
  return std::string("sess-") + hex;
}

std::atomic<bool> g_verbose{false};

std::string now_ms() {
  return std::to_string(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

// Keepalive watchdog state of one connection (see idle_watchdog). Used only
// on the connection's strand.
struct IdleState {
  explicit IdleState(const boost::asio::any_io_executor& ex) : timer(ex) {}
  boost::asio::steady_timer timer;
  std::chrono::steady_clock::time_point last_rx = std::chrono::steady_clock::now();
  bool timed_out = false;
  bool done = false;
};

// Closes the connection (via `close`) when nothing arrived for `timeout`: a
// client that vanished without closing (power off, VPN or Wi-Fi gone) must not
// keep its session, media peer and room slot until TCP gives up (minutes to
// hours). Clients ping every kClientPingIntervalMs.
boost::asio::awaitable<void> idle_watchdog(std::function<void()> close,
                                           std::shared_ptr<IdleState> st,
                                           std::chrono::seconds timeout) {
  for (;;) {
    st->timer.expires_after(std::chrono::seconds(1));
    boost::system::error_code ec;
    co_await st->timer.async_wait(
        boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    if (ec || st->done) co_return;
    if (std::chrono::steady_clock::now() - st->last_rx >= timeout) {
      st->timed_out = true;
      close();  // the reader's pending read fails: normal disconnect
      co_return;
    }
  }
}

// Thread-safe outbound frame queue, drained by the per-connection writer
// coroutine. A short poll interval avoids a lost-wakeup race.
struct WriteQueue {
  std::deque<std::string> queue;
  std::mutex mutex;
  bool closed = false;
  boost::asio::steady_timer timer;

  explicit WriteQueue(boost::asio::io_context& io) : timer(io) {}

  void push(std::string msg) {
    std::lock_guard<std::mutex> lk(mutex);
    queue.push_back(std::move(msg));
  }

  bool pop(std::string& out) {
    std::lock_guard<std::mutex> lk(mutex);
    if (queue.empty()) return false;
    out = std::move(queue.front());
    queue.pop_front();
    return true;
  }

  bool is_closed() {
    std::lock_guard<std::mutex> lk(mutex);
    return closed;
  }

  void close() {
    std::lock_guard<std::mutex> lk(mutex);
    closed = true;
  }
};

boost::asio::awaitable<void> writer(std::shared_ptr<AsyncSsl> conn,
                                    std::shared_ptr<WriteQueue> q,
                                    std::string peer) {
  for (;;) {
    std::string msg;
    while (q->pop(msg)) {
      bool ok = co_await async_write_frame(*conn, msg);
      if (!ok) {
        if (!q->is_closed())
          log("write to " + peer + " failed: " + conn->last_error());
        co_return;
      }
    }
    if (q->is_closed()) co_return;
    q->timer.expires_after(std::chrono::milliseconds(5));
    boost::system::error_code ec;
    co_await q->timer.async_wait(
        boost::asio::redirect_error(boost::asio::use_awaitable, ec));
  }
}

// A WebSocket (web client) connection: the TLS context (owning an extra
// reference to the server's SSL_CTX) and the Beast stream. Kept together so the
// context outlives the stream; shared by the reader and writer coroutines.
struct WsConn {
  boost::asio::ssl::context ctx;
  boost::beast::websocket::stream<
      boost::beast::ssl_stream<boost::asio::ip::tcp::socket>> ws;
  WsConn(boost::asio::ip::tcp::socket socket, SSL_CTX* raw)
      : ctx([raw] {
          SSL_CTX_up_ref(raw);
          return raw;
        }()),
        ws(std::move(socket), ctx) {}
};

// Drain the write queue into a WebSocket stream (same strand as the reader).
boost::asio::awaitable<void> ws_writer(std::shared_ptr<WsConn> conn,
                                       std::shared_ptr<WriteQueue> q,
                                       std::string peer) {
  for (;;) {
    std::string msg;
    while (q->pop(msg)) {
      boost::system::error_code ec;
      co_await conn->ws.async_write(
          boost::asio::buffer(msg),
          boost::asio::redirect_error(boost::asio::use_awaitable, ec));
      if (ec) {
        if (!q->is_closed())
          log("web write to " + peer + " failed: " + ec.message());
        co_return;
      }
    }
    if (q->is_closed()) co_return;
    q->timer.expires_after(std::chrono::milliseconds(5));
    boost::system::error_code ec;
    co_await q->timer.async_wait(
        boost::asio::redirect_error(boost::asio::use_awaitable, ec));
  }
}

}  // namespace

void log(const std::string& msg) {
  if (!g_verbose.load(std::memory_order_relaxed)) return;
  std::fprintf(stderr, "[%s] %s\n", now_ms().c_str(), msg.c_str());
}

void set_server_verbose(bool on) { g_verbose.store(on); }

ConferenceServer::ConferenceServer(ServerSettings settings, std::string db_path)
    : settings_(std::move(settings)),
      db_path_(std::move(db_path)),
      pool_(settings_.effective_thread_count()) {}

ConferenceServer::~ConferenceServer() { stop(); }

void ConferenceServer::start() {
  ssl_ctx_ = make_server_ssl_context(settings_.cert_path, settings_.key_path);

  db_ = std::make_unique<SqliteDb>(db_path_);
  const int version = schema_version(*db_);
  if (version == 0) {
    throw std::runtime_error(
        "database not initialized; run 'conference-admin <db> init' first");
  }
  if (version != kSchemaVersion) {
    throw std::runtime_error(
        "database schema version " + std::to_string(version) + ", expected " +
        std::to_string(kSchemaVersion) +
        "; run 'conference-admin <db> migrate' first");
  }
  room_manager_.load_rooms(*db_);

  // Listen on each configured address (or on all IPv4 addresses). With port
  // 0 (tests) the first acceptor picks the port and the others reuse it.
  std::vector<std::string> ips;
  if (settings_.bind_ip.empty()) {
    ips.push_back("0.0.0.0");
  } else {
    std::string why;
    if (!parse_ip_list(settings_.bind_ip, ips, why))
      throw std::runtime_error("bind_ip: " + why);
  }
  std::uint16_t port = settings_.control_port;
  bound_address_.clear();
  for (const auto& ip : ips) {
    boost::asio::ip::tcp::endpoint ep(boost::asio::ip::make_address(ip), port);
    auto acc = std::make_unique<boost::asio::ip::tcp::acceptor>(pool_.io());
    acc->open(ep.protocol());
    acc->set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
    boost::system::error_code ec;
    acc->bind(ep, ec);
    if (ec)
      throw std::runtime_error("cannot listen on " + ip + ":" +
                               std::to_string(port) + ": " + ec.message());
    acc->listen();
    port = acc->local_endpoint().port();
    if (!bound_address_.empty()) bound_address_ += ",";
    bound_address_ += acc->local_endpoint().address().to_string();
    acceptors_.push_back(std::move(acc));
  }
  port_ = port;

  // WebSocket endpoint (web client), on a separate port, if enabled.
  if (settings_.web_port != 0) {
    web_ssl_ctx_ = make_web_ssl_context(settings_.cert_path, settings_.key_path);
    std::uint16_t wport = settings_.web_port;
    for (const auto& ip : ips) {
      boost::asio::ip::tcp::endpoint ep(boost::asio::ip::make_address(ip),
                                        wport);
      auto acc = std::make_unique<boost::asio::ip::tcp::acceptor>(pool_.io());
      acc->open(ep.protocol());
      acc->set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
      boost::system::error_code ec;
      acc->bind(ep, ec);
      if (ec)
        throw std::runtime_error("cannot listen (web) on " + ip + ":" +
                                 std::to_string(wport) + ": " + ec.message());
      acc->listen();
      wport = acc->local_endpoint().port();
      web_acceptors_.push_back(std::move(acc));
    }
  }

  running_ = true;
  for (auto& acc : acceptors_)
    boost::asio::co_spawn(pool_.io(), accept_loop(*acc), boost::asio::detached);
  for (auto& acc : web_acceptors_)
    boost::asio::co_spawn(pool_.io(), accept_ws_loop(*acc),
                          boost::asio::detached);
}

void ConferenceServer::stop() {
  running_.store(false);
  for (auto& acc : acceptors_) {
    if (acc->is_open()) {
      boost::system::error_code ec;
      acc->close(ec);
    }
  }
  for (auto& acc : web_acceptors_) {
    if (acc->is_open()) {
      boost::system::error_code ec;
      acc->close(ec);
    }
  }
  // Close all live connections so their read/write coroutines wake with an
  // error and finish (destroying their WebRtcPeer) *before* rt_ and pool_ are
  // torn down. Abandoning them (io_context::stop) would leave their frames to
  // be destroyed during ~io_context, after rt_ is already gone — a use-after-
  // free in WebRtcPeer's destructor.
  {
    std::lock_guard<std::mutex> lk(conn_mutex_);
    for (auto& c : conns_) c->close();
    conns_.clear();
  }
  pool_.stop();
}

void ConferenceServer::register_conn(std::shared_ptr<AsyncSsl> conn) {
  std::lock_guard<std::mutex> lk(conn_mutex_);
  conns_.push_back(std::move(conn));
}

void ConferenceServer::unregister_conn(const std::shared_ptr<AsyncSsl>& conn) {
  std::lock_guard<std::mutex> lk(conn_mutex_);
  auto it = std::find(conns_.begin(), conns_.end(), conn);
  if (it != conns_.end()) conns_.erase(it);
}

std::shared_ptr<media::PcmMixer> ConferenceServer::get_mixer(
    const std::string& room) {
  std::lock_guard<std::mutex> lk(mixers_mutex_);
  auto& m = mixers_[room];
  if (!m) m = std::make_shared<media::PcmMixer>(room_manager_.is_echo_room(room));
  return m;
}

std::shared_ptr<media::RoomCompositor> ConferenceServer::get_compositor(
    const std::string& room) {
  std::lock_guard<std::mutex> lk(mixers_mutex_);
  auto& c = compositors_[room];
  if (!c) c = std::make_shared<media::RoomCompositor>();
  return c;
}

void ConferenceServer::release_compositor_if_unused(const std::string& room) {
  std::shared_ptr<media::RoomCompositor> drop;
  {
    std::lock_guard<std::mutex> lk(mixers_mutex_);
    auto it = compositors_.find(room);
    if (it == compositors_.end() || it->second->viewer_count() > 0) return;
    drop = std::move(it->second);  // destroyed outside the lock
    compositors_.erase(it);
  }
}

boost::asio::awaitable<void> ConferenceServer::accept_loop(
    boost::asio::ip::tcp::acceptor& acc) {
  while (running_.load()) {
    boost::asio::ip::tcp::socket socket(pool_.io());
    boost::system::error_code ec;
    co_await acc.async_accept(
        socket, boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    if (ec) break;  // acceptor closed / io stopped
    std::string peer_ip = socket.remote_endpoint().address().to_string();
    // max_clients (0 = unlimited): refuse the connection before spending any
    // work on it. The increment is balanced by handle_connection's guard.
    if (settings_.max_clients != 0 &&
        active_conns_.fetch_add(1, std::memory_order_relaxed) >=
            settings_.max_clients) {
      active_conns_.fetch_sub(1, std::memory_order_relaxed);
      log("connection from " + peer_ip + " rejected: server full (" +
          std::to_string(settings_.max_clients) + " clients)");
      continue;
    }
    log("connection from " + peer_ip);
    // One strand per connection: the reader (handle_connection) and the
    // writer coroutine both use the same SSL object, and OpenSSL forbids
    // concurrent SSL_read/SSL_write on one SSL from different threads (the
    // pool has several). Interleaved calls corrupt the SSL error state, so a
    // busy connection was dropped with a bogus "read failed: timed out".
    boost::asio::co_spawn(boost::asio::make_strand(pool_.io()),
                          handle_connection(std::move(socket), std::move(peer_ip)),
                          boost::asio::detached);
  }
}

std::optional<int> ConferenceServer::authorize_peer(
    const std::string& ip, const std::string& cert_pin, std::string& why) {
  if (cert_pin.empty()) {
    why = "no acceptable client certificate";
    return std::nullopt;
  }
  std::lock_guard<std::mutex> lk(db_mutex_);
  Statement st(*db_,
               "SELECT id, network, enabled FROM clients WHERE cert_pin = ?1;");
  st.bind(1, cert_pin);
  if (!st.step()) {
    why = "unknown client certificate " + cert_pin.substr(0, 16) + "...";
    return std::nullopt;
  }
  const int id = st.column_int(0);
  const std::string name = "client " + std::to_string(id);
  std::vector<IpNetwork> nets;
  std::string net_err;
  if (!parse_network_list(st.column_text(1), nets, net_err)) {
    why = name + " has an invalid network in the database (" +
          net_err + ")";
    return std::nullopt;
  }
  bool inside = false;
  for (const auto& net : nets) inside = inside || ip_in_network(ip, net);
  if (!inside) {
    why = name + " not allowed from this address (networks " +
          format_network_list(nets) + ")";
    return std::nullopt;
  }
  if (st.column_int(2) != 1) {
    why = name + " is disabled";
    return std::nullopt;
  }
  return id;
}

std::optional<int> ConferenceServer::authorize_token(const std::string& ip,
                                                     const std::string& token,
                                                     std::string& why) {
  if (token.empty()) {
    why = "no token";
    return std::nullopt;
  }
  std::lock_guard<std::mutex> lk(db_mutex_);
  Statement st(*db_,
               "SELECT client_id FROM web_tokens "
               "WHERE token = ?1 AND expires_at >= strftime('%s','now');");
  st.bind(1, token);
  if (!st.step()) {
    why = "unknown or expired token";
    return std::nullopt;
  }
  const int id = st.column_int(0);
  Statement c(*db_, "SELECT network, enabled FROM clients WHERE id = ?1;");
  c.bind(1, id);
  if (!c.step()) {
    why = "token refers to a missing client";
    return std::nullopt;
  }
  const std::string name = "client " + std::to_string(id);
  std::vector<IpNetwork> nets;
  std::string net_err;
  if (!parse_network_list(c.column_text(0), nets, net_err)) {
    why = name + " has an invalid network in the database (" + net_err + ")";
    return std::nullopt;
  }
  bool inside = false;
  for (const auto& net : nets) inside = inside || ip_in_network(ip, net);
  if (!inside) {
    why = name + " not allowed from this address (networks " +
          format_network_list(nets) + ")";
    return std::nullopt;
  }
  if (c.column_int(1) != 1) {
    why = name + " is disabled";
    return std::nullopt;
  }
  return id;
}

boost::asio::awaitable<void> ConferenceServer::handle_connection(
    boost::asio::ip::tcp::socket socket, std::string peer_ip) {
  // Balance the increment in accept_loop on every exit path, including the
  // early returns below and a rejected handshake.
  struct CountGuard {
    std::atomic<std::size_t>& count;
    ~CountGuard() { count.fetch_sub(1, std::memory_order_relaxed); }
  } count_guard{active_conns_};

  SSL* ssl = SSL_new(ssl_ctx_.get());
  if (!ssl) co_return;

  auto conn = std::make_shared<AsyncSsl>(std::move(socket), ssl);
  auto ec = co_await conn->handshake(true);
  if (ec) {
    log("TLS handshake failed: " + peer_ip + " (" + conn->last_error() + ")");
    co_return;
  }
  log("TLS handshake complete: " + peer_ip);

  // Register so stop() can close this connection; auto-unregisters when this
  // coroutine completes (all exit paths run the guard's destructor).
  register_conn(conn);
  struct ConnGuard {
    ConferenceServer* self;
    std::shared_ptr<AsyncSsl> conn;
    ~ConnGuard() { self->unregister_conn(conn); }
  } conn_guard{this, conn};

  // Authorize before starting the writer: an unauthorized peer gets a single
  // error frame and is disconnected, so it must not leave a writer polling
  // forever (which would keep the io_context from ever draining).
  std::string why;
  const std::optional<int> client_id =
      authorize_peer(peer_ip, peer_spki_sha256_hex(conn->ssl()), why);
  if (!client_id) {
    log("REJECTED " + peer_ip + " (" + why + ")");
    Message err;
    err.type = MessageType::Error;
    err.payload = {{"reason", "unauthorized"}};
    co_await async_write_frame(*conn, err.serialize());
    co_return;
  }
  log("authorized " + peer_ip + " as client " + std::to_string(*client_id));

  auto queue = std::make_shared<WriteQueue>(pool_.io());
  // Same strand as this coroutine (see accept_loop): never concurrent SSL use.
  const auto strand = co_await boost::asio::this_coro::executor;
  boost::asio::co_spawn(strand, writer(conn, queue, peer_ip + " client " + std::to_string(*client_id)),
                        boost::asio::detached);

  auto send = [queue](const Message& m) { queue->push(m.serialize()); };

  auto idle = std::make_shared<IdleState>(strand);
  struct IdleGuard {
    std::shared_ptr<IdleState> st;
    ~IdleGuard() {
      st->done = true;
      st->timer.cancel();
    }
  } idle_guard{idle};
  if (settings_.client_timeout != 0)
    boost::asio::co_spawn(
        strand,
        idle_watchdog([conn] { conn->close(); }, idle,
                      std::chrono::seconds(settings_.client_timeout)),
        boost::asio::detached);

  const std::string session_id = make_session_id();

  // Transport-agnostic protocol + media session; replies go through the queue.
  Session session(*this, session_id, *client_id, peer_ip,
                  [queue](std::string_view s) { queue->push(std::string(s)); });
  room_manager_.register_participant(
      session_id, peer_ip, *client_id,
      [queue](const Message& m) { queue->push(m.serialize()); });

  const auto connected_at = std::chrono::steady_clock::now();
  auto last_rx = connected_at;
  std::string reason = "unknown";
  for (;;) {
    std::string payload;
    bool ok = false;
    try {
      ok = co_await async_read_frame(*conn, kMaxFrameSize, payload);
    } catch (const ProtocolError& e) {
      reason = std::string("protocol error: ") + e.what();
      break;  // oversize frame -> close
    }
    if (!ok) {
      reason = !running_.load() ? "server shutting down"
               : idle->timed_out
                   ? "no message for " + std::to_string(settings_.client_timeout) +
                         " s (keepalive missed)"
                   : "read failed: " + conn->last_error();
      break;  // EOF / peer closed
    }
    last_rx = std::chrono::steady_clock::now();
    idle->last_rx = last_rx;

    Message msg;
    try {
      msg = Message::parse(payload);
    } catch (const ProtocolError& pe) {
      reason = std::string("bad message: ") + pe.what();
      Message e;
      e.type = MessageType::Error;
      e.session_id = session_id;
      e.payload = {{"reason", "bad_message"}};
      send(e);
      break;
    }

    if (!(co_await session.handle(std::move(msg)))) {
      reason = "session closed";
      break;
    }
  }

  {
    using std::chrono::duration_cast;
    using std::chrono::seconds;
    const auto now = std::chrono::steady_clock::now();
    reason += "; connected " +
              std::to_string(duration_cast<seconds>(now - connected_at).count()) +
              " s, last message " +
              std::to_string(duration_cast<seconds>(now - last_rx).count()) +
              " s ago";
  }
  session.disconnect(reason);
  queue->close();
  conn->close();
}

boost::asio::awaitable<void> ConferenceServer::accept_ws_loop(
    boost::asio::ip::tcp::acceptor& acc) {
  while (running_.load()) {
    boost::asio::ip::tcp::socket socket(pool_.io());
    boost::system::error_code ec;
    co_await acc.async_accept(
        socket, boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    if (ec) break;
    std::string peer_ip = socket.remote_endpoint().address().to_string();
    if (settings_.max_clients != 0 &&
        active_conns_.fetch_add(1, std::memory_order_relaxed) >=
            settings_.max_clients) {
      active_conns_.fetch_sub(1, std::memory_order_relaxed);
      log("web connection from " + peer_ip + " rejected: server full");
      continue;
    }
    log("web connection from " + peer_ip);
    boost::asio::co_spawn(
        boost::asio::make_strand(pool_.io()),
        handle_ws_connection(std::move(socket), std::move(peer_ip)),
        boost::asio::detached);
  }
}

boost::asio::awaitable<void> ConferenceServer::handle_ws_connection(
    boost::asio::ip::tcp::socket socket, std::string peer_ip) {
  struct CountGuard {
    std::atomic<std::size_t>& count;
    ~CountGuard() { count.fetch_sub(1, std::memory_order_relaxed); }
  } count_guard{active_conns_};

  namespace beast = boost::beast;

  auto conn = std::make_shared<WsConn>(std::move(socket), web_ssl_ctx_.get());

  // TLS handshake (server certificate only; the browser verifies it).
  boost::system::error_code ec;
  co_await conn->ws.next_layer().async_handshake(
      boost::asio::ssl::stream_base::server,
      boost::asio::redirect_error(boost::asio::use_awaitable, ec));
  if (ec) {
    log("web TLS handshake failed: " + peer_ip + " (" + ec.message() + ")");
    co_return;
  }

  // WebSocket handshake (HTTP Upgrade).
  co_await conn->ws.async_accept(
      boost::asio::redirect_error(boost::asio::use_awaitable, ec));
  if (ec) {
    log("web handshake failed: " + peer_ip + " (" + ec.message() + ")");
    co_return;
  }

  // The first WebSocket message is the short-lived token.
  beast::flat_buffer buf;
  co_await conn->ws.async_read(
      buf, boost::asio::redirect_error(boost::asio::use_awaitable, ec));
  if (ec) {
    log("web token read failed: " + peer_ip + " (" + ec.message() + ")");
    co_return;
  }
  const std::string token = beast::buffers_to_string(buf.data());
  buf.consume(buf.size());

  std::string why;
  const std::optional<int> client_id = authorize_token(peer_ip, token, why);
  if (!client_id) {
    log("web REJECTED " + peer_ip + " (" + why + ")");
    Message err;
    err.type = MessageType::Error;
    err.payload = {{"reason", "unauthorized"}};
    co_await conn->ws.async_write(
        boost::asio::buffer(err.serialize()),
        boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    co_return;
  }
  log("web authorized " + peer_ip + " as client " + std::to_string(*client_id));

  auto queue = std::make_shared<WriteQueue>(pool_.io());
  const auto strand = co_await boost::asio::this_coro::executor;
  boost::asio::co_spawn(
      strand,
      ws_writer(conn, queue,
                peer_ip + " web client " + std::to_string(*client_id)),
      boost::asio::detached);

  const std::string session_id = make_session_id();
  Session session(*this, session_id, *client_id, peer_ip,
                  [queue](std::string_view s) { queue->push(std::string(s)); });
  room_manager_.register_participant(
      session_id, peer_ip, *client_id,
      [queue](const Message& m) { queue->push(m.serialize()); });

  auto idle = std::make_shared<IdleState>(strand);
  struct IdleGuard {
    std::shared_ptr<IdleState> st;
    ~IdleGuard() {
      st->done = true;
      st->timer.cancel();
    }
  } idle_guard{idle};
  if (settings_.client_timeout != 0)
    boost::asio::co_spawn(
        strand,
        idle_watchdog(
            [conn] { boost::beast::get_lowest_layer(conn->ws).close(); }, idle,
            std::chrono::seconds(settings_.client_timeout)),
        boost::asio::detached);

  const auto connected_at = std::chrono::steady_clock::now();
  auto last_rx = connected_at;
  std::string reason = "unknown";
  for (;;) {
    beast::flat_buffer rb;
    co_await conn->ws.async_read(
        rb, boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    if (ec) {
      reason = !running_.load()
                   ? "server shutting down"
               : idle->timed_out
                   ? "no message for " +
                         std::to_string(settings_.client_timeout) +
                         " s (keepalive missed)"
                   : "read failed: " + ec.message();
      break;
    }
    last_rx = std::chrono::steady_clock::now();
    idle->last_rx = last_rx;

    Message msg;
    try {
      msg = Message::parse(beast::buffers_to_string(rb.data()));
    } catch (const ProtocolError& pe) {
      reason = std::string("bad message: ") + pe.what();
      Message e;
      e.type = MessageType::Error;
      e.session_id = session_id;
      e.payload = {{"reason", "bad_message"}};
      queue->push(e.serialize());
      break;
    }
    if (!(co_await session.handle(std::move(msg)))) {
      reason = "session closed";
      break;
    }
  }

  {
    using std::chrono::duration_cast;
    using std::chrono::seconds;
    const auto now = std::chrono::steady_clock::now();
    reason += "; connected " +
              std::to_string(duration_cast<seconds>(now - connected_at).count()) +
              " s, last message " +
              std::to_string(duration_cast<seconds>(now - last_rx).count()) +
              " s ago";
  }
  session.disconnect(reason);
  queue->close();
  boost::beast::get_lowest_layer(conn->ws).close();
}

}  // namespace conf
