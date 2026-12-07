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

// M4 room membership test: authoritative join/leave, participant snapshots and
// updates, capacity limits, and cross-room isolation across concurrent clients.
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

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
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
  conf::Statement r1(db, "INSERT INTO rooms (name, capacity) VALUES ('general', 20);");
  r1.exec();
  conf::Statement r2(db, "INSERT INTO rooms (name, capacity) VALUES ('standup', 1);");
  r2.exec();
}

// A connected test client with a background receive thread collecting messages.
struct TestClient {
  std::unique_ptr<conf::ConferenceClient> c;
  std::thread recv;
  std::mutex m;
  std::vector<conf::Message> msgs;

  TestClient(const conf::ClientConfig& cfg, const std::string& name)
      : c(std::make_unique<conf::ConferenceClient>(cfg)) {
    c->connect();
    conf::Message hello;
    hello.type = conf::MessageType::Hello;
    hello.payload = {{"name", name}};
    c->send(hello);
    conf::Message w;
    c->receive(w);
    recv = std::thread([this] {
      for (;;) {
        conf::Message msg;
        if (!c->receive(msg)) break;
        std::lock_guard<std::mutex> lk(m);
        msgs.push_back(std::move(msg));
      }
    });
  }

  ~TestClient() {
    c->shutdown();
    if (recv.joinable()) recv.join();
    c->close();
  }

  void join(const std::string& room) {
    conf::Message j;
    j.type = conf::MessageType::RoomJoin;
    j.payload = {{"room", room}};
    c->send(j);
  }

  void leave() {
    conf::Message l;
    l.type = conf::MessageType::RoomLeave;
    c->send(l);
  }

  // Participant count from the most recent snapshot for `room` (-1 if none).
  int snapshot_size(const std::string& room) {
    std::lock_guard<std::mutex> lk(m);
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
      if (it->type == conf::MessageType::ParticipantSnapshot &&
          it->payload.contains("room") && it->payload["room"] == room) {
        return static_cast<int>(it->payload["participants"].size());
      }
    }
    return -1;
  }

  // Number of join/leave updates seen for `room`.
  int update_count(const std::string& room, const std::string& event) {
    std::lock_guard<std::mutex> lk(m);
    int n = 0;
    for (const auto& msg : msgs) {
      if (msg.type == conf::MessageType::ParticipantUpdate &&
          msg.payload.contains("room") && msg.payload["room"] == room &&
          msg.payload.contains("event") && msg.payload["event"] == event) {
        ++n;
      }
    }
    return n;
  }

  // True if an error with the given reason was received.
  bool got_error(const std::string& reason) {
    std::lock_guard<std::mutex> lk(m);
    for (const auto& msg : msgs) {
      if (msg.type == conf::MessageType::Error && msg.payload.contains("reason") &&
          msg.payload["reason"] == reason) {
        return true;
      }
    }
    return false;
  }
};

}  // namespace

int main() {
  using namespace conf;
  using namespace test_support;

  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  CHECK(!schema.empty());

  CertKey ck = make_cert();
  CHECK(ck.cert && ck.key);
  std::string pin = spki_sha256_hex(ck.cert);

  const char* crt = "test_rooms_server.crt";
  const char* keyfile = "test_rooms_server.key";
  const char* db_path = "test_rooms.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  init_db(db_path, schema);

  ServerSettings s;
  s.bind_ip = "127.0.0.1";
  s.control_port = 0;
  s.io_threads = 4;
  s.cert_path = crt;
  s.key_path = keyfile;

  ConferenceServer server(s, db_path);
  server.start();
  std::uint16_t port = server.port();
  CHECK(port > 0);

  auto make_cfg = [&](const std::string& name) {
    ClientConfig cfg;
    cfg.server_vpn_ip = "127.0.0.1";
    cfg.control_port = port;
    cfg.server_spki_sha256 = pin;
    cfg.client_cert_path = test_certs::shared_client().crt;
    cfg.client_key_path = test_certs::shared_client().key;
    cfg.client_name = name;
    return cfg;
  };

  TestClient alice(make_cfg("alice"), "alice");
  alice.join("general");
  TestClient bob(make_cfg("bob"), "bob");
  bob.join("general");
  TestClient carol(make_cfg("carol"), "carol");
  carol.join("standup");

  // Let the messages settle.
  std::this_thread::sleep_for(std::chrono::milliseconds(800));

  // Snapshots.
  CHECK_EQ(alice.snapshot_size("general"), 1);  // only herself when she joined
  CHECK_EQ(bob.snapshot_size("general"), 2);    // alice + bob
  CHECK_EQ(carol.snapshot_size("standup"), 1);  // only herself

  // Join update: alice saw bob join; bob saw nobody join (snapshot already had both).
  CHECK_EQ(alice.update_count("general", "join"), 1);
  CHECK_EQ(bob.update_count("general", "join"), 0);

  // Cross-room isolation: carol never sees anything about "general".
  CHECK_EQ(carol.update_count("general", "join"), 0);
  CHECK_EQ(carol.snapshot_size("general"), -1);
  CHECK_EQ(alice.update_count("standup", "join"), 0);

  // Capacity: standup has capacity 1, so dave's join fails.
  {
    TestClient dave(make_cfg("dave"), "dave");
    dave.join("standup");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(dave.got_error("room full"));
    CHECK_EQ(carol.update_count("standup", "join"), 0);  // dave never joined
  }

  // Leave: alice leaves, bob sees the leave update.
  alice.leave();
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  CHECK_EQ(bob.update_count("general", "leave"), 1);

  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
