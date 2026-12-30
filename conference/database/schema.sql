-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Ivan Stoev
--
-- This file is part of VideoServer.
--
-- VideoServer is free software: you can redistribute it and/or modify it under
-- the terms of the GNU General Public License as published by the Free Software
-- Foundation, either version 3 of the License, or (at your option) any later
-- version.
--
-- VideoServer is distributed in the hope that it will be useful, but WITHOUT
-- ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
-- FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
--
-- You should have received a copy of the GNU General Public License along with
-- VideoServer. If not, see <https://www.gnu.org/licenses/>.

-- Internal Conference — current schema (version 4; see common/schema.hpp).
-- Matches the proposed tables in architecture.md "Persistent configuration".
PRAGMA foreign_keys = ON;

CREATE TABLE IF NOT EXISTS schema_version (
  version    INTEGER PRIMARY KEY,
  applied_at TEXT NOT NULL DEFAULT (datetime('now'))
);

-- Singleton typed settings (bind IP, port, cert/key paths, limits).
CREATE TABLE IF NOT EXISTS server_config (
  key   TEXT PRIMARY KEY,
  value TEXT NOT NULL
);

-- Media defaults (codec, bitrate, resolution, fps).
CREATE TABLE IF NOT EXISTS media_config (
  key   TEXT PRIMARY KEY,
  value TEXT NOT NULL
);

-- Authorized clients (schema version 3). Identity is the client
-- certificate's SPKI SHA-256 pin (mutual TLS); the connection must also come
-- from inside one of the client's networks (CIDR, e.g. 192.168.0.0/24 or a
-- single 10.10.0.10/32; several as a comma-separated list). No name is stored: each participant's display name comes
-- from its own client configuration. cert_pin may be NULL only for clients
-- migrated from version 1 that have not been issued a certificate yet (they
-- cannot connect).
CREATE TABLE IF NOT EXISTS clients (
  id       INTEGER PRIMARY KEY,
  network  TEXT NOT NULL,
  cert_pin TEXT UNIQUE CHECK (cert_pin IS NULL OR length(cert_pin) = 64),
  enabled  INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1))
);

-- Conference rooms. kind 'echo': each participant hears only their own
-- audio, played back after ~2 s (microphone / level / speaker self-test).
CREATE TABLE IF NOT EXISTS rooms (
  id       INTEGER PRIMARY KEY,
  name     TEXT NOT NULL UNIQUE,
  enabled  INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1)),
  capacity INTEGER NOT NULL DEFAULT 20 CHECK (capacity > 0),
  kind     TEXT NOT NULL DEFAULT 'conference'
           CHECK (kind IN ('conference', 'echo'))
);

-- Optional per-room ACL. Empty table means "enabled clients may join any room".
CREATE TABLE IF NOT EXISTS room_members (
  room_id   INTEGER NOT NULL REFERENCES rooms(id)   ON DELETE CASCADE,
  client_id INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
  PRIMARY KEY (room_id, client_id)
);

-- Web users: log in on the web page (name + password, scrypt hash) and get a
-- token. Each belongs to a client (networks, enabled, ACL).
CREATE TABLE IF NOT EXISTS web_users (
  id         INTEGER PRIMARY KEY,
  name       TEXT NOT NULL UNIQUE,
  client_id  INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
  password   TEXT NOT NULL,
  enabled    INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1)),
  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
);

-- Tokens for the web client (WebSocket). A token authenticates the
-- connection and maps it to an authorized client (its network/enabled/ACL all
-- follow from the client row). user_id: issued by a web login (NULL = issued
-- by the admin, web-token issue). expires_at is a unix-epoch (seconds).
CREATE TABLE IF NOT EXISTS web_tokens (
  token      TEXT PRIMARY KEY,
  client_id  INTEGER NOT NULL REFERENCES clients(id) ON DELETE CASCADE,
  expires_at INTEGER NOT NULL,
  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
  user_id    INTEGER REFERENCES web_users(id) ON DELETE CASCADE
);

-- A fresh database is created at the current version. An existing database
-- already has a schema_version row, so nothing is recorded here and
-- conference-admin's migrate step upgrades it (common/schema.cpp).
INSERT INTO schema_version (version)
  SELECT 6 WHERE NOT EXISTS (SELECT 1 FROM schema_version);
