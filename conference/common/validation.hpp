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

// Address and configuration validation helpers shared by the admin CLI, the
// server startup/reload path, and tests. Validation lives in common so it is
// enforced identically everywhere.
//
// Policy (see architecture.md "Persistent configuration"): fail closed on
// invalid input; unknown configuration keys are rejected rather than stored.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace conf {

// Strict IPv4 dotted-quad. No leading zeros, no empty octets, each 0-255.
bool is_valid_ipv4(std::string_view s);

// IPv6 in canonical (non-mapped) form: 1-8 groups of 1-4 hex digits with at
// most one "::" abbreviation. "::" (unspecified) is rejected.
bool is_valid_ipv6(std::string_view s);

// True if s is a valid IPv4 or IPv6 address.
bool is_valid_ip(std::string_view s);

// A comma-separated list of addresses, e.g. "10.10.0.5,192.168.88.10"
// (spaces around entries allowed). Each must be is_valid_ip; duplicates,
// empty entries and an empty list are errors. `out` gets the trimmed entries.
bool parse_ip_list(std::string_view s, std::vector<std::string>& out,
                   std::string& error);

// An IPv4 or IPv6 network in CIDR form (e.g. 192.168.0.0/24, fd00::/64).
struct IpNetwork {
  bool v6 = false;
  unsigned char addr[16] = {};  // network address (first 4 bytes for IPv4)
  int prefix = 0;               // 0-32 (IPv4) or 0-128 (IPv6)
};

// Parse "addr/prefix" or a bare address (= /32 or /128). Fails closed: the
// address must be valid (is_valid_ip) and host bits must be zero, so a typo
// such as 192.168.0.5/24 is rejected (with the intended network in `error`)
// instead of silently widened.
bool parse_network(std::string_view s, IpNetwork& out, std::string& error);

// Canonical text form, e.g. "192.168.0.0/24".
std::string format_network(const IpNetwork& net);

// A comma-separated list of networks, e.g.
// "192.168.88.0/24, 10.10.0.0/24, 127.0.0.1". Each entry as parse_network;
// empty entries and an empty list are errors (fail closed).
bool parse_network_list(std::string_view s, std::vector<IpNetwork>& out,
                        std::string& error);

// Canonical text form of a list: "192.168.88.0/24,10.10.0.0/24,127.0.0.1/32".
std::string format_network_list(const std::vector<IpNetwork>& nets);

// True if `ip` (IPv4, IPv6, or IPv4-mapped IPv6 such as ::ffff:192.168.0.7)
// lies inside `net`. Invalid addresses are never inside.
bool ip_in_network(std::string_view ip, const IpNetwork& net);

// DNS host name: labels of letters, digits and '-', separated by '.', no
// leading/trailing '-' or '.', at most 253 characters. (Not an IP check.)
bool is_valid_hostname(std::string_view s);

// Valid TCP/UDP port number (1-65535). 0 ("unspecified") is rejected.
bool is_valid_port(std::uint64_t port);

// Strict decimal unsigned integer parse (no sign, no whitespace, no overflow).
bool parse_u64(std::string_view s, std::uint64_t& out);

// Validates a (key, value) pair destined for server_config. On success returns
// true; on failure returns false and writes a reason to `error`. Unknown keys
// are rejected so the configuration surface stays typed and documented.
bool validate_server_config(std::string_view key, std::string_view value,
                            std::string& error);

}  // namespace conf
