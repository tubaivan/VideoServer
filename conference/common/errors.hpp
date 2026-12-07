#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace conf {

// Thrown for any protocol-level violation: malformed framing, oversize frames,
// invalid or unknown message types/versions, schema errors.
class ProtocolError : public std::runtime_error {
 public:
  explicit ProtocolError(std::string msg) : std::runtime_error(std::move(msg)) {}
};

}  // namespace conf
