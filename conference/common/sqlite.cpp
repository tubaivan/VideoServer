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

#include "sqlite.hpp"

#include <utility>

namespace conf {

namespace {

void check(int rc, sqlite3* db, const char* what) {
  if (rc != SQLITE_OK) {
    throw SqliteError(std::string(what) + ": " +
                      (db ? sqlite3_errmsg(db) : "sqlite error"));
  }
}

}  // namespace

SqliteDb::SqliteDb(std::string path) {
  int rc = sqlite3_open_v2(path.c_str(), &db_,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  if (rc != SQLITE_OK) {
    std::string msg = db_ ? sqlite3_errmsg(db_) : "cannot open database";
    if (db_) sqlite3_close(db_);
    db_ = nullptr;
    throw SqliteError("open '" + path + "': " + msg);
  }
  sqlite3_busy_timeout(db_, 5000);
  exec("PRAGMA foreign_keys = ON;");
}

SqliteDb::~SqliteDb() {
  if (db_) sqlite3_close(db_);
}

SqliteDb::SqliteDb(SqliteDb&& other) noexcept : db_(other.db_) {
  other.db_ = nullptr;
}

SqliteDb& SqliteDb::operator=(SqliteDb&& other) noexcept {
  if (this != &other) {
    if (db_) sqlite3_close(db_);
    db_ = other.db_;
    other.db_ = nullptr;
  }
  return *this;
}

void SqliteDb::exec(std::string_view sql) {
  std::string s(sql);
  char* err = nullptr;
  int rc = sqlite3_exec(db_, s.c_str(), nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::string msg = err ? err : sqlite3_errmsg(db_);
    sqlite3_free(err);
    throw SqliteError("exec: " + msg);
  }
}

Statement::Statement(SqliteDb& db, std::string_view sql) {
  std::string s(sql);
  int rc = sqlite3_prepare_v2(db.get(), s.c_str(), -1, &stmt_, nullptr);
  if (rc != SQLITE_OK) {
    throw SqliteError("prepare: " + std::string(sqlite3_errmsg(db.get())));
  }
}

Statement::~Statement() {
  if (stmt_) sqlite3_finalize(stmt_);
}

void Statement::bind(int idx, std::string_view text) {
  int rc = sqlite3_bind_text(stmt_, idx, text.data(),
                             static_cast<int>(text.size()), SQLITE_TRANSIENT);
  check(rc, sqlite3_db_handle(stmt_), "bind");
}

void Statement::bind(int idx, int value) {
  check(sqlite3_bind_int(stmt_, idx, value), sqlite3_db_handle(stmt_), "bind");
}

bool Statement::step() {
  int rc = sqlite3_step(stmt_);
  if (rc == SQLITE_ROW) return true;
  if (rc == SQLITE_DONE) return false;
  throw SqliteError("step: " + std::string(sqlite3_errmsg(sqlite3_db_handle(stmt_))));
}

void Statement::exec() {
  while (step()) {
  }
}

int Statement::column_int(int idx) const {
  return sqlite3_column_int(stmt_, idx);
}

std::string Statement::column_text(int idx) const {
  const unsigned char* t = sqlite3_column_text(stmt_, idx);
  return t ? reinterpret_cast<const char*>(t) : std::string{};
}

Transaction::Transaction(SqliteDb& db) : db_(db) {
  db_.exec("BEGIN IMMEDIATE;");
}

Transaction::~Transaction() {
  if (active_) db_.exec("ROLLBACK;");
}

void Transaction::commit() {
  db_.exec("COMMIT;");
  active_ = false;
}

}  // namespace conf
