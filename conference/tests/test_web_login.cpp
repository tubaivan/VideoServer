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

// Web login: POST /login (name + password) -> token -> WebSocket session;
// same-origin check, wrong / unknown / disabled users, client networks,
// logout, and the brute-force limit.
#include "message.hpp"
#include "password.hpp"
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

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;

std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

struct Reply {
  int status = 0;
  nlohmann::json body;
};

// One HTTPS POST to 127.0.0.1:port (certificate not checked, as a browser
// that accepted it). `origin` empty = no Origin header.
Reply post(std::uint16_t port, const std::string& target,
           const nlohmann::json& body, const std::string& origin) {
  boost::asio::io_context io;
  ssl::context ctx{ssl::context::tls_client};
  ctx.set_verify_mode(ssl::verify_none);
  beast::ssl_stream<tcp::socket> s(io, ctx);
  s.next_layer().connect(
      tcp::endpoint(boost::asio::ip::address_v4::loopback(), port));
  s.handshake(ssl::stream_base::client);
  const std::string host = "127.0.0.1:" + std::to_string(port);
  http::request<http::string_body> req{http::verb::post, target, 11};
  req.set(http::field::host, host);
  req.set(http::field::content_type, "application/json");
  if (!origin.empty()) req.set(http::field::origin, origin);
  req.body() = body.dump();
  req.prepare_payload();
  http::write(s, req);
  beast::flat_buffer b;
  http::response<http::string_body> res;
  boost::system::error_code ec;
  http::read(s, b, res, ec);
  Reply r;
  if (ec && ec != http::error::end_of_stream) return r;
  r.status = res.result_int();
  r.body = nlohmann::json::parse(res.body(), nullptr, false);
  return r;
}

std::string same_origin(std::uint16_t port) {
  return "https://127.0.0.1:" + std::to_string(port);
}

Reply login(std::uint16_t port, const std::string& user,
            const std::string& pw) {
  return post(port, "/login", {{"user", user}, {"password", pw}},
              same_origin(port));
}

// WebSocket session with `token`: the first reply's type ("welcome" when the
// token is accepted, "error" otherwise).
std::string ws_with_token(std::uint16_t port, const std::string& token) {
  boost::asio::io_context io;
  ssl::context ctx{ssl::context::tls_client};
  ctx.set_verify_mode(ssl::verify_none);
  websocket::stream<beast::ssl_stream<tcp::socket>> ws(io, ctx);
  beast::get_lowest_layer(ws).connect(
      tcp::endpoint(boost::asio::ip::address_v4::loopback(), port));
  ws.next_layer().handshake(ssl::stream_base::client);
  ws.handshake("127.0.0.1", "/");
  ws.write(boost::asio::buffer(token));
  conf::Message hello;
  hello.type = conf::MessageType::Hello;
  hello.payload = {{"name", "web"}};
  boost::system::error_code ec;
  ws.write(boost::asio::buffer(hello.serialize()), ec);
  beast::flat_buffer b;
  ws.read(b, ec);
  if (ec) return "";
  try {
    const auto m = conf::Message::parse(beast::buffers_to_string(b.data()));
    return m.type == conf::MessageType::Welcome ? "welcome" : "error";
  } catch (...) {
    return "";
  }
}

}  // namespace

int main() {
  const std::string dir = "test_web_login_" + std::to_string(::getpid());
  std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
  test_certs::Identity server_id;
  test_certs::make_identity(server_id, dir + "/server");
  const auto web_port =
      static_cast<std::uint16_t>(20000 + (::getpid() % 20000));

  const std::string db_path = dir + "/server.db";
  {
    conf::SqliteDb db(db_path);
    db.exec(read_file(CONF_TEST_SCHEMA_PATH));
    // client 1: this machine; client 2: another network only.
    db.exec("INSERT INTO clients (network, cert_pin) VALUES "
            "('127.0.0.1/32', '" + std::string(64, 'a') + "'), "
            "('10.99.0.0/16', '" + std::string(64, 'b') + "');");
    const std::string h = conf::hash_password("correct horse");
    for (const char* u : {"ivan", "bob", "maria"}) {
      conf::Statement st(db,
                         "INSERT INTO web_users (name, client_id, password) "
                         "VALUES (?1, 1, ?2);");
      st.bind(1, u);
      st.bind(2, h);
      st.exec();
    }
    conf::Statement st(db,
                       "INSERT INTO web_users (name, client_id, password) "
                       "VALUES ('faraway', 2, ?1);");
    st.bind(1, h);
    st.exec();
  }
  conf::ServerSettings s;
  s.bind_ip = "127.0.0.1";
  s.control_port = 0;
  s.web_port = web_port;
  s.io_threads = 2;
  s.cert_path = server_id.crt;
  s.key_path = server_id.key;
  conf::ConferenceServer server(s, db_path);
  server.start();

  const nlohmann::json good = {{"user", "ivan"}, {"password", "correct horse"}};

  // --- same-origin only ------------------------------------------------------
  CHECK_EQ(post(web_port, "/login", good, "").status, 403);
  CHECK_EQ(post(web_port, "/login", good, "https://evil.example").status, 403);
  CHECK_EQ(post(web_port, "/logout", {{"token", "x"}}, "https://evil.example")
               .status,
           403);
  // Not JSON / wrong method.
  CHECK_EQ(post(web_port, "/login", "not an object", same_origin(web_port)).status,
           400);

  // --- wrong / unknown -------------------------------------------------------
  Reply r = login(web_port, "ivan", "wrong password");
  CHECK_EQ(r.status, 401);
  CHECK_EQ(r.body.value("error", std::string()), "wrong name or password");
  r = login(web_port, "nobody", "correct horse");
  CHECK_EQ(r.status, 401);
  CHECK_EQ(r.body.value("error", std::string()), "wrong name or password");

  // --- login -> token -> session --------------------------------------------
  r = login(web_port, "ivan", "correct horse");
  CHECK_EQ(r.status, 200);
  const std::string token = r.body.value("token", std::string());
  CHECK_EQ(token.size(), 64u);
  CHECK_EQ(r.body.value("user", std::string()), "ivan");
  const std::int64_t expires = r.body.value("expires", std::int64_t{0});
  const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
  CHECK(expires > now + 29 * 24 * 3600 && expires <= now + 30 * 24 * 3600 + 5);
  CHECK_EQ(ws_with_token(web_port, token), "welcome");
  CHECK_EQ(ws_with_token(web_port, token), "welcome");  // kept: reusable
  CHECK_EQ(ws_with_token(web_port, std::string(64, '0')), "error");

  // --- logout ends the login -------------------------------------------------
  CHECK_EQ(post(web_port, "/logout", {{"token", token}}, same_origin(web_port))
               .status,
           200);
  CHECK_EQ(ws_with_token(web_port, token), "error");

  // --- a disabled user: no login, and its existing token stops working -------
  r = login(web_port, "maria", "correct horse");
  CHECK_EQ(r.status, 200);
  const std::string maria = r.body.value("token", std::string());
  {
    conf::SqliteDb db(db_path);
    db.exec("UPDATE web_users SET enabled = 0 WHERE name = 'maria';");
  }
  CHECK_EQ(ws_with_token(web_port, maria), "error");
  r = login(web_port, "maria", "correct horse");
  CHECK_EQ(r.status, 403);
  CHECK_EQ(r.body.value("error", std::string()), "account disabled");

  // --- the client's networks apply to the browser's address ------------------
  r = login(web_port, "faraway", "correct horse");
  CHECK_EQ(r.status, 403);
  CHECK_EQ(r.body.value("error", std::string()), "not allowed from this network");
  {
    conf::SqliteDb db(db_path);
    conf::Statement st(db, "SELECT COUNT(*) FROM web_tokens WHERE user_id = "
                           "(SELECT id FROM web_users WHERE name = 'faraway');");
    CHECK(st.step());
    CHECK_EQ(st.column_int(0), 0);  // no token left behind
  }

  // --- brute force: 5 failures lock the name, even for the right password ---
  for (int i = 0; i < 5; ++i)
    CHECK_EQ(login(web_port, "bob", "guess " + std::to_string(i)).status, 401);
  r = login(web_port, "bob", "correct horse");
  CHECK_EQ(r.status, 429);
  // Another name from the same address still works (the address limit is
  // higher: 20 failures, 7 so far).
  CHECK_EQ(login(web_port, "ivan", "correct horse").status, 200);

  server.stop();
  if (test_support::g_failures == 0) std::system(("rm -rf " + dir).c_str());
  return test_support::finish();
}
