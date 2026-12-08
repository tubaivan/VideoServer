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

// Text chat over XMPP (Prosody) with libstrophe.
//
// - Anonymous login to `domain` on host:port over TLS 1.3 / ffdhe4096 (the
//   policy is applied by the SSL_CTX_set_default_verify_paths hook in
//   media/dtls_policy.cpp). The server certificate is checked against the
//   same SPKI pin as the control channel (fail closed: certfail handler AND a
//   check of the peer certificate once connected).
// - One chat room at a time: <room>@<muc>, joined with the display name as
//   nick (on a nick conflict "name (2)", "name (3)", ...). Joining shows the
//   room's recent history.
// - Room messages (groupchat) and private messages to occupants of the same
//   room (MUC private messages).
// - Runs on its own thread; every public method is thread-safe and returns
//   immediately. Callbacks run on the chat thread.
// - Reconnects automatically (every few seconds) and rejoins the room.

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace conf {

struct ChatSettings {
  std::string host;        // where to connect (IP or host name)
  std::uint16_t port = 5222;
  std::string domain;      // XMPP domain, e.g. conference.lan
  std::string muc;         // MUC domain, e.g. rooms.conference.lan
  std::string pin;         // expected SPKI SHA-256 (hex) of the server cert
  std::string nick;        // display name
};

struct ChatMessage {
  std::string room;
  std::string from;        // nick of the sender
  std::string to;          // private: the other party's nick; room: empty
  std::string body;
  std::string stamp;       // history: original time (XEP-0203), else empty
  bool is_private = false;
  bool outgoing = false;   // private messages we sent (rooms echo ours back)
  bool history = false;    // delivered from the room history on join
  bool self = false;       // sent by us (room message echoed by the server)
};

class ChatClient {
 public:
  struct Callbacks {
    // Connection state; `detail` explains a failure / disconnect.
    std::function<void(bool connected, const std::string& detail)> on_state;
    // Joined (our nick) / left a room.
    std::function<void(const std::string& room, const std::string& nick)>
        on_joined;
    std::function<void(const std::string& room)> on_left;
    // Occupant list of the current room changed (sorted nicks, ours included).
    std::function<void(const std::string& room,
                       const std::vector<std::string>& nicks)>
        on_occupants;
    std::function<void(const ChatMessage&)> on_message;
    std::function<void(const std::string& error)> on_error;
  };

  ChatClient();
  ~ChatClient();
  ChatClient(const ChatClient&) = delete;
  ChatClient& operator=(const ChatClient&) = delete;

  // Start (or restart with new settings) the chat thread and connect.
  void start(ChatSettings settings, Callbacks callbacks);
  // Disconnect and join the thread.
  void stop();

  // Enter `room` (leaving the current one). Remembered across reconnects.
  void join_room(const std::string& room);
  void leave_room();
  void send_room(const std::string& body);
  void send_private(const std::string& nick, const std::string& body);
  // Change the nick used for the next join (and the current room).
  void set_nick(const std::string& nick);

  bool connected() const { return connected_.load(); }

  struct Impl;  // per-connection state (internal; used by libstrophe handlers)

 private:
  struct Command {
    enum Kind { Join, Leave, Room, Private, Nick } kind;
    std::string a, b;
  };
  void post(Command c);
  void run();

  ChatSettings settings_;
  Callbacks cb_;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> connected_{false};
  std::mutex mutex_;
  std::deque<Command> commands_;
};

// SPKI SHA-256 (hex) of a PEM certificate held in memory ("" on error).
std::string spki_sha256_hex_from_pem_data(const std::string& pem);

}  // namespace conf
