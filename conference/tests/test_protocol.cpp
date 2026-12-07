// Unit tests for protocol.hpp: constants, message-type string round-trip,
// uniqueness of wire names, and from_string behavior.
#include "protocol.hpp"
#include "test_support.hpp"
#include "version.hpp"

int main() {
  using namespace conf;
  using namespace test_support;

  // Constants
  CHECK_EQ(kProtocolVersion, 1);
  CHECK_EQ(kMaxFrameSize, 256u * 1024u);
  CHECK_EQ(kDefaultControlPort, 8443);

  // to_string / from_string round trip
  for (int i = static_cast<int>(MessageType::Hello);
       i <= static_cast<int>(MessageType::Error); ++i) {
    MessageType t = static_cast<MessageType>(i);
    std::string_view s = to_string(t);
    CHECK(!s.empty());
    MessageType back{};
    CHECK(from_string(s, back));
    CHECK_EQ(static_cast<int>(back), static_cast<int>(t));
  }

  // from_string unknown -> false and leaves out unchanged
  {
    MessageType out = MessageType::Ping;
    CHECK(!from_string("bogus", out));
    CHECK_EQ(static_cast<int>(out), static_cast<int>(MessageType::Ping));
    CHECK(!from_string("", out));
  }

  // Case sensitivity
  {
    MessageType out{};
    CHECK(!from_string("HELLO", out));
    CHECK(!from_string("Ping", out));
    CHECK(!from_string("Room.Join", out));
  }

  // Known strings map to the right type
  {
    MessageType out{};
    CHECK(from_string("hello", out) && out == MessageType::Hello);
    CHECK(from_string("welcome", out) && out == MessageType::Welcome);
    CHECK(from_string("room.join", out) && out == MessageType::RoomJoin);
    CHECK(from_string("media.offer", out) && out == MessageType::MediaOffer);
    CHECK(from_string("screen.grant", out) && out == MessageType::ScreenGrant);
    CHECK(from_string("ping", out) && out == MessageType::Ping);
    CHECK(from_string("pong", out) && out == MessageType::Pong);
    CHECK(from_string("error", out) && out == MessageType::Error);
  }

  // Wire names are unique (no two types share a string)
  for (int i = static_cast<int>(MessageType::Hello);
       i <= static_cast<int>(MessageType::Error); ++i) {
    for (int j = i + 1; j <= static_cast<int>(MessageType::Error); ++j) {
      CHECK(!(to_string(static_cast<MessageType>(i)) ==
              to_string(static_cast<MessageType>(j))));
    }
  }

  return finish();
}
