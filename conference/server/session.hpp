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

// One client's conference session: the hello/welcome, room and media-signaling
// protocol plus the per-session media lifecycle. Transport-agnostic: both the
// raw-TLS transport (standalone clients) and the WebSocket transport (web
// client) own a Session and feed it parsed messages; replies go out through the
// `send` callback.

#include "message.hpp"
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"

#include <boost/asio/awaitable.hpp>

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace conf {

class ConferenceServer;

class Session {
 public:
  Session(ConferenceServer& server, std::string session_id, int client_id,
          std::string peer_ip, std::function<void(std::string_view)> send);
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Handle one parsed message. Returns false to close the connection.
  boost::asio::awaitable<bool> handle(Message msg);

  // The transport dropped: unregister the participant and tear down media.
  // `reason` is a human-readable explanation for the log.
  void disconnect(const std::string& reason);

  // A web (WebSocket) session: its welcome carries a chat ticket for the
  // XMPP-over-WebSocket forwarding (the browser cannot reach Prosody itself).
  void set_web(bool web) { web_ = web; }

  const std::string& session_id() const { return session_id_; }
  const std::string& client_name() const { return client_name_; }

 private:
  boost::asio::awaitable<void> create_media(std::string room);
  void destroy_media();
  void send(const Message& m) { send_(m.serialize()); }

  ConferenceServer& server_;
  std::string session_id_;
  int client_id_;
  std::string peer_ip_;
  std::string client_name_;
  std::function<void(std::string_view)> send_;

  std::shared_ptr<media::WebRtcPeer> peer_;
  std::string current_room_;
  bool web_ = false;
  bool muted_ = false;     // last media.state from this client (kept across joins)
  bool camera_on_ = false;  // kept across joins
};

}  // namespace conf
