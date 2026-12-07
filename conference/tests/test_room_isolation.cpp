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

// M4 cross-room isolation test: a sine sender in room "standup" must not leak
// into room "general" (which has only silence senders). Also verifies the sine
// sender hears no own voice (mix-minus).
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

  const char* crt = "test_room_isolation_server.crt";
  const char* keyfile = "test_room_isolation_server.key";
  const char* db_path = "test_room_isolation.db";
  write_cert_key_files(ck.cert, ck.key, crt, keyfile);
  std::remove(db_path);
  init_db(db_path, schema, {"general", "standup"});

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

  // general: two silence senders; standup: one loud sine sender.
  MC g0(cfg, "g0", "silence", "general");
  MC g1(cfg, "g1", "silence", "general");
  MC s0(cfg, "s0", "sine", "standup");

  std::this_thread::sleep_for(std::chrono::seconds(3));

  double r0 = g0.rms();
  double r1 = g1.rms();
  double rs = s0.rms();
  std::printf("general clients RMS = %.4f / %.4f, standup sine RMS = %.4f\n",
              r0, r1, rs);

  CHECK(g0.count.load() > 0);
  CHECK(g1.count.load() > 0);
  CHECK(s0.count.load() > 0);

  // The "general" room has only silence senders, so any energy there would be
  // leakage of the standup sine. All three must be silent: cross-room isolation
  // and own-voice suppression.
  CHECK(r0 < 0.05);
  CHECK(r1 < 0.05);
  CHECK(rs < 0.05);

  s0.close();
  g1.close();
  g0.close();
  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
