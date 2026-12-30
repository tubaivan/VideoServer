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

#include "password.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace conf {

namespace {

constexpr unsigned kLogN = 15;
constexpr std::uint64_t kR = 8;
constexpr std::uint64_t kP = 1;
constexpr std::size_t kSaltLen = 16;
constexpr std::size_t kHashLen = 32;
// Upper bounds accepted from a stored hash (refuse absurd costs).
constexpr unsigned kMaxLogN = 20;
constexpr std::uint64_t kMaxR = 32;
constexpr std::uint64_t kMaxP = 16;

std::string to_hex(const unsigned char* p, std::size_t n) {
  static const char* hex = "0123456789abcdef";
  std::string s;
  s.reserve(n * 2);
  for (std::size_t i = 0; i < n; ++i) {
    s += hex[p[i] >> 4];
    s += hex[p[i] & 0x0f];
  }
  return s;
}

bool from_hex(const std::string& s, std::vector<unsigned char>& out) {
  if (s.size() % 2 != 0 || s.empty()) return false;
  out.clear();
  auto val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < s.size(); i += 2) {
    const int hi = val(s[i]), lo = val(s[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out.push_back(static_cast<unsigned char>(hi * 16 + lo));
  }
  return true;
}

bool parse_u(const std::string& s, std::uint64_t& v) {
  if (s.empty() || s.size() > 3) return false;
  v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<std::uint64_t>(c - '0');
  }
  return true;
}

bool scrypt(const std::string& password, const unsigned char* salt,
            std::size_t salt_len, unsigned log_n, std::uint64_t r,
            std::uint64_t p, unsigned char* out, std::size_t out_len) {
  const std::uint64_t n = std::uint64_t{1} << log_n;
  // scrypt needs 128 * N * r * p bytes (+ a little); allow twice that.
  const std::uint64_t maxmem = 2 * 128 * n * r * p + (1u << 20);
  return EVP_PBE_scrypt(password.data(), password.size(), salt, salt_len, n,
                        r, p, maxmem, out, out_len) == 1;
}

}  // namespace

std::string hash_password(const std::string& password) {
  unsigned char salt[kSaltLen];
  if (RAND_bytes(salt, sizeof(salt)) != 1)
    throw std::runtime_error("RAND_bytes failed (password salt)");
  unsigned char hash[kHashLen];
  if (!scrypt(password, salt, sizeof(salt), kLogN, kR, kP, hash, sizeof(hash)))
    throw std::runtime_error("scrypt failed");
  std::ostringstream ss;
  ss << "scrypt$" << kLogN << "$" << kR << "$" << kP << "$"
     << to_hex(salt, sizeof(salt)) << "$" << to_hex(hash, sizeof(hash));
  return ss.str();
}

bool verify_password(const std::string& password, const std::string& stored) {
  std::vector<std::string> parts;
  {
    std::string cur;
    for (char c : stored) {
      if (c == '$') {
        parts.push_back(cur);
        cur.clear();
      } else {
        cur += c;
      }
    }
    parts.push_back(cur);
  }
  if (parts.size() != 6 || parts[0] != "scrypt") return false;
  std::uint64_t log_n = 0, r = 0, p = 0;
  if (!parse_u(parts[1], log_n) || !parse_u(parts[2], r) ||
      !parse_u(parts[3], p))
    return false;
  if (log_n < 10 || log_n > kMaxLogN || r < 1 || r > kMaxR || p < 1 ||
      p > kMaxP)
    return false;
  std::vector<unsigned char> salt, want;
  if (!from_hex(parts[4], salt) || !from_hex(parts[5], want)) return false;
  if (want.size() < 16 || want.size() > 64) return false;
  std::vector<unsigned char> got(want.size());
  if (!scrypt(password, salt.data(), salt.size(), static_cast<unsigned>(log_n),
              r, p, got.data(), got.size()))
    return false;
  return CRYPTO_memcmp(got.data(), want.data(), want.size()) == 0;
}

void burn_password_time(const std::string& password) {
  static const unsigned char salt[kSaltLen] = {0};
  unsigned char out[kHashLen];
  scrypt(password, salt, sizeof(salt), kLogN, kR, kP, out, sizeof(out));
}

bool is_valid_web_user_name(const std::string& name) {
  if (name.empty() || name.size() > 64) return false;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (i == 0 ? !alnum : !(alnum || c == '.' || c == '_' || c == '-'))
      return false;
  }
  return true;
}

}  // namespace conf
