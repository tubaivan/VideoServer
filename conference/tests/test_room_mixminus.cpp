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

// M4.2 integration test: three clients join a room through the real server and
// hear the mix-minus of the OTHER clients. Client 0 sends a loud sine, clients
// 1 and 2 send silence, so client 0 hears silence (not itself) while clients
// 1 and 2 hear client 0's tone. This exercises the server's per-room PcmMixer
// wiring (peer creation moved to room.join, mixer add/remove, offer bootstrap).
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

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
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

  const char* crt = "test_room_mixminus_server.crt";
  const char* keyfile = "test_room_mixminus_server.key";
  const char* db_path = "test_room_mixminus.db";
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
  cfg.client_name = "client";

  constexpr int N = 3;
  const std::array<const char*, N> waves = {"sine", "silence", "silence"};
  std::vector<std::unique_ptr<ConferenceClient>> clients(N);
  std::vector<std::thread> recvs(N);
  std::array<std::atomic<double>, N> energies{};
  std::array<std::atomic<long long>, N> counts{};

  for (int i = 0; i < N; ++i) {
    clients[i] = std::make_unique<ConferenceClient>(cfg);
    CHECK_NOTHROW(clients[i]->connect());

    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", "client-" + std::to_string(i)}};
    CHECK(clients[i]->send(hello));
    Message welcome;
    CHECK(clients[i]->receive(welcome));
    CHECK_EQ(static_cast<int>(welcome.type), static_cast<int>(MessageType::Welcome));

    clients[i]->start_media([&, i](GstSample* sample) {
      GstBuffer* b = gst_sample_get_buffer(sample);
      GstMapInfo m;
      if (gst_buffer_map(b, &m, GST_MAP_READ)) {
        const gint16* pcm = reinterpret_cast<const gint16*>(m.data);
        int n = static_cast<int>(m.size / 2);
        double sum = 0.0;
        for (int k = 0; k < n; ++k) {
          double v = pcm[k] / 32768.0;
          sum += v * v;
        }
        energies[i].fetch_add(sum, std::memory_order_relaxed);
        counts[i].fetch_add(n, std::memory_order_relaxed);
        gst_buffer_unmap(b, &m);
      }
    });
    clients[i]->add_media_source(waves[i]);

    recvs[i] = std::thread([&, i] {
      for (;;) {
        Message m;
        if (!clients[i]->receive(m)) break;
        clients[i]->route_media(m);
      }
    });

    Message join;
    join.type = MessageType::RoomJoin;
    join.payload = {{"room", "general"}};
    CHECK(clients[i]->send(join));
  }

  std::this_thread::sleep_for(std::chrono::seconds(6));

  std::array<double, N> rms{};
  for (int i = 0; i < N; ++i) {
    rms[i] = counts[i] > 0
                 ? std::sqrt(energies[i].load() / counts[i].load())
                 : 0.0;
    std::printf("client %d (%s) received RMS = %.4f\n", i, waves[i], rms[i]);
  }

  CHECK(counts[0].load() > 0);
  CHECK(counts[1].load() > 0);
  CHECK(counts[2].load() > 0);
  CHECK(rms[0] < 0.05);  // client 0 (sine) hears B+C silence, not itself
  CHECK(rms[1] > 0.05);  // client 1 (silence) hears client 0's tone
  CHECK(rms[2] > 0.05);  // client 2 (silence) hears client 0's tone

  // --- Leave: client 0 leaves; clients 1 and 2 must now hear silence ---
  // (no stale participant: client 0's tone is removed from their mix).
  {
    Message leave;
    leave.type = MessageType::RoomLeave;
    CHECK(clients[0]->send(leave));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    for (int i = 1; i < N; ++i) {
      energies[i].store(0.0, std::memory_order_relaxed);
      counts[i].store(0, std::memory_order_relaxed);
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));

    double r1 = counts[1] > 0 ? std::sqrt(energies[1].load() / counts[1].load()) : 0.0;
    double r2 = counts[2] > 0 ? std::sqrt(energies[2].load() / counts[2].load()) : 0.0;
    std::printf("after leave: client 1 RMS = %.4f, client 2 RMS = %.4f\n", r1, r2);
    CHECK(r1 < 0.05);
    CHECK(r2 < 0.05);
  }

  // Teardown: unblock the recv threads, then close.
  for (int i = 0; i < N; ++i) {
    clients[i]->shutdown();
    recvs[i].join();
    clients[i]->close();
  }

  server.stop();

  X509_free(ck.cert);
  EVP_PKEY_free(ck.key);
  std::remove(crt);
  std::remove(keyfile);
  std::remove(db_path);

  return finish();
}
