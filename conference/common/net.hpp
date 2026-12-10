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

// Small TCP socket helpers (IPv4/IPv6). Used by the server listener and the
// client's source-IP-bound connect.

#include "socket_compat.hpp"

#include <cstdint>
#include <string>

namespace conf::net {

// Create a listening TCP socket bound to `ip` (empty = any) on `port`
// (0 = ephemeral). Returns the fd. Throws std::runtime_error on failure.
int tcp_listen(const std::string& ip, std::uint16_t port);

// Create a connected TCP socket to `server_ip:port`, binding the local end to
// `source_ip` (empty = any). Returns the fd. Throws on failure, including when
// the source address is not available locally (fail closed).
int tcp_connect(const std::string& server_ip, std::uint16_t port,
                const std::string& source_ip);

// Local port of a socket (use after tcp_listen with port 0).
std::uint16_t tcp_local_port(int fd);

// Local IP address of a socket (no port).
std::string tcp_local_ip(int fd);

// Peer IP address of a connected socket (no port).
std::string tcp_peer_ip(int fd);

// IP string (no port) from a sockaddr (IPv4 or IPv6).
std::string sockaddr_to_ip(const sockaddr* sa);

// Set SO_RCVTIMEO/SO_SNDTIMEO to bound blocking calls.
void set_socket_timeouts(int fd, int seconds);

}  // namespace conf::net
