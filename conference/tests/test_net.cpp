// Unit tests for net.hpp: listen/connect round trip, address helpers, source
// binding, and fail-closed connect behavior.
#include "net.hpp"
#include "test_support.hpp"

#include <unistd.h>

int main() {
  using namespace conf::net;
  using namespace test_support;

  // Listen on loopback with an ephemeral port.
  int lfd = tcp_listen("127.0.0.1", 0);
  CHECK(lfd >= 0);
  std::uint16_t port = tcp_local_port(lfd);
  CHECK(port > 0);
  CHECK_EQ(tcp_local_ip(lfd), "127.0.0.1");

  // Connect from 127.0.0.1.
  int cfd = tcp_connect("127.0.0.1", port, "127.0.0.1");
  CHECK(cfd >= 0);

  // Accept and verify peer/local addresses.
  int afd = accept(lfd, nullptr, nullptr);
  CHECK(afd >= 0);
  CHECK_EQ(tcp_peer_ip(afd), "127.0.0.1");
  CHECK_EQ(tcp_peer_ip(cfd), "127.0.0.1");

  close(afd);
  close(cfd);
  close(lfd);

  // Connecting with an unavailable source IP fails closed.
  CHECK_THROWS_AS(tcp_connect("127.0.0.1", port, "192.0.2.99"),
                  std::runtime_error);

  // Connecting to a closed port fails.
  {
    int l2 = tcp_listen("127.0.0.1", 0);
    std::uint16_t p2 = tcp_local_port(l2);
    close(l2);
    CHECK_THROWS_AS(tcp_connect("127.0.0.1", p2, "127.0.0.1"),
                    std::runtime_error);
  }

  return finish();
}
