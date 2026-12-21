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

#include "socket_compat.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#endif

#include <stdexcept>

namespace conf::net {

void init_sockets() {
  static const bool once = [] {
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
      throw std::runtime_error("WSAStartup failed");
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
  }();
  (void)once;
}

void close_socket(int fd) {
  if (fd < 0) return;
#ifdef _WIN32
  ::closesocket(static_cast<SOCKET>(fd));
#else
  ::close(fd);
#endif
}

void shutdown_socket(int fd) {
  if (fd < 0) return;
#ifdef _WIN32
  ::shutdown(static_cast<SOCKET>(fd), SD_BOTH);
#else
  ::shutdown(fd, SHUT_RDWR);
#endif
}

int wait_readable(int fd, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD p{};
  p.fd = static_cast<SOCKET>(fd);
  p.events = POLLRDNORM;
  return ::WSAPoll(&p, 1, timeout_ms);
#else
  pollfd p{fd, POLLIN, 0};
  return ::poll(&p, 1, timeout_ms);
#endif
}

int wait_writable(int fd, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD p{};
  p.fd = static_cast<SOCKET>(fd);
  p.events = POLLWRNORM;
  return ::WSAPoll(&p, 1, timeout_ms);
#else
  pollfd p{fd, POLLOUT, 0};
  return ::poll(&p, 1, timeout_ms);
#endif
}

void set_nonblocking(int fd, bool on) {
#ifdef _WIN32
  u_long mode = on ? 1UL : 0UL;
  ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode);
#else
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return;
  ::fcntl(fd, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

int last_socket_error() {
#ifdef _WIN32
  return ::WSAGetLastError();
#else
  return errno;
#endif
}

bool is_timeout_error(int err) {
#ifdef _WIN32
  return err == WSAETIMEDOUT || err == WSAEWOULDBLOCK;
#else
  return err == EAGAIN || err == EWOULDBLOCK;
#endif
}

std::string socket_error_string(int err) {
#ifdef _WIN32
  char* msg = nullptr;
  const DWORD n = FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, static_cast<DWORD>(err), 0, reinterpret_cast<char*>(&msg), 0,
      nullptr);
  std::string s = n && msg ? std::string(msg, n) : "error " + std::to_string(err);
  if (msg) LocalFree(msg);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == '.'))
    s.pop_back();
  return s;
#else
  return std::strerror(err);
#endif
}

}  // namespace conf::net
