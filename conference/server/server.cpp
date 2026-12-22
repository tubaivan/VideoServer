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
#include "message.hpp"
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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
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

void log(const std::string& msg) {
  if (!g_verbose.load(std::memory_order_relaxed)) return;
  std::fprintf(stderr, "[%s] %s\n", now_ms().c_str(), msg.c_str());
}

// Push a 20 ms silence buffer into an appsrc. The mix-minus send appsrc is
// passive (unlike audiotestsrc), so it needs data flowing to emit caps and make
// the webrtcbin create a transceiver + fire on-negotiation-needed.
void push_silence(GstElement* appsrc) {
  constexpr int samples = 48000 * 20 / 1000;
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, samples * 2, nullptr);
  GstMapInfo map;
  if (gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
    std::memset(map.data, 0, map.size);
    gst_buffer_unmap(buf, &map);
  }
  gst_app_src_push_buffer(GST_APP_SRC(appsrc), buf);
}

// RMS of a decoded S16LE mono frame (0..1), for the speaking indicator.
double sample_rms(GstSample* sample) {
  GstBuffer* b = gst_sample_get_buffer(sample);
  GstMapInfo m;
  if (!gst_buffer_map(b, &m, GST_MAP_READ)) return 0.0;
  const gint16* pcm = reinterpret_cast<const gint16*>(m.data);
  int n = static_cast<int>(m.size / 2);
  double sum = 0.0;
  for (int i = 0; i < n; ++i) {
    double v = pcm[i] / 32768.0;
    sum += v * v;
  }
  gst_buffer_unmap(b, &m);
  return n > 0 ? std::sqrt(sum / n) : 0.0;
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

// Closes `conn` when nothing arrived for `timeout`: a client that vanished
// without closing (power off, VPN or Wi-Fi gone) must not keep its session,
// media peer and room slot until TCP gives up (minutes to hours). Clients
// ping every kClientPingIntervalMs.
boost::asio::awaitable<void> idle_watchdog(std::shared_ptr<AsyncSsl> conn,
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
      conn->close();  // the reader's pending read fails: normal disconnect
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

}  // namespace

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

  running_ = true;
  for (auto& acc : acceptors_)
    boost::asio::co_spawn(pool_.io(), accept_loop(*acc), boost::asio::detached);
}

void ConferenceServer::stop() {
  running_.store(false);
  for (auto& acc : acceptors_) {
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
        idle_watchdog(conn, idle, std::chrono::seconds(settings_.client_timeout)),
        boost::asio::detached);

  const std::string session_id = make_session_id();
  // Until hello supplies the client's configured name.
  std::string client_name = "client-" + std::to_string(*client_id);
  std::shared_ptr<media::WebRtcPeer> peer;

  room_manager_.register_participant(
      session_id, peer_ip, *client_id,
      [queue](const Message& m) { queue->push(m.serialize()); });

  // Media lifecycle, tied to room membership: a WebRtcPeer is created (and
  // wired into the room's mix-minus mixer) on join, torn down on leave or
  // disconnect. The peer's appsrc is owned by the pipeline, so it is always
  // removed from the mixer *before* the peer is destroyed.
  std::string current_room;
  bool muted = false;       // last media.state from this client (kept
  bool camera_on = false;   // across joins)
  auto destroy_media = [&]() {
    if (!peer) return;
    if (!current_room.empty()) {
      auto mixer = get_mixer(current_room);
      if (mixer) mixer->remove_participant(session_id);
      auto comp = get_compositor(current_room);
      comp->remove_viewer(session_id);
      comp->remove_camera(session_id);
      if (comp->presenter() == session_id) comp->set_presenter("");
      comp.reset();
      release_compositor_if_unused(current_room);
    }
    peer.reset();
    current_room.clear();
  };
  auto create_media = [&](std::string room) -> boost::asio::awaitable<void> {
    log("create_media: " + session_id + " room=" + room);
    peer = std::make_shared<media::WebRtcPeer>(rt_);
    peer->set_on_sdp([queue, session_id](const std::string& type,
                                         const std::string& sdp) {
      if (type == "offer") {
        log("media.offer sent to " + session_id);
        Message m;
        m.type = MessageType::MediaOffer;
        m.session_id = session_id;
        m.payload = {{"sdp", sdp}};
        queue->push(m.serialize());
      }
    });
    peer->set_on_ice([queue, session_id](int mline,
                                         const std::string& cand) {
      Message m;
      m.type = MessageType::MediaIce;
      m.session_id = session_id;
      m.payload = {{"mline", mline}, {"candidate", cand}};
      queue->push(m.serialize());
    });
    GstElement* appsrc = peer->enable_audio_send();
    auto mixer = get_mixer(room);
    mixer->add_participant(session_id, appsrc);
    // A client muted before joining (e.g. push-to-talk mode) must stay muted.
    mixer->set_muted(session_id, muted);
    // Video: m-line 1 = the room view (encoded once per room), m-line 2 = this
    // client's screen (shown when it holds the presenter lease).
    auto comp = get_compositor(room);
    GstElement* view_src = peer->add_encoded_video_sender(
        media::WebRtcPeer::kMlineRoomView, media::RoomCompositor::kWidth,
        media::RoomCompositor::kHeight, media::RoomCompositor::kFps);
    comp->add_viewer(session_id, view_src);
    peer->add_video_receive_channel(
        media::WebRtcPeer::kMlineScreen,
        [comp, session_id](GstSample* s) { comp->on_screen_frame(session_id, s); });
    // m-line 3: this client's camera, shown in the room grid while on.
    comp->add_camera(session_id, client_name);
    comp->set_camera_on(session_id, camera_on);
    peer->add_video_receive_channel(
        media::WebRtcPeer::kMlineCamera,
        [comp, session_id](GstSample* s) { comp->on_camera_frame(session_id, s); });
    if (room_manager_.presenter(room) == session_id) comp->set_presenter(session_id);
    peer->enable_audio_receive([mixer, session_id, this](GstSample* s) {
      int n = received_buffers_.fetch_add(1, std::memory_order_relaxed) + 1;
      double rms = sample_rms(s);
      if (n == 1) {
        log("first audio from " + session_id + " (rms=" + std::to_string(rms) +
            ")");
      } else if (n % 100 == 0) {
        log("audio " + session_id + " bufs=" + std::to_string(n) +
            " rms=" + std::to_string(rms));
      }
      mixer->on_pcm(session_id, s);
      room_manager_.update_speaking(session_id, rms);
    });
    // The send appsrc is passive, so it must be bootstrapped: play the pipeline,
    // push a steady stream of silence so the encode chain establishes caps and
    // assigns an SSRC, then create the offer. Creating the offer before the SSRC
    // exists yields an SDP missing a=ssrc that the answerer cannot negotiate.
    peer->play();
    // Push the silence stream at 20 ms intervals without blocking the I/O
    // thread: each iteration waits on a timer instead of sleeping.
    boost::asio::steady_timer bootstrap(
        co_await boost::asio::this_coro::executor);
    for (int i = 0; i < 20; ++i) {
      push_silence(appsrc);
      bootstrap.expires_after(std::chrono::milliseconds(20));
      boost::system::error_code ec;
      co_await bootstrap.async_wait(
          boost::asio::redirect_error(boost::asio::use_awaitable, ec));
      if (ec) break;  // shutting down
    }
    peer->create_offer();
    current_room = room;
    co_return;
  };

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

    switch (msg.type) {
      case MessageType::Hello: {
        if (msg.payload.contains("name") && msg.payload["name"].is_string() &&
            !msg.payload["name"].get<std::string>().empty()) {
          client_name = msg.payload["name"].get<std::string>();
        }
        room_manager_.set_name(session_id, client_name);
        if (peer && !current_room.empty())  // name under the camera
          get_compositor(current_room)->set_name(session_id, client_name);
        log("hello: " + client_name + " (" + peer_ip + ", client " +
            std::to_string(*client_id) + ")");
        Message w;
        w.type = MessageType::Welcome;
        w.session_id = session_id;
        w.payload = {{"name", client_name}, {"server", build_version()}};
        // Chat (XMPP): where to connect; the client verifies the chat
        // server's certificate with the same pin as ours.
        if (!settings_.xmpp_domain.empty()) {
          w.payload["chat"] = {{"domain", settings_.xmpp_domain},
                               {"muc", settings_.xmpp_muc_domain},
                               {"port", settings_.xmpp_port},
                               {"host", settings_.xmpp_host}};
        }
        send(w);
        break;
      }
      case MessageType::MediaAnswer: {
        log("media.answer from " + client_name);
        if (peer && msg.payload.contains("sdp") &&
            msg.payload["sdp"].is_string()) {
          peer->set_remote_description("answer",
                                       msg.payload["sdp"].get<std::string>());
        }
        break;
      }
      case MessageType::MediaIce: {
        if (peer && msg.payload.contains("mline") &&
            msg.payload["mline"].is_number_integer() &&
            msg.payload.contains("candidate") &&
            msg.payload["candidate"].is_string()) {
          peer->add_ice_candidate(msg.payload["mline"].get<int>(),
                                  msg.payload["candidate"].get<std::string>());
        }
        break;
      }
      case MessageType::MediaState: {
        // Mute/unmute: excluded from others' mix (mixer), reflected in
        // participant snapshots/updates (room manager).
        // Fields are independent: a message may carry only one of them.
        if (msg.payload.contains("muted") && msg.payload["muted"].is_boolean()) {
          muted = msg.payload["muted"].get<bool>();
          log("media.state: " + client_name + " muted=" + (muted ? "1" : "0"));
          room_manager_.set_muted(session_id, muted);
          if (!current_room.empty()) {
            auto mixer = get_mixer(current_room);
            if (mixer) mixer->set_muted(session_id, muted);
          }
        }
        if (msg.payload.contains("camera") && msg.payload["camera"].is_boolean()) {
          camera_on = msg.payload["camera"].get<bool>();
          log("media.state: " + client_name + " camera=" +
              (camera_on ? "on" : "off"));
          if (peer && !current_room.empty())
            get_compositor(current_room)->set_camera_on(session_id, camera_on);
        }
        break;
      }
      case MessageType::ScreenRequest: {
        std::string room_name = current_room;
        if (msg.payload.contains("room") && msg.payload["room"].is_string()) {
          room_name = msg.payload["room"].get<std::string>();
        }
        std::string err;
        if (room_manager_.request_presenter(session_id, room_name, err)) {
          log("screen.request granted: " + client_name + " in " + room_name);
          if (peer && room_name == current_room)
            get_compositor(room_name)->set_presenter(session_id);
          Message g;
          g.type = MessageType::ScreenGrant;
          g.session_id = session_id;
          g.request_id = msg.request_id;
          g.payload = {{"room", room_name}};
          send(g);
        } else {
          log("screen.request rejected: " + client_name + " (" + err + ")");
          Message e;
          e.type = MessageType::Error;
          e.session_id = session_id;
          e.request_id = msg.request_id;
          e.payload = {{"reason", err}};
          send(e);
        }
        break;
      }
      case MessageType::ScreenRelease: {
        log("screen.release: " + client_name);
        room_manager_.release_presenter(session_id);
        if (!current_room.empty()) {
          auto comp = get_compositor(current_room);
          if (comp->presenter() == session_id) comp->set_presenter("");
        }
        break;
      }
      case MessageType::RoomList: {
        Message r;
        r.type = MessageType::RoomList;
        r.session_id = session_id;
        r.request_id = msg.request_id;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& room : room_manager_.list_rooms()) {
          arr.push_back({{"name", room.name},
                         {"capacity", room.capacity},
                         {"participants", room.participant_count}});
        }
        r.payload = {{"rooms", arr}};
        send(r);
        break;
      }
      case MessageType::RoomJoin: {
        std::string room_name;
        if (msg.payload.contains("room") && msg.payload["room"].is_string()) {
          room_name = msg.payload["room"].get<std::string>();
        }
        std::string err;
        if (!room_manager_.join(session_id, room_name, err)) {
          log("room.join rejected: " + client_name + " -> " + room_name + " (" +
              err + ")");
          Message e;
          e.type = MessageType::Error;
          e.session_id = session_id;
          e.request_id = msg.request_id;
          e.payload = {{"reason", err}};
          send(e);
        } else {
          log("room.join: " + client_name + " -> " + room_name);
          // Re-wire media for the (new) room: tear down any previous room's
          // peer, then create a fresh one wired into this room's mixer.
          destroy_media();
          co_await create_media(room_name);
        }
        break;
      }
      case MessageType::RoomLeave: {
        log("room.leave: " + client_name);
        room_manager_.leave(session_id);
        destroy_media();
        break;
      }
      case MessageType::Ping: {
        Message p;
        p.type = MessageType::Pong;
        p.session_id = session_id;
        p.request_id = msg.request_id;
        send(p);
        break;
      }
      default: {
        log("unsupported message type from " + client_name);
        Message e;
        e.type = MessageType::Error;
        e.session_id = session_id;
        e.payload = {{"reason", "unsupported"}};
        send(e);
        break;
      }
    }
  }

  {
    using std::chrono::duration_cast;
    using std::chrono::seconds;
    const auto now = std::chrono::steady_clock::now();
    log("disconnected: " + client_name + " (" + peer_ip + ", client " +
        std::to_string(*client_id) + ", " + session_id + ") reason: " + reason +
        "; connected " +
        std::to_string(duration_cast<seconds>(now - connected_at).count()) +
        " s, last message " +
        std::to_string(duration_cast<seconds>(now - last_rx).count()) +
        " s ago" + (current_room.empty() ? "" : ", room " + current_room));
  }
  room_manager_.unregister_participant(session_id);
  destroy_media();
  queue->close();
  conn->close();
}

}  // namespace conf
