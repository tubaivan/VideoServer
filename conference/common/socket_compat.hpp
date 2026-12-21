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

// The few socket calls that differ between POSIX and Windows (Winsock).
//
// Sockets are passed around as `int`, as before: on Windows a SOCKET is a
// small kernel handle value, and OpenSSL's SSL_set_fd takes an int there too.
// INVALID_SOCKET converts to -1, so `fd < 0` still means "no socket".

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <string>

namespace conf::net {

// Once per process before any socket call (WSAStartup on Windows; ignores
// SIGPIPE on POSIX so a write to a closed peer fails instead of killing us).
// Idempotent and thread-safe.
void init_sockets();

// Close / shut down both directions of a socket.
void close_socket(int fd);
void shutdown_socket(int fd);

// Wait until `fd` is readable (or has an error / was closed). Returns >0 if
// so, 0 on timeout, <0 on error (EINTR included).
int wait_readable(int fd, int timeout_ms);

// Wait until `fd` is writable (used to wait out a non-blocking connect()).
// Returns >0 if so, 0 on timeout, <0 on error.
int wait_writable(int fd, int timeout_ms);

// Put the socket into non-blocking (true) or blocking (false) mode.
void set_nonblocking(int fd, bool on);

// The last socket error of this thread (errno / WSAGetLastError()), and
// whether it means a receive/send timeout (SO_RCVTIMEO / SO_SNDTIMEO).
int last_socket_error();
bool is_timeout_error(int err);
std::string socket_error_string(int err);

}  // namespace conf::net
