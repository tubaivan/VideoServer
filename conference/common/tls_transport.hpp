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
