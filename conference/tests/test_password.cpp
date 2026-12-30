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

// Web user passwords (scrypt) and user names.
#include "password.hpp"
#include "test_support.hpp"

#include <string>

int main() {
  using namespace conf;
  const std::string h = hash_password("correct horse");
  CHECK_EQ(h.rfind("scrypt$15$8$1$", 0), 0u);
  CHECK(verify_password("correct horse", h));
  CHECK(!verify_password("correct horsE", h));
  CHECK(!verify_password("", h));
  // A fresh salt each time.
  const std::string h2 = hash_password("correct horse");
  CHECK(h2 != h);
  CHECK(verify_password("correct horse", h2));
  // Unicode passwords are bytes (UTF-8).
  CHECK(verify_password("парола123", hash_password("парола123")));

  // Malformed stored values never verify (and do not crash).
  CHECK(!verify_password("x", ""));
  CHECK(!verify_password("x", "scrypt"));
  CHECK(!verify_password("x", "plain$x"));
  CHECK(!verify_password("x", "scrypt$15$8$1$zz$00"));
  CHECK(!verify_password("x", "scrypt$40$8$1$00112233445566778899aabbccddeeff$" +
                                  std::string(64, '0')));  // absurd cost
  std::string tampered = h;
  tampered.back() = tampered.back() == '0' ? '1' : '0';
  CHECK(!verify_password("correct horse", tampered));
  burn_password_time("anything");

  CHECK(is_valid_web_user_name("ivan"));
  CHECK(is_valid_web_user_name("ivan.stoev_2-x"));
  CHECK(!is_valid_web_user_name(""));
  CHECK(!is_valid_web_user_name(".ivan"));
  CHECK(!is_valid_web_user_name("ivan stoev"));
  CHECK(!is_valid_web_user_name("иван"));
  CHECK(!is_valid_web_user_name(std::string(65, 'a')));
  return test_support::finish();
}
