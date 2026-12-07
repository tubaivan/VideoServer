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
