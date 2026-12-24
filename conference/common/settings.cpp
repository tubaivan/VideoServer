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

#include "settings.hpp"

#include "validation.hpp"

#include <boost/program_options.hpp>

namespace conf {

namespace {

std::string get_config(SqliteDb& db, std::string_view key,
                       std::string_view default_value) {
  Statement st(db, "SELECT value FROM server_config WHERE key = ?1;");
  st.bind(1, key);
  if (st.step()) return st.column_text(0);
  return std::string(default_value);
}

}  // namespace

ServerSettings load_settings(SqliteDb& db) {
  ServerSettings s;

  s.bind_ip = get_config(db, "bind_ip", "");

  std::uint64_t port = 0;
  if (parse_u64(get_config(db, "control_port",
                           std::to_string(kDefaultControlPort)),
                port) &&
      is_valid_port(port)) {
    s.control_port = static_cast<std::uint16_t>(port);
  }

  std::uint64_t wport = 0;
  if (parse_u64(get_config(db, "web_port", "0"), wport) &&
      (wport == 0 || is_valid_port(wport))) {
    s.web_port = static_cast<std::uint16_t>(wport);
  }

  std::uint64_t threads = 0;
  if (parse_u64(get_config(db, "io_threads", "0"), threads) && threads <= 4096) {
    s.io_threads = static_cast<std::size_t>(threads);
  }

  std::uint64_t maxc = 0;
  if (parse_u64(get_config(db, "max_clients", "0"), maxc)) {
    s.max_clients = static_cast<std::size_t>(maxc);
  }

  std::uint64_t idle = 0;
  if (parse_u64(get_config(db, "client_timeout",
                           std::to_string(kDefaultClientTimeoutSec)),
                idle) &&
      (idle == 0 || (idle >= 5 && idle <= 3600))) {
    s.client_timeout = static_cast<unsigned>(idle);
  }

  s.cert_path = get_config(db, "cert_path", "");
  s.key_path = get_config(db, "key_path", "");

  s.xmpp_domain = get_config(db, "xmpp_domain", "");
  s.xmpp_muc_domain = get_config(db, "xmpp_muc_domain", "");
  if (s.xmpp_muc_domain.empty() && !s.xmpp_domain.empty())
    s.xmpp_muc_domain = "rooms." + s.xmpp_domain;
  std::uint64_t xport = 0;
  if (parse_u64(get_config(db, "xmpp_port", "5222"), xport) &&
      is_valid_port(xport)) {
    s.xmpp_port = static_cast<std::uint16_t>(xport);
  }
  s.xmpp_host = get_config(db, "xmpp_host", "");
  std::uint64_t wsport = 0;
  if (parse_u64(get_config(db, "xmpp_ws_port", "5280"), wsport) &&
      (wsport == 0 || is_valid_port(wsport))) {
    s.xmpp_ws_port = static_cast<std::uint16_t>(wsport);
  }

  return s;
}

bool parse_cli_options(const std::vector<std::string>& args, CliOptions& out,
                       std::string& error) {
  namespace po = boost::program_options;

  po::options_description desc("Allowed options");
  desc.add_options()
      ("help,h", "print usage")
      ("db", po::value<std::string>(), "SQLite database path")
      ("bind-ip", po::value<std::string>(), "bind address(es), comma-separated (override)")
      ("control-port", po::value<unsigned int>(), "control port (override)")
      ("web-port", po::value<unsigned int>(), "WebSocket port for the web client (override; 0 = disabled)")
      ("io-threads", po::value<std::size_t>(), "I/O thread count (0 = auto)")
      ("cert", po::value<std::string>(), "TLS certificate path")
      ("key", po::value<std::string>(), "TLS private key path")
      ("verbose,v", "enable debug logging to stderr");

  po::variables_map vm;
  try {
    po::store(po::command_line_parser(args).options(desc).run(), vm);
    po::notify(vm);
  } catch (const po::error& e) {
    error = e.what();
    return false;
  }

  out = CliOptions{};
  if (vm.count("help")) out.help = true;
  if (vm.count("verbose")) out.verbose = true;
  if (vm.count("db")) out.db_path = vm["db"].as<std::string>();
  if (vm.count("bind-ip")) out.bind_ip = vm["bind-ip"].as<std::string>();

  if (vm.count("control-port")) {
    unsigned int p = vm["control-port"].as<unsigned int>();
    if (!is_valid_port(p)) {
      error = "control-port must be 1-65535";
      return false;
    }
    out.control_port = static_cast<std::uint16_t>(p);
    out.has_control_port = true;
  }

  if (vm.count("web-port")) {
    unsigned int p = vm["web-port"].as<unsigned int>();
    if (p != 0 && !is_valid_port(p)) {
      error = "web-port must be 0 (disabled) or 1-65535";
      return false;
    }
    out.web_port = static_cast<std::uint16_t>(p);
    out.has_web_port = true;
  }

  if (vm.count("io-threads")) {
    std::size_t n = vm["io-threads"].as<std::size_t>();
    if (n > 4096) {
      error = "io-threads must be 0-4096";
      return false;
    }
    out.io_threads = n;
    out.has_io_threads = true;
  }

  if (vm.count("cert")) out.cert_path = vm["cert"].as<std::string>();
  if (vm.count("key")) out.key_path = vm["key"].as<std::string>();

  return true;
}

void apply_overrides(ServerSettings& s, const CliOptions& o) {
  if (!o.bind_ip.empty()) s.bind_ip = o.bind_ip;
  if (o.has_control_port) s.control_port = o.control_port;
  if (o.has_web_port) s.web_port = o.web_port;
  if (o.has_io_threads) s.io_threads = o.io_threads;
  if (!o.cert_path.empty()) s.cert_path = o.cert_path;
  if (!o.key_path.empty()) s.key_path = o.key_path;
}

}  // namespace conf
