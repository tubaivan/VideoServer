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

// Control-protocol constants and message types.
//
// The control channel is length-prefixed UTF-8 JSON over TLS/TCP. Every frame
// carries a message type, request id, session id and payload (see
// architecture.md "Control protocol"). The types below are the authoritative
// set the server validates against.
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace conf {

// Maximum accepted frame size for the control protocol (256 KiB, per spec).
inline constexpr std::size_t kMaxFrameSize = 256 * 1024;

// Placeholder default control port. Real value is per-deployment and pinned
// into each client build; this is not a secret.
inline constexpr std::uint16_t kDefaultControlPort = 8443;

// Clients send a ping every kClientPingIntervalMs. The server closes a
// connection that sent nothing for client_timeout seconds (server_config,
// default kDefaultClientTimeoutSec: three missed pings).
inline constexpr int kClientPingIntervalMs = 4000;
inline constexpr unsigned kDefaultClientTimeoutSec = 13;

enum class MessageType : std::uint8_t {
  Hello = 1,
  Welcome,
  RoomList,
  RoomJoin,
  RoomLeave,
  ParticipantSnapshot,
  ParticipantUpdate,
  MediaOffer,
  MediaAnswer,
  MediaIce,
  MediaState,
  ScreenRequest,
  ScreenGrant,
  ScreenRelease,
  Ping,
  Pong,
  Error,
};

// Wire string for each message type; must round-trip with the JSON protocol.
constexpr std::string_view to_string(MessageType t) noexcept {
  switch (t) {
    case MessageType::Hello: return "hello";
    case MessageType::Welcome: return "welcome";
    case MessageType::RoomList: return "room.list";
    case MessageType::RoomJoin: return "room.join";
    case MessageType::RoomLeave: return "room.leave";
    case MessageType::ParticipantSnapshot: return "participant.snapshot";
    case MessageType::ParticipantUpdate: return "participant.update";
    case MessageType::MediaOffer: return "media.offer";
    case MessageType::MediaAnswer: return "media.answer";
    case MessageType::MediaIce: return "media.ice";
    case MessageType::MediaState: return "media.state";
    case MessageType::ScreenRequest: return "screen.request";
    case MessageType::ScreenGrant: return "screen.grant";
    case MessageType::ScreenRelease: return "screen.release";
    case MessageType::Ping: return "ping";
    case MessageType::Pong: return "pong";
    case MessageType::Error: return "error";
  }
  return "error";
}

// Returns true if `s` names a known message type (case-sensitive), writing it
// to `out`. Unknown names return false and leave `out` unchanged.
constexpr bool from_string(std::string_view s, MessageType& out) noexcept {
  for (int i = static_cast<int>(MessageType::Hello);
       i <= static_cast<int>(MessageType::Error); ++i) {
    MessageType t = static_cast<MessageType>(i);
    if (to_string(t) == s) {
      out = t;
      return true;
    }
  }
  return false;
}

}  // namespace conf
