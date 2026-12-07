// M4 mute test: two clients in a room. Client 0 sends a sine, client 1 sends
// silence, so client 1 hears client 0's tone. When client 0 mutes, client 1
// hears silence; when client 0 unmutes, client 1 hears the tone again.
#include "test_media_setup.hpp"
#include "test_certs.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace conf;
using namespace test_media;

int main() {
  using namespace test_support;

  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  CHECK(!schema.empty());

  Certs ck = make_cert();
  CHECK(ck.cert && ck.key);
  std::string pin = spki_sha256_hex(ck.cert);

  const char* crt = "test_room_mute_server.crt";
  const char* keyfile = "test_room_mute_server.key";
  const char* db_path = "test_room_mute.db";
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

  // Let negotiation settle and audio flow.
  std::this_thread::sleep_for(std::chrono::seconds(3));

  std::printf("unmuted:  b RMS = %.4f\n", b.rms());
  CHECK(b.count.load() > 0);
  CHECK(b.rms() > 0.05);  // b hears a's tone

  // Speaking indicator: the speaking update is broadcast to everyone (including
  // the speaker), so both b and a see a reported as speaking.
  CHECK(b.speaking_updates.load() > 0);
  CHECK(a.speaking_updates.load() > 0);

  // Mute a -> b hears silence.
  {
    Message m;
    m.type = MessageType::MediaState;
    m.payload = {{"muted", true}};
    a.send(m);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    b.reset();
    std::this_thread::sleep_for(std::chrono::seconds(2));
    std::printf("muted:    b RMS = %.4f\n", b.rms());
    CHECK(b.count.load() > 0);
    CHECK(b.rms() < 0.05);
  }

  // Unmute a -> b hears the tone again.
  {
    Message m;
    m.type = MessageType::MediaState;
    m.payload = {{"muted", false}};
    a.send(m);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    b.reset();
    std::this_thread::sleep_for(std::chrono::seconds(2));
    std::printf("unmuted:  b RMS = %.4f\n", b.rms());
    CHECK(b.count.load() > 0);
    CHECK(b.rms() > 0.05);
  }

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
