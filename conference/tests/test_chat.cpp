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

// Chat integration test: a real Prosody, configured by
// scripts/gen_prosody_config.sh (TLS 1.3 / ffdhe4096 / RSA, anonymous, MUC),
// and ChatClient (libstrophe). Skipped (exit 77) when prosody is not
// installed.
#include "chat_client.hpp"
#include "media/dtls_policy.hpp"
#include "test_certs.hpp"
#include "test_support.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace {

using namespace std::chrono_literals;

// Collects everything a ChatClient reports.
struct Recorder {
  std::mutex mu;
  std::condition_variable cv;
  bool connected = false;
  std::string last_detail;
  std::string joined_room, joined_nick;
  std::vector<std::string> occupants;
  std::vector<std::string> left;
  std::vector<conf::ChatMessage> messages;
  std::vector<std::string> errors;

  conf::ChatClient::Callbacks callbacks() {
    conf::ChatClient::Callbacks cb;
    cb.on_state = [this](bool c, const std::string& d) {
      std::lock_guard<std::mutex> lk(mu);
      connected = c;
      last_detail = d;
      cv.notify_all();
    };
    cb.on_joined = [this](const std::string& r, const std::string& n) {
      std::lock_guard<std::mutex> lk(mu);
      joined_room = r;
      joined_nick = n;
      cv.notify_all();
    };
    cb.on_left = [this](const std::string& r) {
      std::lock_guard<std::mutex> lk(mu);
      left.push_back(r);
      joined_room.clear();
      cv.notify_all();
    };
    cb.on_occupants = [this](const std::string&, const std::vector<std::string>& n) {
      std::lock_guard<std::mutex> lk(mu);
      occupants = n;
      cv.notify_all();
    };
    cb.on_message = [this](const conf::ChatMessage& m) {
      std::lock_guard<std::mutex> lk(mu);
      messages.push_back(m);
      cv.notify_all();
    };
    cb.on_error = [this](const std::string& e) {
      std::lock_guard<std::mutex> lk(mu);
      errors.push_back(e);
      cv.notify_all();
    };
    return cb;
  }

  bool wait(const std::function<bool()>& pred,
            std::chrono::milliseconds timeout = 10s) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, timeout, pred);
  }

  bool has_message(const std::function<bool(const conf::ChatMessage&)>& f) {
    return std::any_of(messages.begin(), messages.end(), f);
  }
};

bool port_open(std::uint16_t port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
  ::close(fd);
  return ok;
}

bool have_prosody() {
  return std::system("command -v prosody >/dev/null 2>&1") == 0;
}

}  // namespace

int main() {
  if (!have_prosody()) {
    std::printf("prosody not installed: skipping chat test\n");
    return 77;
  }

  const std::string dir =
      "test_chat_" + std::to_string(::getpid());
  std::system(("rm -rf " + dir + " && mkdir -p " + dir + "/data").c_str());
  char cwd[4096];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  const std::string abs = std::string(cwd) + "/" + dir;

  // Server certificate (RSA-3072, the policy floor) and its pin.
  test_certs::Identity server_id;
  test_certs::make_identity(server_id, dir + "/server");
  const std::uint16_t port =
      static_cast<std::uint16_t>(20000 + (::getpid() % 20000));

  const std::string gen =
      std::string(CONF_TEST_SCRIPTS_DIR) + "/gen_prosody_config.sh --out " +
      abs + "/prosody.cfg.lua --cert " + std::string(cwd) + "/" + server_id.crt +
      " --key " + std::string(cwd) + "/" + server_id.key + " --data " + abs +
      "/data --port " + std::to_string(port) + " --log " + abs +
      "/prosody.log >/dev/null";
  CHECK_EQ(std::system(gen.c_str()), 0);

  // Launch Prosody.
  const std::string cfg = abs + "/prosody.cfg.lua";
  pid_t pid = 0;
  {
    const char* argv[] = {"prosody", "--config", cfg.c_str(), nullptr};
    CHECK_EQ(posix_spawnp(&pid, "prosody", nullptr, nullptr,
                          const_cast<char* const*>(argv), environ),
             0);
  }
  bool up = false;
  for (int i = 0; i < 100 && !up; ++i) {
    up = port_open(port);
    if (!up) std::this_thread::sleep_for(100ms);
  }
  CHECK(up);

  conf::ChatSettings base;
  base.host = "127.0.0.1";
  base.port = port;
  base.domain = "conference.lan";
  base.muc = "rooms.conference.lan";
  base.pin = server_id.pin;

  auto settings_for = [&](const std::string& nick) {
    conf::ChatSettings s = base;
    s.nick = nick;
    return s;
  };

  // --- alice and bob join "general" -----------------------------------------
  Recorder ra, rb;
  conf::ChatClient alice, bob;
  alice.join_room("general");  // before start: remembered
  alice.start(settings_for("alice"), ra.callbacks());
  bob.start(settings_for("bob"), rb.callbacks());
  bob.join_room("general");

  CHECK(ra.wait([&] { return ra.joined_room == "general"; }));
  CHECK(rb.wait([&] { return rb.joined_room == "general"; }));
  CHECK_EQ(ra.joined_nick, "alice");
  CHECK(ra.wait([&] {
    return std::find(ra.occupants.begin(), ra.occupants.end(), "bob") !=
           ra.occupants.end();
  }));
  // The chat TLS context got the control-channel policy (TLS 1.3 / ffdhe4096);
  // without it the handshake with this Prosody fails.
  CHECK(conf::media::dtls_policy::tls_contexts_configured() >= 2);

  // --- room message ---------------------------------------------------------
  alice.send_room("hello everyone");
  CHECK(rb.wait([&] {
    return rb.has_message([](const conf::ChatMessage& m) {
      return m.body == "hello everyone" && m.from == "alice" && !m.is_private &&
             !m.history && !m.self;
    });
  }));
  CHECK(ra.wait([&] {  // our own message comes back from the room
    return ra.has_message([](const conf::ChatMessage& m) {
      return m.body == "hello everyone" && m.self;
    });
  }));

  // --- private message (bob -> alice) ---------------------------------------
  bob.send_private("alice", "psst");
  CHECK(ra.wait([&] {
    return ra.has_message([](const conf::ChatMessage& m) {
      return m.is_private && m.from == "bob" && m.body == "psst" && !m.outgoing;
    });
  }));
  CHECK(rb.wait([&] {
    return rb.has_message([](const conf::ChatMessage& m) {
      return m.is_private && m.outgoing && m.to == "alice" && m.body == "psst";
    });
  }));
  // Not visible to the room: carol (below) must not see it in history either.

  // --- history: carol joins later and sees the earlier room message ---------
  Recorder rc;
  conf::ChatClient carol;
  carol.join_room("general");
  carol.start(settings_for("carol"), rc.callbacks());
  CHECK(rc.wait([&] { return rc.joined_room == "general"; }));
  CHECK(rc.wait([&] {
    return rc.has_message([](const conf::ChatMessage& m) {
      return m.history && m.body == "hello everyone" && m.from == "alice" &&
             !m.stamp.empty();
    });
  }));
  std::this_thread::sleep_for(300ms);
  {
    std::lock_guard<std::mutex> lk(rc.mu);
    CHECK(!rc.has_message(
        [](const conf::ChatMessage& m) { return m.body == "psst"; }));
  }

  // --- nick conflict: a second "alice" becomes "alice (2)" ------------------
  Recorder rd;
  conf::ChatClient alice2;
  alice2.join_room("general");
  alice2.start(settings_for("alice"), rd.callbacks());
  CHECK(rd.wait([&] { return rd.joined_room == "general"; }));
  CHECK_EQ(rd.joined_nick, "alice (2)");
  alice2.stop();

  // --- wrong pin: never connects --------------------------------------------
  {
    Recorder re;
    conf::ChatClient eve;
    conf::ChatSettings s = settings_for("eve");
    s.pin = std::string(64, '0');
    eve.join_room("general");
    eve.start(s, re.callbacks());
    CHECK(re.wait([&] { return !re.last_detail.empty(); }));
    CHECK(!re.connected);
    CHECK(re.last_detail.find("pinned") != std::string::npos);
    eve.stop();
  }

  // --- leave: bob no longer sees alice --------------------------------------
  alice.leave_room();
  CHECK(ra.wait([&] { return !ra.left.empty(); }));
  CHECK(rb.wait([&] {
    return std::find(rb.occupants.begin(), rb.occupants.end(), "alice") ==
           rb.occupants.end();
  }));

  alice.stop();
  bob.stop();
  carol.stop();

  ::kill(pid, SIGTERM);
  int status = 0;
  for (int i = 0; i < 50; ++i) {
    if (::waitpid(pid, &status, WNOHANG) == pid) break;
    std::this_thread::sleep_for(100ms);
    if (i == 49) {
      ::kill(pid, SIGKILL);
      ::waitpid(pid, &status, 0);
    }
  }
  if (test_support::g_failures == 0)
    std::system(("rm -rf " + dir).c_str());
  else
    std::printf("prosody log: %s/prosody.log\n", abs.c_str());
  return test_support::finish();
}
