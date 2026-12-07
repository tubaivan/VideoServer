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

// Unit tests for tls.hpp: SPKI pin computation, normalization, PEM loading,
// and pin enforcement over a real (in-process) TLS 1.3 handshake.
#include "tls.hpp"
#include "test_support.hpp"

#include <openssl/asn1.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <string>
#include <thread>

namespace {

struct CertKey {
  X509* cert = nullptr;
  EVP_PKEY* key = nullptr;
};

// Default: RSA-3072 (the policy floor; faster to generate than 4096).
CertKey make_cert(EVP_PKEY* key = nullptr) {
  CertKey ck;
  ck.key = key ? key : EVP_RSA_gen(3072);
  if (!ck.key) return ck;
  ck.cert = X509_new();
  if (!ck.cert) {
    EVP_PKEY_free(ck.key);
    ck.key = nullptr;
    return ck;
  }
  X509_set_version(ck.cert, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(ck.cert), 1);
  X509_gmtime_adj(X509_get_notBefore(ck.cert), 0);
  X509_gmtime_adj(X509_get_notAfter(ck.cert), 3600L * 24 * 365);
  X509_set_pubkey(ck.cert, ck.key);
  X509_NAME* name = X509_get_subject_name(ck.cert);
  X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                             reinterpret_cast<const unsigned char*>("conf-test"),
                             -1, -1, 0);
  X509_set_issuer_name(ck.cert, name);
  X509_sign(ck.cert, ck.key, EVP_sha256());
  return ck;
}

struct Handshake {
  bool client_ok;
  bool server_ok;
  std::string group;  // negotiated key-exchange group (client side)
};

// `policy` applies conf::apply_crypto_policy to the side(s) selected.
enum Policy { kNone = 0, kServer = 1, kClient = 2, kBoth = 3 };

Handshake run_handshake(X509* cert, EVP_PKEY* key, const std::string& pin,
                        int policy = kBoth) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return {false, false, {}};

  // Guard against a hang if either side stalls.
  struct timeval tv;
  tv.tv_sec = 5;
  tv.tv_usec = 0;
  setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(sv[1], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  std::atomic<bool> client_ok{false};
  std::atomic<bool> server_ok{false};
  std::string group;

  std::thread server([&] {
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return;
    if (policy & kServer) conf::apply_crypto_policy(ctx);
    SSL_CTX_use_certificate(ctx, cert);
    SSL_CTX_use_PrivateKey(ctx, key);
    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
      SSL_CTX_free(ctx);
      return;
    }
    SSL_set_fd(ssl, sv[0]);
    server_ok = (SSL_accept(ssl) == 1);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
  });

  std::thread client([&] {
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return;
    if (policy & kClient) conf::apply_crypto_policy(ctx);
    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
      SSL_CTX_free(ctx);
      return;
    }
    SSL_set_fd(ssl, sv[1]);
    if (!pin.empty()) conf::ssl_enforce_pin(ssl, pin);
    client_ok = (SSL_connect(ssl) == 1);
    if (client_ok) {
      const char* g = SSL_group_to_name(ssl, SSL_get_negotiated_group(ssl));
      if (g) group = g;
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
  });

  server.join();
  client.join();
  close(sv[0]);
  close(sv[1]);
  return {client_ok, server_ok, group};
}

bool all_hex(const std::string& s) {
  for (char c : s) {
    bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok) return false;
  }
  return true;
}

}  // namespace

int main() {
  using namespace conf;
  using namespace test_support;

  CertKey a = make_cert();
  CertKey b = make_cert();
  CHECK(a.cert && a.key && b.cert && b.key);

  // Pin properties
  std::string pa = spki_sha256_hex(a.cert);
  std::string pa2 = spki_sha256_hex(a.cert);
  std::string pb = spki_sha256_hex(b.cert);
  CHECK_EQ(pa.size(), 64u);
  CHECK(pa == pa2);
  CHECK(all_hex(pa));
  CHECK(pa != pb);

  // normalize_pin
  CHECK_EQ(normalize_pin("AA:BB"), "aabb");
  CHECK_EQ(normalize_pin("aa:bb"), "aabb");
  CHECK_EQ(normalize_pin("AA-BB"), "aabb");
  CHECK_EQ(normalize_pin(" aAbB "), "aabb");
  CHECK_EQ(normalize_pin("AABB"), "aabb");
  CHECK_EQ(normalize_pin(""), "");

  // from_pem round trip
  {
    const char* path = "test_cert.pem";
    FILE* f = std::fopen(path, "wb");
    CHECK(f != nullptr);
    if (f) {
      PEM_write_X509(f, a.cert);
      std::fclose(f);
      CHECK_EQ(spki_sha256_hex_from_pem(path), pa);
      std::remove(path);
    }
  }

  // from_pem: missing and malformed files throw
  CHECK_THROWS_AS(spki_sha256_hex_from_pem("/nonexistent/conf_cert.pem"),
                  std::runtime_error);
  {
    const char* path = "test_bad.pem";
    FILE* f = std::fopen(path, "wb");
    if (f) {
      std::fputs("not a certificate", f);
      std::fclose(f);
      CHECK_THROWS_AS(spki_sha256_hex_from_pem(path), std::runtime_error);
      std::remove(path);
    }
  }

  // Handshake: correct pin -> both sides succeed
  {
    Handshake h = run_handshake(a.cert, a.key, pa);
    CHECK(h.client_ok);
    CHECK(h.server_ok);
  }

  // Handshake: pin with separators/uppercase (normalized) -> succeeds
  {
    std::string mangled;
    for (std::size_t i = 0; i < pa.size(); ++i) {
      char c = pa[i];
      mangled.push_back(
          (i % 2 == 0) ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                       : c);
      if (i % 8 == 7 && i + 1 < pa.size()) mangled.push_back(':');
    }
    Handshake h = run_handshake(a.cert, a.key, mangled);
    CHECK(h.client_ok);
  }

  // Handshake: wrong pin -> client fails closed
  {
    std::string wrong = pa;
    wrong[0] = (wrong[0] == '0') ? '1' : '0';
    Handshake h = run_handshake(a.cert, a.key, wrong);
    CHECK(!h.client_ok);
  }

  // Handshake: no pin -> client connects (sanity; production always pins)
  {
    Handshake h = run_handshake(a.cert, a.key, "");
    CHECK(h.client_ok);
  }

  // Policy: key exchange is ffdhe4096 (no EC groups)
  {
    Handshake h = run_handshake(a.cert, a.key, pa);
    CHECK(h.client_ok);
    CHECK_EQ(h.group, "ffdhe4096");
  }

  // Policy: a peer that only offers EC groups cannot connect
  {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval tv{5, 0};
    for (int fd : sv) {
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    std::atomic<bool> srv_ok{false}, cli_ok{false};
    std::thread srv([&] {
      SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
      apply_crypto_policy(ctx);
      SSL_CTX_use_certificate(ctx, a.cert);
      SSL_CTX_use_PrivateKey(ctx, a.key);
      SSL* ssl = SSL_new(ctx);
      SSL_set_fd(ssl, sv[0]);
      srv_ok = (SSL_accept(ssl) == 1);
      SSL_free(ssl);
      SSL_CTX_free(ctx);
    });
    std::thread cli([&] {
      SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
      SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
      SSL_CTX_set1_groups_list(ctx, "X25519:P-256");
      SSL* ssl = SSL_new(ctx);
      SSL_set_fd(ssl, sv[1]);
      cli_ok = (SSL_connect(ssl) == 1);
      SSL_free(ssl);
      SSL_CTX_free(ctx);
    });
    srv.join();
    cli.join();
    close(sv[0]);
    close(sv[1]);
    CHECK(!srv_ok);
    CHECK(!cli_ok);
  }

  // Policy: a server with an EC (P-256) certificate is refused by the client,
  // even with the correct pin.
  {
    CertKey ec = make_cert(EVP_EC_gen("prime256v1"));
    CHECK(ec.cert && ec.key);
    Handshake h = run_handshake(ec.cert, ec.key, spki_sha256_hex(ec.cert),
                                kClient);
    CHECK(!h.client_ok);
    CHECK_THROWS_AS(require_rsa_key(ec.key, "ec"), std::runtime_error);
    X509_free(ec.cert);
    EVP_PKEY_free(ec.key);
  }

  // Policy: RSA-2048 is below the floor
  {
    EVP_PKEY* small = EVP_RSA_gen(2048);
    CHECK(small != nullptr);
    CHECK_THROWS_AS(require_rsa_key(small, "rsa2048"), std::runtime_error);
    require_rsa_key(a.key, "rsa3072");  // must not throw
    EVP_PKEY_free(small);
  }

  X509_free(a.cert);
  X509_free(b.cert);
  EVP_PKEY_free(a.key);
  EVP_PKEY_free(b.key);

  return finish();
}
