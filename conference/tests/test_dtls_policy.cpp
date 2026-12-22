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

// Media-plane DTLS policy: the OpenSSL hooks are active, DTLS contexts are
// restricted to the secure cipher/group set (ECDHE over X25519/P-256 for the
// web client's browser, plus finite-field DHE/ffdhe4096 for the standalone
// clients), non-DTLS contexts are untouched, a real webrtcbin <-> webrtcbin
// DTLS-SRTP handshake negotiates an allowed suite with RSA-4096 certificates,
// and a peer whose certificate does not match the SDP a=fingerprint is refused
// (webrtcbin itself does not check it).
#include "media/dtls_policy.hpp"
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"
#include "test_support.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

namespace {

// Names of the ciphers enabled on a context (TLS 1.2-style list only).
[[maybe_unused]] std::string cipher_names(SSL_CTX* ctx) {
  std::string out;
  STACK_OF(SSL_CIPHER)* sk = SSL_CTX_get_ciphers(ctx);
  for (int i = 0; i < sk_SSL_CIPHER_num(sk); ++i) {
    const std::string name = SSL_CIPHER_get_name(sk_SSL_CIPHER_value(sk, i));
    if (name.rfind("TLS_", 0) == 0) continue;  // TLS 1.3 suites (separate list)
    out += name;
    out += ":";
  }
  return out;
}

// Two in-process peers; `tamper` corrupts the offer's a=fingerprint before the
// answerer sees it. Returns the number of audio buffers the answerer got.
int run_call(bool tamper) {
  using namespace conf::media;
  GstRuntime rt;
  auto offerer = std::make_shared<WebRtcPeer>(rt);
  auto answerer = std::make_shared<WebRtcPeer>(rt);
  std::atomic<int> buffers{0};
  offerer->set_on_sdp([&](const std::string& type, std::string sdp) {
    if (tamper) {
      const std::string tag = "a=fingerprint:sha-256 ";
      for (std::size_t p = sdp.find(tag); p != std::string::npos;
           p = sdp.find(tag, p + 1)) {
        char& c = sdp[p + tag.size()];
        c = (c == '0') ? '1' : '0';
      }
    }
    answerer->set_remote_description(type, sdp);
  });
  answerer->set_on_sdp([&](const std::string& type, const std::string& sdp) {
    offerer->set_remote_description(type, sdp);
  });
  offerer->set_on_ice([&](int mline, const std::string& cand) {
    answerer->add_ice_candidate(mline, cand);
  });
  answerer->set_on_ice([&](int mline, const std::string& cand) {
    offerer->add_ice_candidate(mline, cand);
  });
  answerer->enable_audio_receive(
      [&](GstSample*) { buffers.fetch_add(1, std::memory_order_relaxed); });
  offerer->add_audio_source();
  offerer->create_offer();
  const int max_ticks = tamper ? 40 : 100;  // 4 s is plenty to see no media
  for (int i = 0; i < max_ticks && buffers.load() == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  return buffers.load();
}

// Self-signed RSA certificate of `bits` (PEM, certificate only).
std::string make_cert_pem(int bits) {
  EVP_PKEY* key = EVP_RSA_gen(bits);
  X509* cert = X509_new();
  X509_set_version(cert, 2);
  X509_gmtime_adj(X509_get_notBefore(cert), 0);
  X509_gmtime_adj(X509_get_notAfter(cert), 3600);
  X509_set_pubkey(cert, key);
  X509_set_issuer_name(cert, X509_get_subject_name(cert));
  X509_sign(cert, key, EVP_sha256());
  BIO* bio = BIO_new(BIO_s_mem());
  PEM_write_bio_X509(bio, cert);
  char* data = nullptr;
  long len = BIO_get_mem_data(bio, &data);
  std::string pem(data, static_cast<std::size_t>(len));
  BIO_free(bio);
  X509_free(cert);
  EVP_PKEY_free(key);
  return pem;
}

std::string sha256_hex(const std::string& pem) {
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  unsigned char d[EVP_MAX_MD_SIZE];
  unsigned int n = 0;
  X509_digest(cert, EVP_sha256(), d, &n);
  X509_free(cert);
  char buf[3];
  std::string out;
  for (unsigned int i = 0; i < n; ++i) {
    std::snprintf(buf, sizeof buf, "%02x", d[i]);
    out += buf;
  }
  return out;
}

}  // namespace

int main() {
  using namespace conf::media;
  using namespace test_support;

  CHECK_NOTHROW(dtls_policy::install());

  CHECK(dtls_policy::cipher_allowed("DHE-RSA-AES256-GCM-SHA384"));
  CHECK(dtls_policy::cipher_allowed("DHE-RSA-CHACHA20-POLY1305"));
  CHECK(dtls_policy::cipher_allowed("ECDHE-RSA-AES256-GCM-SHA384"));
  CHECK(dtls_policy::cipher_allowed("ECDHE-ECDSA-AES256-GCM-SHA384"));
  CHECK(dtls_policy::cipher_allowed("ECDHE-RSA-CHACHA20-POLY1305"));
  CHECK(dtls_policy::cipher_allowed("ECDHE-ECDSA-CHACHA20-POLY1305"));
  CHECK(!dtls_policy::cipher_allowed("AES256-GCM-SHA384"));  // RSA transport
  CHECK(!dtls_policy::cipher_allowed("ECDHE-RSA-AES128-GCM-SHA256"));  // AES-128
  CHECK(!dtls_policy::cipher_allowed(""));
  CHECK(dtls_policy::cipher_allowed("TLS_AES_256_GCM_SHA384"));        // DTLS 1.3
  CHECK(dtls_policy::cipher_allowed("TLS_CHACHA20_POLY1305_SHA256"));
  CHECK(!dtls_policy::cipher_allowed("TLS_AES_128_GCM_SHA256"));

#ifndef _WIN32
  // Linux: the hook is process-wide (interposed symbol), so this test's own
  // calls go through it too. On Windows it is patched into the dtls plugin's
  // and libstrophe's import tables only; the real call below covers it.
  // DTLS context: whatever list is requested, only the policy's DHE suites.
  {
    SSL_CTX* ctx = SSL_CTX_new(DTLS_method());
    CHECK(ctx != nullptr);
    CHECK_EQ(SSL_CTX_set_cipher_list(ctx, "ALL:!ADH:!LOW:!EXP:!MD5:@STRENGTH"), 1);
    std::string names = cipher_names(ctx);
    std::printf("DTLS ciphers: %s\n", names.c_str());
    CHECK(names == "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
                   "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
                   "DHE-RSA-AES256-GCM-SHA384:DHE-RSA-CHACHA20-POLY1305:");
    SSL_CTX_free(ctx);
  }

  // Non-DTLS context: passed through unchanged.
  {
    SSL_CTX* ctx = SSL_CTX_new(TLS_method());
    CHECK(ctx != nullptr);
    CHECK_EQ(SSL_CTX_set_cipher_list(ctx, "ECDHE-RSA-AES256-GCM-SHA384"), 1);
    CHECK_EQ(cipher_names(ctx), std::string("ECDHE-RSA-AES256-GCM-SHA384:"));
    SSL_CTX_free(ctx);
  }
#endif

  // SDP fingerprint parsing: session/media level, CRLF, case, separators.
  {
    auto fps = dtls_policy::parse_sdp_fingerprints(
        "v=0\r\n"
        "a=fingerprint:SHA-256 AB:CD:EF\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=fingerprint:sha-384 0a0b\r\n"
        "a=fingerprint:broken\r\n");
    CHECK_EQ(fps.size(), std::size_t(2));
    CHECK_EQ(fps[0].hash, std::string("sha-256"));
    CHECK_EQ(fps[0].hex, std::string("abcdef"));
    CHECK_EQ(fps[1].hash, std::string("sha-384"));
    CHECK_EQ(fps[1].hex, std::string("0a0b"));
    CHECK(dtls_policy::parse_sdp_fingerprints("v=0\r\n").empty());
  }

  // certificate_matches: right fingerprint, wrong one, weak key, SHA-1.
  {
    const std::string good = make_cert_pem(3072);
    const std::string hex = sha256_hex(good);
    std::string why;
    CHECK(dtls_policy::certificate_matches(good, {{"sha-256", hex}}, why));
    std::string wrong = hex;
    wrong[0] = (wrong[0] == '0') ? '1' : '0';
    CHECK(!dtls_policy::certificate_matches(good, {{"sha-256", wrong}}, why));
    CHECK(why.find("fingerprint") != std::string::npos);
    CHECK(!dtls_policy::certificate_matches(good, {}, why));  // none in SDP
    CHECK(!dtls_policy::certificate_matches(good, {{"sha-1", hex}}, why));
    const std::string weak = make_cert_pem(2048);
    CHECK(!dtls_policy::certificate_matches(
        weak, {{"sha-256", sha256_hex(weak)}}, why));
    CHECK(why.find("RSA") != std::string::npos);
    CHECK(!dtls_policy::certificate_matches("garbage", {{"sha-256", hex}}, why));
  }

  // Real DTLS-SRTP between two webrtcbin peers.
  const std::size_t before = dtls_policy::handshakes().size();
  CHECK(run_call(false) > 0);  // media flows under the policy

  const auto hs = dtls_policy::handshakes();
  CHECK(hs.size() >= before + 2);  // both ends completed a handshake
  CHECK(dtls_policy::contexts_configured() >= 1);
  int clients = 0;
  for (std::size_t i = before; i < hs.size(); ++i) {
    const auto& h = hs[i];
    CHECK(dtls_policy::cipher_allowed(h.cipher));
    CHECK_EQ(h.peer_cert_type, std::string("RSA"));
    CHECK_EQ(h.peer_cert_bits, dtls_policy::kCertBits);  // not GStreamer's 2048
    if (!h.server) {
      ++clients;
      // Finite-field DHE (ffdhe4096) or a secure EC curve (X25519 / P-256).
      CHECK(h.kx_type == "DH" || h.kx_type == "X25519" || h.kx_type == "EC");
      if (h.kx_type == "DH") CHECK_EQ(h.kx_bits, 4096);
    }
  }
  CHECK(clients >= 1);

  // Tampered SDP fingerprint (what a man in the middle would cause): the
  // answerer refuses the handshake, no SRTP keys, no media.
  CHECK_EQ(run_call(true), 0);

  return finish();
}
