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

#include "net.hpp"

#ifndef _WIN32
#include <sys/time.h>
#endif

#include <cerrno>
#include <stdexcept>

namespace conf::net {

// Connect timeout: an unreachable server (VPN down, dropped route) must fail
// in seconds so an auto-reconnecting client can back off and retry, instead of
// hanging in the OS's minutes-long TCP connect timeout.
constexpr int kConnectTimeoutMs = 5000;

namespace {
// The pending connect() result (SO_ERROR): 0 = connected, otherwise the error.
int connect_so_error(int fd) {
  int err = 0;
#ifdef _WIN32
  int len = sizeof(err);
  ::getsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_ERROR,
               reinterpret_cast<char*>(&err), &len);
#else
  socklen_t len = sizeof(err);
  ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
#endif
  return err;
}
}  // namespace

std::string sockaddr_to_ip(const sockaddr* sa) {
  char buf[INET6_ADDRSTRLEN] = {0};
  if (sa->sa_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
    inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
  } else if (sa->sa_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
    inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf));
  } else {
    return {};
  }
  return buf;
}

int tcp_listen(const std::string& ip, std::uint16_t port) {
  init_sockets();  // WSAStartup / SIGPIPE ignored, once
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  addrinfo* res = nullptr;
  const char* node = ip.empty() ? nullptr : ip.c_str();
  int rc = getaddrinfo(node, std::to_string(port).c_str(), &hints, &res);
  if (rc != 0)
    throw std::runtime_error("getaddrinfo failed: " +
                             std::string(gai_strerror(rc)));

  int fd = -1;
  for (addrinfo* ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&one), sizeof(one));
    if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 &&
        listen(fd, SOMAXCONN) == 0) {
      freeaddrinfo(res);
      return fd;
    }
    close_socket(fd);
  }
  freeaddrinfo(res);
  throw std::runtime_error("cannot bind/listen on " + ip + ":" +
                           std::to_string(port));
}

int tcp_connect(const std::string& server_ip, std::uint16_t port,
                const std::string& source_ip) {
  init_sockets();  // WSAStartup / SIGPIPE ignored, once
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  int rc = getaddrinfo(server_ip.c_str(), std::to_string(port).c_str(), &hints,
                       &res);
  if (rc != 0)
    throw std::runtime_error("cannot resolve server: " + server_ip);

  for (addrinfo* ai = res; ai; ai = ai->ai_next) {
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;

    if (!source_ip.empty()) {
      addrinfo sh{};
      sh.ai_family = ai->ai_family;
      sh.ai_socktype = SOCK_STREAM;
      sh.ai_flags = AI_NUMERICHOST;
      addrinfo* sres = nullptr;
      if (getaddrinfo(source_ip.c_str(), nullptr, &sh, &sres) != 0 || !sres) {
        if (sres) freeaddrinfo(sres);
        close_socket(fd);
        continue;
      }
      int b = bind(fd, sres->ai_addr, sres->ai_addrlen);
      freeaddrinfo(sres);
      if (b != 0) {
        close_socket(fd);
        continue;
      }
    }

    // Non-blocking connect with a timeout, so an unreachable server (VPN down,
    // dropped route) fails in seconds rather than the OS's minutes-long default.
    set_nonblocking(fd, true);
    const int cr = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (cr == 0) {  // connected immediately (e.g. loopback)
      set_nonblocking(fd, false);
      freeaddrinfo(res);
      return fd;
    }
    const int err = last_socket_error();
    const bool in_progress =
#ifdef _WIN32
        err == WSAEINPROGRESS || err == WSAEWOULDBLOCK;
#else
        err == EINPROGRESS;
#endif
    if (in_progress && wait_writable(fd, kConnectTimeoutMs) > 0 &&
        connect_so_error(fd) == 0) {
      set_nonblocking(fd, false);
      freeaddrinfo(res);
      return fd;
    }
    close_socket(fd);
  }
  freeaddrinfo(res);
  throw std::runtime_error("cannot connect to " + server_ip + ":" +
                           std::to_string(port));
}

std::uint16_t tcp_local_port(int fd) {
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return 0;
  if (ss.ss_family == AF_INET)
    return ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
  if (ss.ss_family == AF_INET6)
    return ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
  return 0;
}

std::string tcp_local_ip(int fd) {
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return {};
  return sockaddr_to_ip(reinterpret_cast<sockaddr*>(&ss));
}

std::string tcp_peer_ip(int fd) {
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return {};
  return sockaddr_to_ip(reinterpret_cast<sockaddr*>(&ss));
}

void set_socket_timeouts(int fd, int seconds) {
#ifdef _WIN32
  // Winsock takes a DWORD in milliseconds.
  const DWORD ms = static_cast<DWORD>(seconds) * 1000;
  setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_RCVTIMEO,
             reinterpret_cast<const char*>(&ms), sizeof(ms));
  setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_SNDTIMEO,
             reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
  struct timeval tv;
  tv.tv_sec = seconds;
  tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

}  // namespace conf::net
