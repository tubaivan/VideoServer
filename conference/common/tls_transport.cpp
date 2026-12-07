#include "tls_transport.hpp"

#include "frame.hpp"

namespace conf {

bool ssl_write_all(SSL* ssl, const char* data, std::size_t n) {
  std::size_t off = 0;
  while (off < n) {
    int r = SSL_write(ssl, data + off, static_cast<int>(n - off));
    if (r <= 0) return false;
    off += static_cast<std::size_t>(r);
  }
  return true;
}

bool ssl_read_exact(SSL* ssl, char* data, std::size_t n) {
  std::size_t off = 0;
  while (off < n) {
    int r = SSL_read(ssl, data + off, static_cast<int>(n - off));
    if (r <= 0) return false;
    off += static_cast<std::size_t>(r);
  }
  return true;
}

bool ssl_write_frame(SSL* ssl, std::string_view payload) {
  std::string frame = encode_frame(payload);
  return ssl_write_all(ssl, frame.data(), frame.size());
}

bool ssl_read_frame(SSL* ssl, std::size_t max_frame_size, std::string& out) {
  unsigned char hdr[4];
  if (!ssl_read_exact(ssl, reinterpret_cast<char*>(hdr), 4)) return false;
  std::uint32_t len = (static_cast<std::uint32_t>(hdr[0]) << 24) |
                      (static_cast<std::uint32_t>(hdr[1]) << 16) |
                      (static_cast<std::uint32_t>(hdr[2]) << 8) |
                      (static_cast<std::uint32_t>(hdr[3]));
  if (len > max_frame_size)
    throw ProtocolError("frame too large: " + std::to_string(len));
  out.resize(len);
  if (len == 0) return true;
  return ssl_read_exact(ssl, out.data(), len);
}

SslWriter::~SslWriter() {
  if (ssl_) SSL_free(ssl_);
}

bool SslWriter::send(std::string_view payload) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (!ssl_) return false;
  return ssl_write_frame(ssl_, payload);
}

}  // namespace conf
