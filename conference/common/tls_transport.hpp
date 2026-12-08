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

// Blocking framed I/O over an established SSL connection. Returns false on EOF
// or I/O error; throws ProtocolError on an oversize frame.

#include "errors.hpp"
#include "protocol.hpp"

#include <openssl/ssl.h>

#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>

namespace conf {

bool ssl_write_all(SSL* ssl, const char* data, std::size_t n);
bool ssl_read_exact(SSL* ssl, char* data, std::size_t n);

// Human-readable reason for a failed SSL_read/SSL_write/SSL_accept/SSL_connect
// that returned `ret`. Call right after the failing call (uses errno and the
// OpenSSL error queue, which it clears). E.g. "connection closed by peer",
// "timed out", "Connection reset by peer", "TLS error: ...".
std::string ssl_failure_reason(SSL* ssl, int ret);

// Reason for the last failure of ssl_write_all / ssl_read_exact (and so the
// frame functions) on the calling thread.
const std::string& last_ssl_io_error();

// Write a length-prefixed frame containing `payload`.
bool ssl_write_frame(SSL* ssl, std::string_view payload);

// Read one frame's payload. Returns false on EOF/close; throws ProtocolError
// if the declared length exceeds max_frame_size.
bool ssl_read_frame(SSL* ssl, std::size_t max_frame_size, std::string& out);

// Owns an established SSL connection (frees it on destruction) and serializes
// framed writes across threads. Share via std::shared_ptr so the write path
// (and the underlying SSL object) lives exactly as long as any writer needs it
// — the reader still uses ssl() directly on its own thread.
class SslWriter {
 public:
  explicit SslWriter(SSL* ssl) : ssl_(ssl) {}
  ~SslWriter();

  SslWriter(const SslWriter&) = delete;
  SslWriter& operator=(const SslWriter&) = delete;

  SSL* ssl() const { return ssl_; }

  // Thread-safe framed write of `payload`. Returns false on write failure.
  bool send(std::string_view payload);

 private:
  SSL* ssl_ = nullptr;
  std::mutex mutex_;
};

}  // namespace conf
