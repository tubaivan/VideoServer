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

// Server runtime settings. Canonical values come from the SQLite
// server_config table (load_settings); command-line options parsed with
// boost::program_options (parse_cli_options) may override them
// (apply_overrides).

#include "protocol.hpp"
#include "sqlite.hpp"
#include "thread_pool.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace conf {

struct ServerSettings {
  std::string bind_ip;           // empty = unset
  std::uint16_t control_port = kDefaultControlPort;
  // WebSocket endpoint for the web client (WSS, token auth). 0 = disabled.
  std::uint16_t web_port = 0;
  std::size_t io_threads = 0;    // 0 = auto (hardware concurrency)
  std::size_t max_clients = 0;   // 0 = unset
  // Close a connection that sent nothing (not even a ping) for this long;
  // 0 = never.
  unsigned client_timeout = kDefaultClientTimeoutSec;
  std::string cert_path;         // empty = unset
  std::string key_path;          // empty = unset

  // Chat (XMPP, Prosody). Empty xmpp_domain = chat disabled. Sent to clients
  // in welcome.chat so they need no chat configuration of their own.
  std::string xmpp_domain;       // e.g. "conference.lan"
  std::string xmpp_muc_domain;   // e.g. "rooms.conference.lan"
  std::uint16_t xmpp_port = 5222;
  std::string xmpp_host;         // empty = same address as conference-server
  // Prosody's XMPP-over-WebSocket port on 127.0.0.1 (mod_websocket). The web
  // endpoint forwards wss://<server>:<web_port>/xmpp there. 0 = no web chat.
  std::uint16_t xmpp_ws_port = 5280;

  // Effective I/O worker thread count (io_threads, or auto when 0).
  std::size_t effective_thread_count() const {
    return resolve_thread_count(io_threads);
  }
};

// Load settings from the server_config table. Missing keys keep their
// defaults; stored values are parsed defensively (invalid values are ignored
// rather than causing a crash — the admin CLI validates on write).
ServerSettings load_settings(SqliteDb& db);

// Command-line options that may override database settings.
struct CliOptions {
  std::string db_path;
  bool help = false;
  std::string bind_ip;
  bool has_control_port = false;
  std::uint16_t control_port = 0;
  bool has_web_port = false;
  std::uint16_t web_port = 0;
  bool has_io_threads = false;
  std::size_t io_threads = 0;
  std::string cert_path;
  std::string key_path;
  bool verbose = false;
};

// Parse argv (including argv[0]) into CliOptions. Returns false and sets
// `error` on an unknown option or an out-of-range value. --help sets help=true.
bool parse_cli_options(const std::vector<std::string>& args, CliOptions& out,
                       std::string& error);

// Apply command-line overrides onto a settings value. Only fields explicitly
// set on the command line are applied.
void apply_overrides(ServerSettings& s, const CliOptions& o);

}  // namespace conf
