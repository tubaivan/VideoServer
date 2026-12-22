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

// SPKI pin computation and enforcement for the pinned-TLS control channel.
// The client pins the SHA-256 of the server certificate's SubjectPublicKeyInfo
// (SPKI) DER and fails closed unless the peer's pin matches exactly.

#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

#include <string>
#include <string_view>

namespace conf {

// Lowercase hex SHA-256 of the certificate's SPKI DER. Throws std::runtime_error
// on failure.
std::string spki_sha256_hex(X509* cert);

// Same as above, reading a PEM certificate from a file. Throws on read/parse
// failure, and with require_rsa when the key is not RSA >= kMinRsaBits.
std::string spki_sha256_hex_from_pem(const std::string& cert_path,
                                     bool require_rsa = false);

// Normalize a pin for comparison: strip separators (':' '-' ' ') and lowercase.
std::string normalize_pin(std::string_view pin);

// Install the expected pin on an SSL connection and enforce it via a verify
// callback. The callback fails closed: no pin configured, or a mismatched pin,
// aborts the handshake. The stored pin is freed automatically with the SSL.
void ssl_enforce_pin(SSL* ssl, std::string pin_hex);

// RAII wrapper around an SSL_CTX (owns the OpenSSL pointer).
class SslContext {
 public:
  SslContext() = default;
  explicit SslContext(SSL_CTX* ctx) : ctx_(ctx) {}
  ~SslContext();

  SslContext(SslContext&& other) noexcept;
  SslContext& operator=(SslContext&& other) noexcept;
  SslContext(const SslContext&) = delete;
  SslContext& operator=(const SslContext&) = delete;

  SSL_CTX* get() const { return ctx_; }
  explicit operator bool() const { return ctx_ != nullptr; }

 private:
  SSL_CTX* ctx_ = nullptr;
};

// Crypto policy for every control-channel TLS context (no elliptic curves):
//   - TLS 1.3 only
//   - key exchange: ffdhe4096 only (finite-field DH; no X25519 / P-256 ECDHE)
//   - signatures: RSA-PSS only (no ECDSA / EdDSA)
//   - security level 3: RSA keys >= 3072 bits, >= 128-bit security
// Applied by make_server_ssl_context / make_client_ssl_context; exposed for
// tests. Throws std::runtime_error if OpenSSL rejects the policy.
void apply_crypto_policy(SSL_CTX* ctx);

// Minimum RSA modulus accepted for our own keys (security level 3 floor).
inline constexpr int kMinRsaBits = 3072;

// Throws std::runtime_error unless `key` is RSA with >= kMinRsaBits bits.
// `what` names the key in the error message.
void require_rsa_key(const EVP_PKEY* key, const std::string& what);

// TLS 1.3 server context loaded from a certificate + private key (PEM).
// Requires a client certificate (mutual TLS): the handshake fails if the
// client presents none. Self-signed client certificates are accepted at the
// TLS layer (the handshake still proves possession of the private key); the
// caller identifies the client afterwards by peer_spki_sha256_hex().
SslContext make_server_ssl_context(const std::string& cert_path,
                                   const std::string& key_path);

// TLS 1.3 server context for the WebSocket (web client) endpoint: server
// certificate only, no client certificate. The web client authenticates with a
// short-lived token instead of mutual TLS.
SslContext make_web_ssl_context(const std::string& cert_path,
                                const std::string& key_path);

// TLS 1.3 client context. With cert_path/key_path set, the client presents
// that certificate (RSA >= kMinRsaBits) for mutual TLS; throws if it cannot be
// loaded. Empty paths mean no client certificate (a production server rejects
// such a client). The server pin is enforced per connection via
// ssl_enforce_pin.
SslContext make_client_ssl_context(const std::string& cert_path = {},
                                   const std::string& key_path = {});

// SPKI SHA-256 pin (lowercase hex) of the peer's certificate, or "" when the
// peer presented none or its key is not RSA >= kMinRsaBits.
std::string peer_spki_sha256_hex(SSL* ssl);

}  // namespace conf
