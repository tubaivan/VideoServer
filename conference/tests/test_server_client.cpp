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

// Integration test: conference-server + conference-client over a real TLS 1.3
// handshake on loopback. Covers the M2 gate — authorized client connects,
// and all negative cases (wrong pin, unavailable source IP, peer IP outside
// the client's network, missing/unknown client certificate, disabled client,
// oversize frame, abrupt disconnect) are rejected/handled.
#include "client.hpp"
#include "config.hpp"
#include "message.hpp"
#include "net.hpp"
#include "server.hpp"
#include "settings.hpp"
#include "sqlite.hpp"
#include "test_support.hpp"
#include "test_certs.hpp"
#include "tls.hpp"

#include <thread>
#include <chrono>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/asn1.h>

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

struct CertKey {
  X509* cert = nullptr;
  EVP_PKEY* key = nullptr;
};

CertKey make_cert() {
  CertKey ck;
  ck.key = EVP_RSA_gen(3072);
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

std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

void write_cert_key_files(X509* cert, EVP_PKEY* key, const std::string& crt,
                          const std::string& keyfile) {
  FILE* f = std::fopen(crt.c_str(), "wb");
  PEM_write_X509(f, cert);
  std::fclose(f);
  f = std::fopen(keyfile.c_str(), "wb");
  PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
  std::fclose(f);
}

struct DbClient {
  std::string network;
  std::string pin;
  int enabled;
};

void init_db(const std::string& db_path, const std::string& schema,
             const std::vector<DbClient>& clients) {
  conf::SqliteDb db(db_path);
  db.exec(schema);
  for (const auto& c : clients) {
    conf::Statement st(db,
                       "INSERT INTO clients (network, cert_pin, enabled) "
                       "VALUES (?1, ?2, ?3);");
    st.bind(1, c.network);
    st.bind(2, c.pin);
    st.bind(3, c.enabled);
    st.exec();
  }
}

// True when the server turned the client away: either the TLS handshake failed
// (connect throws) or, since TLS 1.3 finishes the client side before the server
// has checked the client certificate, the first read gets EOF or an error
// frame.
bool rejected(conf::ConferenceClient& c) {
  try {
    c.connect();
  } catch (const std::runtime_error&) {
    return true;
  }
  conf::Message resp;
  bool got = false;
  try {
    got = c.receive(resp);
  } catch (...) {
    return true;
  }
  c.close();
  return !got || resp.type == conf::MessageType::Error;
}

void set_client_enabled(const std::string& db_path, int enabled) {
  conf::SqliteDb db(db_path);
  conf::Statement st(db, "UPDATE clients SET enabled = ?1 WHERE cert_pin = ?2;");
  st.bind(1, enabled);
  st.bind(2, test_certs::shared_client().pin);
  st.exec();
}

void set_client_network(const std::string& db_path, const std::string& net) {
  conf::SqliteDb db(db_path);
  conf::Statement st(db, "UPDATE clients SET network = ?1 WHERE cert_pin = ?2;");
  st.bind(1, net);
  st.bind(2, test_certs::shared_client().pin);
  st.exec();
}

// `source` = local source address ("" = any, as the shipped clients use).
conf::ClientConfig make_cfg(const std::string& source, std::uint16_t port,
                            const std::string& pin, const std::string& name) {
  conf::ClientConfig cfg;
  cfg.source_ip = source;
  cfg.server_vpn_ip = "127.0.0.1";
  cfg.control_port = port;
  cfg.server_spki_sha256 = pin;
  cfg.client_cert_path = test_certs::shared_client().crt;
  cfg.client_key_path = test_certs::shared_client().key;
  cfg.client_name = name;
  return cfg;
}

void raw_send_oversize(std::uint16_t port, const std::string& pin) {
  int fd = conf::net::tcp_connect("127.0.0.1", port, "127.0.0.1");
  conf::SslContext ctx = conf::make_client_ssl_context(
      test_certs::shared_client().crt, test_certs::shared_client().key);
  SSL* ssl = SSL_new(ctx.get());
  SSL_set_fd(ssl, fd);
  conf::ssl_enforce_pin(ssl, pin);
  if (SSL_connect(ssl) == 1) {
    unsigned char hdr[4] = {0xff, 0xff, 0xff, 0xff};
    SSL_write(ssl, hdr, 4);
    char buf[256];
    while (SSL_read(ssl, buf, sizeof(buf)) > 0) {
    }
  }
  SSL_free(ssl);
  ::close(fd);
}

}  // namespace

int main() {
  using namespace conf;
  using namespace test_support;

  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  CHECK(!schema.empty());

  CertKey ck = make_cert();
  CHECK(ck.cert && ck.key);
  std::string pin = spki_sha256_hex(ck.cert);

  const char* crt = "test_server.crt";
  const char* keyfile = "test_server.key";
  const char* db_path = "test_server_client.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  // A second, valid-looking identity that is NOT registered on the server.
  test_certs::Identity stranger;
  test_certs::make_identity(stranger, "test_stranger");

  init_db(db_path, schema,
          {{"127.0.0.1/32", test_certs::shared_client().pin, 1}});

  ServerSettings s;
  s.bind_ip = "127.0.0.1";
  s.control_port = 0;  // ephemeral
  s.io_threads = 2;
  s.cert_path = crt;
  s.key_path = keyfile;

  ConferenceServer server(s, db_path);
  server.start();
  std::uint16_t port = server.port();
  CHECK(port > 0);
  CHECK_EQ(server.bound_address(), "127.0.0.1");

  // --- Positive: authorized client, correct pin ---
  {
    ConferenceClient c(make_cfg("", port, pin, "alice"));  // any source
    CHECK_NOTHROW(c.connect());

    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "alice"}};
    CHECK(c.send(hello));

    Message welcome;
    CHECK(c.receive(welcome));
    CHECK_EQ(static_cast<int>(welcome.type), static_cast<int>(MessageType::Welcome));
    CHECK(!welcome.session_id.empty());
    CHECK(!welcome.payload.contains("chat"));  // chat not configured

    Message ping;
    ping.type = MessageType::Ping;
    ping.request_id = "rq-1";
    CHECK(c.send(ping));

    Message pong;
    CHECK(c.receive(pong));
    CHECK_EQ(static_cast<int>(pong.type), static_cast<int>(MessageType::Pong));
    CHECK_EQ(pong.request_id, "rq-1");

    c.close();
  }

  // --- Negative: wrong pin -> connect throws (fail closed before app data) ---
  {
    ConferenceClient c(make_cfg("127.0.0.1", port, std::string(64, '0'), "eve"));
    CHECK_THROWS_AS(c.connect(), std::runtime_error);
  }

  // --- Negative: forced source IP not available locally -> connect throws ---
  {
    ConferenceClient c(make_cfg("192.0.2.99", port, pin, "eve"));
    CHECK_THROWS_AS(c.connect(), std::runtime_error);
  }

  // --- Negative: source IP outside the client's network -> error frame ---
  {
    ConferenceClient c(make_cfg("127.0.0.2", port, pin, "mallory"));
    CHECK_NOTHROW(c.connect());
    Message resp;
    CHECK(c.receive(resp));
    CHECK_EQ(static_cast<int>(resp.type), static_cast<int>(MessageType::Error));
    c.close();
  }

  // --- Subnet: the same certificate is accepted from anywhere in its network
  //     (127.0.0.0/8), and rejected again once the network is narrowed ---
  set_client_network(db_path, "10.10.0.0/24,127.0.0.0/8");  // a list
  {
    ConferenceClient c(make_cfg("127.0.0.2", port, pin, "roaming"));
    CHECK_NOTHROW(c.connect());
    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "roaming"}};
    CHECK(c.send(hello));
    Message welcome;
    CHECK(c.receive(welcome));
    CHECK_EQ(static_cast<int>(welcome.type), static_cast<int>(MessageType::Welcome));
    // The display name is the client's own (the server stores none).
    CHECK_EQ(welcome.payload.value("name", ""), "roaming");
    c.close();
  }
  {
    // A hello without a name gets a placeholder derived from the client id.
    ConferenceClient c(make_cfg("127.0.0.1", port, pin, "unnamed"));
    CHECK_NOTHROW(c.connect());
    Message hello;
    hello.type = MessageType::Hello;
    CHECK(c.send(hello));
    Message welcome;
    CHECK(c.receive(welcome));
    CHECK_EQ(welcome.payload.value("name", "").rfind("client-", 0), 0u);
    c.close();
  }
  set_client_network(db_path, "127.0.0.1/32");
  {
    ConferenceClient c(make_cfg("127.0.0.2", port, pin, "roaming"));
    CHECK(rejected(c));
  }

  // --- Negative: no client certificate -> rejected (mutual TLS) ---
  {
    conf::ClientConfig cfg = make_cfg("127.0.0.1", port, pin, "anon");
    cfg.client_cert_path.clear();
    cfg.client_key_path.clear();
    ConferenceClient c(cfg);
    CHECK(rejected(c));
  }

  // --- Negative: unknown client certificate -> rejected ---
  {
    conf::ClientConfig cfg = make_cfg("127.0.0.1", port, pin, "stranger");
    cfg.client_cert_path = stranger.crt;
    cfg.client_key_path = stranger.key;
    ConferenceClient c(cfg);
    CHECK(rejected(c));
  }

  // --- Negative: client key that does not match its certificate ---
  {
    conf::ClientConfig cfg = make_cfg("127.0.0.1", port, pin, "mixed");
    cfg.client_key_path = stranger.key;  // shared_client's cert, wrong key
    ConferenceClient c(cfg);
    CHECK_THROWS_AS(c.connect(), std::runtime_error);
  }

  // --- Negative: disabled client -> server rejects with error ---
  set_client_enabled(db_path, 0);
  {
    ConferenceClient c(make_cfg("127.0.0.1", port, pin, "disabled"));
    CHECK_NOTHROW(c.connect());
    Message resp;
    CHECK(c.receive(resp));
    CHECK_EQ(static_cast<int>(resp.type), static_cast<int>(MessageType::Error));
    c.close();
  }
  set_client_enabled(db_path, 1);

  // --- Negative: oversize frame -> server closes; server survives ---
  raw_send_oversize(port, pin);

  // --- Negative: abrupt disconnect -> server survives ---
  {
    ConferenceClient c(make_cfg("127.0.0.1", port, pin, "drop"));
    c.connect();
    Message hello;
    hello.type = MessageType::Hello;
    c.send(hello);
    Message welcome;
    c.receive(welcome);
    c.close();  // no SSL_shutdown
  }

  // --- Server still healthy after negative cases ---
  {
    ConferenceClient c(make_cfg("127.0.0.1", port, pin, "after"));
    CHECK_NOTHROW(c.connect());
    Message hello;
    hello.type = MessageType::Hello;
    CHECK(c.send(hello));
    Message welcome;
    CHECK(c.receive(welcome));
    CHECK_EQ(static_cast<int>(welcome.type), static_cast<int>(MessageType::Welcome));
    c.close();
  }

  // --- Chat configured: welcome.chat tells the client where the XMPP server is
  {
    ServerSettings sc = s;
    sc.xmpp_domain = "conference.lan";
    sc.xmpp_muc_domain = "rooms.conference.lan";
    sc.xmpp_port = 15222;
    ConferenceServer chat_server(sc, db_path);
    chat_server.start();
    ConferenceClient c(make_cfg("", chat_server.port(), pin, "alice"));
    CHECK_NOTHROW(c.connect());
    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "alice"}};
    CHECK(c.send(hello));
    Message welcome;
    CHECK(c.receive(welcome));
    CHECK(welcome.payload.contains("chat"));
    if (welcome.payload.contains("chat")) {
      const auto& chat = welcome.payload["chat"];
      CHECK_EQ(chat.value("domain", ""), "conference.lan");
      CHECK_EQ(chat.value("muc", ""), "rooms.conference.lan");
      CHECK_EQ(chat.value("port", 0), 15222);
      CHECK_EQ(chat.value("host", "x"), "");
    }
    c.close();
    chat_server.stop();
  }

  // --- Keepalive: a client that sends nothing for client_timeout is closed;
  //     one that pings stays (clients ping every kClientPingIntervalMs).
  {
    ServerSettings si = s;
    si.client_timeout = 2;
    ConferenceServer idle_server(si, db_path);
    idle_server.start();
    auto hello_ok = [](ConferenceClient& c) {
      Message hello;
      hello.type = MessageType::Hello;
      Message welcome;
      return c.send(hello) && c.receive(welcome) &&
             welcome.type == MessageType::Welcome;
    };

    ConferenceClient silent(make_cfg("", idle_server.port(), pin, "silent"));
    CHECK_NOTHROW(silent.connect());
    CHECK(hello_ok(silent));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(silent.wait_readable(6000));  // the server closes the connection
    Message m;
    CHECK(!silent.receive(m));
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    CHECK(waited >= 1500 && waited <= 4500);
    silent.close();

    ConferenceClient pinger(make_cfg("", idle_server.port(), pin, "pinger"));
    CHECK_NOTHROW(pinger.connect());
    CHECK(hello_ok(pinger));
    for (int i = 0; i < 5; ++i) {  // 5 s, longer than the timeout
      std::this_thread::sleep_for(std::chrono::seconds(1));
      Message ping;
      ping.type = MessageType::Ping;
      Message pong;
      CHECK(pinger.send(ping));
      CHECK(pinger.receive(pong));
      CHECK_EQ(static_cast<int>(pong.type), static_cast<int>(MessageType::Pong));
    }
    pinger.close();
    idle_server.stop();
  }

  // --- Several listen addresses (bind_ip list): reachable on each, not on
  //     others.
  {
    ServerSettings sm = s;
    sm.bind_ip = "127.0.0.1,127.0.0.3";
    sm.control_port = 0;
    ConferenceServer multi(sm, db_path);
    multi.start();
    CHECK_EQ(multi.bound_address(), "127.0.0.1,127.0.0.3");
    for (const char* addr : {"127.0.0.1", "127.0.0.3"}) {
      auto cfg = make_cfg("", multi.port(), pin, "multi");
      cfg.server_vpn_ip = addr;
      ConferenceClient c(cfg);
      CHECK_NOTHROW(c.connect());
      c.close();
    }
    auto ocfg = make_cfg("", multi.port(), pin, "other");
    ocfg.server_vpn_ip = "127.0.0.4";
    ConferenceClient other(ocfg);
    CHECK_THROWS_AS(other.connect(), std::runtime_error);
    multi.stop();

    ServerSettings bad = s;
    bad.bind_ip = "127.0.0.1,not-an-ip";
    ConferenceServer bad_server(bad, db_path);
    CHECK_THROWS_AS(bad_server.start(), std::runtime_error);
  }

  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
