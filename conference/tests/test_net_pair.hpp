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

// A connected pair of TCP sockets over loopback: the portable stand-in for
// socketpair(AF_UNIX) (Windows has none). Both ends get 5 s I/O timeouts so a
// stalled test fails instead of hanging.

#include "net.hpp"

namespace test_support {

inline bool tcp_pair(int sv[2]) {
  using namespace conf::net;
  int l = tcp_listen("127.0.0.1", 0);
  const auto port = tcp_local_port(l);
  int c = tcp_connect("127.0.0.1", port, "");
  int a = static_cast<int>(::accept(l, nullptr, nullptr));
  close_socket(l);
  if (a < 0) {
    close_socket(c);
    return false;
  }
  set_socket_timeouts(a, 5);
  set_socket_timeouts(c, 5);
  sv[0] = a;
  sv[1] = c;
  return true;
}

}  // namespace test_support
