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

// DTLS policy for the media plane (WebRTC DTLS-SRTP).
//
// webrtcbin's DTLS runs inside GStreamer's dtls plugin (libgstdtls), which
// builds its own OpenSSL SSL_CTX with SSL_CTX_set_cipher_list("ALL:...") and
// no group / DH settings, so by default it negotiates ECDHE over X25519. There
// is no GStreamer API to change that (see docs/decisions.md, "Media-plane DTLS
// without elliptic curves").
//
// This module interposes SSL_CTX_set_cipher_list: our executables export that
// symbol (linker --dynamic-list, set up by conference-common), so the plugin's
// call binds to ours. For DTLS contexts we replace the cipher list and restrict
// groups to the secure set in kGroups (X25519/P-256/ffdhe4096), install
// ffdhe4096 DH parameters, and add an info callback that records what every
// handshake negotiated. The control channel (stream TLS) stays strictly no-EC;
// DTLS allows the secure EC curves a browser needs (the web client), so
// standalone clients' finite-field DHE and the web client's ECDHE both work.
// Non-DTLS contexts are passed through unchanged. RSA_generate_key_ex is
// interposed too, so GStreamer's auto-generated DTLS certificate is RSA-4096
// instead of RSA-2048, and SSL_set_verify to check the peer certificate against
// the SDP fingerprint (below; RSA >= 3072 or EC >= 256 accepted).
//
// install() verifies that the interposition is actually in effect and throws
// otherwise (fail closed); GstRuntime calls it before any pipeline exists.

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace conf::media::dtls_policy {

// Cipher suites allowed for DTLS 1.2. Browsers (the web client) negotiate
// ECDHE with an ECDSA or RSA certificate, so ECDHE-* is allowed in addition to
// the finite-field DHE the standalone clients use. All are AES-256-GCM or
// CHACHA20-POLY1305 (no weak ciphers).
inline constexpr const char* kCipherList =
    "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
    "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
    "DHE-RSA-AES256-GCM-SHA384:DHE-RSA-CHACHA20-POLY1305";

// Cipher suites allowed for DTLS 1.3 (OpenSSL >= 3.6/4 negotiates it, e.g. the
// Windows client between two of its own peers). Key exchange is still only
// kGroups; authentication the RSA certificate.
inline constexpr const char* kCipherSuites13 =
    "TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256";

// Key-exchange groups for DTLS (DHE in 1.2, the key share in 1.3). The web
// client's browser uses ECDHE, so the secure curves X25519 and P-256 are
// allowed; ffdhe4096 stays for the standalone clients' finite-field DHE. No
// weak curves (P-192, P-224) are in the list.
inline constexpr const char* kGroups = "X25519:P-256:ffdhe4096";

// RSA size GStreamer's auto-generated DTLS certificate is raised to (its
// default is 2048), and the minimum accepted from a peer (as on the control
// channel). Browsers present an ECDSA certificate instead, so an EC key of at
// least kMinEcBits (P-256 = 256) is also accepted.
inline constexpr int kCertBits = 4096;
inline constexpr int kMinCertBits = 3072;
inline constexpr int kMinEcBits = 256;

// Verify the interposition is active and prepare the DH parameters. Throws
// std::runtime_error if the executable does not export the hook (link
// misconfiguration) — media would otherwise silently use X25519. Idempotent.
void install();

// Number of TLS (stream) client contexts that got the control-channel policy
// through the SSL_CTX_set_default_verify_paths hook (libstrophe's chat
// connections: it offers no way to configure its SSL_CTX).
std::size_t tls_contexts_configured();

// --- Peer certificate verification -----------------------------------------
//
// webrtcbin does NOT check the peer's DTLS certificate against the SDP
// a=fingerprint (measured: a tampered fingerprint still connects), so the
// media plane would not be bound to the authenticated control channel. We do
// it ourselves: WebRtcPeer records the remote SDP's fingerprints; when the
// dtls element reports the peer certificate (notify::peer-pem, emitted
// synchronously inside OpenSSL's verify callback) it calls
// report_peer_verdict(); our SSL_set_verify hook then fails the handshake on
// a mismatch, before any SRTP keys exist.

// One a=fingerprint from an SDP: hash name (lowercase, e.g. "sha-256") and the
// digest as lowercase hex without separators.
struct Fingerprint {
  std::string hash;
  std::string hex;
};

// All a=fingerprint lines (session and media level) of an SDP.
std::vector<Fingerprint> parse_sdp_fingerprints(const std::string& sdp);

// True if the PEM certificate matches one of `expected` (sha-256/384/512) and
// its key is RSA >= kMinCertBits. On false, `why` says what failed.
bool certificate_matches(const std::string& cert_pem,
                         const std::vector<Fingerprint>& expected,
                         std::string& why);

// Fingerprints a WebRtcPeer expects from its remote end (shared with the
// GStreamer signal handlers; thread-safe).
class RemoteFingerprints {
 public:
  void set(std::vector<Fingerprint> fps);
  std::vector<Fingerprint> get() const;

 private:
  mutable std::mutex mu_;
  std::vector<Fingerprint> fps_;
};

// Called (on the DTLS thread) from the peer-certificate notification with the
// verdict for the handshake currently being verified on this thread.
void report_peer_verdict(bool ok);

// One completed DTLS handshake, as recorded by the info callback.
struct Handshake {
  std::string version;  // e.g. "DTLSv1.2"
  std::string cipher;   // e.g. "DHE-RSA-AES256-GCM-SHA384"
  std::string kx_type;  // server's ephemeral key-exchange key type, e.g. "DH"
  int kx_bits = 0;      // its size, e.g. 4096 (client side only; 0 on server)
  std::string peer_cert_type;  // peer's DTLS certificate key type, e.g. "RSA"
  int peer_cert_bits = 0;      // its size
  bool server = false;
};

// Handshakes completed so far in this process (for tests and diagnostics).
std::vector<Handshake> handshakes();

// Number of DTLS contexts the policy was applied to.
std::size_t contexts_configured();

// True if the cipher is one of kCipherList or kCipherSuites13 (i.e. no ECDHE,
// no RSA key transport).
bool cipher_allowed(const std::string& cipher);

}  // namespace conf::media::dtls_policy
