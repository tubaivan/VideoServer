#include "message.hpp"

namespace conf {

std::string Message::serialize() const {
  nlohmann::json j;
  j["version"] = version;
  j["type"] = std::string(to_string(type));
  j["request_id"] = request_id;
  j["session_id"] = session_id;
  j["payload"] = payload;
  return j.dump();
}

Message Message::parse(std::string_view body) {
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(std::string(body));
  } catch (const nlohmann::json::exception& e) {
    throw ProtocolError(std::string("invalid JSON: ") + e.what());
  }
  if (!j.is_object()) throw ProtocolError("message must be a JSON object");

  Message m;

  if (!j.contains("version") || !j["version"].is_number_integer())
    throw ProtocolError("message missing integer 'version'");
  m.version = j["version"].get<int>();
  if (m.version != kProtocolVersion)
    throw ProtocolError("unsupported protocol version: " +
                        std::to_string(m.version));

  if (!j.contains("type") || !j["type"].is_string())
    throw ProtocolError("message missing string 'type'");
  std::string t = j["type"].get<std::string>();
  if (!from_string(t, m.type)) throw ProtocolError("unknown message type: " + t);

  if (j.contains("request_id")) {
    if (!j["request_id"].is_string())
      throw ProtocolError("'request_id' must be a string");
    m.request_id = j["request_id"].get<std::string>();
  }
  if (j.contains("session_id")) {
    if (!j["session_id"].is_string())
      throw ProtocolError("'session_id' must be a string");
    m.session_id = j["session_id"].get<std::string>();
  }
  if (j.contains("payload")) {
    if (!j["payload"].is_object())
      throw ProtocolError("'payload' must be an object");
    m.payload = j["payload"];
  }

  return m;
}

}  // namespace conf
