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

#include "client_settings.hpp"

#include "media/webrtc_peer.hpp"
#include "validation.hpp"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>

namespace conf {

namespace {

const char* kUsage =
    "Options:\n"
    "  --server-ip ADDR   server address (IP or host name)\n"
    "  --port N           server control port\n"
    "  --config FILE      config file (default: %CONFIG%)\n"
    "  --print-config     print the effective configuration and exit\n"
    "  --connect          (GUI) connect at start\n"
    "  --join ROOM        (GUI) connect and join ROOM\n"
    "  -h, --help         show this help\n";

std::string trim(const std::string& s) {
  std::size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  std::size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

// IP address, or a DNS host name (letters, digits, '-', '.').
bool valid_server_addr(const std::string& s) {
  if (s.empty() || s.size() > 253) return false;
  if (is_valid_ip(s)) return true;
  if (s.front() == '.' || s.front() == '-' || s.back() == '-') return false;
  for (char c : s) {
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.'))
      return false;
  }
  return true;
}

bool parse_port(const std::string& s, std::uint16_t& out) {
  std::uint64_t v = 0;
  if (!parse_u64(s, v) || !is_valid_port(v)) return false;
  out = static_cast<std::uint16_t>(v);
  return true;
}

// Path separators: '/' everywhere, also '\\' on Windows.
#ifdef _WIN32
constexpr const char* kSeparators = "/\\";
#else
constexpr const char* kSeparators = "/";
#endif

bool is_absolute(const std::string& p) {
  if (!p.empty() && p.front() == '/') return true;
#ifdef _WIN32
  if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) &&
      p[1] == ':' && (p[2] == '\\' || p[2] == '/'))
    return true;  // C:\...
  if (p.size() >= 2 && p[0] == '\\' && p[1] == '\\') return true;  // \\server
#endif
  return false;
}

std::string dir_of(const std::string& path) {
  std::size_t slash = path.find_last_of(kSeparators);
  if (slash == std::string::npos) return ".";
  return slash == 0 ? "/" : path.substr(0, slash);
}

// "~/x" -> $HOME/x; relative -> relative to `base_dir`; absolute unchanged.
std::string resolve_path(const std::string& p, const std::string& base_dir) {
  if (p.rfind("~/", 0) == 0) {
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    return std::string(home ? home : ".") + p.substr(1);
  }
  if (is_absolute(p)) return p;
  return base_dir + "/" + p;
}

}  // namespace

std::string default_client_config_path() {
  return default_client_file("", "client.conf");
}

bool load_client_config_file(const std::string& path, bool must_exist,
                             ClientConfig& cfg, std::string& error) {
  std::ifstream f(path);
  if (!f) {
    if (!must_exist) return true;
    error = "cannot open config file: " + path;
    return false;
  }
  const std::string base = dir_of(path);
  std::string line;
  int lineno = 0;
  auto fail = [&](const std::string& what) {
    error = path + ":" + std::to_string(lineno) + ": " + what;
    return false;
  };
  while (std::getline(f, line)) {
    ++lineno;
    if (std::size_t hash = line.find('#'); hash != std::string::npos)
      line.erase(hash);
    line = trim(line);
    if (line.empty()) continue;
    std::size_t eq = line.find('=');
    if (eq == std::string::npos) return fail("expected 'key = value'");
    const std::string key = trim(line.substr(0, eq));
    const std::string value = trim(line.substr(eq + 1));

    if (key == "server_ip") {
      if (!valid_server_addr(value)) return fail("invalid server_ip: " + value);
      cfg.server_vpn_ip = value;
    } else if (key == "port") {
      if (!parse_port(value, cfg.control_port))
        return fail("invalid port: " + value);
    } else if (key == "name") {
      if (value.empty()) return fail("name must not be empty");
      cfg.client_name = value;
    } else if (key == "cert") {
      if (value.empty()) return fail("cert must not be empty");
      cfg.client_cert_path = resolve_path(value, base);
    } else if (key == "key") {
      if (value.empty()) return fail("key must not be empty");
      cfg.client_key_path = resolve_path(value, base);
    } else if (key == "audio_source") {
      cfg.audio_source = value;  // empty = system default
    } else if (key == "audio_sink") {
      cfg.audio_sink = value;
    } else if (key == "mic_volume") {
      std::uint64_t v = 0;
      if (!parse_u64(value, v) || v > 200)
        return fail("invalid mic_volume (0-200 percent): " + value);
      cfg.mic_volume = static_cast<int>(v);
    } else if (key == "camera") {
      if (!media::WebRtcPeer::is_valid_video_source(value))
        return fail("invalid camera (v4l2:/dev/videoN, mf:<device path> on "
                    "Windows, rtp:PORT[:h264|vp8|jpeg], test, or empty): " +
                    value);
      cfg.camera = value;
    } else if (key == "speaker_volume") {
      std::uint64_t v = 0;
      if (!parse_u64(value, v) || v > 200)
        return fail("invalid speaker_volume (0-200 percent): " + value);
      cfg.speaker_volume = static_cast<int>(v);
    } else if (key == "server_pin") {
      return fail("server_pin cannot be set in the config file (it is "
                  "compiled in; rebuild with -DCONF_CLIENT_PIN=...)");
    } else {
      return fail("unknown key: " + key);
    }
  }
  return true;
}

bool save_client_settings(
    const std::string& path,
    const std::vector<std::pair<std::string, std::string>>& values,
    std::string& error) {
  for (const auto& [k, v] : values) {
    if (v.find_first_of("#\r\n") != std::string::npos) {
      error = "invalid value for " + k + ": " + v;
      return false;
    }
  }
  std::vector<std::string> lines;
  {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
  }
  std::vector<bool> done(values.size(), false);
  for (auto& line : lines) {
    std::string body = line;
    if (std::size_t hash = body.find('#'); hash != std::string::npos)
      body.erase(hash);
    std::size_t eq = body.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = trim(body.substr(0, eq));
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (key == values[i].first) {
        line = values[i].first + " = " + values[i].second;
        done[i] = true;
      }
    }
  }
  for (std::size_t i = 0; i < values.size(); ++i)
    if (!done[i]) lines.push_back(values[i].first + " = " + values[i].second);

  std::error_code ec;
  const std::filesystem::path p(path);
  if (p.has_parent_path())
    std::filesystem::create_directories(p.parent_path(), ec);
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) {
      error = "cannot write " + tmp;
      return false;
    }
    for (const auto& l : lines) out << l << "\n";
    if (!out) {
      error = "write failed: " + tmp;
      return false;
    }
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    error = "cannot replace " + path + ": " + ec.message();
    return false;
  }
  return true;
}

namespace {

// UTF-16LE (after the BOM) -> UTF-8; unpaired surrogates become U+FFFD.
std::string utf16le_to_utf8(const std::string& in) {
  std::string out;
  auto unit = [&](std::size_t i) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(in[i])) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(in[i + 1])) << 8;
  };
  for (std::size_t i = 0; i + 1 < in.size(); i += 2) {
    std::uint32_t c = unit(i);
    if (c >= 0xD800 && c <= 0xDBFF && i + 3 < in.size() &&
        unit(i + 2) >= 0xDC00 && unit(i + 2) <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
      i += 2;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = 0xFFFD;
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | (c >> 6));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 | (c >> 12));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (c >> 18));
      out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return out;
}

// A file name in the config directory: no directories, no "..".
bool plain_file_name(const std::string& s) {
  return !s.empty() && s.size() <= 128 && s != "." && s != ".." &&
         s.find_first_of("/\\:") == std::string::npos;
}

}  // namespace

bool apply_setup(const std::string& path, const std::string& text,
                 std::string& error) {
  std::string body;
  if (text.rfind("\xFF\xFE", 0) == 0)
    body = utf16le_to_utf8(text.substr(2));
  else if (text.rfind("\xEF\xBB\xBF", 0) == 0)
    body = text.substr(3);
  else
    body = text;

  static const char* const kKeys[] = {"server_ip", "port", "name", "cert", "key"};
  std::vector<std::pair<std::string, std::string>> values;
  std::istringstream in(body);
  std::string line;
  while (std::getline(in, line)) {
    line = trim(line);
    if (line.empty()) continue;
    const std::size_t eq = line.find('=');
    if (eq == std::string::npos) {
      error = "setup: malformed line: " + line;
      return false;
    }
    const std::string key = trim(line.substr(0, eq));
    const std::string value = trim(line.substr(eq + 1));
    bool known = false;
    for (const char* k : kKeys) known = known || key == k;
    if (!known) {
      error = "setup: unknown key: " + key;
      return false;
    }
    for (const auto& kv : values) {
      if (kv.first == key) {
        error = "setup: duplicate key: " + key;
        return false;
      }
    }
    std::uint16_t port = 0;
    if (key == "server_ip" && !valid_server_addr(value)) {
      error = "setup: invalid server address: " + value;
      return false;
    }
    if (key == "port" && !parse_port(value, port)) {
      error = "setup: invalid port: " + value;
      return false;
    }
    if ((key == "cert" || key == "key") && !plain_file_name(value)) {
      error = "setup: " + key + " must be a file name: " + value;
      return false;
    }
    if (key == "name") {
      if (value.empty()) continue;  // keep the current name
      std::size_t chars = 0;  // UTF-8: count the non-continuation bytes
      for (char ch : value) chars += (static_cast<unsigned char>(ch) & 0xC0) != 0x80;
      if (chars > 64) {
        error = "setup: the name is longer than 64 characters";
        return false;
      }
    }
    values.emplace_back(key, value);
  }
  for (const char* k : {"server_ip", "cert", "key"}) {
    bool have = false;
    for (const auto& kv : values) have = have || kv.first == k;
    if (!have) {
      error = std::string("setup: missing ") + k;
      return false;
    }
  }
  bool have_name = false;
  for (const auto& kv : values) have_name = have_name || kv.first == "name";
  if (!have_name) {
    ClientConfig old;
    std::string ignored;
    if (!load_client_config_file(path, false, old, ignored) ||
        old.client_name.empty()) {
      error = "setup: no display name given and none configured";
      return false;
    }
  }
  if (!save_client_settings(path, values, error)) return false;
  ClientConfig check;
  if (!load_client_config_file(path, true, check, error)) return false;
  return true;
}

std::string format_client_config(const ClientConfig& cfg) {
  std::ostringstream o;
  o << "server_ip    = " << cfg.server_vpn_ip << "\n"
    << "port         = " << cfg.control_port << "\n"
    << "name         = " << cfg.client_name << "\n"
    << "cert         = " << cfg.client_cert_path << "\n"
    << "key          = " << cfg.client_key_path << "\n"
    << "audio_source = " << cfg.audio_source << "\n"
    << "audio_sink   = " << cfg.audio_sink << "\n"
    << "mic_volume   = " << cfg.mic_volume << "\n"
    << "speaker_volume = " << cfg.speaker_volume << "\n"
    << "camera       = " << cfg.camera << "\n"
    << "# server_pin = " << cfg.server_spki_sha256 << "  (compiled in)\n";
  return o.str();
}

int configure_client(const std::vector<std::string>& args, ClientConfig& cfg,
                     std::string& message) {
  std::string config_path = default_client_config_path();
  bool config_explicit = false;
  std::optional<std::string> server_ip;
  std::optional<std::uint16_t> port;
  bool print_config = false;

  auto usage = [&] {
    std::string u = kUsage;
    u.replace(u.find("%CONFIG%"), 8, default_client_config_path());
    return u;
  };

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    // Accept both "--opt value" and "--opt=value".
    std::string opt = a, val;
    bool has_inline = false;
    if (a.rfind("--", 0) == 0) {
      if (std::size_t eq = a.find('='); eq != std::string::npos) {
        opt = a.substr(0, eq);
        val = a.substr(eq + 1);
        has_inline = true;
      }
    }
    auto value = [&](std::string& out) {
      if (has_inline) {
        out = val;
        return true;
      }
      if (i + 1 >= args.size()) return false;
      out = args[++i];
      return true;
    };

    if (opt == "-h" || opt == "--help") {
      message = usage();
      return 0;
    } else if (opt == "--print-config") {
      print_config = true;
    } else if (opt == "--server-ip") {
      std::string v;
      if (!value(v) || !valid_server_addr(v)) {
        message = "error: --server-ip needs an IP address or host name\n";
        return 2;
      }
      server_ip = v;
    } else if (opt == "--port") {
      std::string v;
      std::uint16_t p = 0;
      if (!value(v) || !parse_port(v, p)) {
        message = "error: --port needs a port number (1-65535)\n";
        return 2;
      }
      port = p;
    } else if (opt == "--connect") {
      cfg.auto_connect = true;
    } else if (opt == "--join") {
      std::string v;
      if (!value(v) || v.empty()) {
        message = "error: --join needs a room name\n";
        return 2;
      }
      cfg.auto_connect = true;
      cfg.auto_join = v;
    } else if (opt == "--config") {
      if (!value(config_path) || config_path.empty()) {
        message = "error: --config needs a file\n";
        return 2;
      }
      config_explicit = true;
    } else {
      message = "error: unknown option: " + a + "\n" + usage();
      return 2;
    }
  }

  std::string err;
  if (!load_client_config_file(config_path, config_explicit, cfg, err)) {
    message = "error: " + err + "\n";
    return 2;
  }
  cfg.config_file = config_path;
  if (server_ip) cfg.server_vpn_ip = *server_ip;
  if (port) cfg.control_port = *port;

  if (print_config) {
    message = "# effective configuration (config file: " + config_path + ")\n" +
              format_client_config(cfg);
    return 0;
  }
  return -1;
}

}  // namespace conf
