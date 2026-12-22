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

// M6 presenter lease test: one presenter per room. A requests and is granted;
// B's request is rejected; A releases; B is then granted; and a disconnect
// auto-releases the lease.
#include "client.hpp"
#include "config.hpp"
#include "message.hpp"
#include "server.hpp"
#include "settings.hpp"
#include "sqlite.hpp"
#include "test_support.hpp"
#include "test_certs.hpp"
#include "test_media_setup.hpp"
#include "tls.hpp"

#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace conf;
using namespace test_media;

namespace {

// A connected client with a background receive thread collecting messages.
struct TC {
  std::unique_ptr<ConferenceClient> c;
  std::thread recv;
  std::mutex m;
  std::vector<Message> msgs;

  explicit TC(const ClientConfig& cfg) : c(std::make_unique<ConferenceClient>(cfg)) {
    c->connect();
    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "t"}};
    c->send(hello);
    Message w;
    c->receive(w);
    recv = std::thread([this] {
      for (;;) {
        Message msg;
        if (!c->receive(msg)) break;
        std::lock_guard<std::mutex> lk(m);
        msgs.push_back(std::move(msg));
      }
    });
  }

  ~TC() {
    c->shutdown();
    if (recv.joinable()) recv.join();
    c->close();
  }

  void send(const Message& m) { c->send(m); }

  bool got(MessageType t) {
    std::lock_guard<std::mutex> lk(m);
    for (const auto& m : msgs) {
      if (m.type == t) return true;
    }
    return false;
  }

  bool got_error(const std::string& reason) {
    std::lock_guard<std::mutex> lk(m);
    for (const auto& m : msgs) {
      if (m.type == MessageType::Error && m.payload.contains("reason") &&
          m.payload["reason"] == reason) {
        return true;
      }
    }
    return false;
  }
};

}  // namespace

int main() {
  using namespace test_support;

  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  CHECK(!schema.empty());

  Certs ck = make_cert();
  CHECK(ck.cert && ck.key);
  std::string pin = spki_sha256_hex(ck.cert);

  const char* crt = "test_presenter_server.crt";
  const char* keyfile = "test_presenter_server.key";
  const char* db_path = "test_presenter.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  init_db(db_path, schema, {"general", "reconnect"});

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
  cfg.client_name = "t";

  // A second, distinct client (different certificate -> different client id):
  // "one presenter per room" is about *clients*, not sessions.
  test_certs::Identity id_b;
  test_certs::make_identity(id_b, "test_presenter_b");
  {
    conf::SqliteDb db(db_path);
    conf::Statement st(db,
        "INSERT INTO clients (network, cert_pin, enabled) "
        "VALUES ('127.0.0.1/32', ?1, 1);");
    st.bind(1, id_b.pin);
    st.exec();
  }
  ClientConfig cfg_b = cfg;
  cfg_b.client_cert_path = id_b.crt;
  cfg_b.client_key_path = id_b.key;

  TC a(cfg);
  TC b(cfg_b);

  auto join = [](TC& c) {
    Message j;
    j.type = MessageType::RoomJoin;
    j.payload = {{"room", "general"}};
    c.send(j);
  };
  join(a);
  join(b);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  // A requests the presenter lease -> granted.
  {
    Message r;
    r.type = MessageType::ScreenRequest;
    r.payload = {{"room", "general"}};
    a.send(r);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(a.got(MessageType::ScreenGrant));
  }

  // B's request is rejected (A already presents).
  {
    Message r;
    r.type = MessageType::ScreenRequest;
    r.payload = {{"room", "general"}};
    b.send(r);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(b.got_error("presenter exists"));
  }

  // A releases -> B can now present.
  {
    Message r;
    r.type = MessageType::ScreenRelease;
    a.send(r);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Message r2;
    r2.type = MessageType::ScreenRequest;
    r2.payload = {{"room", "general"}};
    b.send(r2);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(b.got(MessageType::ScreenGrant));
  }

  // Reconnect: a new session of the same client (same certificate, same client
  // id) takes over the presenter lease from its own previous session, which
  // the server may not have noticed is gone yet (client_timeout).
  {
    Message j;
    j.type = MessageType::RoomJoin;
    j.payload = {{"room", "reconnect"}};
    Message req;
    req.type = MessageType::ScreenRequest;
    req.payload = {{"room", "reconnect"}};

    TC c(cfg);  // client 1, first session
    c.send(j);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    c.send(req);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    CHECK(c.got(MessageType::ScreenGrant));

    TC c2(cfg);  // client 1 again, a fresh session (reconnect)
    c2.send(j);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    c2.send(req);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    CHECK(c2.got(MessageType::ScreenGrant));  // took over, not "presenter exists"
    CHECK(!c2.got_error("presenter exists"));
  }

  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
