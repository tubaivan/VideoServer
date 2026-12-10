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

// Unit tests for net.hpp: listen/connect round trip, address helpers, source
// binding, and fail-closed connect behavior.
#include "net.hpp"
#include "test_support.hpp"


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
  int afd = static_cast<int>(accept(lfd, nullptr, nullptr));
  CHECK(afd >= 0);
  CHECK_EQ(tcp_peer_ip(afd), "127.0.0.1");
  CHECK_EQ(tcp_peer_ip(cfd), "127.0.0.1");

  close_socket(afd);
  close_socket(cfd);
  close_socket(lfd);

  // Connecting with an unavailable source IP fails closed.
  CHECK_THROWS_AS(tcp_connect("127.0.0.1", port, "192.0.2.99"),
                  std::runtime_error);

  // Connecting to a closed port fails.
  {
    int l2 = tcp_listen("127.0.0.1", 0);
    std::uint16_t p2 = tcp_local_port(l2);
    close_socket(l2);
    CHECK_THROWS_AS(tcp_connect("127.0.0.1", p2, "127.0.0.1"),
                    std::runtime_error);
  }

  return finish();
}
