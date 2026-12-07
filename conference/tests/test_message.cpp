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

// Unit tests for message.hpp: envelope serialization/parsing, validation of
// version/type/field types, and payload round-trip.
#include "message.hpp"
#include "test_support.hpp"

#include <string>

int main() {
  using namespace conf;
  using namespace test_support;

  // Round trip with all fields populated
  {
    Message m;
    m.type = MessageType::RoomJoin;
    m.request_id = "req-1";
    m.session_id = "sess-1";
    m.payload = nlohmann::json{{"room", "general"}};
    Message p = Message::parse(m.serialize());
    CHECK_EQ(p.version, m.version);
    CHECK_EQ(static_cast<int>(p.type), static_cast<int>(m.type));
    CHECK_EQ(p.request_id, m.request_id);
    CHECK_EQ(p.session_id, m.session_id);
    CHECK_EQ(p.payload["room"].get<std::string>(), "general");
  }

  // Default message serializes with expected defaults
  {
    Message m;
    Message p = Message::parse(m.serialize());
    CHECK_EQ(p.version, kProtocolVersion);
    CHECK_EQ(static_cast<int>(p.type), static_cast<int>(MessageType::Error));
    CHECK_EQ(p.request_id, "");
    CHECK_EQ(p.session_id, "");
    CHECK(p.payload.is_object());
    CHECK(p.payload.empty());
  }

  // Missing type
  CHECK_THROWS_AS(Message::parse(R"({"version":1})"), ProtocolError);
  // Wrong version
  CHECK_THROWS_AS(Message::parse(R"({"version":99,"type":"hello"})"),
                  ProtocolError);
  // Unknown type
  CHECK_THROWS_AS(Message::parse(R"({"version":1,"type":"nope"})"),
                  ProtocolError);
  // Malformed JSON
  CHECK_THROWS_AS(Message::parse("{not json"), ProtocolError);
  // Top-level not an object
  CHECK_THROWS_AS(Message::parse("[1,2,3]"), ProtocolError);
  CHECK_THROWS_AS(Message::parse("42"), ProtocolError);
  CHECK_THROWS_AS(Message::parse("\"hi\""), ProtocolError);
  // payload not an object
  CHECK_THROWS_AS(Message::parse(R"({"version":1,"type":"ping","payload":42})"),
                  ProtocolError);
  CHECK_THROWS_AS(Message::parse(R"({"version":1,"type":"ping","payload":"x"})"),
                  ProtocolError);
  // request_id not a string
  CHECK_THROWS_AS(Message::parse(R"({"version":1,"type":"ping","request_id":7})"),
                  ProtocolError);
  // session_id not a string
  CHECK_THROWS_AS(Message::parse(R"({"version":1,"type":"ping","session_id":{}})"),
                  ProtocolError);
  // version not an integer
  CHECK_THROWS_AS(Message::parse(R"({"version":"1","type":"ping"})"),
                  ProtocolError);
  CHECK_THROWS_AS(Message::parse(R"({"version":1.0,"type":"ping"})"),
                  ProtocolError);
  // type not a string
  CHECK_THROWS_AS(Message::parse(R"({"version":1,"type":7})"), ProtocolError);

  // Missing optional fields default to empty
  {
    Message p = Message::parse(R"({"version":1,"type":"ping"})");
    CHECK_EQ(p.request_id, "");
    CHECK_EQ(p.session_id, "");
    CHECK(p.payload.is_object());
    CHECK(p.payload.empty());
  }

  // Nested payload round-trips
  {
    Message m;
    m.type = MessageType::MediaOffer;
    m.payload = nlohmann::json{{"sdp", "v=0..."},
                               {"n", 3},
                               {"flags", nlohmann::json::array({true, false})}};
    Message p = Message::parse(m.serialize());
    CHECK_EQ(p.payload["sdp"].get<std::string>(), "v=0...");
    CHECK_EQ(p.payload["n"].get<int>(), 3);
    CHECK_EQ(p.payload["flags"].size(), 2u);
    CHECK(p.payload["flags"][0].get<bool>());
    CHECK(!p.payload["flags"][1].get<bool>());
  }

  // serialize output is valid UTF-8 JSON beginning with '{'
  {
    Message m;
    m.type = MessageType::Hello;
    std::string body = m.serialize();
    CHECK(!body.empty());
    CHECK(body.front() == '{');
    CHECK(body.back() == '}');
  }

  return finish();
}
