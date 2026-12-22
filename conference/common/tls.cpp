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

#include "tls.hpp"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/tls1.h>

#include <cctype>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace conf {

namespace {

int g_pin_ex_index = -1;

void pin_free(void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*) {
  delete static_cast<std::string*>(ptr);
}

void ensure_pin_index() {
  if (g_pin_ex_index < 0)
    g_pin_ex_index = SSL_get_ex_new_index(0, const_cast<char*>("spki_pin"),
                                          nullptr, nullptr, pin_free);
}

int pin_verify_callback(int /*preverify_ok*/, X509_STORE_CTX* ctx) {
  SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(
      ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
  const std::string* pin =
      ssl ? static_cast<const std::string*>(SSL_get_ex_data(ssl, g_pin_ex_index))
          : nullptr;
  if (!pin || pin->empty()) return 0;  // fail closed
  X509* cert = X509_STORE_CTX_get0_cert(ctx);
  if (!cert) return 0;
  std::string actual;
  try {
    actual = spki_sha256_hex(cert);
  } catch (...) {
    return 0;
  }
  return actual == *pin ? 1 : 0;
}

// Server-side verify callback: accept the (self-signed) client certificate at
// the TLS layer. TLS 1.3 CertificateVerify still proves the client holds the
// matching private key; authorization is by SPKI pin after the handshake.
int accept_client_cert(int /*preverify_ok*/, X509_STORE_CTX* /*ctx*/) {
  return 1;
}

}  // namespace

std::string spki_sha256_hex(X509* cert) {
  int len = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), nullptr);
  if (len < 0) throw std::runtime_error("i2d_X509_PUBKEY length failed");

  std::string der(static_cast<std::size_t>(len), '\0');
  unsigned char* p = reinterpret_cast<unsigned char*>(der.data());
  if (i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &p) != len)
    throw std::runtime_error("i2d_X509_PUBKEY encode failed");

  unsigned char md[SHA256_DIGEST_LENGTH];
  if (SHA256(reinterpret_cast<const unsigned char*>(der.data()), len, md) ==
      nullptr)
    throw std::runtime_error("SHA256 failed");

  static const char* hex = "0123456789abcdef";
  std::string out;
  out.reserve(SHA256_DIGEST_LENGTH * 2);
  for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
    out.push_back(hex[md[i] >> 4]);
    out.push_back(hex[md[i] & 0x0f]);
  }
  return out;
}

std::string spki_sha256_hex_from_pem(const std::string& cert_path,
                                     bool require_rsa) {
  std::ifstream f(cert_path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open cert: " + cert_path);
  std::string pem((std::istreambuf_iterator<char>(f)),
                  std::istreambuf_iterator<char>());

  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (!bio) throw std::runtime_error("BIO_new_mem_buf failed");
  X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (!cert) throw std::runtime_error("cannot parse cert: " + cert_path);

  std::string pin;
  try {
    if (require_rsa) require_rsa_key(X509_get0_pubkey(cert), cert_path);
    pin = spki_sha256_hex(cert);
  } catch (...) {
    X509_free(cert);
    throw;
  }
  X509_free(cert);
  return pin;
}

std::string normalize_pin(std::string_view pin) {
  std::string out;
  out.reserve(pin.size());
  for (char c : pin) {
    if (c == ':' || c == '-' || c == ' ') continue;
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

void ssl_enforce_pin(SSL* ssl, std::string pin_hex) {
  ensure_pin_index();
  auto* stored = new std::string(normalize_pin(pin_hex));
  if (SSL_set_ex_data(ssl, g_pin_ex_index, stored) != 1) {
    delete stored;
    throw std::runtime_error("SSL_set_ex_data failed");
  }
  SSL_set_verify(ssl, SSL_VERIFY_PEER, pin_verify_callback);
}

SslContext::~SslContext() {
  if (ctx_) SSL_CTX_free(ctx_);
}

SslContext::SslContext(SslContext&& other) noexcept : ctx_(other.ctx_) {
  other.ctx_ = nullptr;
}

SslContext& SslContext::operator=(SslContext&& other) noexcept {
  if (this != &other) {
    if (ctx_) SSL_CTX_free(ctx_);
    ctx_ = other.ctx_;
    other.ctx_ = nullptr;
  }
  return *this;
}

void require_rsa_key(const EVP_PKEY* key, const std::string& what) {
  if (!key || !EVP_PKEY_is_a(key, "RSA"))
    throw std::runtime_error("key is not RSA (EC keys are not accepted): " +
                             what);
  if (EVP_PKEY_get_bits(key) < kMinRsaBits)
    throw std::runtime_error("RSA key too small (< " +
                             std::to_string(kMinRsaBits) + " bits): " + what);
}

void apply_crypto_policy(SSL_CTX* ctx) {
  if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1)
    throw std::runtime_error("cannot set TLS 1.3 minimum");
  // Non-EC key exchange only. ffdhe4096 relies on finite-field discrete log,
  // not on elliptic curves.
  if (SSL_CTX_set1_groups_list(ctx, "ffdhe4096") != 1)
    throw std::runtime_error("cannot set TLS groups (ffdhe4096)");
  // RSA-PSS signatures only: an ECDSA/EdDSA certificate cannot be used.
  if (SSL_CTX_set1_sigalgs_list(
          ctx, "rsa_pss_rsae_sha512:rsa_pss_rsae_sha384:rsa_pss_rsae_sha256") !=
      1)
    throw std::runtime_error("cannot set TLS signature algorithms");
  // Level 3: RSA >= 3072 bits, DH >= 3072 bits, 128-bit security.
  SSL_CTX_set_security_level(ctx, 3);
}

SslContext make_server_ssl_context(const std::string& cert_path,
                                   const std::string& key_path) {
  SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
  if (!ctx) throw std::runtime_error("SSL_CTX_new (server) failed");
  try {
    apply_crypto_policy(ctx);
  } catch (...) {
    SSL_CTX_free(ctx);
    throw;
  }
  if (SSL_CTX_use_certificate_chain_file(ctx, cert_path.c_str()) != 1) {
    SSL_CTX_free(ctx);
    throw std::runtime_error("cannot load certificate: " + cert_path);
  }
  if (SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) !=
      1) {
    SSL_CTX_free(ctx);
    throw std::runtime_error("cannot load private key: " + key_path);
  }
  try {
    require_rsa_key(SSL_CTX_get0_privatekey(ctx), key_path);
  } catch (...) {
    SSL_CTX_free(ctx);
    throw;
  }
  // Mutual TLS: a client certificate is mandatory. Client certificates are
  // self-signed, so chain verification is skipped here (accept_client_cert);
  // identity is the SPKI pin, checked by the server against its database.
  // No TLS 1.3 session tickets: sessions are never resumed, and a ticket is a
  // non-application record that would make a client's SSL_read (taken under
  // its I/O lock once poll() reports data) block waiting for real data.
  SSL_CTX_set_num_tickets(ctx, 0);
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                     accept_client_cert);
  return SslContext(ctx);
}

SslContext make_web_ssl_context(const std::string& cert_path,
                                const std::string& key_path) {
  SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
  if (!ctx) throw std::runtime_error("SSL_CTX_new (web) failed");
  // TLS 1.3 only, but with the default crypto policy: a browser must be able
  // to connect (the restrictive no-EC/ffdhe4096 policy is for the mutual-TLS
  // control channel, not for the browser-facing WebSocket endpoint).
  if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1) {
    SSL_CTX_free(ctx);
    throw std::runtime_error("cannot set TLS 1.3 minimum");
  }
  if (SSL_CTX_use_certificate_chain_file(ctx, cert_path.c_str()) != 1) {
    SSL_CTX_free(ctx);
    throw std::runtime_error("cannot load certificate: " + cert_path);
  }
  if (SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) !=
      1) {
    SSL_CTX_free(ctx);
    throw std::runtime_error("cannot load private key: " + key_path);
  }
  try {
    require_rsa_key(SSL_CTX_get0_privatekey(ctx), key_path);
  } catch (...) {
    SSL_CTX_free(ctx);
    throw;
  }
  // Server-authenticated only: the browser verifies our certificate; the web
  // client is authenticated by a short-lived token (see web_tokens).
  SSL_CTX_set_num_tickets(ctx, 0);
  return SslContext(ctx);
}

SslContext make_client_ssl_context(const std::string& cert_path,
                                   const std::string& key_path) {
  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
  if (!ctx) throw std::runtime_error("SSL_CTX_new (client) failed");
  SslContext owned(ctx);
  apply_crypto_policy(ctx);
  if (!cert_path.empty() || !key_path.empty()) {
    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path.c_str()) != 1)
      throw std::runtime_error("cannot load client certificate: " + cert_path);
    if (SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) !=
        1)
      throw std::runtime_error("cannot load client private key: " + key_path);
    if (SSL_CTX_check_private_key(ctx) != 1)
      throw std::runtime_error("client key does not match certificate: " +
                               key_path);
    require_rsa_key(SSL_CTX_get0_privatekey(ctx), key_path);
  }
  return owned;
}

std::string peer_spki_sha256_hex(SSL* ssl) {
  X509* cert = SSL_get1_peer_certificate(ssl);
  if (!cert) return {};
  std::string pin;
  try {
    require_rsa_key(X509_get0_pubkey(cert), "peer certificate");
    pin = spki_sha256_hex(cert);
  } catch (...) {
    pin.clear();
  }
  X509_free(cert);
  return pin;
}

}  // namespace conf
