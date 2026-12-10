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

// Test client identities for mutual TLS: a self-signed RSA-3072 certificate +
// key written to PEM files, and the certificate's SPKI pin (what the server
// stores in clients.cert_pin). RSA-3072 is the policy floor and is faster to
// generate than the 4096-bit keys the scripts issue.
#include "tls.hpp"

#include <openssl/asn1.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#ifdef _WIN32
#include <process.h>
#define CONF_TEST_GETPID _getpid
#else
#include <unistd.h>
#define CONF_TEST_GETPID ::getpid
#endif

#include <cstdio>
#include <stdexcept>
#include <string>

namespace test_certs {

struct Identity {
  std::string crt;
  std::string key;
  std::string pin;

  Identity() = default;
  Identity(const Identity&) = delete;
  Identity& operator=(const Identity&) = delete;
  ~Identity() {
    if (!crt.empty()) std::remove(crt.c_str());
    if (!key.empty()) std::remove(key.c_str());
  }
};

// Generate a new identity, writing <prefix>-<pid>.crt / .key in the CWD.
inline void make_identity(Identity& id, const std::string& prefix) {
  EVP_PKEY* key = EVP_RSA_gen(3072);
  X509* cert = X509_new();
  if (!key || !cert) throw std::runtime_error("test identity: keygen failed");
  X509_set_version(cert, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
  X509_gmtime_adj(X509_get_notBefore(cert), 0);
  X509_gmtime_adj(X509_get_notAfter(cert), 3600L * 24 * 365);
  X509_set_pubkey(cert, key);
  X509_NAME* name = X509_NAME_new();  // OpenSSL 4: the cert's own is const
  X509_NAME_add_entry_by_txt(
      name, "CN", MBSTRING_ASC,
      reinterpret_cast<const unsigned char*>(prefix.c_str()), -1, -1, 0);
  X509_set_subject_name(cert, name);
  X509_set_issuer_name(cert, name);
  X509_NAME_free(name);
  X509_sign(cert, key, EVP_sha256());

  const std::string base = prefix + "-" + std::to_string(CONF_TEST_GETPID());
  id.crt = base + ".crt";
  id.key = base + ".key";
  FILE* f = std::fopen(id.crt.c_str(), "wb");
  PEM_write_X509(f, cert);
  std::fclose(f);
  f = std::fopen(id.key.c_str(), "wb");
  PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
  std::fclose(f);
  id.pin = conf::spki_sha256_hex(cert);

  X509_free(cert);
  EVP_PKEY_free(key);
}

// One identity shared by every client in a test process (generated on first
// use, files removed at exit).
inline const Identity& shared_client() {
  static Identity id;
  if (id.pin.empty()) make_identity(id, "test_client");
  return id;
}

}  // namespace test_certs
