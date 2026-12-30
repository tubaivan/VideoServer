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

// Web user passwords: scrypt (OpenSSL EVP_PBE_scrypt), random 16-byte salt.
// Stored as "scrypt$<log2 N>$<r>$<p>$<salt hex>$<hash hex>" so the cost can
// be raised later without breaking existing hashes.

#include <string>

namespace conf {

inline constexpr std::size_t kMinPasswordLength = 8;
inline constexpr std::size_t kMaxPasswordLength = 1024;

// Hash a password with the current cost (N = 2^15, r = 8, p = 1: ~32 MiB,
// tens of milliseconds). Throws std::runtime_error if OpenSSL fails.
std::string hash_password(const std::string& password);

// True when `password` matches `stored` (constant-time comparison). False for
// a malformed `stored`.
bool verify_password(const std::string& password, const std::string& stored);

// The same work as a verification, against nothing: keeps the time of a login
// for an unknown user equal to that of a wrong password.
void burn_password_time(const std::string& password);

// Web user names: 1-64 of letters, digits, '.', '_', '-', starting with a
// letter or digit.
bool is_valid_web_user_name(const std::string& name);

}  // namespace conf
