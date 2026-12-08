#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Ivan Stoev
#
# This file is part of VideoServer.
#
# VideoServer is free software: you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free Software
# Foundation, either version 3 of the License, or (at your option) any later
# version.
#
# VideoServer is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License along with
# VideoServer. If not, see <https://www.gnu.org/licenses/>.

# End-to-end smoke test for conference-admin. Exercises init idempotence,
# client/room CRUD guards, typed config validation, and seed idempotence.
set -euo pipefail

BIN="$1"
SCHEMA="$2"
DB="$(mktemp -u /tmp/conf-smoke-XXXXXX.db)"
trap 'rm -f "$DB" "$DB-wal" "$DB-shm"' EXIT

# init is idempotent
"$BIN" "$DB" init --schema "$SCHEMA" >/dev/null
"$BIN" "$DB" init --schema "$SCHEMA" >/dev/null

# client add / update guards (identity = certificate pin, network = CIDR)
PIN_A="$(printf 'a%.0s' {1..64})"
PIN_B="$(printf 'b%.0s' {1..64})"
PIN_C="$(printf 'c%.0s' {1..64})"
expect_fail() {  # expect_fail <description> <admin args...>
  local what="$1"; shift
  if "$BIN" "$DB" "$@" >/dev/null 2>&1; then
    echo "FAIL: $what"; exit 1
  fi
}
"$BIN" "$DB" client add 192.0.2.0/24 "$PIN_A" >/dev/null
"$BIN" "$DB" client add 192.0.2.0/24 "$PIN_B" >/dev/null   # shared network ok
"$BIN" "$DB" client add 192.0.2.30 "$PIN_C" >/dev/null     # bare IP = /32
"$BIN" "$DB" client list | grep -q $'^3\t192.0.2.30/32\t' || {
  echo "FAIL: bare IP not stored as /32"; exit 1; }
"$BIN" "$DB" client set-network 3 "192.0.2.30, 10.10.0.0/24" >/dev/null   # list
"$BIN" "$DB" client list | grep -q $'^3\t192.0.2.30/32,10.10.0.0/24\t' || {
  echo "FAIL: network list not stored"; exit 1; }
expect_fail "bad entry in network list accepted" client set-network 3 "10.10.0.0/24,"
expect_fail "name accepted (names come from the client config)" \
  client add alice 198.51.100.0/24 "$(printf 'd%.0s' {1..64})"
expect_fail "duplicate certificate pin accepted" client add 198.51.100.0/24 "$PIN_A"
expect_fail "invalid network accepted" client add 999.1.1.0/24 "$(printf 'e%.0s' {1..64})"
expect_fail "host bits accepted" client add 192.0.2.5/24 "$(printf 'e%.0s' {1..64})"
expect_fail "client without certificate accepted" client add 192.0.2.0/24
expect_fail "malformed pin accepted" client add 192.0.2.0/24 abc
# <client> = id ...
"$BIN" "$DB" client set-network 2 198.51.100.0/24 >/dev/null
"$BIN" "$DB" client set-enabled 2 0 >/dev/null
"$BIN" "$DB" client list | grep -q $'^2\t198.51.100.0/24\tdisabled' || {
  echo "FAIL: set-network/set-enabled by id"; exit 1; }
# ... or pin
"$BIN" "$DB" client set-cert "$PIN_B" "$(printf 'f%.0s' {1..64})" >/dev/null
"$BIN" "$DB" client set-enabled "$(printf 'f%.0s' {1..64})" 1 >/dev/null
expect_fail "set-cert reused another client's pin" client set-cert 2 "$PIN_A"
expect_fail "set-network on unknown id" client set-network 99 10.0.0.0/8
expect_fail "set-network on unknown pin" client set-network "$PIN_B" 10.0.0.0/8
"$BIN" "$DB" client remove 3 >/dev/null
expect_fail "remove of unknown client" client remove 3

# an old (version 1) database is refused until migrated
OLD="$(mktemp -u /tmp/conf-smoke-old-XXXXXX.db)"
trap 'rm -f "$DB" "$DB-wal" "$DB-shm" "$OLD" "$OLD-wal" "$OLD-shm"' EXIT
sqlite3 "$OLD" "CREATE TABLE schema_version (version INTEGER PRIMARY KEY, applied_at TEXT);
  CREATE TABLE clients (id INTEGER PRIMARY KEY, ip TEXT NOT NULL UNIQUE, name TEXT NOT NULL, enabled INTEGER NOT NULL DEFAULT 1);
  CREATE TABLE rooms (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, enabled INTEGER NOT NULL DEFAULT 1, capacity INTEGER NOT NULL DEFAULT 20);
  INSERT INTO schema_version (version) VALUES (1);
  INSERT INTO clients (ip, name) VALUES ('10.10.0.10', 'alice');" 2>/dev/null || OLD=""
if [ -n "$OLD" ]; then
  if "$BIN" "$OLD" client list >/dev/null 2>&1; then
    echo "FAIL: version 1 database used without migration"; exit 1
  fi
  "$BIN" "$OLD" migrate | grep -q $'1\talice' || {
    echo "FAIL: migrate did not print the old client names"; exit 1; }
  "$BIN" "$OLD" client list | grep -q $'^1\t10.10.0.10/32\t' || {
    echo "FAIL: migration did not convert ip to network"; exit 1; }
fi

# rooms: conference (default) and echo
"$BIN" "$DB" room add general 20 >/dev/null
"$BIN" "$DB" room add echo-test 5 --echo >/dev/null
"$BIN" "$DB" room list | grep -q $'echo-test\tenabled \tcap 5\techo' || {
  echo "FAIL: echo room not stored"; exit 1; }
"$BIN" "$DB" room list | grep -q $'general\tenabled \tcap 20\tconference' || {
  echo "FAIL: conference room kind"; exit 1; }
expect_fail "bad capacity accepted" room add x abc

# typed config validation
"$BIN" "$DB" config set control_port 9443 >/dev/null
if "$BIN" "$DB" config set control_port 0 >/dev/null 2>&1; then
  echo "FAIL: invalid port accepted"; exit 1
fi
if "$BIN" "$DB" config set bogus_key x >/dev/null 2>&1; then
  echo "FAIL: unknown config key accepted"; exit 1
fi

# seed is idempotent
"$BIN" "$DB" seed >/dev/null
"$BIN" "$DB" seed >/dev/null

echo "admin CLI smoke test passed"
