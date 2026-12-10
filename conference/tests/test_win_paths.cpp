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

// Windows client paths: the default config in %APPDATA%\conference, paths in
// client.conf relative to the config file (backslash or slash), "~/" =
// %USERPROFILE%, and drive / UNC paths taken as absolute.
#include "client_settings.hpp"
#include "test_support.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
conf::ClientConfig defaults() {
  conf::ClientConfig c;
  c.server_vpn_ip = "127.0.0.1";
  c.control_port = 8443;
  return c;
}
}  // namespace

int main() {
  using namespace conf;
  using namespace test_support;
  namespace fs = std::filesystem;

  const fs::path dir = fs::temp_directory_path() / "conf-win-paths";
  fs::remove_all(dir);
  fs::create_directories(dir / "appdata");
  const std::string d = dir.string();

  _putenv_s("APPDATA", (d + "\\appdata").c_str());
  _putenv_s("USERPROFILE", "C:\\Users\\tester");
  CHECK_EQ(default_client_config_path(), d + "\\appdata\\conference\\client.conf");

  const std::string conf_path = d + "\\client.conf";
  std::ofstream(conf_path) << "server_ip = 10.10.0.5\n"
                              "name = Ivan\n"
                              "cert = tuba.crt\n"
                              "key  = ~/keys/tuba.key\n";
  ClientConfig c = defaults();
  std::string err;
  CHECK(load_client_config_file(conf_path, true, c, err));
  CHECK_EQ(c.server_vpn_ip, "10.10.0.5");
  CHECK_EQ(c.client_cert_path, d + "/tuba.crt");            // next to the file
  CHECK_EQ(c.client_key_path, "C:\\Users\\tester/keys/tuba.key");

  std::ofstream(conf_path) << "cert = D:\\certs\\a.crt\nkey = \\\\srv\\share\\a.key\n";
  c = defaults();
  CHECK(load_client_config_file(conf_path, true, c, err));
  CHECK_EQ(c.client_cert_path, "D:\\certs\\a.crt");          // drive: absolute
  CHECK_EQ(c.client_key_path, "\\\\srv\\share\\a.key");      // UNC: absolute

  fs::remove_all(dir);
  return finish();
}
