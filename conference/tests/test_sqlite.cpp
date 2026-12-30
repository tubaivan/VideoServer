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

// M1 unit tests for the SQLite layer: migration idempotence, transaction
// rollback/commit, and uniqueness constraints. Runs against schema.sql via the
// compile-time CONF_TEST_SCHEMA_PATH definition.
#include "schema.hpp"
#include "sqlite.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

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

#define CHECK_EQ(a, b) CHECK((a) == (b))

static std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::printf("cannot open %s\n", path.c_str());
    std::exit(2);
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

int main() {
  const std::string schema = read_file(CONF_TEST_SCHEMA_PATH);
  const char* db_path = "test_m1.db";
  std::remove(db_path);

  using conf::SqliteDb;
  using conf::SqliteError;
  using conf::Statement;
  using conf::Transaction;
  using conf::kSchemaVersion;
  using conf::migrate;
  using conf::schema_version;

  // Schema idempotence: applying the schema twice is safe, and the
  // schema_version table holds exactly one row (the current version).
  {
    SqliteDb db(db_path);
    db.exec(schema);
    db.exec(schema);
    Statement st(db, "SELECT version FROM schema_version;");
    CHECK(st.step());
    CHECK(st.column_int(0) == kSchemaVersion);
    CHECK(!st.step());  // exactly one row
  }

  const std::string pin_a(64, 'a'), pin_b(64, 'b'), pin_c(64, 'c');
  auto insert_client = [](SqliteDb& db, const std::string& net,
                          const std::string& pin) {
    Statement st(db, "INSERT INTO clients (network, cert_pin) VALUES (?1, ?2);");
    st.bind(1, net);
    st.bind(2, pin);
    st.exec();
  };
  auto throws_sqlite = [](auto&& fn) {
    try {
      fn();
    } catch (const SqliteError&) {
      return true;
    }
    return false;
  };

  // Fresh database is created at the current schema version.
  {
    std::remove(db_path);
    SqliteDb db(db_path);
    db.exec(schema);
    CHECK_EQ(schema_version(db), kSchemaVersion);
    CHECK_EQ(migrate(db), 0);
    db.exec(schema);  // idempotent: no second version row
    CHECK_EQ(schema_version(db), kSchemaVersion);
  }

  // Transaction rollback: an uncommitted transaction leaves no rows.
  {
    SqliteDb db(db_path);
    db.exec(schema);
    {
      Transaction txn(db);
      insert_client(db, "10.0.0.1/32", pin_a);
      // txn destructor rolls back
    }
    Statement c(db, "SELECT COUNT(*) FROM clients;");
    CHECK(c.step());
    CHECK(c.column_int(0) == 0);
  }

  // Transaction commit: a committed transaction persists.
  {
    SqliteDb db(db_path);
    db.exec(schema);
    {
      Transaction txn(db);
      insert_client(db, "10.0.0.0/24", pin_b);
      txn.commit();
    }
    Statement c(db, "SELECT COUNT(*) FROM clients;");
    CHECK(c.step());
    CHECK(c.column_int(0) == 1);
  }

  // Several clients may share a network; pins are unique; no name column.
  {
    std::remove(db_path);
    SqliteDb db(db_path);
    db.exec(schema);
    insert_client(db, "192.168.0.0/24", pin_a);
    insert_client(db, "192.168.0.0/24", pin_c);  // same network: ok
    CHECK(throws_sqlite(
        [&] { insert_client(db, "10.0.0.9/32", pin_a); }));  // pin
    CHECK(throws_sqlite(
        [&] { insert_client(db, "10.0.0.9/32", "short"); }));  // length
    CHECK(throws_sqlite([&] {
      db.exec("INSERT INTO clients (network, name) VALUES ('10.0.0.9/32', 'x');");
    }));
  }

  // Migration 1 -> 3: ip -> network (/32 or /128), names dropped, ids kept,
  // no certificate yet, room_members preserved.
  {
    std::remove(db_path);
    SqliteDb db(db_path);
    db.exec(R"sql(
      CREATE TABLE schema_version (version INTEGER PRIMARY KEY,
                                   applied_at TEXT NOT NULL DEFAULT (datetime('now')));
      CREATE TABLE server_config (key TEXT PRIMARY KEY, value TEXT NOT NULL);
      CREATE TABLE media_config (key TEXT PRIMARY KEY, value TEXT NOT NULL);
      CREATE TABLE clients (id INTEGER PRIMARY KEY, ip TEXT NOT NULL UNIQUE,
                            name TEXT NOT NULL,
                            enabled INTEGER NOT NULL DEFAULT 1);
      CREATE TABLE rooms (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE,
                          enabled INTEGER NOT NULL DEFAULT 1,
                          capacity INTEGER NOT NULL DEFAULT 20);
      CREATE TABLE room_members (
        room_id   INTEGER NOT NULL REFERENCES rooms(id)   ON DELETE CASCADE,
        client_id INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
        PRIMARY KEY (room_id, client_id));
      INSERT INTO schema_version (version) VALUES (1);
      INSERT INTO clients (id, ip, name, enabled) VALUES
        (1, '10.10.0.10', 'alice', 1),
        (2, '10.10.0.11', 'alice', 0),
        (3, 'fd00::7', 'bob', 1);
      INSERT INTO rooms (id, name) VALUES (1, 'general');
      INSERT INTO room_members (room_id, client_id) VALUES (1, 1), (1, 3);
    )sql");
    db.exec(schema);  // what `conference-admin init` does on an old database
    CHECK_EQ(schema_version(db), 1);
    CHECK_EQ(migrate(db), 5);
    CHECK_EQ(schema_version(db), kSchemaVersion);
    CHECK_EQ(migrate(db), 0);

    Statement st(db,
                 "SELECT id, network, enabled, cert_pin IS NULL "
                 "FROM clients ORDER BY id;");
    CHECK(st.step());
    CHECK_EQ(st.column_int(0), 1);
    CHECK_EQ(st.column_text(1), "10.10.0.10/32");
    CHECK_EQ(st.column_int(2), 1);
    CHECK_EQ(st.column_int(3), 1);
    CHECK(st.step());
    CHECK_EQ(st.column_int(0), 2);
    CHECK_EQ(st.column_text(1), "10.10.0.11/32");
    CHECK_EQ(st.column_int(2), 0);
    CHECK(st.step());
    CHECK_EQ(st.column_int(0), 3);
    CHECK_EQ(st.column_text(1), "fd00::7/128");
    CHECK(!st.step());

    Statement m(db, "SELECT COUNT(*) FROM room_members;");
    CHECK(m.step());
    CHECK_EQ(m.column_int(0), 2);
    // Foreign keys still enforced after the migration.
    CHECK(throws_sqlite([&] {
      db.exec("INSERT INTO room_members (room_id, client_id) VALUES (1, 99);");
    }));
    // Migrated clients can be given a certificate.
    db.exec("UPDATE clients SET cert_pin = '" + pin_a + "' WHERE id = 1;");
  }

  // Migration 2 -> 3: name dropped; network, pin, enabled and ids kept.
  {
    std::remove(db_path);
    SqliteDb db(db_path);
    db.exec(R"sql(
      CREATE TABLE schema_version (version INTEGER PRIMARY KEY,
                                   applied_at TEXT NOT NULL DEFAULT (datetime('now')));
      CREATE TABLE clients (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE,
                            network TEXT NOT NULL,
                            cert_pin TEXT UNIQUE,
                            enabled INTEGER NOT NULL DEFAULT 1);
      CREATE TABLE rooms (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE,
                          enabled INTEGER NOT NULL DEFAULT 1,
                          capacity INTEGER NOT NULL DEFAULT 20);
      CREATE TABLE room_members (
        room_id   INTEGER NOT NULL REFERENCES rooms(id)   ON DELETE CASCADE,
        client_id INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
        PRIMARY KEY (room_id, client_id));
      INSERT INTO schema_version (version) VALUES (1), (2);
      INSERT INTO rooms (id, name) VALUES (1, 'general');
    )sql");
    db.exec("INSERT INTO clients (id, name, network, cert_pin, enabled) VALUES "
            "(4, 'alice', '192.168.88.0/24', '" + pin_a + "', 1), "
            "(7, 'local', '127.0.0.1/32', '" + pin_b + "', 0);");
    db.exec("INSERT INTO room_members (room_id, client_id) VALUES (1, 7);");
    db.exec(schema);
    CHECK_EQ(schema_version(db), 2);
    CHECK_EQ(migrate(db), 4);
    CHECK_EQ(schema_version(db), kSchemaVersion);

    Statement st(db, "SELECT id, network, cert_pin, enabled FROM clients "
                     "ORDER BY id;");
    CHECK(st.step());
    CHECK_EQ(st.column_int(0), 4);
    CHECK_EQ(st.column_text(1), "192.168.88.0/24");
    CHECK_EQ(st.column_text(2), pin_a);
    CHECK_EQ(st.column_int(3), 1);
    CHECK(st.step());
    CHECK_EQ(st.column_int(0), 7);
    CHECK_EQ(st.column_text(2), pin_b);
    CHECK_EQ(st.column_int(3), 0);
    CHECK(!st.step());
    Statement m(db, "SELECT client_id FROM room_members;");
    CHECK(m.step());
    CHECK_EQ(m.column_int(0), 7);
    CHECK(throws_sqlite([&] { db.exec("SELECT name FROM clients;"); }));
  }

  // A version-5 database (web_tokens without user_id, no web_users), as on a
  // server before web logins: migrate adds both and keeps the tokens.
  {
    SqliteDb db(":memory:");
    db.exec(schema);
    db.exec(R"sql(
      DROP TABLE web_tokens;
      DROP TABLE web_users;
      CREATE TABLE web_tokens (
        token      TEXT PRIMARY KEY,
        client_id  INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
        expires_at INTEGER NOT NULL,
        created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
      );
      DELETE FROM schema_version;
      INSERT INTO schema_version (version) VALUES (5);
      INSERT INTO clients (id, network) VALUES (1, '10.0.0.0/8');
      INSERT INTO web_tokens (token, client_id, expires_at) VALUES ('t', 1, 9);
    )sql");
    CHECK_EQ(migrate(db), 1);
    CHECK_EQ(schema_version(db), kSchemaVersion);
    Statement st(db, "SELECT token, user_id IS NULL FROM web_tokens;");
    CHECK(st.step());
    CHECK_EQ(st.column_text(0), "t");
    CHECK_EQ(st.column_int(1), 1);
    db.exec("INSERT INTO web_users (name, client_id, password) "
            "VALUES ('ivan', 1, 'x');");
  }

  std::remove(db_path);

  if (failures) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all sqlite checks passed\n");
  return 0;
}
