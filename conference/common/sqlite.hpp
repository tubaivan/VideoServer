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

// RAII wrappers around the SQLite3 C API. No ORM, no blocking work on
// real-time/media threads (per architecture.md "Runtime and lifecycle").
#include <sqlite3.h>

#include <stdexcept>
#include <string>
#include <string_view>

namespace conf {

class SqliteError : public std::runtime_error {
 public:
  explicit SqliteError(std::string msg) : std::runtime_error(std::move(msg)) {}
};

// Owns one SQLite connection. Enables foreign keys and a busy timeout on open.
class SqliteDb {
 public:
  explicit SqliteDb(std::string path);
  ~SqliteDb();
  SqliteDb(const SqliteDb&) = delete;
  SqliteDb& operator=(const SqliteDb&) = delete;
  SqliteDb(SqliteDb&& other) noexcept;
  SqliteDb& operator=(SqliteDb&& other) noexcept;

  sqlite3* get() const { return db_; }

  // Execute one or more statements (no result). Used for migrations/DDL.
  void exec(std::string_view sql);

 private:
  sqlite3* db_ = nullptr;
};

// Owns one prepared statement.
class Statement {
 public:
  Statement(SqliteDb& db, std::string_view sql);
  ~Statement();
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  void bind(int idx, std::string_view text);
  void bind(int idx, int value);

  // Returns true if a row is available, false on SQLITE_DONE.
  bool step();
  // Steps to completion; for statements without result rows.
  void exec();

  int column_int(int idx) const;
  std::string column_text(int idx) const;

 private:
  sqlite3_stmt* stmt_ = nullptr;
};

// Rolls back on scope exit unless commit() was called.
class Transaction {
 public:
  explicit Transaction(SqliteDb& db);
  ~Transaction();
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  void commit();

 private:
  SqliteDb& db_;
  bool active_ = true;
};

}  // namespace conf
