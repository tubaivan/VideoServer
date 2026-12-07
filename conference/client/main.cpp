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

// conference-client — console client. Defaults are compiled in via the
// CONF_CLIENT_* CMake variables (see CMakeLists.txt) and can be overridden by
// the config file and command line (see client_settings.hpp).
#include "client.hpp"
#include "client_settings.hpp"
#include "config.hpp"
#include "message.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  using namespace conf;

  ClientConfig cfg;
  cfg.server_vpn_ip = CONF_CLIENT_SERVER_IP;
  cfg.control_port = static_cast<std::uint16_t>(std::atoi(CONF_CLIENT_PORT));
  cfg.server_spki_sha256 = CONF_CLIENT_PIN;
  cfg.client_name = CONF_CLIENT_NAME;
  cfg.client_cert_path = conf::default_client_file(CONF_CLIENT_CERT, "client.crt");
  cfg.client_key_path = conf::default_client_file(CONF_CLIENT_KEY, "client.key");

  // Config file + command line override the compiled-in defaults.
  {
    std::string msg;
    int rc = configure_client(std::vector<std::string>(argv + 1, argv + argc),
                              cfg, msg);
    if (rc >= 0) {
      (rc == 0 ? std::cout : std::cerr) << msg;
      return rc;
    }
  }

  if (cfg.server_spki_sha256.empty()) {
    std::cerr << "error: client built without a server SPKI pin "
                 "(set CONF_CLIENT_PIN at configure time)\n";
    return 2;
  }

  ConferenceClient client(cfg);
  try {
    client.connect();
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }

  Message hello;
  hello.type = MessageType::Hello;
  hello.payload = {{"name", cfg.client_name}};
  if (!client.send(hello)) {
    std::cerr << "error: send(hello) failed\n";
    return 1;
  }

  Message welcome;
  if (!client.receive(welcome)) {
    std::cerr << "error: no welcome received\n";
    return 1;
  }
  std::cout << "connected: session=" << welcome.session_id;
  if (welcome.payload.contains("server") &&
      welcome.payload["server"].is_string()) {
    std::cout << " server=" << welcome.payload["server"].get<std::string>();
  }
  std::cout << "\n";

  Message ping;
  ping.type = MessageType::Ping;
  ping.request_id = "1";
  if (!client.send(ping)) {
    std::cerr << "error: send(ping) failed\n";
    return 1;
  }
  Message pong;
  if (!client.receive(pong)) {
    std::cerr << "error: no pong received\n";
    return 1;
  }
  std::cout << "pong received\n";

  client.close();
  std::cout << "ok\n";
  return 0;
}
