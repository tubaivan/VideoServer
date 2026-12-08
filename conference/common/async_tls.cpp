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

#include "async_tls.hpp"

#include "errors.hpp"
#include "frame.hpp"
#include "tls_transport.hpp"

#include <utility>

namespace conf {

using boost::asio::use_awaitable;
using boost::asio::redirect_error;

AsyncSsl::AsyncSsl(boost::asio::ip::tcp::socket socket, SSL* ssl)
    : socket_(std::move(socket)), ssl_(ssl) {
  socket_.non_blocking(true);
  SSL_set_fd(ssl_, socket_.native_handle());
  SSL_set_mode(ssl_, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                         SSL_MODE_ENABLE_PARTIAL_WRITE);
}

AsyncSsl::~AsyncSsl() {
  if (ssl_) SSL_free(ssl_);
}

void AsyncSsl::close() {
  boost::system::error_code ec;
  socket_.close(ec);
}

std::string AsyncSsl::last_error() const {
  std::lock_guard<std::mutex> lk(error_mutex_);
  return last_error_.empty() ? "unknown" : last_error_;
}

void AsyncSsl::set_error(std::string why) {
  std::lock_guard<std::mutex> lk(error_mutex_);
  last_error_ = std::move(why);
}

boost::asio::awaitable<boost::system::error_code> AsyncSsl::handshake(
    bool server) {
  if (server)
    SSL_set_accept_state(ssl_);
  else
    SSL_set_connect_state(ssl_);

  for (;;) {
    int r = server ? SSL_accept(ssl_) : SSL_connect(ssl_);
    if (r == 1) co_return boost::system::error_code{};
    int err = SSL_get_error(ssl_, r);
    if (err == SSL_ERROR_WANT_READ) {
      boost::system::error_code ec;
      co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_read,
                                  redirect_error(use_awaitable, ec));
      if (ec) {
        set_error("socket: " + ec.message());
        co_return ec;
      }
    } else if (err == SSL_ERROR_WANT_WRITE) {
      boost::system::error_code ec;
      co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_write,
                                  redirect_error(use_awaitable, ec));
      if (ec) {
        set_error("socket: " + ec.message());
        co_return ec;
      }
    } else {
      set_error(ssl_failure_reason(ssl_, r));
      co_return boost::system::error_code(boost::asio::error::eof);
    }
  }
}

boost::asio::awaitable<std::size_t> AsyncSsl::read_some(
    boost::asio::mutable_buffer buf) {
  for (;;) {
    int r = SSL_read(ssl_, buf.data(), static_cast<int>(buf.size()));
    if (r > 0) co_return static_cast<std::size_t>(r);
    int err = SSL_get_error(ssl_, r);
    if (err == SSL_ERROR_WANT_READ) {
      boost::system::error_code ec;
      co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_read,
                                  redirect_error(use_awaitable, ec));
      if (ec) {
        set_error("socket: " + ec.message());
        co_return 0;
      }
    } else if (err == SSL_ERROR_WANT_WRITE) {
      boost::system::error_code ec;
      co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_write,
                                  redirect_error(use_awaitable, ec));
      if (ec) {
        set_error("socket: " + ec.message());
        co_return 0;
      }
    } else {
      set_error(ssl_failure_reason(ssl_, r));  // EOF or error
      co_return 0;
    }
  }
}

boost::asio::awaitable<std::size_t> AsyncSsl::write_some(
    boost::asio::const_buffer buf) {
  for (;;) {
    int r = SSL_write(ssl_, buf.data(), static_cast<int>(buf.size()));
    if (r > 0) co_return static_cast<std::size_t>(r);
    int err = SSL_get_error(ssl_, r);
    if (err == SSL_ERROR_WANT_READ) {
      boost::system::error_code ec;
      co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_read,
                                  redirect_error(use_awaitable, ec));
      if (ec) {
        set_error("socket: " + ec.message());
        co_return 0;
      }
    } else if (err == SSL_ERROR_WANT_WRITE) {
      boost::system::error_code ec;
      co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_write,
                                  redirect_error(use_awaitable, ec));
      if (ec) {
        set_error("socket: " + ec.message());
        co_return 0;
      }
    } else {
      set_error(ssl_failure_reason(ssl_, r));
      co_return 0;
    }
  }
}

boost::asio::awaitable<bool> async_read_frame(AsyncSsl& ssl,
                                              std::size_t max_frame_size,
                                              std::string& out) {
  unsigned char hdr[4];
  std::size_t n = 0;
  while (n < 4) {
    std::size_t r =
        co_await ssl.read_some(boost::asio::buffer(hdr + n, 4 - n));
    if (r == 0) co_return false;
    n += r;
  }
  std::uint32_t len = (static_cast<std::uint32_t>(hdr[0]) << 24) |
                      (static_cast<std::uint32_t>(hdr[1]) << 16) |
                      (static_cast<std::uint32_t>(hdr[2]) << 8) |
                      (static_cast<std::uint32_t>(hdr[3]));
  if (len > max_frame_size)
    throw ProtocolError("frame too large: " + std::to_string(len));
  out.resize(len);
  n = 0;
  while (n < len) {
    std::size_t r = co_await ssl.read_some(
        boost::asio::buffer(out.data() + n, len - n));
    if (r == 0) co_return false;
    n += r;
  }
  co_return true;
}

boost::asio::awaitable<bool> async_write_frame(AsyncSsl& ssl,
                                               std::string_view payload) {
  std::string frame = encode_frame(payload);
  std::size_t n = 0;
  while (n < frame.size()) {
    std::size_t r = co_await ssl.write_some(
        boost::asio::buffer(frame.data() + n, frame.size() - n));
    if (r == 0) co_return false;
    n += r;
  }
  co_return true;
}

}  // namespace conf
