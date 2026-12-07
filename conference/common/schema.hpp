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
inline constexpr int kSchemaVersion = 2;

// Highest applied version, or 0 if schema_version is missing or empty.
int schema_version(SqliteDb& db);

// Apply pending migrations up to kSchemaVersion, each atomically. Returns the
// number of migrations applied. Throws SqliteError / std::runtime_error on
// failure (the database is left at the last fully-applied version).
int migrate(SqliteDb& db);

}  // namespace conf
