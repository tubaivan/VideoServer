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

// M4 leave/re-join test: a client that leaves a room is removed from the mix
// (others stop hearing it), and rejoining re-negotiates media so others hear it
// again. Exercises the client's answerer recreation on re-offer.
#include "test_media_setup.hpp"
#include "test_certs.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace conf;
using namespace test_media;

int main() {
  using namespace test_support;

  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  CHECK(!schema.empty());

  Certs ck = make_cert();
  CHECK(ck.cert && ck.key);
  std::string pin = spki_sha256_hex(ck.cert);

  const char* crt = "test_rejoin_server.crt";
  const char* keyfile = "test_rejoin_server.key";
  const char* db_path = "test_rejoin.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  init_db(db_path, schema, {"general"});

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
  cfg.client_name = "client";

  MC a(cfg, "a", "sine", "general");
  MC b(cfg, "b", "silence", "general");

  std::this_thread::sleep_for(std::chrono::seconds(3));
  std::printf("joined:    b RMS = %.4f\n", b.rms());
  CHECK(b.count.load() > 0);
  CHECK(b.rms() > 0.05);  // b hears a's tone

  // A leaves -> b hears silence.
  a.leave();
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  b.reset();
  std::this_thread::sleep_for(std::chrono::seconds(2));
  std::printf("after leave: b RMS = %.4f\n", b.rms());
  CHECK(b.rms() < 0.05);

  // A rejoins -> b hears a's tone again (fresh negotiation).
  a.join("general");
  std::this_thread::sleep_for(std::chrono::seconds(3));
  b.reset();
  std::this_thread::sleep_for(std::chrono::seconds(2));
  std::printf("after rejoin: b RMS = %.4f\n", b.rms());
  CHECK(b.count.load() > 0);
  CHECK(b.rms() > 0.05);

  b.close();
  a.close();
  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
