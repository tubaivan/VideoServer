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

// Headless control-channel server: async mutual-TLS (coroutines) accept loop,
// authorizes each connection by client-certificate pin + the client's network
// (SQLite `clients`), and handles the hello/welcome, room and media signaling
// messages.

#include "settings.hpp"
#include "schema.hpp"
#include "sqlite.hpp"
#include "thread_pool.hpp"
#include "tls.hpp"
#include "async_tls.hpp"
#include "media/gst_runtime.hpp"
#include "media/pcm_mixer.hpp"
#include "media/room_compositor.hpp"
#include "room_manager.hpp"

#include <boost/asio.hpp>
#include <boost/asio/awaitable.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include <mutex>
#include <string>

namespace conf {

// Enable/disable debug logging to stderr (from the --verbose CLI flag). The
// server logs connection lifecycle, authorization, room membership, media
// signaling, and per-participant audio activity when enabled.
void set_server_verbose(bool on);

class Session;

class ConferenceServer {
 public:
  ConferenceServer(ServerSettings settings, std::string db_path);
  ~ConferenceServer();

  ConferenceServer(const ConferenceServer&) = delete;
  ConferenceServer& operator=(const ConferenceServer&) = delete;

  // Load the TLS context, bind/listen, open+validate the DB, and start the async
  // accept loop. Throws std::runtime_error on failure (fail closed).
  void start();

  // Stop the acceptor and the io_context workers. Safe to call multiple times.
  void stop();

  std::uint16_t port() const { return port_; }
  // The bound address(es), comma-separated.
  const std::string& bound_address() const { return bound_address_; }
  int received_buffers() const { return received_buffers_.load(); }

 private:
  friend class Session;
  boost::asio::awaitable<void> accept_loop(boost::asio::ip::tcp::acceptor& acc);
  boost::asio::awaitable<void> handle_connection(boost::asio::ip::tcp::socket socket,
                                                 std::string peer_ip);
  // Look up the client by its certificate SPKI pin. Returns the client's id
  // when the pin belongs to an enabled client whose address matches `ip`;
  // otherwise std::nullopt with `why` set (for the log). The display name is
  // not stored on the server; it comes from the client's hello.
  std::optional<int> authorize_peer(const std::string& ip,
                                    const std::string& cert_pin,
                                    std::string& why);
  // Look up the client by a short-lived web token (web_tokens table). Same
  // network/enabled checks as authorize_peer.
  std::optional<int> authorize_token(const std::string& ip,
                                     const std::string& token,
                                     std::string& why);
  // WebSocket (web client) endpoint: WSS + token auth, same Session protocol.
  boost::asio::awaitable<void> accept_ws_loop(boost::asio::ip::tcp::acceptor& acc);
  boost::asio::awaitable<void> handle_ws_connection(
      boost::asio::ip::tcp::socket socket, std::string peer_ip);
  // Web chat: a one-time ticket (in the web session's welcome) lets the
  // browser open wss://<server>:<web_port>/xmpp, which is forwarded to
  // Prosody's WebSocket on 127.0.0.1 (xmpp_ws_port). Valid for
  // kChatTicketTtl, from the same address only, once.
  std::string issue_chat_ticket(int client_id, const std::string& ip);
  bool redeem_chat_ticket(const std::string& ticket, const std::string& ip,
                          int& client_id);
  // Web login (POST /login): name + password of a web user -> a token for
  // kWebLoginTtl. Returns the HTTP status (200 with `token`/`expires` set;
  // 401 wrong name or password, 403 user/client disabled or address outside
  // the client's networks, 429 too many failures, 503 busy) and `why` for
  // the log.
  int web_login(const std::string& ip, const std::string& user,
                const std::string& password, std::string& token,
                std::int64_t& expires, std::string& why);
  // POST /logout: forget the token (a login on this browser ends).
  void web_logout(const std::string& token);
  void register_conn(std::shared_ptr<AsyncSsl> conn);
  void unregister_conn(const std::shared_ptr<AsyncSsl>& conn);
  std::shared_ptr<media::PcmMixer> get_mixer(const std::string& room);
  // Room view (video), created on first use; dropped with its last viewer.
  std::shared_ptr<media::RoomCompositor> get_compositor(const std::string& room);
  void release_compositor_if_unused(const std::string& room);

  ServerSettings settings_;
  std::string db_path_;
  ThreadPool pool_;
  SslContext ssl_ctx_;
  SslContext web_ssl_ctx_;  // server-only TLS for the WebSocket endpoint
  // One per bind address (bind_ip may list several; empty = all IPv4).
  std::vector<std::unique_ptr<boost::asio::ip::tcp::acceptor>> acceptors_;
  std::vector<std::unique_ptr<boost::asio::ip::tcp::acceptor>> web_acceptors_;
  std::atomic<bool> running_{false};
  std::string bound_address_;
  std::uint16_t port_ = 0;
  std::unique_ptr<SqliteDb> db_;
  std::mutex db_mutex_;
  media::GstRuntime rt_;
  RoomManager room_manager_;
  std::atomic<int> received_buffers_{0};

  // Accepted-but-not-yet-finished connections (incremented in accept_loop,
  // decremented when handle_connection ends). Enforces max_clients.
  std::atomic<std::size_t> active_conns_{0};

  // Live connections, so stop() can close them and let their coroutines finish
  // (destroying their WebRtcPeer) before rt_ and pool_ are torn down.
  std::mutex conn_mutex_;
  std::vector<std::shared_ptr<AsyncSsl>> conns_;

  // Per-room mix-minus mixers, keyed by room name.
  std::mutex mixers_mutex_;
  std::map<std::string, std::shared_ptr<media::PcmMixer>> mixers_;
  std::map<std::string, std::shared_ptr<media::RoomCompositor>> compositors_;

  struct ChatTicket {
    int client_id;
    std::string ip;
    std::chrono::steady_clock::time_point expires;
  };
  std::mutex tickets_mutex_;
  std::map<std::string, ChatTicket> chat_tickets_;

  // Failed web logins per "u:<name>" and "ip:<address>" (fixed window).
  struct LoginFailures {
    int count = 0;
    std::chrono::steady_clock::time_point since;
  };
  std::mutex login_mutex_;
  std::map<std::string, LoginFailures> login_failures_;
  std::atomic<int> logins_in_flight_{0};
};

}  // namespace conf
