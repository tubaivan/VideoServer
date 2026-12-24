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

// Web chat integration test: a real Prosody (gen_prosody_config.sh, with its
// loopback XMPP-over-WebSocket listener), a ConferenceServer with the web
// endpoint, a "browser" (Beast WSS client: token, hello, welcome.chat.ticket,
// then XMPP over wss://.../xmpp?ticket=...), and a native ChatClient
// (libstrophe, TLS ffdhe4096) in the same room. Skipped (exit 77) without
// prosody.
#include "chat_client.hpp"
#include "message.hpp"
#include "server.hpp"
#include "settings.hpp"
#include "sqlite.hpp"
#include "test_certs.hpp"
#include "test_support.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>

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
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace {

using namespace std::chrono_literals;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;
using Wss = websocket::stream<beast::ssl_stream<tcp::socket>>;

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

std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// A browser-like WSS client (no certificate check: the browser was told to
// accept the self-signed certificate). Synchronous, with a read deadline.
struct Browser {
  boost::asio::io_context io;
  ssl::context ctx{ssl::context::tls_client};
  std::unique_ptr<Wss> ws;

  // Opens wss://127.0.0.1:port<target>; false when the upgrade is refused.
  bool open(std::uint16_t port, const std::string& target,
            const std::string& subprotocol = "") {
    ctx.set_verify_mode(ssl::verify_none);
    ws = std::make_unique<Wss>(io, ctx);
    beast::get_lowest_layer(*ws).connect(
        tcp::endpoint(boost::asio::ip::address_v4::loopback(), port));
    ws->next_layer().handshake(ssl::stream_base::client);
    if (!subprotocol.empty())
      ws->set_option(websocket::stream_base::decorator(
          [subprotocol](websocket::request_type& r) {
            r.set(beast::http::field::sec_websocket_protocol, subprotocol);
          }));
    boost::system::error_code ec;
    websocket::response_type res;
    ws->handshake(res, "127.0.0.1", target, ec);
    if (ec) return false;
    if (!subprotocol.empty() &&
        res[beast::http::field::sec_websocket_protocol] != subprotocol)
      return false;
    return true;
  }

  void send(const std::string& s) {
    boost::system::error_code ec;
    ws->write(boost::asio::buffer(s), ec);
    CHECK(!ec);
  }

  // Next frame, or "" after `timeout` / on error.
  std::string read(std::chrono::milliseconds timeout = 10s) {
    std::string out;
    bool done = false;
    beast::flat_buffer b;
    ws->async_read(b, [&](boost::system::error_code ec, std::size_t) {
      done = true;
      if (!ec) out = beast::buffers_to_string(b.data());
    });
    io.restart();
    io.run_for(timeout);
    if (!done) {  // abandon the read: close the socket, drain the handler
      boost::system::error_code ignored;
      beast::get_lowest_layer(*ws).close(ignored);
      io.restart();
      io.run_for(1s);
    }
    return out;
  }

  // Reads frames until one contains `needle` (returns it) or time runs out.
  std::string read_until(const std::string& needle,
                         std::chrono::milliseconds timeout = 10s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          end - std::chrono::steady_clock::now());
      std::string f = read(left);
      if (std::getenv("WEB_CHAT_TRACE")) std::printf("<< %s\n", f.c_str());
      if (f.empty()) return {};
      if (f.find(needle) != std::string::npos) return f;
    }
    return {};
  }
};

struct Recorder {
  std::mutex mu;
  std::condition_variable cv;
  std::string joined_room;
  std::vector<std::string> occupants;
  std::vector<conf::ChatMessage> messages;

  conf::ChatClient::Callbacks callbacks() {
    conf::ChatClient::Callbacks cb;
    cb.on_joined = [this](const std::string& r, const std::string&) {
      std::lock_guard<std::mutex> lk(mu);
      joined_room = r;
      cv.notify_all();
    };
    cb.on_occupants = [this](const std::string&,
                             const std::vector<std::string>& n) {
      std::lock_guard<std::mutex> lk(mu);
      occupants = n;
      cv.notify_all();
    };
    cb.on_message = [this](const conf::ChatMessage& m) {
      std::lock_guard<std::mutex> lk(mu);
      messages.push_back(m);
      cv.notify_all();
    };
    return cb;
  }

  bool wait(const std::function<bool()>& pred,
            std::chrono::milliseconds timeout = 10s) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, timeout, pred);
  }
};

const char* kFraming = "urn:ietf:params:xml:ns:xmpp-framing";

std::string stream_open() {
  return std::string("<open xmlns=\"") + kFraming +
         "\" to=\"conference.lan\" version=\"1.0\"/>";
}

// Logs the browser into the web endpoint (token, hello) and returns the
// welcome's chat payload.
nlohmann::json web_login(Browser& b, std::uint16_t web_port,
                         const std::string& token, const std::string& name) {
  CHECK(b.open(web_port, "/"));
  b.send(token);
  conf::Message hello;
  hello.type = conf::MessageType::Hello;
  hello.payload = {{"name", name}};
  b.send(hello.serialize());
  const std::string w = b.read_until("\"welcome\"");
  CHECK(!w.empty());
  if (w.empty()) return {};
  conf::Message welcome = conf::Message::parse(w);
  CHECK(welcome.payload.contains("chat"));
  return welcome.payload.value("chat", nlohmann::json::object());
}

}  // namespace

int main() {
  if (std::system("command -v prosody >/dev/null 2>&1") != 0) {
    std::printf("prosody not installed: skipping web chat test\n");
    return 77;
  }
  const std::string dir = "test_web_chat_" + std::to_string(::getpid());
  std::system(("rm -rf " + dir + " && mkdir -p " + dir + "/data").c_str());
  char cwd[4096];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  const std::string abs = std::string(cwd) + "/" + dir;

  test_certs::Identity server_id;
  test_certs::make_identity(server_id, dir + "/server");
  const auto base = static_cast<std::uint16_t>(20000 + (::getpid() % 15000) * 2);
  const std::uint16_t xmpp_port = base;
  const std::uint16_t xmpp_ws_port = base + 1;
  const std::uint16_t web_port = base + 2;

  // --- Prosody --------------------------------------------------------------
  const std::string gen =
      std::string(CONF_TEST_SCRIPTS_DIR) + "/gen_prosody_config.sh --out " +
      abs + "/prosody.cfg.lua --cert " + std::string(cwd) + "/" + server_id.crt +
      " --key " + std::string(cwd) + "/" + server_id.key + " --data " + abs +
      "/data --port " + std::to_string(xmpp_port) + " --http-port " +
      std::to_string(xmpp_ws_port) + " --log " + abs + "/prosody.log >/dev/null";
  CHECK_EQ(std::system(gen.c_str()), 0);
  {
    // The WebSocket listener is loopback-only and there is no HTTPS one.
    const std::string cfg = read_file(abs + "/prosody.cfg.lua");
    CHECK(cfg.find("http_interfaces = { \"127.0.0.1\" }") != std::string::npos);
    CHECK(cfg.find("https_ports = { }") != std::string::npos);
    CHECK(cfg.find("\"websocket\"") != std::string::npos);
  }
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
    up = port_open(xmpp_port) && port_open(xmpp_ws_port);
    if (!up) std::this_thread::sleep_for(100ms);
  }
  CHECK(up);

  // --- conference server with the web endpoint ------------------------------
  const std::string db_path = dir + "/server.db";
  {
    conf::SqliteDb db(db_path);
    db.exec(read_file(CONF_TEST_SCHEMA_PATH));
    db.exec("INSERT INTO clients (network, cert_pin, enabled) "
            "VALUES ('127.0.0.1/32', '" + std::string(64, 'a') + "', 1);");
    db.exec("INSERT INTO web_tokens (token, client_id, expires_at) VALUES "
            "('tok-web', 1, strftime('%s','now') + 600);");
  }
  conf::ServerSettings s;
  s.bind_ip = "127.0.0.1";
  s.control_port = 0;
  s.web_port = web_port;
  s.io_threads = 2;
  s.cert_path = server_id.crt;
  s.key_path = server_id.key;
  s.xmpp_domain = "conference.lan";
  s.xmpp_muc_domain = "rooms.conference.lan";
  s.xmpp_port = xmpp_port;
  s.xmpp_ws_port = xmpp_ws_port;
  conf::ConferenceServer server(s, db_path);
  server.start();

  // --- native client bob in "general" ---------------------------------------
  Recorder rb;
  conf::ChatClient bob;
  {
    conf::ChatSettings cs;
    cs.host = "127.0.0.1";
    cs.port = xmpp_port;
    cs.domain = "conference.lan";
    cs.muc = "rooms.conference.lan";
    cs.pin = server_id.pin;
    cs.nick = "bob";
    bob.join_room("general");
    bob.start(cs, rb.callbacks());
  }
  CHECK(rb.wait([&] { return rb.joined_room == "general"; }));

  // --- browser: login, ticket ----------------------------------------------
  Browser page;
  nlohmann::json chat = web_login(page, web_port, "tok-web", "webby");
  CHECK_EQ(chat.value("ws", std::string()), "/xmpp");
  const std::string ticket = chat.value("ticket", std::string());
  CHECK_EQ(ticket.size(), 64u);
  CHECK_EQ(chat.value("muc", std::string()), "rooms.conference.lan");

  // No / bad ticket: refused before any WebSocket.
  {
    Browser x;
    CHECK(!x.open(web_port, "/xmpp", "xmpp"));
  }
  {
    Browser x;
    CHECK(!x.open(web_port, "/xmpp?ticket=" + std::string(64, '0'), "xmpp"));
  }

  // --- browser: XMPP over the forwarded WebSocket ---------------------------
  Browser xmpp;
  CHECK(xmpp.open(web_port, "/xmpp?ticket=" + ticket, "xmpp"));
  xmpp.send(stream_open());
  CHECK(!xmpp.read_until("ANONYMOUS").empty());
  xmpp.send("<auth xmlns=\"urn:ietf:params:xml:ns:xmpp-sasl\" "
            "mechanism=\"ANONYMOUS\"/>");
  CHECK(!xmpp.read_until("<success").empty());
  xmpp.send(stream_open());
  CHECK(!xmpp.read_until("urn:ietf:params:xml:ns:xmpp-bind").empty());
  xmpp.send("<iq xmlns=\"jabber:client\" type=\"set\" id=\"b1\"><bind "
            "xmlns=\"urn:ietf:params:xml:ns:xmpp-bind\"/></iq>");
  CHECK(!xmpp.read_until("<jid>").empty());
  xmpp.send("<presence xmlns=\"jabber:client\" to=\"general@rooms.conference.lan/webby\"><x "
            "xmlns=\"http://jabber.org/protocol/muc\"/></presence>");
  CHECK(!xmpp.read_until("code='110'").empty());  // self-presence
  CHECK(rb.wait([&] {
    return std::find(rb.occupants.begin(), rb.occupants.end(), "webby") !=
           rb.occupants.end();
  }));

  // web -> native
  xmpp.send("<message xmlns=\"jabber:client\" to=\"general@rooms.conference.lan\" type=\"groupchat\">"
            "<body>hello from the browser</body></message>");
  CHECK(rb.wait([&] {
    return std::any_of(rb.messages.begin(), rb.messages.end(),
                       [](const conf::ChatMessage& m) {
                         return m.from == "webby" &&
                                m.body == "hello from the browser";
                       });
  }));
  // native -> web
  bob.send_room("hi browser");
  CHECK(!xmpp.read_until("hi browser").empty());

  // The ticket is single-use.
  {
    Browser x;
    CHECK(!x.open(web_port, "/xmpp?ticket=" + ticket, "xmpp"));
  }
  // A new hello on the same web session gives a fresh ticket.
  {
    conf::Message hello;
    hello.type = conf::MessageType::Hello;
    hello.payload = {{"name", "webby"}};
    page.send(hello.serialize());
    const std::string w = page.read_until("\"welcome\"");
    CHECK(!w.empty());
    const std::string t2 =
        w.empty() ? std::string()
                  : conf::Message::parse(w).payload["chat"].value(
                        "ticket", std::string());
    CHECK(t2.size() == 64 && t2 != ticket);
  }

  // Closing the browser side leaves the room (the forwarded stream ends).
  xmpp.send(std::string("<close xmlns=\"") + kFraming + "\"/>");
  xmpp.read(2s);
  CHECK(rb.wait([&] {
    return std::find(rb.occupants.begin(), rb.occupants.end(), "webby") ==
           rb.occupants.end();
  }));

  bob.stop();
  server.stop();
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
    std::printf("logs: %s/prosody.log\n", abs.c_str());
  return test_support::finish();
}
