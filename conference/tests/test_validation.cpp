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

// M1 unit tests for address/port parsing and typed server_config validation.
#include "validation.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {
int failures = 0;
}

#define CHECK(cond)                                                \
  do {                                                             \
    if (!(cond)) {                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      ++failures;                                                  \
    }                                                              \
  } while (0)

int main() {
  using namespace conf;

  // IPv4
  CHECK(is_valid_ipv4("192.0.2.10"));
  CHECK(is_valid_ipv4("0.0.0.0"));
  CHECK(is_valid_ipv4("255.255.255.255"));
  CHECK(!is_valid_ipv4(""));
  CHECK(!is_valid_ipv4("256.0.0.1"));
  CHECK(!is_valid_ipv4("1.2.3"));
  CHECK(!is_valid_ipv4("1.2.3.4.5"));
  CHECK(!is_valid_ipv4("01.2.3.4"));
  CHECK(!is_valid_ipv4("1.2.3.4 "));
  CHECK(!is_valid_ipv4("1.2.3.4."));
  CHECK(!is_valid_ipv4("1.2..4"));
  CHECK(!is_valid_ipv4("1.2.3.4x"));

  // IPv6
  CHECK(is_valid_ipv6("fe80::1"));
  CHECK(is_valid_ipv6("2001:db8::1"));
  CHECK(is_valid_ipv6("::1"));
  CHECK(is_valid_ipv6("1:2:3:4:5:6:7:8"));
  CHECK(is_valid_ipv6("1::2"));
  CHECK(is_valid_ipv6("2001:db8:0:0:0:0:0:1"));
  CHECK(!is_valid_ipv6("::"));
  CHECK(!is_valid_ipv6("1:2:3:4:5:6:7:8:9"));
  CHECK(!is_valid_ipv6("1:2:3"));
  CHECK(!is_valid_ipv6("gggg::1"));
  CHECK(!is_valid_ipv6("1::2::3"));
  CHECK(!is_valid_ipv6(":1"));
  CHECK(!is_valid_ipv6("1:"));

  // Combined
  CHECK(is_valid_ip("192.0.2.10"));
  CHECK(is_valid_ip("fe80::1"));
  CHECK(!is_valid_ip("not-an-ip"));
  CHECK(!is_valid_ip(""));

  // Ports
  CHECK(is_valid_port(1));
  CHECK(is_valid_port(65535));
  CHECK(!is_valid_port(0));
  CHECK(!is_valid_port(65536));

  // parse_u64
  std::uint64_t v = 0;
  CHECK(parse_u64("0", v) && v == 0);
  CHECK(parse_u64("8443", v) && v == 8443);
  CHECK(!parse_u64("", v));
  CHECK(!parse_u64("12x", v));
  CHECK(!parse_u64("-1", v));
  CHECK(!parse_u64("18446744073709551616", v));  // overflow

  // Typed server_config validation
  std::string err;
  CHECK(validate_server_config("control_port", "8443", err));
  CHECK(!validate_server_config("control_port", "0", err));
  CHECK(!validate_server_config("control_port", "65536", err));
  CHECK(!validate_server_config("control_port", "abc", err));
  CHECK(validate_server_config("bind_ip", "192.0.2.10", err));
  CHECK(validate_server_config("bind_ip", "fe80::1", err));
  CHECK(!validate_server_config("bind_ip", "999.1.1.1", err));
  CHECK(validate_server_config("bind_ip", "10.10.0.5,192.168.88.10", err));
  CHECK(validate_server_config("bind_ip", "10.10.0.5, 127.0.0.1", err));
  CHECK(!validate_server_config("bind_ip", "10.10.0.5,", err));
  CHECK(!validate_server_config("bind_ip", "10.10.0.5,10.10.0.5", err));
  CHECK(!validate_server_config("bind_ip", "10.10.0.5,10.10.0.0/24", err));
  {
    std::vector<std::string> ips;
    CHECK(parse_ip_list(" 10.10.0.5 ,127.0.0.1", ips, err));
    CHECK(ips.size() == 2 && ips[0] == "10.10.0.5" && ips[1] == "127.0.0.1");
    CHECK(!parse_ip_list("", ips, err));
  }
  CHECK(validate_server_config("max_clients", "100", err));
  CHECK(!validate_server_config("max_clients", "0", err));
  CHECK(!validate_server_config("max_clients", "100001", err));
  CHECK(validate_server_config("client_timeout", "13", err));
  CHECK(validate_server_config("client_timeout", "0", err));  // never
  CHECK(!validate_server_config("client_timeout", "4", err));
  CHECK(!validate_server_config("client_timeout", "3601", err));
  CHECK(!validate_server_config("client_timeout", "x", err));
  CHECK(validate_server_config("io_threads", "0", err));  // 0 = auto
  CHECK(validate_server_config("io_threads", "8", err));
  CHECK(validate_server_config("io_threads", "4096", err));
  CHECK(!validate_server_config("io_threads", "4097", err));
  // chat (XMPP)
  CHECK(validate_server_config("xmpp_domain", "conference.lan", err));
  CHECK(validate_server_config("xmpp_domain", "", err));  // = chat disabled
  CHECK(!validate_server_config("xmpp_domain", "bad domain", err));
  CHECK(!validate_server_config("xmpp_domain", "-x.lan", err));
  CHECK(!validate_server_config("xmpp_domain", "x..lan", err));
  CHECK(validate_server_config("xmpp_muc_domain", "rooms.conference.lan", err));
  CHECK(validate_server_config("xmpp_port", "5222", err));
  CHECK(!validate_server_config("xmpp_port", "0", err));
  CHECK(validate_server_config("xmpp_ws_port", "5280", err));
  CHECK(validate_server_config("xmpp_ws_port", "0", err));  // = no web chat
  CHECK(!validate_server_config("xmpp_ws_port", "65536", err));
  CHECK(!validate_server_config("xmpp_ws_port", "x", err));
  CHECK(validate_server_config("xmpp_host", "10.10.0.5", err));
  CHECK(validate_server_config("xmpp_host", "chat.lan", err));
  CHECK(validate_server_config("xmpp_host", "", err));
  CHECK(!validate_server_config("xmpp_host", "a b", err));
  CHECK(conf::is_valid_hostname("conference.lan"));
  CHECK(conf::is_valid_hostname("a-b.c1"));
  CHECK(!conf::is_valid_hostname("a-.b"));
  CHECK(!conf::is_valid_hostname("a.b."));
  CHECK(!conf::is_valid_hostname(""));
  CHECK(!validate_server_config("io_threads", "abc", err));
  CHECK(!validate_server_config("io_threads", "", err));
  CHECK(validate_server_config("cert_path", "/etc/conf/server.crt", err));
  CHECK(validate_server_config("key_path", "/etc/conf/server.key", err));
  CHECK(!validate_server_config("cert_path", "", err));
  CHECK(!validate_server_config("bogus_key", "x", err));

  // parse_network / format_network / ip_in_network
  {
    using conf::IpNetwork;
    using conf::format_network;
    using conf::ip_in_network;
    using conf::parse_network;
    IpNetwork n;
    std::string e;
    CHECK(parse_network("192.168.0.0/24", n, e));
    CHECK(format_network(n) == "192.168.0.0/24");
    CHECK(ip_in_network("192.168.0.1", n));
    CHECK(ip_in_network("192.168.0.255", n));
    CHECK(!ip_in_network("192.168.1.1", n));
    CHECK(!ip_in_network("10.0.0.1", n));
    CHECK(ip_in_network("::ffff:192.168.0.7", n));  // v4-mapped peer
    CHECK(!ip_in_network("fd00::1", n));
    CHECK(!ip_in_network("garbage", n));

    CHECK(parse_network("10.10.0.10", n, e));  // bare address = /32
    CHECK(format_network(n) == "10.10.0.10/32");
    CHECK(ip_in_network("10.10.0.10", n));
    CHECK(!ip_in_network("10.10.0.11", n));

    CHECK(parse_network("10.0.0.0/8", n, e));
    CHECK(ip_in_network("10.255.1.2", n));
    CHECK(parse_network("172.16.0.0/12", n, e));  // non-octet boundary
    CHECK(ip_in_network("172.31.255.255", n));
    CHECK(!ip_in_network("172.32.0.0", n));
    CHECK(parse_network("0.0.0.0/0", n, e));
    CHECK(ip_in_network("8.8.8.8", n));

    CHECK(parse_network("fd00::/64", n, e));
    CHECK(format_network(n) == "fd00::/64");
    CHECK(ip_in_network("fd00::1234", n));
    CHECK(!ip_in_network("fd00:0:0:1::1", n));
    CHECK(!ip_in_network("192.168.0.1", n));
    CHECK(parse_network("fd00::7", n, e));
    CHECK(format_network(n) == "fd00::7/128");

    // Host bits set: rejected with the intended network suggested.
    CHECK(!parse_network("192.168.0.5/24", n, e));
    CHECK(e.find("192.168.0.0/24") != std::string::npos);
    CHECK(!parse_network("192.168.0.0/33", n, e));
    CHECK(!parse_network("192.168.0.0/", n, e));
    CHECK(!parse_network("192.168.0.0/-1", n, e));
    CHECK(!parse_network("192.168.0/24", n, e));
    CHECK(!parse_network("", n, e));
    CHECK(!parse_network("fd00::/129", n, e));
  }

  // parse_network_list / format_network_list
  {
    std::vector<conf::IpNetwork> nets;
    std::string e;
    CHECK(conf::parse_network_list("192.168.88.0/24, 10.10.0.0/24,127.0.0.1",
                                   nets, e));
    CHECK(nets.size() == 3);
    CHECK(conf::format_network_list(nets) ==
          "192.168.88.0/24,10.10.0.0/24,127.0.0.1/32");
    CHECK(conf::ip_in_network("10.10.0.10", nets[1]));
    CHECK(conf::parse_network_list("10.0.0.0/8", nets, e) && nets.size() == 1);
    CHECK(!conf::parse_network_list("", nets, e));
    CHECK(!conf::parse_network_list("10.0.0.0/8,", nets, e));
    CHECK(!conf::parse_network_list("10.0.0.0/8,,127.0.0.1", nets, e));
    CHECK(!conf::parse_network_list("10.0.0.0/8,192.168.0.5/24", nets, e));
  }

  if (failures) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all validation checks passed\n");
  return 0;
}
