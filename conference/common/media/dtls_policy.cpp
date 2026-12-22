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

#include "media/dtls_policy.hpp"

#include "tls.hpp"

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/rsa.h>
#include <openssl/core_names.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/ssl.h>

#ifdef _WIN32
#include <gst/gst.h>
#include <windows.h>

#include <cstring>
#else
#include <dlfcn.h>
#endif

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace conf::media::dtls_policy {
namespace {

using SetCipherListFn = int (*)(SSL_CTX*, const char*);
using SetVerifyFn = void (*)(SSL*, int, SSL_verify_cb);
using DefaultVerifyPathsFn = int (*)(SSL_CTX*);

// Verdict for the DTLS handshake being verified on this thread (set by
// report_peer_verdict from inside GStreamer's verify callback).
struct Verdict {
  bool reported = false;
  bool ok = false;
};
thread_local Verdict t_verdict;

std::mutex g_mu;
std::vector<Handshake> g_handshakes;
std::size_t g_contexts = 0;
EVP_PKEY* g_dh = nullptr;  // ffdhe4096 parameters (one reference kept here)

#ifndef _WIN32
// Linux: our definitions below interpose OpenSSL's (exported from the
// executable, see dtls_policy.dynlist); the real ones are the next in the
// lookup order.
SetCipherListFn real_set_cipher_list() {
  static SetCipherListFn fn = reinterpret_cast<SetCipherListFn>(
      dlsym(RTLD_NEXT, "SSL_CTX_set_cipher_list"));
  return fn;
}

using RsaKeygenFn = int (*)(RSA*, int, BIGNUM*, BN_GENCB*);

RsaKeygenFn real_rsa_keygen() {
  static RsaKeygenFn fn = reinterpret_cast<RsaKeygenFn>(
      dlsym(RTLD_NEXT, "RSA_generate_key_ex"));
  return fn;
}

DefaultVerifyPathsFn real_default_verify_paths() {
  static auto fn = reinterpret_cast<DefaultVerifyPathsFn>(
      dlsym(RTLD_NEXT, "SSL_CTX_set_default_verify_paths"));
  return fn;
}
#endif

std::size_t g_tls_contexts = 0;  // guarded by g_mu

#ifndef _WIN32
SetVerifyFn real_set_verify() {
  static SetVerifyFn fn =
      reinterpret_cast<SetVerifyFn>(dlsym(RTLD_NEXT, "SSL_set_verify"));
  return fn;
}
#else
// Windows: the hooks are patched into the import tables of GStreamer's dtls
// plugin and libstrophe only (install()); our own module still calls
// OpenSSL directly, so the real functions are simply OpenSSL's.
SetVerifyFn real_set_verify() { return &::SSL_set_verify; }
SetCipherListFn real_set_cipher_list() { return &::SSL_CTX_set_cipher_list; }
DefaultVerifyPathsFn real_default_verify_paths() {
  return &::SSL_CTX_set_default_verify_paths;
}
#endif

// SSL ex_data slot holding GStreamer's original verify callback (heap
// SSL_verify_cb, freed with the SSL).
void free_verify_cb(void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*) {
  delete static_cast<SSL_verify_cb*>(ptr);
}

int verify_cb_index() {
  static int idx =
      SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, free_verify_cb);
  return idx;
}

// Wraps GStreamer's DTLS verify callback: run it (it emits the peer
// certificate, which triggers report_peer_verdict on this thread), then
// require a positive fingerprint verdict. Fails closed if none was reported.
int verify_wrapper(int preverify_ok, X509_STORE_CTX* store) {
  SSL* ssl = static_cast<SSL*>(
      X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
  auto* holder = ssl ? static_cast<SSL_verify_cb*>(
                           SSL_get_ex_data(ssl, verify_cb_index()))
                     : nullptr;
  SSL_verify_cb orig = holder ? *holder : nullptr;
  t_verdict = Verdict{};
  int r = orig ? orig(preverify_ok, store) : preverify_ok;
  if (r != 1) return r;
  if (!t_verdict.reported) {
    std::fprintf(stderr,
                 "[dtls] REJECTED: peer certificate was not checked against "
                 "the SDP fingerprint\n");
    return 0;
  }
  return t_verdict.ok ? 1 : 0;
}

EVP_PKEY* make_ffdhe4096() {
  EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_from_name(nullptr, "DH", nullptr);
  if (!pctx) return nullptr;
  EVP_PKEY* pkey = nullptr;
  char group[] = "ffdhe4096";
  OSSL_PARAM params[] = {
      OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, group, 0),
      OSSL_PARAM_construct_end()};
  if (EVP_PKEY_paramgen_init(pctx) != 1 ||
      EVP_PKEY_CTX_set_params(pctx, params) != 1 ||
      EVP_PKEY_paramgen(pctx, &pkey) != 1) {
    pkey = nullptr;
  }
  EVP_PKEY_CTX_free(pctx);
  return pkey;
}

// Caller holds g_mu.
EVP_PKEY* dh_params_locked() {
  if (!g_dh) g_dh = make_ffdhe4096();
  return g_dh;
}

bool is_dtls(const SSL_CTX* ctx) {
  const SSL_METHOD* m = SSL_CTX_get_ssl_method(ctx);
  return m == DTLS_method() || m == DTLS_server_method() ||
         m == DTLS_client_method();
}

void info_callback(const SSL* ssl, int where, int /*ret*/) {
  if (!(where & SSL_CB_HANDSHAKE_DONE)) return;
  Handshake h;
  h.version = SSL_get_version(ssl);
  const char* c = SSL_get_cipher_name(ssl);
  h.cipher = c ? c : "";
  h.server = SSL_is_server(ssl) != 0;
  // The server's ephemeral key-exchange key, as seen by the client (DTLS 1.2
  // DHE reports no named group; the server has freed its own by now).
  EVP_PKEY* kx = nullptr;
  if (!h.server && SSL_get_peer_tmp_key(const_cast<SSL*>(ssl), &kx)) {
    const char* t = EVP_PKEY_get0_type_name(kx);
    h.kx_type = t ? t : "";
    h.kx_bits = EVP_PKEY_get_bits(kx);
    EVP_PKEY_free(kx);
  }
  // The peer's DTLS certificate key (both sides present one in WebRTC).
  if (X509* peer = SSL_get1_peer_certificate(ssl)) {
    if (EVP_PKEY* pk = X509_get0_pubkey(peer)) {
      const char* t = EVP_PKEY_get0_type_name(pk);
      h.peer_cert_type = t ? t : "";
      h.peer_cert_bits = EVP_PKEY_get_bits(pk);
    }
    X509_free(peer);
  }
  const std::string kx_desc =
      h.kx_type.empty() ? "" : " " + h.kx_type + "/" + std::to_string(h.kx_bits);
  const bool cert_ok =
      (h.peer_cert_type == "RSA" && h.peer_cert_bits >= kMinCertBits) ||
      ((h.peer_cert_type == "EC" || h.peer_cert_type == "ECDSA") &&
       h.peer_cert_bits >= kMinEcBits);
  std::fprintf(stderr, "[dtls] %s %s %s%s peer-cert %s/%d%s%s\n",
               h.server ? "server" : "client", h.version.c_str(),
               h.cipher.c_str(), kx_desc.c_str(), h.peer_cert_type.c_str(),
               h.peer_cert_bits,
               cipher_allowed(h.cipher) ? "" : "  <-- CIPHER NOT ALLOWED BY POLICY",
               cert_ok ? "" : "  <-- PEER CERTIFICATE BELOW POLICY");
  std::lock_guard<std::mutex> lk(g_mu);
  g_handshakes.push_back(std::move(h));
}

// Apply the policy to a DTLS context. Returns false if any step failed, in
// which case the caller makes SSL_CTX_set_cipher_list fail too (GStreamer then
// refuses to create the DTLS agent rather than running with defaults).
bool configure(SSL_CTX* ctx) {
  SetCipherListFn real = real_set_cipher_list();
  if (!real || real(ctx, kCipherList) != 1) return false;
  if (SSL_CTX_set_ciphersuites(ctx, kCipherSuites13) != 1) return false;
  if (SSL_CTX_set1_groups_list(ctx, kGroups) != 1) return false;
  SSL_CTX_set_dh_auto(ctx, 0);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    EVP_PKEY* dh = dh_params_locked();
    if (!dh || EVP_PKEY_up_ref(dh) != 1) return false;
    if (SSL_CTX_set0_tmp_dh_pkey(ctx, dh) != 1) {  // takes the new reference
      EVP_PKEY_free(dh);
      return false;
    }
    ++g_contexts;
  }
  SSL_CTX_set_info_callback(ctx, info_callback);
  return true;
}

[[maybe_unused]] bool dbg() {
  static const bool on = std::getenv("CONF_DTLS_DEBUG") != nullptr;
  return on;
}

// --- The hooked OpenSSL entry points (Linux: interposed symbols; Windows:
//     import-table entries of the dtls plugin / libstrophe) -----------------

// On DTLS connections (GStreamer's), wrap the verify callback with the
// SDP-fingerprint check; anything else (our control channel) is unchanged.
void hook_set_verify(SSL* ssl, int mode, SSL_verify_cb cb) {
  auto real = real_set_verify();
  if (!real) return;
  if (ssl && SSL_is_dtls(ssl) && (mode & SSL_VERIFY_PEER)) {
    delete static_cast<SSL_verify_cb*>(SSL_get_ex_data(ssl, verify_cb_index()));
    SSL_set_ex_data(ssl, verify_cb_index(), new SSL_verify_cb(cb));
    real(ssl, mode | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, verify_wrapper);
    return;
  }
  real(ssl, mode, cb);
}

// DTLS contexts get the media policy; anything else is unchanged.
int hook_set_cipher_list(SSL_CTX* ctx, const char* str) {
#ifdef _WIN32
  if (dbg()) { std::fprintf(stderr, "[dtls-hook] set_cipher_list dtls=%d\n", ctx ? int(is_dtls(ctx)) : -1); std::fflush(stderr); }
#endif
  if (ctx && is_dtls(ctx)) return configure(ctx) ? 1 : 0;
  auto real = real_set_cipher_list();
  return real ? real(ctx, str) : 0;
}

// libstrophe (the XMPP chat client) calls this on every TLS client context it
// creates, and offers no other way to configure it. Apply the control-channel
// policy there (TLS 1.3, ffdhe4096 only, RSA-PSS, security level 3): without
// it OpenSSL's default groups don't even include ffdhe4096 and Prosody
// (configured the same way) refuses the handshake. DTLS contexts are left
// alone.
int hook_default_verify_paths(SSL_CTX* ctx) {
  auto real = real_default_verify_paths();
  const int r = real ? real(ctx) : 0;
  if (ctx && !is_dtls(ctx)) {
    try {
      conf::apply_crypto_policy(ctx);
      std::lock_guard<std::mutex> lk(g_mu);
      ++g_tls_contexts;
    } catch (...) {
      // Never unwind into C. Fail closed: no TLS 1.3 suites, no TLS 1.2.
      SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
      SSL_CTX_set_ciphersuites(ctx, "");
      return 0;
    }
  }
  return r;
}

#ifdef _WIN32
// GStreamer >= 1.28 generates its DTLS certificate with an ECDSA P-256 key:
//   pkey = EVP_PKEY_new(); ec = EC_KEY_new_by_curve_name(..);
//   EC_KEY_generate_key(ec); EVP_PKEY_assign(pkey, EVP_PKEY_EC, ec);
//   X509_set_pubkey(x509, pkey); X509_sign(x509, pkey, ..)
// Within the dtls plugin only, EVP_PKEY_new returns an RSA-4096 key instead
// and the EC assignment onto it is dropped (the EC key freed): the
// certificate is signed with RSA-4096 and GStreamer computes the SDP
// fingerprint from that same certificate. Anything else passes through; if
// the plugin ever generates keys differently, install()'s self-test fails.
std::size_t g_rsa_certs = 0;  // guarded by g_mu

EVP_PKEY* hook_pkey_new() {
  if (dbg()) { std::fprintf(stderr, "[dtls-hook] EVP_PKEY_new -> RSA-%d\n", kCertBits); std::fflush(stderr); }
  EVP_PKEY* k = EVP_RSA_gen(kCertBits);
  if (dbg()) { std::fprintf(stderr, "[dtls-hook]   key %p\n", static_cast<void*>(k)); std::fflush(stderr); }
  if (k) {
    std::lock_guard<std::mutex> lk(g_mu);
    ++g_rsa_certs;
  }
  return k;  // nullptr: GStreamer gives up on the certificate (fail closed)
}

int hook_pkey_assign(EVP_PKEY* pkey, int type, void* key) {
  if (dbg()) { std::fprintf(stderr, "[dtls-hook] EVP_PKEY_assign type %d base %d\n", type, pkey ? EVP_PKEY_get_base_id(pkey) : -1); std::fflush(stderr); }
  if (type == EVP_PKEY_EC && pkey && EVP_PKEY_get_base_id(pkey) == EVP_PKEY_RSA) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    EC_KEY_free(static_cast<EC_KEY*>(key));  // ownership was to pass to pkey
#pragma GCC diagnostic pop
    return 1;
  }
  return EVP_PKEY_assign(pkey, type, key);
}

// Point `module`'s import of `real` (exported by `dll`) at `hook`. The entry
// is found by its resolved address, so it works with or without import name
// tables. Returns false if the module does not import it.
bool patch_import(HMODULE module, HMODULE dll, const char* func, void* hook) {
  void* real = reinterpret_cast<void*>(GetProcAddress(dll, func));
  if (!module || !real) return false;
  auto* base = reinterpret_cast<BYTE*>(module);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  const IMAGE_DATA_DIRECTORY& dir =
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return false;
  bool patched = false;
  for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
           base + dir.VirtualAddress);
       imp->Name; ++imp) {
    for (auto* t = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
         t->u1.Function; ++t) {
      if (reinterpret_cast<void*>(t->u1.Function) != real) continue;
      DWORD old = 0;
      if (!VirtualProtect(&t->u1.Function, sizeof(t->u1.Function),
                          PAGE_READWRITE, &old))
        return false;
      t->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
      VirtualProtect(&t->u1.Function, sizeof(t->u1.Function), old, &old);
      patched = true;
    }
  }
  return patched;
}

// The DLL in the process whose name starts with `prefix` among `module`'s
// imports (e.g. "libssl-" -> libssl-4-x64.dll), so no OpenSSL version is
// hard-coded.
HMODULE imported_dll(HMODULE module, const char* prefix) {
  if (!module) return nullptr;
  auto* base = reinterpret_cast<BYTE*>(module);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(
      base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const IMAGE_DATA_DIRECTORY& dir =
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return nullptr;
  for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
           base + dir.VirtualAddress);
       imp->Name; ++imp) {
    const char* name = reinterpret_cast<const char*>(base + imp->Name);
    if (_strnicmp(name, prefix, std::strlen(prefix)) == 0)
      return GetModuleHandleA(name);
  }
  return nullptr;
}

// Plain C entry points for the import tables (one calling convention on x64).
extern "C" {
void win_set_verify(SSL* s, int m, SSL_verify_cb cb) { hook_set_verify(s, m, cb); }
int win_set_cipher_list(SSL_CTX* c, const char* l) {
  return hook_set_cipher_list(c, l);
}
int win_default_verify_paths(SSL_CTX* c) { return hook_default_verify_paths(c); }
EVP_PKEY* win_pkey_new(void) { return hook_pkey_new(); }
int win_pkey_assign(EVP_PKEY* p, int t, void* k) { return hook_pkey_assign(p, t, k); }
}
#endif  // _WIN32

}  // namespace

void report_peer_verdict(bool ok) {
  t_verdict.reported = true;
  t_verdict.ok = ok;
}

void RemoteFingerprints::set(std::vector<Fingerprint> fps) {
  std::lock_guard<std::mutex> lk(mu_);
  fps_ = std::move(fps);
}

std::vector<Fingerprint> RemoteFingerprints::get() const {
  std::lock_guard<std::mutex> lk(mu_);
  return fps_;
}

std::vector<Fingerprint> parse_sdp_fingerprints(const std::string& sdp) {
  std::vector<Fingerprint> out;
  std::istringstream in(sdp);
  std::string line;
  const std::string tag = "a=fingerprint:";
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind(tag, 0) != 0) continue;
    std::istringstream f(line.substr(tag.size()));
    Fingerprint fp;
    std::string value;
    if (!(f >> fp.hash >> value)) continue;
    for (char& c : fp.hash) c = static_cast<char>(std::tolower(c));
    for (char c : value) {
      if (c == ':') continue;
      fp.hex.push_back(static_cast<char>(std::tolower(c)));
    }
    out.push_back(std::move(fp));
  }
  return out;
}

bool certificate_matches(const std::string& cert_pem,
                         const std::vector<Fingerprint>& expected,
                         std::string& why) {
  if (expected.empty()) {
    why = "no a=fingerprint in the remote SDP";
    return false;
  }
  BIO* bio = BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size()));
  X509* cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
  BIO_free(bio);
  if (!cert) {
    why = "cannot parse the peer certificate";
    return false;
  }
  bool ok = false;
  EVP_PKEY* pk = X509_get0_pubkey(cert);
  const bool rsa_ok =
      pk && EVP_PKEY_is_a(pk, "RSA") && EVP_PKEY_get_bits(pk) >= kMinCertBits;
  const bool ec_ok =
      pk && EVP_PKEY_is_a(pk, "EC") && EVP_PKEY_get_bits(pk) >= kMinEcBits;
  if (!rsa_ok && !ec_ok) {
    why = "peer certificate key below policy (RSA >= " +
          std::to_string(kMinCertBits) + " or EC >= " +
          std::to_string(kMinEcBits) + " bits)";
  } else {
    why = "peer certificate does not match the SDP fingerprint";
    for (const auto& fp : expected) {
      const EVP_MD* md = fp.hash == "sha-256"   ? EVP_sha256()
                         : fp.hash == "sha-384" ? EVP_sha384()
                         : fp.hash == "sha-512" ? EVP_sha512()
                                                : nullptr;
      if (!md) continue;  // sha-1 / unknown: not accepted
      unsigned char d[EVP_MAX_MD_SIZE];
      unsigned int n = 0;
      if (X509_digest(cert, md, d, &n) != 1) continue;
      static const char* hex = "0123456789abcdef";
      std::string actual;
      for (unsigned int i = 0; i < n; ++i) {
        actual.push_back(hex[d[i] >> 4]);
        actual.push_back(hex[d[i] & 0x0f]);
      }
      if (actual == fp.hex) {
        ok = true;
        why.clear();
        break;
      }
    }
  }
  X509_free(cert);
  return ok;
}

bool cipher_allowed(const std::string& cipher) {
  for (const char* allowed : {kCipherList, kCipherSuites13}) {
    std::istringstream list(allowed);
    std::string item;
    while (std::getline(list, item, ':')) {
      if (item == cipher) return true;
    }
  }
  return false;
}

#ifdef _WIN32
void install() {
  static std::mutex once_mu;
  static bool done = false;
  std::lock_guard<std::mutex> once(once_mu);
  if (done) return;
  auto fail = [](const std::string& why) {
    throw std::runtime_error("DTLS/chat no-EC policy inactive: " + why);
  };

  // Chat: libstrophe is linked to the client executable, so it is loaded
  // already (processes without chat, e.g. tests, have none). The chat client
  // also checks after connecting that the policy reached its context
  // (tls_contexts_configured), so chat fails closed either way.
  if (HMODULE strophe = GetModuleHandleA("libstrophe-0.dll")) {
    HMODULE strophe_ssl = imported_dll(strophe, "libssl-");
    if (!patch_import(strophe, strophe_ssl, "SSL_CTX_set_default_verify_paths",
                      reinterpret_cast<void*>(&win_default_verify_paths)))
      fail("cannot hook SSL_CTX_set_default_verify_paths in libstrophe");
  }

  // Media: load GStreamer's dtls plugin now (plugins are never unloaded) and
  // patch its imports before any DTLS agent exists.
  gst_init(nullptr, nullptr);
  GstPlugin* plugin = gst_plugin_load_by_name("dtls");
  if (!plugin) fail("GStreamer dtls plugin not found");
  gst_object_unref(plugin);
  HMODULE dtls = GetModuleHandleA("libgstdtls.dll");
  if (!dtls) fail("libgstdtls.dll not loaded");
  HMODULE ssl = imported_dll(dtls, "libssl-");
  HMODULE crypto = imported_dll(dtls, "libcrypto-");
  if (!ssl || !crypto) fail("dtls plugin does not import OpenSSL");
  if (!patch_import(dtls, ssl, "SSL_CTX_set_cipher_list",
                    reinterpret_cast<void*>(&win_set_cipher_list)) ||
      !patch_import(dtls, ssl, "SSL_set_verify",
                    reinterpret_cast<void*>(&win_set_verify)) ||
      !patch_import(dtls, crypto, "EVP_PKEY_new",
                    reinterpret_cast<void*>(&win_pkey_new)) ||
      !patch_import(dtls, crypto, "EVP_PKEY_assign",
                    reinterpret_cast<void*>(&win_pkey_assign)))
    fail("cannot hook the dtls plugin's OpenSSL imports");
  if (verify_cb_index() < 0) fail("no SSL ex_data slot");
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!dh_params_locked()) fail("cannot create ffdhe4096 parameters");
  }

  // Self-test: a dtlsdec creates the process-wide generated certificate and
  // its DTLS context. Require an RSA >= kCertBits certificate and our policy
  // on the context, or refuse media.
  const std::size_t contexts_before = contexts_configured();
  GstElement* dec = gst_element_factory_make("dtlsdec", nullptr);
  if (!dec) fail("cannot create dtlsdec");
  gchar* pem = nullptr;
  g_object_get(dec, "pem", &pem, nullptr);
  gst_object_unref(dec);
  int bits = 0;
  std::string type;
  if (pem) {
    if (BIO* bio = BIO_new_mem_buf(pem, -1)) {
      if (X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) {
        if (EVP_PKEY* pk = X509_get0_pubkey(cert)) {
          bits = EVP_PKEY_get_bits(pk);
          const char* t = EVP_PKEY_get0_type_name(pk);
          type = t ? t : "";
        }
        X509_free(cert);
      }
      BIO_free(bio);
    }
    g_free(pem);
  }
  if (type != "RSA" || bits < kCertBits)
    fail("DTLS certificate is " + (type.empty() ? std::string("missing") : type) +
         "/" + std::to_string(bits) + ", need RSA/" + std::to_string(kCertBits));
  if (contexts_configured() <= contexts_before)
    fail("the dtls plugin's context did not get the cipher policy");
  done = true;
}
#else
void install() {
  // The plugin resolves SSL_CTX_set_cipher_list through the global symbol
  // scope; it only reaches our definition if the executable exports it.
  void* global = dlsym(RTLD_DEFAULT, "SSL_CTX_set_cipher_list");
  if (global != reinterpret_cast<void*>(&::SSL_CTX_set_cipher_list)) {
    throw std::runtime_error(
        "DTLS no-EC policy inactive: the executable does not export "
        "SSL_CTX_set_cipher_list (link with conference-common's dynamic list)");
  }
  if (dlsym(RTLD_DEFAULT, "SSL_set_verify") !=
      reinterpret_cast<void*>(&::SSL_set_verify)) {
    throw std::runtime_error(
        "DTLS fingerprint check inactive: the executable does not export "
        "SSL_set_verify (link with conference-common's dynamic list)");
  }
  // Referencing the deprecated function is the point here (it is what
  // GStreamer calls).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  void* const own_keygen = reinterpret_cast<void*>(&::RSA_generate_key_ex);
#pragma GCC diagnostic pop
  if (dlsym(RTLD_DEFAULT, "RSA_generate_key_ex") != own_keygen) {
    throw std::runtime_error(
        "DTLS certificate size policy inactive: the executable does not "
        "export RSA_generate_key_ex (link with conference-common's dynamic "
        "list)");
  }
  if (dlsym(RTLD_DEFAULT, "SSL_CTX_set_default_verify_paths") !=
      reinterpret_cast<void*>(&::SSL_CTX_set_default_verify_paths)) {
    throw std::runtime_error(
        "chat TLS policy inactive: the executable does not export "
        "SSL_CTX_set_default_verify_paths (link with conference-common's "
        "dynamic list)");
  }
  if (!real_set_cipher_list() || !real_set_verify() || !real_rsa_keygen() ||
      !real_default_verify_paths() || verify_cb_index() < 0)
    throw std::runtime_error("DTLS policy: cannot find OpenSSL's "
                             "SSL_CTX_set_cipher_list / SSL_set_verify");
  std::lock_guard<std::mutex> lk(g_mu);
  if (!dh_params_locked())
    throw std::runtime_error("DTLS policy: cannot create ffdhe4096 parameters");
}
#endif

std::vector<Handshake> handshakes() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_handshakes;
}

std::size_t tls_contexts_configured() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_tls_contexts;
}

std::size_t contexts_configured() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_contexts;
}

}  // namespace conf::media::dtls_policy

#ifndef _WIN32
// Linux: interposed OpenSSL entry points (exported from the executable, see
// dtls_policy.dynlist), so GStreamer's dtls plugin and libstrophe call these.
extern "C" void SSL_set_verify(SSL* ssl, int mode, SSL_verify_cb cb) {
  conf::media::dtls_policy::hook_set_verify(ssl, mode, cb);
}

extern "C" int SSL_CTX_set_cipher_list(SSL_CTX* ctx, const char* str) {
  return conf::media::dtls_policy::hook_set_cipher_list(ctx, str);
}

// (Deprecated) GStreamer < 1.28 generates its DTLS certificate with
// RSA_generate_key_ex(.., 2048, ..); raise that to kCertBits. Our own code
// uses EVP_RSA_gen and never calls this. GStreamer generates the certificate
// itself, so the SDP a=fingerprint it advertises stays consistent with the
// certificate used in the handshake.
extern "C" int RSA_generate_key_ex(RSA* rsa, int bits, BIGNUM* e,
                                   BN_GENCB* cb) {
  using namespace conf::media::dtls_policy;
  auto real = real_rsa_keygen();
  if (!real) return 0;
  return real(rsa, bits < kCertBits ? kCertBits : bits, e, cb);
}

extern "C" int SSL_CTX_set_default_verify_paths(SSL_CTX* ctx) {
  return conf::media::dtls_policy::hook_default_verify_paths(ctx);
}
#endif  // !_WIN32
