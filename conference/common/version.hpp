#pragma once

namespace conf {

// Control-protocol version. Increment on any wire-incompatible change.
inline constexpr int kProtocolVersion = 1;

// Human-readable software version (tracked per milestone, e.g. "0.2.0").
const char* build_version() noexcept;

}  // namespace conf
