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

// JSON message envelope for the control protocol. See docs/protocol.md.

#include "errors.hpp"
#include "protocol.hpp"
#include "version.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace conf {

// One control-protocol message. The envelope always carries a version, message
// type, request id, session id and a payload object.
struct Message {
  int version = kProtocolVersion;
  MessageType type = MessageType::Error;
  std::string request_id;  // client-chosen correlation id ("" if none)
  std::string session_id;  // server-issued session id ("" if none)
  nlohmann::json payload = nlohmann::json::object();

  // Serialize to the JSON frame body (without the length prefix).
  std::string serialize() const;

  // Parse a JSON frame body into a Message. Throws ProtocolError on malformed
  // JSON, non-object envelope, unsupported version, unknown type, or a payload
  // that is not an object.
  static Message parse(std::string_view body);
};

}  // namespace conf
