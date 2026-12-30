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

// Database schema versioning and in-place migrations.
//
// database/schema.sql always creates the *current* schema on a fresh database
// (and records kSchemaVersion). Existing databases are upgraded by migrate(),
// which conference-admin runs on `init` and `migrate`. The server refuses to
// start on an out-of-date schema instead of migrating implicitly.

#include "sqlite.hpp"

namespace conf {

// Version 1: clients(ip UNIQUE, name, enabled) — allowlist by exact VPN IP.
// Version 2: clients(name UNIQUE, network CIDR, cert_pin UNIQUE, enabled) —
//            identity by client-certificate SPKI pin, allowed source network.
// Version 3: clients(network, cert_pin UNIQUE, enabled) — no name; display
//            names come from each client's own configuration (hello).
// Version 4: rooms.kind ('conference' | 'echo'): an echo room plays each
//            participant's own audio back after a delay (level/device test).
// Version 5: web_tokens: short-lived tokens that authenticate the web client
//            (WebSocket), mapped to an authorized client for access control.
// Version 6: web_users (name, scrypt password, client) log in from the web
//            page and get a token (web_tokens.user_id; revoked with the user).
inline constexpr int kSchemaVersion = 6;

// Highest applied version, or 0 if schema_version is missing or empty.
int schema_version(SqliteDb& db);

// Apply pending migrations up to kSchemaVersion, each atomically. Returns the
// number of migrations applied. Throws SqliteError / std::runtime_error on
// failure (the database is left at the last fully-applied version).
int migrate(SqliteDb& db);

}  // namespace conf
