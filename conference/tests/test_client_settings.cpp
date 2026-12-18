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

// Unit tests for client_settings: config file parsing, path resolution,
// command-line overrides and precedence (compiled-in < file < command line).
#include "client_settings.hpp"
#include "test_support.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

const std::string kDir = "test_client_settings_dir";

std::string write_conf(const std::string& name, const std::string& body) {
  std::string path = kDir + "/" + name;
  std::ofstream(path) << body;
  return path;
}

conf::ClientConfig compiled_defaults() {
  conf::ClientConfig c;
  c.server_vpn_ip = "10.10.0.5";
  c.control_port = 8443;
  c.client_name = "builtin";
  c.client_cert_path = "/builtin/client.crt";
  c.client_key_path = "/builtin/client.key";
  c.server_spki_sha256 = std::string(64, 'a');
  return c;
}

}  // namespace

int main() {
  using namespace conf;
  using namespace test_support;

  std::system(("rm -rf " + kDir + " && mkdir -p " + kDir).c_str());
  char cwd[4096];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  const std::string abs_dir = std::string(cwd) + "/" + kDir;
  // Keep the default config path inside the test directory.
  setenv("XDG_CONFIG_HOME", (abs_dir + "/xdg").c_str(), 1);
  setenv("HOME", "/home/tester", 1);

  CHECK_EQ(default_client_config_path(), abs_dir + "/xdg/conference/client.conf");

  // Full file: every key, comments, blank lines, whitespace.
  {
    write_conf("full.conf",
                                  "# client settings\n"
                                  "\n"
                                  "server_ip = 192.168.0.5   # LAN address\n"
                                  "  port=9443\n"
                                  "name = alice\n"
                                  "cert = certs/alice.crt\n"
                                  "key  = ~/.config/conference/alice.key\n"
                                  "audio_source = echo-src\n"
                                  "audio_sink = echo-sink\n"
                                  "mic_volume = 70\n"
                                  "speaker_volume = 150\n");
    ClientConfig c = compiled_defaults();
    std::string err;
    CHECK(load_client_config_file(abs_dir + "/full.conf", true, c, err));
    CHECK_EQ(c.server_vpn_ip, "192.168.0.5");
    CHECK_EQ(static_cast<int>(c.control_port), 9443);
    CHECK_EQ(c.client_name, "alice");
    CHECK_EQ(c.client_cert_path, abs_dir + "/certs/alice.crt");  // relative
    CHECK_EQ(c.client_key_path, "/home/tester/.config/conference/alice.key");
    CHECK_EQ(c.audio_source, "echo-src");
    CHECK_EQ(c.audio_sink, "echo-sink");
    CHECK_EQ(c.mic_volume, 70);
    CHECK_EQ(c.speaker_volume, 150);
    CHECK_EQ(c.server_spki_sha256, std::string(64, 'a'));  // untouched
  }

  // save_client_settings: replaces existing keys in place, keeps comments and
  // other keys, appends missing ones; the result loads back.
  {
    write_conf("save.conf",
               "# my settings\n"
               "server_ip = 10.10.0.5\n"
               "mic_volume = 100   # old\n");
    std::string err;
    CHECK(save_client_settings(abs_dir + "/save.conf",
                               {{"mic_volume", "65"},
                                {"speaker_volume", "120"},
                                {"audio_sink", ""}},
                               err));
    ClientConfig c = compiled_defaults();
    CHECK(load_client_config_file(abs_dir + "/save.conf", true, c, err));
    CHECK_EQ(c.server_vpn_ip, "10.10.0.5");
    CHECK_EQ(c.mic_volume, 65);
    CHECK_EQ(c.speaker_volume, 120);
    std::ifstream in(abs_dir + "/save.conf");
    std::string first;
    std::getline(in, first);
    CHECK_EQ(first, "# my settings");
    // A new file (and directory) is created.
    CHECK(save_client_settings(abs_dir + "/sub/new.conf", {{"mic_volume", "80"}},
                               err));
    c = compiled_defaults();
    CHECK(load_client_config_file(abs_dir + "/sub/new.conf", true, c, err));
    CHECK_EQ(c.mic_volume, 80);
    // Values that would break the file are refused.
    CHECK(!save_client_settings(abs_dir + "/save.conf",
                                {{"audio_sink", "x # y"}}, err));
  }

  // camera: a valid source, or an error with file:line.
  {
    write_conf("cam.conf", "camera = rtp:5004:h264\n");
    ClientConfig c = compiled_defaults();
    std::string err;
    CHECK(load_client_config_file(abs_dir + "/cam.conf", true, c, err));
    CHECK_EQ(c.camera, "rtp:5004:h264");
    write_conf("cam2.conf", "camera = v4l2:/dev/video0\n");
    CHECK(load_client_config_file(abs_dir + "/cam2.conf", true, c, err));
    CHECK_EQ(c.camera, "v4l2:/dev/video0");
    write_conf("cam3.conf", "camera = webcam\n");
    CHECK(!load_client_config_file(abs_dir + "/cam3.conf", true, c, err));
    CHECK(err.find("cam3.conf:1") != std::string::npos);
  }

  // mic_volume out of range is an error.
  {
    write_conf("vol.conf", "mic_volume = 250\n");
    ClientConfig c = compiled_defaults();
    std::string err;
    CHECK(!load_client_config_file(abs_dir + "/vol.conf", true, c, err));
    CHECK(err.find("mic_volume") != std::string::npos);
  }

  // Partial file: only the keys present change.
  {
    write_conf("partial.conf", "server_ip = srv.example.lan\n");
    ClientConfig c = compiled_defaults();
    std::string err;
    CHECK(load_client_config_file(abs_dir + "/partial.conf", true, c, err));
    CHECK_EQ(c.server_vpn_ip, "srv.example.lan");
    CHECK_EQ(static_cast<int>(c.control_port), 8443);
    CHECK_EQ(c.client_cert_path, "/builtin/client.crt");
  }

  // Missing file: fine when implicit, an error when named explicitly.
  {
    ClientConfig c = compiled_defaults();
    std::string err;
    CHECK(load_client_config_file(abs_dir + "/nope.conf", false, c, err));
    CHECK_EQ(c.server_vpn_ip, "10.10.0.5");
    CHECK(!load_client_config_file(abs_dir + "/nope.conf", true, c, err));
  }

  // Invalid content fails closed, with file:line in the error.
  {
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"typo.conf", "server-ip = 1.2.3.4\n"},
        {"noeq.conf", "server_ip 1.2.3.4\n"},
        {"badip.conf", "server_ip = 1.2.3.4 5\n"},
        {"badport.conf", "port = 70000\n"},
        {"zeroport.conf", "port = 0\n"},
        {"pin.conf", "server_pin = " + std::string(64, 'b') + "\n"},
        {"emptyname.conf", "name =\n"},
        {"emptycert.conf", "cert =\n"},
    };
    for (const auto& [name, body] : bad) {
      write_conf(name, "# ok\n" + body);
      ClientConfig c = compiled_defaults();
      std::string err;
      CHECK(!load_client_config_file(abs_dir + "/" + name, true, c, err));
      CHECK(err.find(":2:") != std::string::npos);
    }
  }

  // configure_client: precedence compiled < default file < command line.
  {
    std::system(("mkdir -p " + abs_dir + "/xdg/conference").c_str());
    std::ofstream(abs_dir + "/xdg/conference/client.conf")
        << "server_ip = 192.168.0.5\nport = 9443\n";

    ClientConfig c = compiled_defaults();
    std::string msg;
    CHECK_EQ(configure_client({}, c, msg), -1);
    CHECK_EQ(c.server_vpn_ip, "192.168.0.5");
    CHECK_EQ(static_cast<int>(c.control_port), 9443);

    c = compiled_defaults();
    CHECK_EQ(configure_client({"--server-ip", "10.20.0.1"}, c, msg), -1);
    CHECK_EQ(c.server_vpn_ip, "10.20.0.1");               // command line wins
    CHECK_EQ(static_cast<int>(c.control_port), 9443);     // file still applies

    c = compiled_defaults();
    CHECK_EQ(configure_client({"--server-ip=10.20.0.2", "--port=7000"}, c, msg),
             -1);
    CHECK_EQ(c.server_vpn_ip, "10.20.0.2");
    CHECK_EQ(static_cast<int>(c.control_port), 7000);

    // --config replaces the default file.
    write_conf("other.conf", "server_ip = 172.16.0.9\n");
    c = compiled_defaults();
    CHECK_EQ(configure_client({"--config", abs_dir + "/other.conf"}, c, msg), -1);
    CHECK_EQ(c.server_vpn_ip, "172.16.0.9");
    CHECK_EQ(static_cast<int>(c.control_port), 8443);

    // Errors and informational exits.
    c = compiled_defaults();
    CHECK_EQ(configure_client({"--config", abs_dir + "/nope.conf"}, c, msg), 2);
    CHECK_EQ(configure_client({"--server-ip"}, c, msg), 2);
    CHECK_EQ(configure_client({"--server-ip", "bad ip"}, c, msg), 2);
    CHECK_EQ(configure_client({"--port", "0"}, c, msg), 2);
    CHECK_EQ(configure_client({"--bogus"}, c, msg), 2);
    CHECK_EQ(configure_client({"--help"}, c, msg), 0);
    CHECK(msg.find("--server-ip") != std::string::npos);

    c = compiled_defaults();
    CHECK_EQ(configure_client({"--print-config", "--server-ip", "10.0.0.7"}, c,
                              msg),
             0);
    CHECK(msg.find("server_ip    = 10.0.0.7") != std::string::npos);
    CHECK(msg.find("(compiled in)") != std::string::npos);
  }

  // apply_setup (Windows installer): UTF-16LE with BOM, installer keys only,
  // other settings kept, an empty name keeps the current one.
  {
    write_conf("setup.conf",
               "server_ip = 10.0.0.1\nname = Old\nmic_volume = 70\n");
    // "server_ip=10.10.0.5\nname=Иван\ncert=tuba.crt\nkey=tuba.key\nport=8443\n"
    const std::string utf8 =
        "server_ip=10.10.0.5\r\nname=\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD\r\n"
        "cert=tuba.crt\r\nkey=tuba.key\r\nport=8443\r\n";
    std::string utf16 = "\xFF\xFE";
    for (std::size_t i = 0; i < utf8.size();) {  // UTF-8 -> UTF-16LE (BMP)
      unsigned char c = static_cast<unsigned char>(utf8[i]);
      unsigned cp = c;
      if (c >= 0xC0) {
        cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
        i += 2;
      } else {
        ++i;
      }
      utf16 += static_cast<char>(cp & 0xFF);
      utf16 += static_cast<char>(cp >> 8);
    }
    std::string err;
    CHECK(apply_setup(abs_dir + "/setup.conf", utf16, err));
    ClientConfig c = compiled_defaults();
    CHECK(load_client_config_file(abs_dir + "/setup.conf", true, c, err));
    CHECK_EQ(c.server_vpn_ip, "10.10.0.5");
    CHECK_EQ(c.client_name, "\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD");
    CHECK_EQ(c.mic_volume, 70);
    CHECK_EQ(c.client_key_path, abs_dir + "/tuba.key");
    // Empty name: the current one stays.
    CHECK(apply_setup(abs_dir + "/setup.conf",
                      "server_ip=10.10.0.6\nname=\ncert=a.crt\nkey=a.key\n", err));
    c = compiled_defaults();
    CHECK(load_client_config_file(abs_dir + "/setup.conf", true, c, err));
    CHECK_EQ(c.server_vpn_ip, "10.10.0.6");
    CHECK_EQ(c.client_name, "\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD");
    // ...but a new file needs one.
    CHECK(!apply_setup(abs_dir + "/setup-new.conf",
                       "server_ip=10.10.0.5\ncert=a.crt\nkey=a.key\n", err));
    // Refused: other keys, paths, bad values, '#'.
    CHECK(!apply_setup(abs_dir + "/setup.conf",
                       "server_ip=10.10.0.5\ncert=a.crt\nkey=a.key\ncamera=x\n", err));
    CHECK(!apply_setup(abs_dir + "/setup.conf",
                       "server_ip=10.10.0.5\ncert=a.crt\nkey=..\\a.key\n", err));
    CHECK(!apply_setup(abs_dir + "/setup.conf",
                       "server_ip=bad address\ncert=a.crt\nkey=a.key\n", err));
    CHECK(!apply_setup(abs_dir + "/setup.conf",
                       "server_ip=10.10.0.5\nname=a#b\ncert=a.crt\nkey=a.key\n", err));
    c = compiled_defaults();
    CHECK(load_client_config_file(abs_dir + "/setup.conf", true, c, err));
    CHECK_EQ(c.server_vpn_ip, "10.10.0.6");  // unchanged by the refused ones
  }

  std::system(("rm -rf " + kDir).c_str());
  return finish();
}
