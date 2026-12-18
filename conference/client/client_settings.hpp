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

// Runtime client configuration: a config file and command-line options layered
// over the compiled-in defaults (CONF_CLIENT_* CMake variables).
//
// Precedence (lowest to highest): compiled-in -> config file -> command line.
//
// Config file: $XDG_CONFIG_HOME/conference/client.conf (default
// ~/.config/conference/client.conf), or --config FILE. Format:
//
//   # comment
//   server_ip    = 192.168.0.5
//   port         = 8443
//   name         = alice
//   cert         = client.crt        # relative to the config file's directory
//   key          = ~/.config/conference/client.key
//   audio_source = echo-cancel-source
//   audio_sink   = echo-cancel-sink
//   mic_volume   = 80                # percent, 0-200 (GUI slider start)
//   speaker_volume = 100             # percent, 0-200 (GUI slider start)
//   camera       = v4l2:/dev/video0  # or mf:<path> (Windows), rtp:5004:h264;
//                                    # GUI preselection
//
// Unknown keys and malformed values are errors (fail closed: a typo must not
// silently fall back to a default). The server SPKI pin is deliberately NOT
// configurable here: it stays compiled in, so a writable config file cannot
// redirect the client to a different server.

#include "config.hpp"

#include <string>
#include <vector>

namespace conf {

// Default config file path ($XDG_CONFIG_HOME or ~/.config)/conference/client.conf.
std::string default_client_config_path();

// Apply a config file to `cfg`. A missing file is not an error unless
// `must_exist` (i.e. it was named explicitly with --config). On error returns
// false and sets `error` (with file:line).
bool load_client_config_file(const std::string& path, bool must_exist,
                             ClientConfig& cfg, std::string& error);

// Set `values` (key -> value) in the config file at `path`, keeping every
// other line (comments, other keys) as is: an existing "key = ..." line is
// replaced, a missing key is appended. Creates the file (and its directory)
// if needed. Values are written verbatim (no '#' or newlines allowed).
bool save_client_settings(const std::string& path,
                          const std::vector<std::pair<std::string, std::string>>& values,
                          std::string& error);

// Installer support (the Windows setup.exe runs the GUI program with
// --apply-setup FILE). `text` holds "key=value" lines, UTF-8 or UTF-16LE with
// a BOM (what NSIS writes), for the keys the installer owns: server_ip, port,
// name, cert, key. An empty or missing name keeps the current one (the
// installer cannot read UTF-8 names back). Writes them into the config file at
// `path` with save_client_settings (other lines kept) and checks that the
// result loads.
bool apply_setup(const std::string& path, const std::string& text,
                 std::string& error);

// Human-readable dump of the effective configuration (for --print-config).
std::string format_client_config(const ClientConfig& cfg);

// Full setup for a client executable: parse `args` (argv[1..]), load the
// config file, apply command-line overrides. Returns -1 to continue running,
// or an exit code (0 for --help / --print-config, 2 for errors) with the text
// to print in `message`.
int configure_client(const std::vector<std::string>& args, ClientConfig& cfg,
                     std::string& message);

}  // namespace conf
