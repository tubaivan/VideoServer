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

// conference-admin — Internal Conference configuration CLI.
//
// M1 slice: migrations (init/seed) and CRUD over server_config, clients, rooms.
// Uses the RAII SQLite wrapper and validation helpers in conference-common.
#include "schema.hpp"
#include "sqlite.hpp"
#include "tls.hpp"
#include "validation.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using conf::SqliteDb;
using conf::Statement;

namespace {

const char* kUsage = R"(conference-admin — Internal Conference configuration CLI

Usage:
  conference-admin <db> init [--schema FILE]
  conference-admin <db> migrate
  conference-admin <db> seed
  conference-admin <db> config get <key>
  conference-admin <db> config set <key> <value>
  conference-admin <db> client add <name> <network> <client.crt | pin>
  conference-admin <db> client list
  conference-admin <db> client set-enabled <name> <0|1>
  conference-admin <db> client set-network <name> <network>
  conference-admin <db> client set-cert <name> <client.crt | pin>
  conference-admin <db> client remove <name>
  conference-admin <db> room add <name> [capacity]
  conference-admin <db> room list
  conference-admin <db> room set-enabled <name> <0|1>

<network> is CIDR (192.168.0.0/24, fd00::/64) or a single address (= /32,
/128). A client may connect from any address in its network and is identified
by its certificate (scripts/gen_client_cert.sh).
)";

[[noreturn]] void fail(const std::string& msg) {
  std::cerr << "error: " << msg << "\n";
  std::exit(1);
}

void require_args(const std::vector<std::string>& a, std::size_t need,
                  const std::string& what) {
  if (a.size() < need) fail("missing " + what);
}

std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) fail("cannot open file: " + path);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// --- subcommands -----------------------------------------------------------

void cmd_migrate(SqliteDb& db) {
  const int from = conf::schema_version(db);
  const int n = conf::migrate(db);
  if (n == 0)
    std::cout << "schema is up to date (version " << from << ")\n";
  else
    std::cout << "migrated schema " << from << " -> " << conf::kSchemaVersion
              << "\n";
}

void cmd_init(SqliteDb& db, const std::string& schema_path) {
  db.exec(read_file(schema_path));
  std::cout << "initialized: " << schema_path << "\n";
  cmd_migrate(db);  // upgrade an existing older database in place
}

// Fail unless the last statement changed a row (UPDATE/DELETE by name).
void require_changed(SqliteDb& db, const std::string& name) {
  if (sqlite3_changes(db.get()) == 0) fail("no such client: " + name);
}

std::string network_arg(const std::string& arg) {
  conf::IpNetwork net;
  std::string err;
  if (!conf::parse_network(arg, net, err)) fail(err);
  return conf::format_network(net);
}

void cmd_seed(SqliteDb& db) {
  // Placeholder addresses only (RFC 5737 TEST-NET / documentation ranges),
  // per implementation_plan.md M1 "Seed sample DB using placeholder addresses".
  // No certificates: seeded clients cannot connect until `client set-cert`.
  const std::pair<const char*, const char*> kClients[] = {
      {"192.0.2.10/32", "alice"},
      {"192.0.2.0/24", "bob"},
      {"198.51.100.20/32", "carol"},
      {"203.0.113.30/32", "dave"},
  };
  for (const auto& [net, name] : kClients) {
    Statement st(
        db, "INSERT OR IGNORE INTO clients (network, name) VALUES (?1, ?2);");
    st.bind(1, net);
    st.bind(2, name);
    st.exec();
  }
  const std::pair<const char*, int> kRooms[] = {
      {"general", 20},
      {"standup", 10},
  };
  for (const auto& [name, cap] : kRooms) {
    Statement st(
        db, "INSERT OR IGNORE INTO rooms (name, capacity) VALUES (?1, ?2);");
    st.bind(1, name);
    st.bind(2, cap);
    st.exec();
  }
  std::cout << "seeded placeholder clients and rooms\n";
}

void cmd_config_get(SqliteDb& db, const std::string& key) {
  Statement st(db, "SELECT value FROM server_config WHERE key = ?1;");
  st.bind(1, key);
  if (st.step()) {
    std::cout << st.column_text(0) << "\n";
  } else {
    fail("no such config key: " + key);
  }
}

void cmd_config_set(SqliteDb& db, const std::string& key,
                    const std::string& value) {
  std::string err;
  if (!conf::validate_server_config(key, value, err))
    fail("invalid config: " + err);
  Statement st(db,
               "INSERT INTO server_config (key, value) VALUES (?1, ?2) "
               "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
  st.bind(1, key);
  st.bind(2, value);
  st.exec();
  std::cout << "set " << key << "\n";
}

// Client identity: a PEM certificate file (its SPKI SHA-256 pin is computed
// and the key checked to be RSA >= 3072) or a 64-hex-digit pin directly.
std::string client_pin_arg(const std::string& arg) {
  std::string pin = conf::normalize_pin(arg);
  bool hex64 = pin.size() == 64 &&
               pin.find_first_not_of("0123456789abcdef") == std::string::npos;
  if (hex64) return pin;
  try {
    return conf::spki_sha256_hex_from_pem(arg, /*require_rsa=*/true);
  } catch (const std::exception& e) {
    fail(std::string("client certificate: ") + e.what());
  }
}

void cmd_client_add(SqliteDb& db, const std::string& name,
                    const std::string& network, const std::string& cert_or_pin) {
  if (name.empty()) fail("client name must not be empty");
  const std::string net = network_arg(network);
  const std::string pin = client_pin_arg(cert_or_pin);
  Statement st(
      db, "INSERT INTO clients (name, network, cert_pin) VALUES (?1, ?2, ?3);");
  st.bind(1, name);
  st.bind(2, net);
  st.bind(3, pin);
  st.exec();
  std::cout << "added client " << name << " " << net << " pin " << pin << "\n";
}

void cmd_client_list(SqliteDb& db) {
  Statement st(db,
               "SELECT id, name, network, enabled, cert_pin FROM clients "
               "ORDER BY id;");
  while (st.step()) {
    std::string pin = st.column_text(4);
    std::cout << st.column_int(0) << "\t" << st.column_text(1) << "\t"
              << st.column_text(2) << "\t"
              << (st.column_int(3) ? "enabled " : "disabled") << "\t"
              << (pin.empty() ? "(no certificate)" : pin) << "\n";
  }
}

void cmd_client_set_enabled(SqliteDb& db, const std::string& name,
                            bool enabled) {
  Statement st(db, "UPDATE clients SET enabled = ?1 WHERE name = ?2;");
  st.bind(1, enabled ? 1 : 0);
  st.bind(2, name);
  st.exec();
  require_changed(db, name);
  std::cout << (enabled ? "enabled " : "disabled ") << name << "\n";
}

void cmd_client_set_network(SqliteDb& db, const std::string& name,
                            const std::string& network) {
  const std::string net = network_arg(network);
  Statement st(db, "UPDATE clients SET network = ?1 WHERE name = ?2;");
  st.bind(1, net);
  st.bind(2, name);
  st.exec();
  require_changed(db, name);
  std::cout << "client " << name << " network " << net << "\n";
}

void cmd_client_set_cert(SqliteDb& db, const std::string& name,
                         const std::string& cert_or_pin) {
  const std::string pin = client_pin_arg(cert_or_pin);
  Statement st(db, "UPDATE clients SET cert_pin = ?1 WHERE name = ?2;");
  st.bind(1, pin);
  st.bind(2, name);
  st.exec();
  require_changed(db, name);
  std::cout << "client " << name << " pin " << pin << "\n";
}

void cmd_client_remove(SqliteDb& db, const std::string& name) {
  Statement st(db, "DELETE FROM clients WHERE name = ?1;");
  st.bind(1, name);
  st.exec();
  require_changed(db, name);
  std::cout << "removed client " << name << "\n";
}

void cmd_room_add(SqliteDb& db, const std::string& name, int capacity) {
  if (name.empty()) fail("room name must not be empty");
  if (capacity <= 0) fail("capacity must be > 0");
  Statement st(db, "INSERT INTO rooms (name, capacity) VALUES (?1, ?2);");
  st.bind(1, name);
  st.bind(2, capacity);
  st.exec();
  std::cout << "added room " << name << "\n";
}

void cmd_room_list(SqliteDb& db) {
  Statement st(db, "SELECT id, name, enabled, capacity FROM rooms ORDER BY id;");
  while (st.step()) {
    std::cout << st.column_int(0) << "\t" << st.column_text(1) << "\t"
              << (st.column_int(2) ? "enabled " : "disabled") << "\t"
              << "cap " << st.column_int(3) << "\n";
  }
}

void cmd_room_set_enabled(SqliteDb& db, const std::string& name, bool enabled) {
  Statement st(db, "UPDATE rooms SET enabled = ?1 WHERE name = ?2;");
  st.bind(1, enabled ? 1 : 0);
  st.bind(2, name);
  st.exec();
  std::cout << (enabled ? "enabled " : "disabled ") << name << "\n";
}

int parse_bool(const std::string& s) {
  if (s == "0") return 0;
  if (s == "1") return 1;
  fail("expected 0 or 1, got: " + s);
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> a(argv + 1, argv + argc);
  if (a.size() < 2) {
    std::cerr << kUsage;
    return 2;
  }
  const std::string db_path = a[0];
  const std::string cmd = a[1];

  try {
    SqliteDb db(db_path);

    if (cmd == "init") {
#ifdef CONF_SCHEMA_PATH
      std::string schema_path = CONF_SCHEMA_PATH;
#else
      std::string schema_path;
#endif
      if (a.size() >= 4 && a[2] == "--schema") schema_path = a[3];
      if (schema_path.empty()) fail("init requires --schema FILE");
      cmd_init(db, schema_path);

    } else if (cmd == "migrate") {
      cmd_migrate(db);

    } else if (conf::schema_version(db) != conf::kSchemaVersion) {
      fail("database schema version " + std::to_string(conf::schema_version(db)) +
           " (expected " + std::to_string(conf::kSchemaVersion) +
           "); run 'conference-admin " + db_path + " migrate' first");

    } else if (cmd == "seed") {
      cmd_seed(db);

    } else if (cmd == "config") {
      require_args(a, 3, "config subcommand");
      if (a[2] == "get") {
        require_args(a, 4, "key");
        cmd_config_get(db, a[3]);
      } else if (a[2] == "set") {
        require_args(a, 5, "value");
        cmd_config_set(db, a[3], a[4]);
      } else {
        fail("unknown config subcommand: " + a[2]);
      }

    } else if (cmd == "client") {
      require_args(a, 3, "client subcommand");
      if (a[2] == "add") {
        require_args(a, 6, "<name> <network> <client.crt | pin>");
        cmd_client_add(db, a[3], a[4], a[5]);
      } else if (a[2] == "list") {
        cmd_client_list(db);
      } else if (a[2] == "set-enabled") {
        require_args(a, 5, "<name> <0|1>");
        cmd_client_set_enabled(db, a[3], parse_bool(a[4]) != 0);
      } else if (a[2] == "set-network") {
        require_args(a, 5, "<name> <network>");
        cmd_client_set_network(db, a[3], a[4]);
      } else if (a[2] == "set-cert") {
        require_args(a, 5, "<name> <client.crt | pin>");
        cmd_client_set_cert(db, a[3], a[4]);
      } else if (a[2] == "remove") {
        require_args(a, 4, "<name>");
        cmd_client_remove(db, a[3]);
      } else {
        fail("unknown client subcommand: " + a[2]);
      }

    } else if (cmd == "room") {
      require_args(a, 3, "room subcommand");
      if (a[2] == "add") {
        require_args(a, 4, "name");
        int cap = (a.size() >= 5) ? std::stoi(a[4]) : 20;
        cmd_room_add(db, a[3], cap);
      } else if (a[2] == "list") {
        cmd_room_list(db);
      } else if (a[2] == "set-enabled") {
        require_args(a, 5, "0|1");
        cmd_room_set_enabled(db, a[3], parse_bool(a[4]) != 0);
      } else {
        fail("unknown room subcommand: " + a[2]);
      }

    } else {
      fail("unknown command: " + cmd);
    }

  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
