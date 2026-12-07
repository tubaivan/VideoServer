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

// Integration test: conference-server + conference-client exchanging SDP/ICE
// over the pinned-TLS control channel, with bidirectional Opus audio, a
// control-plane RTT measurement, and a reconnect after disconnect.
#include "client.hpp"
#include "config.hpp"
#include "message.hpp"
#include "server.hpp"
#include "settings.hpp"
#include "sqlite.hpp"
#include "test_support.hpp"
#include "test_certs.hpp"
#include "tls.hpp"

#include <openssl/asn1.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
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

void init_db(const std::string& db_path, const std::string& schema) {
  conf::SqliteDb db(db_path);
  db.exec(schema);
  conf::Statement st(
      db, "INSERT INTO clients (network, name, cert_pin, enabled) "
          "VALUES ('127.0.0.1/32', 't', ?1, 1);");
  st.bind(1, test_certs::shared_client().pin);
  st.exec();
  conf::Statement r(db, "INSERT INTO rooms (name, capacity) VALUES ('general', 20);");
  r.exec();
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

  const char* crt = "test_media_server.crt";
  const char* keyfile = "test_media_server.key";
  const char* db_path = "test_media.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  init_db(db_path, schema);

  ServerSettings s;
  s.bind_ip = "127.0.0.1";
  s.control_port = 0;
  s.io_threads = 2;
  s.cert_path = crt;
  s.key_path = keyfile;

  ConferenceServer server(s, db_path);
  server.start();
  std::uint16_t port = server.port();
  CHECK(port > 0);

  ClientConfig cfg;
  cfg.server_vpn_ip = "127.0.0.1";
  cfg.control_port = port;
  cfg.server_spki_sha256 = pin;
  cfg.client_cert_path = test_certs::shared_client().crt;
  cfg.client_key_path = test_certs::shared_client().key;
  cfg.client_name = "alice";

  // --- First connection: bidirectional + RTT ---
  {
    ConferenceClient client(cfg);
    CHECK_NOTHROW(client.connect());

    auto t0 = std::chrono::steady_clock::now();
    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "alice"}};
    CHECK(client.send(hello));
    Message welcome;
    CHECK(client.receive(welcome));
    auto t1 = std::chrono::steady_clock::now();
    std::printf("control RTT (hello->welcome): %lld ms\n",
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                    t1 - t0)
                    .count());

    std::atomic<int> client_buffers{0};
    client.start_media([&](GstSample*) {
      client_buffers.fetch_add(1, std::memory_order_relaxed);
    });
    client.add_media_source();

    // Media is tied to room membership now: join triggers the server's offer.
    Message join;
    join.type = MessageType::RoomJoin;
    join.payload = {{"room", "general"}};
    CHECK(client.send(join));

    std::thread recv([&] {
      for (;;) {
        Message m;
        if (!client.receive(m)) break;
        client.route_media(m);
      }
    });

    std::this_thread::sleep_for(std::chrono::seconds(5));

    std::printf("bidirectional: client received %d, server received %d\n",
                client_buffers.load(), server.received_buffers());
    CHECK(client_buffers.load() > 0);
    CHECK(server.received_buffers() > 0);

    client.shutdown();
    recv.join();
    client.close();
  }

  // --- Reconnect: a fresh connection negotiates media again ---
  {
    int before = server.received_buffers();

    ConferenceClient client(cfg);
    CHECK_NOTHROW(client.connect());
    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "alice"}};
    CHECK(client.send(hello));
    Message welcome;
    CHECK(client.receive(welcome));

    std::atomic<int> buffers{0};
    client.start_media([&](GstSample*) { buffers.fetch_add(1, std::memory_order_relaxed); });
    client.add_media_source();

    Message join;
    join.type = MessageType::RoomJoin;
    join.payload = {{"room", "general"}};
    CHECK(client.send(join));

    std::thread recv([&] {
      for (;;) {
        Message m;
        if (!client.receive(m)) break;
        client.route_media(m);
      }
    });

    // Longer settle than the first phase: the previous peer's teardown may still
    // be draining on the GLib thread when this connection re-negotiates.
    std::this_thread::sleep_for(std::chrono::seconds(5));

    std::printf("reconnect: client received %d, server delta %d\n",
                buffers.load(), server.received_buffers() - before);
    CHECK(buffers.load() > 0);
    CHECK(server.received_buffers() > before);

    client.shutdown();
    recv.join();
    client.close();
  }

  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
