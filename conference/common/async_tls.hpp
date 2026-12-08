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

// Async control-plane transport: raw OpenSSL driven by a Boost.Asio TCP socket
// as C++20 coroutines. Sets SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER so a reader and
// a writer coroutine can run concurrently on the same SSL object (full duplex).

#include <utility>

#include <boost/asio.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <openssl/ssl.h>

#include <mutex>
#include <string>
#include <string_view>

namespace conf {

// Wraps an accepted socket + an SSL*. Owns the SSL (frees on destruction); the
// socket is RAII. All operations are coroutines.
class AsyncSsl {
 public:
  AsyncSsl(boost::asio::ip::tcp::socket socket, SSL* ssl);
  ~AsyncSsl();

  AsyncSsl(const AsyncSsl&) = delete;
  AsyncSsl& operator=(const AsyncSsl&) = delete;

  // TLS handshake. Returns the error code (empty on success).
  boost::asio::awaitable<boost::system::error_code> handshake(bool server);

  // Read/write some bytes. Returns 0 on EOF (read) or error.
  boost::asio::awaitable<std::size_t> read_some(
      boost::asio::mutable_buffer buf);
  boost::asio::awaitable<std::size_t> write_some(
      boost::asio::const_buffer buf);

  SSL* ssl() const { return ssl_; }

  // Close the underlying socket (cancels pending async operations).
  void close();

  // Why the last handshake / read_some / write_some failed (for logs).
  std::string last_error() const;

 private:
  void set_error(std::string why);

  boost::asio::ip::tcp::socket socket_;
  SSL* ssl_ = nullptr;
  mutable std::mutex error_mutex_;
  std::string last_error_;
};

// Framed I/O over AsyncSsl (4-byte big-endian length prefix, max frame size).
// Returns false on EOF (read) or write failure; throws ProtocolError on an
// oversize frame.
boost::asio::awaitable<bool> async_read_frame(AsyncSsl& ssl,
                                              std::size_t max_frame_size,
                                              std::string& out);
boost::asio::awaitable<bool> async_write_frame(AsyncSsl& ssl,
                                               std::string_view payload);

}  // namespace conf
