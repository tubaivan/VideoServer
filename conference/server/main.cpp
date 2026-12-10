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

// conference-server — headless control-channel server.
#include "server.hpp"
#include "settings.hpp"
#include "sqlite.hpp"
#include "version.hpp"

#include <csignal>
#include <cstdio>
#include <execinfo.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

void crash_handler(int sig) {
  std::fprintf(stderr, "[server] CRASH: signal %d\n", sig);
  void* buf[64];
  int n = backtrace(buf, 64);
  backtrace_symbols_fd(buf, n, 2);
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}
}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);  // writes to closed peers must return EPIPE
  std::signal(SIGSEGV, crash_handler);
  std::signal(SIGABRT, crash_handler);
  std::vector<std::string> args(argv, argv + argc);
  conf::CliOptions opts;
  std::string err;
  if (!conf::parse_cli_options(args, opts, err)) {
    std::cerr << "error: " << err << "\n";
    return 2;
  }
  if (opts.help) {
    std::cout
        << "usage: conference-server --db FILE [--bind-ip IP[,IP...]] "
           "[--control-port P] [--io-threads N] [--cert F] [--key F] "
           "[--verbose]\n";
    return 0;
  }
  if (opts.db_path.empty()) {
    std::cerr << "error: --db FILE is required\n";
    return 2;
  }

  try {
    conf::SqliteDb db(opts.db_path);
    conf::ServerSettings s = conf::load_settings(db);
    conf::apply_overrides(s, opts);
    if (s.cert_path.empty() || s.key_path.empty()) {
      std::cerr << "error: cert_path/key_path not configured "
                   "(set them in server_config or via --cert/--key)\n";
      return 2;
    }

    conf::set_server_verbose(opts.verbose);
    conf::ConferenceServer server(s, opts.db_path);
    server.start();
    std::cerr << "conference-server " << conf::build_version()
              << " listening on " << server.bound_address() << ":"
              << server.port() << "\n";

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    while (!g_stop) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.stop();
    std::cerr << "stopped\n";
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
