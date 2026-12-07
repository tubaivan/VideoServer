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

// Minimal, dependency-free test harness (no Catch2). Each unit under test has
// its own executable that links conference-common and uses these macros.

#include <cstdio>
#include <sstream>
#include <string_view>

namespace test_support {

inline int g_failures = 0;

inline void check(bool ok, const char* file, int line, const char* expr) {
  if (!ok) {
    std::printf("FAIL %s:%d: %s\n", file, line, expr);
    ++g_failures;
  }
}

template <typename A, typename B>
inline void check_eq(const A& a, const B& b, const char* file, int line,
                     const char* ea, const char* eb) {
  if (!(a == b)) {
    std::ostringstream os;
    os << ea << " == " << eb << "  [" << a << " != " << b << "]";
    std::printf("FAIL %s:%d: %s\n", file, line, os.str().c_str());
    ++g_failures;
  }
}

template <typename Fn>
inline void check_throws(Fn fn, const char* file, int line, const char* expr) {
  bool threw = false;
  try {
    fn();
  } catch (...) {
    threw = true;
  }
  if (!threw) {
    std::printf("FAIL %s:%d: expected throw: %s\n", file, line, expr);
    ++g_failures;
  }
}

template <typename Ex, typename Fn>
inline void check_throws_as(Fn fn, const char* file, int line, const char* expr) {
  bool threw = false;
  try {
    fn();
  } catch (const Ex&) {
    threw = true;
  } catch (...) {
    std::printf("FAIL %s:%d: wrong exception type: %s\n", file, line, expr);
    ++g_failures;
    return;
  }
  if (!threw) {
    std::printf("FAIL %s:%d: expected throw: %s\n", file, line, expr);
    ++g_failures;
  }
}

template <typename Fn>
inline void check_nothrow(Fn fn, const char* file, int line, const char* expr) {
  bool threw = false;
  try {
    fn();
  } catch (...) {
    threw = true;
  }
  if (threw) {
    std::printf("FAIL %s:%d: unexpected throw: %s\n", file, line, expr);
    ++g_failures;
  }
}

inline int finish() {
  if (g_failures) {
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("all checks passed\n");
  return 0;
}

}  // namespace test_support

#define CHECK(expr) ::test_support::check(bool(expr), __FILE__, __LINE__, #expr)
#define CHECK_EQ(a, b) \
  ::test_support::check_eq((a), (b), __FILE__, __LINE__, #a, #b)
#define CHECK_THROWS(expr) \
  ::test_support::check_throws([&]() { expr; }, __FILE__, __LINE__, #expr)
#define CHECK_THROWS_AS(expr, Ex) \
  ::test_support::check_throws_as<Ex>([&]() { expr; }, __FILE__, __LINE__, #expr)
#define CHECK_NOTHROW(expr) \
  ::test_support::check_nothrow([&]() { expr; }, __FILE__, __LINE__, #expr)
