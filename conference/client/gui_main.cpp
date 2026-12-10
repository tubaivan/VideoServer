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

// Qt5 GUI client entry point (M5). Defaults are compiled in (CONF_CLIENT_*
// CMake variables) and can be overridden by the config file and command line
// (see client_settings.hpp).
#include "client_settings.hpp"
#include "config.hpp"
#include "gui_client.hpp"

#include <QApplication>
#include <QMessageBox>
#include <QTimer>

#include <csignal>
#include <cstdio>
#ifndef _WIN32
#include <execinfo.h>
#endif
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {
void crash_handler(int sig) {
  std::fprintf(stderr, "[client] CRASH: signal %d\n", sig);
#ifndef _WIN32
  void* buf[64];
  int n = backtrace(buf, 64);
  backtrace_symbols_fd(buf, n, 2);
#endif
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}
}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGSEGV, crash_handler);
  std::signal(SIGABRT, crash_handler);
#ifdef SIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
#endif

  QApplication app(argc, argv);

  conf::ClientConfig cfg;
  cfg.server_vpn_ip = CONF_CLIENT_SERVER_IP;
  cfg.control_port = static_cast<std::uint16_t>(std::atoi(CONF_CLIENT_PORT));
  cfg.server_spki_sha256 = CONF_CLIENT_PIN;
  cfg.client_name = CONF_CLIENT_NAME;
  cfg.client_cert_path = conf::default_client_file(CONF_CLIENT_CERT, "client.crt");
  cfg.client_key_path = conf::default_client_file(CONF_CLIENT_KEY, "client.key");
  cfg.audio_source = CONF_CLIENT_AUDIO_SOURCE;
  cfg.audio_sink = CONF_CLIENT_AUDIO_SINK;

  // Config file + command line override the compiled-in defaults. QApplication
  // has already removed its own options from argv.
  {
    std::string msg;
    int rc = conf::configure_client(
        std::vector<std::string>(argv + 1, argv + argc), cfg, msg);
    if (rc == 0) {
      std::cout << msg;
      return 0;
    }
    if (rc > 0) {
      std::cerr << msg;
      QMessageBox::critical(nullptr, "Conference client",
                            QString::fromStdString(msg));
      return rc;
    }
  }

  if (cfg.server_spki_sha256.empty()) {
    std::cerr << "error: client built without a server SPKI pin "
                 "(set CONF_CLIENT_PIN at configure time)\n";
    return 2;
  }

  conf_gui::ClientController controller(cfg);
  conf_gui::MainWindow window(controller);
  window.resize(1400, 760);
  window.show();

  // Enumerate audio devices for the mic/speaker selectors (populates the UI via
  // a queued signal). Connection starts when the user clicks Connect.
  controller.enumerateDevices();

  // CONF_GUI_SCREENSHOT=FILE (testing): save the window after
  // CONF_GUI_SCREENSHOT_MS (default 10000) ms, then quit.
  if (const char* shot = std::getenv("CONF_GUI_SCREENSHOT")) {
    const char* ms = std::getenv("CONF_GUI_SCREENSHOT_MS");
    const QString path = QString::fromLocal8Bit(shot);
    QTimer::singleShot(ms ? std::atoi(ms) : 10000, &window, [&window, path] {
      window.grab().save(path);
      QApplication::quit();
    });
  }

  return app.exec();
}
