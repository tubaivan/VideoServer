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

#include "schema.hpp"

#include <stdexcept>
#include <string>

namespace conf {

namespace {

// 1 -> 2: clients.ip becomes clients.network (exact IP -> /32 or /128), a
// nullable unique cert_pin is added, and names become unique (duplicates get a
// "-<id>" suffix). Migrated clients have no certificate yet and cannot connect
// until `conference-admin <db> client set-cert <name> <crt>` is run.
//
// SQLite cannot alter a column in place; this is the documented
// create-copy-drop-rename procedure (foreign keys are disabled by the caller so
// that dropping the old table does not cascade into room_members, whose
// client_id values are preserved).
constexpr const char* kMigration2 = R"sql(
CREATE TABLE clients_v2 (
  id       INTEGER PRIMARY KEY,
  name     TEXT NOT NULL UNIQUE,
  network  TEXT NOT NULL,
  cert_pin TEXT UNIQUE CHECK (cert_pin IS NULL OR length(cert_pin) = 64),
  enabled  INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1))
);
INSERT INTO clients_v2 (id, name, network, cert_pin, enabled)
  SELECT c.id,
         CASE WHEN EXISTS (SELECT 1 FROM clients d
                           WHERE d.name = c.name AND d.id < c.id)
              THEN c.name || '-' || c.id ELSE c.name END,
         c.ip || CASE WHEN instr(c.ip, ':') > 0 THEN '/128' ELSE '/32' END,
         NULL,
         c.enabled
  FROM clients c;
DROP TABLE clients;
ALTER TABLE clients_v2 RENAME TO clients;
INSERT INTO schema_version (version) VALUES (2);
)sql";

// 2 -> 3: the name column is dropped. A participant's display name comes from
// its own client.conf (sent in hello); the server identifies a client only by
// its certificate pin, and the admin CLI by id / certificate / pin. Ids (and
// therefore room_members) are preserved; conference-admin prints the old
// names with their ids before migrating.
constexpr const char* kMigration3 = R"sql(
CREATE TABLE clients_v3 (
  id       INTEGER PRIMARY KEY,
  network  TEXT NOT NULL,
  cert_pin TEXT UNIQUE CHECK (cert_pin IS NULL OR length(cert_pin) = 64),
  enabled  INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1))
);
INSERT INTO clients_v3 (id, network, cert_pin, enabled)
  SELECT id, network, cert_pin, enabled FROM clients;
DROP TABLE clients;
ALTER TABLE clients_v3 RENAME TO clients;
INSERT INTO schema_version (version) VALUES (3);
)sql";

// 3 -> 4: room kind. 'echo' rooms play each participant's own audio back to
// them after a short delay (a self-test of microphone, levels and speakers
// through the real server path).
constexpr const char* kMigration4 = R"sql(
ALTER TABLE rooms ADD COLUMN kind TEXT NOT NULL DEFAULT 'conference'
  CHECK (kind IN ('conference', 'echo'));
INSERT INTO schema_version (version) VALUES (4);
)sql";

// 4 -> 5: web tokens. A short-lived token authenticates a WebSocket (web
// client) connection and maps it to an authorized client (network + enabled +
// ACL all follow from the client row). Tokens expire: the server refuses an
// expired one, and `web-token issue`/`revoke` manage them. IF NOT EXISTS keeps
// it idempotent with schema.sql (which also creates the table on a fresh DB).
constexpr const char* kMigration5 = R"sql(
CREATE TABLE IF NOT EXISTS web_tokens (
  token      TEXT PRIMARY KEY,
  client_id  INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
  expires_at INTEGER NOT NULL,
  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
);
INSERT INTO schema_version (version) VALUES (5);
)sql";

// 5 -> 6: web users. A person logs in on the web page with a name and a
// password (scrypt hash, see password.hpp) and gets a token; the user belongs
// to a client (networks, enabled, ACL). Tokens of a user go with it.
constexpr const char* kMigration6 = R"sql(
CREATE TABLE IF NOT EXISTS web_users (
  id         INTEGER PRIMARY KEY,
  name       TEXT NOT NULL UNIQUE,
  client_id  INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
  password   TEXT NOT NULL,
  enabled    INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1)),
  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
);
INSERT INTO schema_version (version) VALUES (6);
)sql";
// Separate: `init` on an old database runs the current schema.sql first, which
// may already have created web_tokens with user_id.
constexpr const char* kMigration6Column = R"sql(
ALTER TABLE web_tokens ADD COLUMN user_id INTEGER
  REFERENCES web_users(id) ON DELETE CASCADE;
)sql";

bool has_column(SqliteDb& db, const char* table, const char* column) {
  Statement st(db, std::string("PRAGMA table_info(") + table + ");");
  while (st.step())
    if (st.column_text(1) == column) return true;
  return false;
}

void apply(SqliteDb& db, int to, const char* sql) {
  db.exec("PRAGMA foreign_keys = OFF;");
  try {
    Transaction txn(db);
    db.exec(sql);
    Statement fk(db, "PRAGMA foreign_key_check;");
    if (fk.step())
      throw std::runtime_error("migration " + std::to_string(to) +
                               ": foreign key check failed");
    txn.commit();
  } catch (...) {
    db.exec("PRAGMA foreign_keys = ON;");
    throw;
  }
  db.exec("PRAGMA foreign_keys = ON;");
}

}  // namespace

int schema_version(SqliteDb& db) {
  try {
    Statement st(db, "SELECT COALESCE(MAX(version), 0) FROM schema_version;");
    return st.step() ? st.column_int(0) : 0;
  } catch (const SqliteError&) {
    return 0;  // no schema_version table
  }
}

int migrate(SqliteDb& db) {
  int v = schema_version(db);
  if (v == 0)
    throw std::runtime_error("database not initialized (no schema_version)");
  if (v > kSchemaVersion)
    throw std::runtime_error("database schema version " + std::to_string(v) +
                             " is newer than this build supports (" +
                             std::to_string(kSchemaVersion) + ")");
  int applied = 0;
  if (v < 2) {
    apply(db, 2, kMigration2);
    ++applied;
  }
  if (v < 3) {
    apply(db, 3, kMigration3);
    ++applied;
  }
  if (v < 4) {
    apply(db, 4, kMigration4);
    ++applied;
  }
  if (v < 5) {
    apply(db, 5, kMigration5);
    ++applied;
  }
  if (v < 6) {
    const std::string sql =
        std::string(has_column(db, "web_tokens", "user_id") ? "" : kMigration6Column) +
        kMigration6;
    apply(db, 6, sql.c_str());
    ++applied;
  }
  return applied;
}

}  // namespace conf
