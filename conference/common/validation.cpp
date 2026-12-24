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

#include "validation.hpp"

#include "socket_compat.hpp"  // inet_pton / inet_ntop

#include <cstring>

#include <limits>

namespace conf {

bool is_valid_ipv4(std::string_view s) {
  if (s.empty() || s.size() > 15 || s.back() == '.') return false;
  int octets = 0;
  std::size_t i = 0;
  while (i < s.size()) {
    std::size_t j = s.find('.', i);
    if (j == std::string_view::npos) j = s.size();
    std::string_view part = s.substr(i, j - i);
    if (part.empty() || part.size() > 3) return false;
    if (part.size() > 1 && part[0] == '0') return false;  // no leading zeros
    int v = 0;
    for (char c : part) {
      if (c < '0' || c > '9') return false;
      v = v * 10 + (c - '0');
    }
    if (v > 255) return false;
    ++octets;
    if (j == s.size()) break;
    i = j + 1;
  }
  return octets == 4;
}

namespace {
bool is_hex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}
}  // namespace

bool is_valid_ipv6(std::string_view s) {
  if (s.empty()) return false;

  // Reject more than one "::".
  std::size_t first = s.find("::");
  if (first != std::string_view::npos &&
      s.find("::", first + 1) != std::string_view::npos) {
    return false;
  }
  bool compressed = first != std::string_view::npos;

  std::size_t groups = 0;
  std::size_t i = 0;
  while (i < s.size()) {
    std::size_t j = s.find(':', i);
    if (j == std::string_view::npos) j = s.size();
    std::string_view part = s.substr(i, j - i);
    if (!part.empty()) {
      if (part.size() > 4) return false;
      for (char c : part) {
        if (!is_hex(c)) return false;
      }
      ++groups;
    }
    if (j == s.size()) break;
    i = j + 1;
  }

  if (compressed) return groups >= 1 && groups <= 7;
  return groups == 8;
}

bool is_valid_ip(std::string_view s) {
  return is_valid_ipv4(s) || is_valid_ipv6(s);
}

namespace {

// Parse an address into 4 (IPv4) or 16 (IPv6) bytes.
bool parse_addr(std::string_view ip, bool& v6, unsigned char* out) {
  const std::string str(ip);
  if (inet_pton(AF_INET, str.c_str(), out) == 1) {
    v6 = false;
    return true;
  }
  if (inet_pton(AF_INET6, str.c_str(), out) == 1) {
    v6 = true;
    return true;
  }
  return false;
}

// True if `a` and `b` agree on their first `prefix` bits.
bool same_prefix(const unsigned char* a, const unsigned char* b, int prefix) {
  int full = prefix / 8;
  for (int i = 0; i < full; ++i)
    if (a[i] != b[i]) return false;
  int rem = prefix % 8;
  if (rem == 0) return true;
  unsigned char mask = static_cast<unsigned char>(0xff << (8 - rem));
  return (a[full] & mask) == (b[full] & mask);
}

}  // namespace

bool parse_network(std::string_view s, IpNetwork& out, std::string& error) {
  std::string_view addr = s;
  std::string_view len;
  bool has_len = false;
  if (auto slash = s.find('/'); slash != std::string_view::npos) {
    addr = s.substr(0, slash);
    len = s.substr(slash + 1);
    has_len = true;
  }
  if (!is_valid_ip(addr)) {
    error = "invalid network address: " + std::string(addr);
    return false;
  }
  IpNetwork n;
  if (!parse_addr(addr, n.v6, n.addr)) {
    error = "invalid network address: " + std::string(addr);
    return false;
  }
  const int max = n.v6 ? 128 : 32;
  std::uint64_t p = static_cast<std::uint64_t>(max);
  if (has_len && (!parse_u64(len, p) || p > static_cast<std::uint64_t>(max))) {
    error = "invalid prefix length /" + std::string(len) + " (0-" +
            std::to_string(max) + ")";
    return false;
  }
  n.prefix = static_cast<int>(p);

  // Host bits must be zero.
  IpNetwork masked = n;
  const int bytes = n.v6 ? 16 : 4;
  for (int bit = n.prefix; bit < bytes * 8; ++bit)
    masked.addr[bit / 8] &= static_cast<unsigned char>(~(0x80 >> (bit % 8)));
  for (int i = 0; i < bytes; ++i) {
    if (masked.addr[i] != n.addr[i]) {
      error = std::string(s) + " has host bits set; did you mean " +
              format_network(masked) + "?";
      return false;
    }
  }
  out = n;
  return true;
}

bool parse_ip_list(std::string_view s, std::vector<std::string>& out,
                   std::string& error) {
  out.clear();
  std::size_t start = 0;
  for (;;) {
    std::size_t comma = s.find(',', start);
    std::string_view item = s.substr(
        start, comma == std::string_view::npos ? std::string_view::npos
                                               : comma - start);
    while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
      item.remove_prefix(1);
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
      item.remove_suffix(1);
    if (item.empty()) {
      error = "empty address in list: '" + std::string(s) + "'";
      return false;
    }
    if (!is_valid_ip(item)) {
      error = "not a valid IP address: '" + std::string(item) + "'";
      return false;
    }
    for (const auto& seen : out) {
      if (seen == item) {
        error = "duplicate address: '" + std::string(item) + "'";
        return false;
      }
    }
    out.emplace_back(item);
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return true;
}

bool parse_network_list(std::string_view s, std::vector<IpNetwork>& out,
                        std::string& error) {
  out.clear();
  std::size_t start = 0;
  for (;;) {
    std::size_t comma = s.find(',', start);
    std::string_view item = s.substr(
        start, comma == std::string_view::npos ? std::string_view::npos
                                               : comma - start);
    while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
      item.remove_prefix(1);
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
      item.remove_suffix(1);
    if (item.empty()) {
      error = "empty network in list: '" + std::string(s) + "'";
      return false;
    }
    IpNetwork net;
    if (!parse_network(item, net, error)) return false;
    out.push_back(net);
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return true;
}

std::string format_network_list(const std::vector<IpNetwork>& nets) {
  std::string out;
  for (const auto& n : nets) {
    if (!out.empty()) out += ",";
    out += format_network(n);
  }
  return out;
}

std::string format_network(const IpNetwork& net) {
  char buf[INET6_ADDRSTRLEN] = {};
  inet_ntop(net.v6 ? AF_INET6 : AF_INET, net.addr, buf, sizeof(buf));
  return std::string(buf) + "/" + std::to_string(net.prefix);
}

bool ip_in_network(std::string_view ip, const IpNetwork& net) {
  bool v6 = false;
  unsigned char a[16] = {};
  if (!parse_addr(ip, v6, a)) return false;
  // IPv4-mapped IPv6 (::ffff:a.b.c.d) from a dual-stack socket.
  static const unsigned char kMapped[12] = {0, 0, 0, 0, 0, 0,
                                            0, 0, 0, 0, 0xff, 0xff};
  if (v6 && !net.v6 && std::memcmp(a, kMapped, 12) == 0) {
    std::memmove(a, a + 12, 4);
    v6 = false;
  }
  if (v6 != net.v6) return false;
  return same_prefix(a, net.addr, net.prefix);
}

bool is_valid_port(std::uint64_t port) {
  return port >= 1 && port <= 65535;
}

bool parse_u64(std::string_view s, std::uint64_t& out) {
  if (s.empty()) return false;
  std::uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    std::uint64_t d = static_cast<std::uint64_t>(c - '0');
    if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10) return false;
    v = v * 10 + d;
  }
  out = v;
  return true;
}

bool is_valid_hostname(std::string_view s) {
  if (s.empty() || s.size() > 253) return false;
  std::size_t label = 0;
  char prev = '.';
  for (char c : s) {
    if (c == '.') {
      if (label == 0 || prev == '-') return false;
      label = 0;
    } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-') {
      if (label == 0 && c == '-') return false;
      if (++label > 63) return false;
    } else {
      return false;
    }
    prev = c;
  }
  return label > 0 && prev != '-';
}

bool validate_server_config(std::string_view key, std::string_view value,
                            std::string& error) {
  auto reject = [&](std::string_view msg) {
    error.assign(msg);
    return false;
  };

  if (key == "control_port") {
    std::uint64_t port = 0;
    if (!parse_u64(value, port) || !is_valid_port(port))
      return reject("control_port must be an integer in 1-65535");
  } else if (key == "web_port") {
    std::uint64_t port = 0;
    if (!parse_u64(value, port) || (port != 0 && !is_valid_port(port)))
      return reject("web_port must be 0 (disabled) or an integer in 1-65535");
  } else if (key == "bind_ip") {
    std::vector<std::string> ips;
    std::string why;
    if (!parse_ip_list(value, ips, why))
      return reject("bind_ip must be an IP address or a comma-separated list "
                    "of them (" + why + ")");
  } else if (key == "max_clients") {
    std::uint64_t n = 0;
    if (!parse_u64(value, n) || n < 1 || n > 100000)
      return reject("max_clients must be an integer in 1-100000");
  } else if (key == "client_timeout") {
    std::uint64_t n = 0;
    if (!parse_u64(value, n) || (n != 0 && (n < 5 || n > 3600)))
      return reject("client_timeout must be 0 (never) or 5-3600 seconds");
  } else if (key == "io_threads") {
    std::uint64_t n = 0;
    if (!parse_u64(value, n) || n > 4096)
      return reject("io_threads must be an integer in 0-4096 (0 = auto)");
  } else if (key == "xmpp_domain" || key == "xmpp_muc_domain") {
    // Empty xmpp_domain disables chat; empty xmpp_muc_domain = rooms.<domain>.
    if (!value.empty() && !is_valid_hostname(value))
      return reject(std::string(key) + " must be a domain name (e.g. "
                    "conference.lan), or empty");
  } else if (key == "xmpp_port") {
    std::uint64_t port = 0;
    if (!parse_u64(value, port) || !is_valid_port(port))
      return reject("xmpp_port must be an integer in 1-65535");
  } else if (key == "xmpp_ws_port") {
    // Prosody's WebSocket port on 127.0.0.1, for the web client's chat.
    std::uint64_t port = 0;
    if (!parse_u64(value, port) || (port != 0 && !is_valid_port(port)))
      return reject("xmpp_ws_port must be 0 (no web chat) or an integer in 1-65535");
  } else if (key == "xmpp_host") {
    // Empty = clients use the address they reached conference-server on.
    if (!value.empty() && !is_valid_ip(value) && !is_valid_hostname(value))
      return reject("xmpp_host must be an IP address or host name, or empty");
  } else if (key == "cert_path" || key == "key_path") {
    if (value.empty()) {
      error = std::string(key) + " must not be empty";
      return false;
    }
  } else {
    return reject("unknown server_config key: " + std::string(key));
  }
  return true;
}

}  // namespace conf
