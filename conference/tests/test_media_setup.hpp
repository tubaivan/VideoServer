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

// Shared setup for server+client media integration tests (mix-minus, mute,
// cross-room isolation). Encapsulates cert generation, DB seeding, server
// startup, and a connected client with energy-measuring media receive.
//
// Not used by pure unit tests (which have no GStreamer/media dependency).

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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace test_media {

struct Certs {
  X509* cert = nullptr;
  EVP_PKEY* key = nullptr;
};

inline Certs make_cert() {
  Certs ck;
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

inline std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

inline void write_cert_key_files(X509* cert, EVP_PKEY* key, const std::string& crt,
                                 const std::string& keyfile) {
  FILE* f = std::fopen(crt.c_str(), "wb");
  PEM_write_X509(f, cert);
  std::fclose(f);
  f = std::fopen(keyfile.c_str(), "wb");
  PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
  std::fclose(f);
}

// Seed the DB: one enabled client (127.0.0.1) plus the named rooms (capacity 20).
inline void init_db(const std::string& db_path, const std::string& schema,
                    const std::vector<std::string>& rooms) {
  conf::SqliteDb db(db_path);
  db.exec(schema);
  conf::Statement st(
      db, "INSERT INTO clients (network, cert_pin, enabled) "
          "VALUES ('127.0.0.1/32', ?1, 1);");
  st.bind(1, test_certs::shared_client().pin);
  st.exec();
  for (const auto& room : rooms) {
    conf::Statement r(
        db, "INSERT INTO rooms (name, capacity) VALUES (?1, 20);");
    r.bind(1, room);
    r.exec();
  }
}

// A connected client with a background receive thread (routing media) and an
// energy accumulator for the decoded audio it receives.
struct MC {
  std::unique_ptr<conf::ConferenceClient> c;
  std::thread recv;
  std::atomic<double> energy{0.0};
  std::atomic<long long> count{0};
  std::atomic<int> speaking_updates{0};  // "speaking:true" participant updates seen
  std::atomic<int> screen_grants{0};     // screen.grant received
  std::atomic<int> errors{0};            // error messages received

  // `setup` runs after hello and before media/join (e.g. video callbacks).
  MC(conf::ClientConfig cfg, const std::string& name, const std::string& wave,
     const std::string& room,
     const std::function<void(conf::ConferenceClient&)>& setup = nullptr)
      : c(std::make_unique<conf::ConferenceClient>(cfg)) {
    c->connect();
    conf::Message hello;
    hello.type = conf::MessageType::Hello;
    hello.payload = {{"name", name}};
    c->send(hello);
    conf::Message welcome;
    c->receive(welcome);

    if (setup) setup(*c);
    c->start_media([this](GstSample* s) {
      GstBuffer* b = gst_sample_get_buffer(s);
      GstMapInfo m;
      if (gst_buffer_map(b, &m, GST_MAP_READ)) {
        const gint16* pcm = reinterpret_cast<const gint16*>(m.data);
        int n = static_cast<int>(m.size / 2);
        double sum = 0.0;
        for (int k = 0; k < n; ++k) {
          double v = pcm[k] / 32768.0;
          sum += v * v;
        }
        energy.fetch_add(sum, std::memory_order_relaxed);
        count.fetch_add(n, std::memory_order_relaxed);
        gst_buffer_unmap(b, &m);
      }
    });
    c->add_media_source(wave);

    recv = std::thread([this] {
      for (;;) {
        conf::Message m;
        if (!c->receive(m)) break;
        if (m.type == conf::MessageType::ScreenGrant) ++screen_grants;
        if (m.type == conf::MessageType::Error) ++errors;
        if (m.type == conf::MessageType::ParticipantUpdate &&
            m.payload.contains("speaking") &&
            m.payload["speaking"].is_boolean() &&
            m.payload["speaking"].get<bool>()) {
          speaking_updates.fetch_add(1, std::memory_order_relaxed);
        }
        c->route_media(m);
      }
    });

    if (!room.empty()) {
      conf::Message j;
      j.type = conf::MessageType::RoomJoin;
      j.payload = {{"room", room}};
      c->send(j);
    }
  }

  ~MC() { close(); }

  void send(const conf::Message& m) { c->send(m); }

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

  void reset() {
    energy.store(0.0, std::memory_order_relaxed);
    count.store(0, std::memory_order_relaxed);
  }

  double rms() const {
    long long n = count.load();
    return n > 0 ? std::sqrt(energy.load() / static_cast<double>(n)) : 0.0;
  }

  void close() {
    if (!c) return;
    c->shutdown();
    if (recv.joinable()) recv.join();
    c->close();
    c.reset();
  }
};

}  // namespace test_media
