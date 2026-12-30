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
#include "password.hpp"
#include "schema.hpp"
#include "sqlite.hpp"
#include "tls.hpp"
#include "validation.hpp"

#include <openssl/rand.h>

#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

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
  conference-admin <db> client add <network> <client.crt | pin>
  conference-admin <db> client list
  conference-admin <db> client set-enabled <client> <0|1>
  conference-admin <db> client set-network <client> <network>
  conference-admin <db> client set-cert <client> <client.crt | pin>
  conference-admin <db> client remove <client>
  conference-admin <db> room add <name> [capacity] [--echo]
  conference-admin <db> room list
  conference-admin <db> room set-enabled <name> <0|1>
  conference-admin <db> web-token issue --client <client> [--ttl SECONDS]
  conference-admin <db> web-token revoke <token>
  conference-admin <db> web-token list
  conference-admin <db> web-user add <name> --client <client> [--password-stdin]
  conference-admin <db> web-user passwd <name> [--password-stdin]
  conference-admin <db> web-user list
  conference-admin <db> web-user set-enabled <name> <0|1>
  conference-admin <db> web-user remove <name>

<network> is CIDR (192.168.0.0/24, fd00::/64) or a single address (= /32,
/128), or a comma-separated list of them (192.168.88.0/24,10.10.0.0/24). A
client may connect from any address in its networks and is identified by its
certificate (scripts/gen_client_cert.sh).

<client> is the id shown by 'client list', the client's certificate file, or
its pin. The server stores no client names: each participant's display name
comes from its own client.conf ('name = ...').

A web user logs in on the web page (name + password) and gets a token for 30
days; it belongs to <client> (its networks apply to the browser's address).
The password is asked twice on the terminal, or read as one line from stdin
with --password-stdin (at least 8 characters). passwd, set-enabled 0 and
remove also end the user's logins (tokens).

An --echo room plays each participant's own audio back after ~2 s: join it to
check your microphone, levels and speakers through the real server path.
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
  if (from > 0 && from < 3) {
    // Version 3 drops client names; show which id belonged to whom.
    Statement st(db, "SELECT id, name FROM clients ORDER BY id;");
    bool header = false;
    while (st.step()) {
      if (!header) {
        std::cout << "client names are no longer stored (they come from each "
                     "client's config); ids of the existing clients:\n";
        header = true;
      }
      std::cout << "  " << st.column_int(0) << "\t" << st.column_text(1)
                << "\n";
    }
  }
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

// One network or a comma-separated list ("192.168.88.0/24,10.10.0.0/24").
std::string network_arg(const std::string& arg) {
  std::vector<conf::IpNetwork> nets;
  std::string err;
  if (!conf::parse_network_list(arg, nets, err)) fail(err);
  return conf::format_network_list(nets);
}

void cmd_seed(SqliteDb& db) {
  // Placeholder addresses only (RFC 5737 TEST-NET / documentation ranges),
  // per implementation_plan.md M1 "Seed sample DB using placeholder addresses".
  // No certificates: seeded clients cannot connect until `client set-cert`.
  // Seeding is idempotent: clients are only added to an empty table.
  Statement count(db, "SELECT COUNT(*) FROM clients;");
  if (count.step() && count.column_int(0) == 0) {
    const char* kNetworks[] = {"192.0.2.10/32", "192.0.2.0/24",
                               "198.51.100.20/32", "203.0.113.30/32"};
    for (const char* net : kNetworks) {
      Statement st(db, "INSERT INTO clients (network) VALUES (?1);");
      st.bind(1, net);
      st.exec();
    }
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

// <client> argument: a numeric id (from `client list`), or the client's
// certificate file / pin. Returns the id; fails if no such client exists.
int client_id_arg(SqliteDb& db, const std::string& arg) {
  const bool numeric =
      !arg.empty() && arg.size() <= 9 &&
      arg.find_first_not_of("0123456789") == std::string::npos;
  if (numeric) {
    Statement st(db, "SELECT id FROM clients WHERE id = ?1;");
    st.bind(1, std::stoi(arg));
    if (!st.step()) fail("no such client: " + arg);
    return st.column_int(0);
  }
  const std::string pin = client_pin_arg(arg);
  Statement st(db, "SELECT id FROM clients WHERE cert_pin = ?1;");
  st.bind(1, pin);
  if (!st.step()) fail("no client with certificate pin " + pin);
  return st.column_int(0);
}

void cmd_client_add(SqliteDb& db, const std::string& network,
                    const std::string& cert_or_pin) {
  const std::string net = network_arg(network);
  const std::string pin = client_pin_arg(cert_or_pin);
  Statement st(db, "INSERT INTO clients (network, cert_pin) VALUES (?1, ?2);");
  st.bind(1, net);
  st.bind(2, pin);
  st.exec();
  std::cout << "added client " << sqlite3_last_insert_rowid(db.get()) << " "
            << net << " pin " << pin << "\n";
}

void cmd_client_list(SqliteDb& db) {
  Statement st(db,
               "SELECT id, network, enabled, cert_pin FROM clients "
               "ORDER BY id;");
  while (st.step()) {
    std::string pin = st.column_text(3);
    std::cout << st.column_int(0) << "\t" << st.column_text(1) << "\t"
              << (st.column_int(2) ? "enabled " : "disabled") << "\t"
              << (pin.empty() ? "(no certificate)" : pin) << "\n";
  }
}

void cmd_client_set_enabled(SqliteDb& db, const std::string& client,
                            bool enabled) {
  const int id = client_id_arg(db, client);
  Statement st(db, "UPDATE clients SET enabled = ?1 WHERE id = ?2;");
  st.bind(1, enabled ? 1 : 0);
  st.bind(2, id);
  st.exec();
  std::cout << (enabled ? "enabled client " : "disabled client ") << id
            << "\n";
}

void cmd_client_set_network(SqliteDb& db, const std::string& client,
                            const std::string& network) {
  const int id = client_id_arg(db, client);
  const std::string net = network_arg(network);
  Statement st(db, "UPDATE clients SET network = ?1 WHERE id = ?2;");
  st.bind(1, net);
  st.bind(2, id);
  st.exec();
  std::cout << "client " << id << " network " << net << "\n";
}

void cmd_client_set_cert(SqliteDb& db, const std::string& client,
                         const std::string& cert_or_pin) {
  const int id = client_id_arg(db, client);
  const std::string pin = client_pin_arg(cert_or_pin);
  Statement st(db, "UPDATE clients SET cert_pin = ?1 WHERE id = ?2;");
  st.bind(1, pin);
  st.bind(2, id);
  st.exec();
  std::cout << "client " << id << " pin " << pin << "\n";
}

void cmd_client_remove(SqliteDb& db, const std::string& client) {
  const int id = client_id_arg(db, client);
  Statement st(db, "DELETE FROM clients WHERE id = ?1;");
  st.bind(1, id);
  st.exec();
  std::cout << "removed client " << id << "\n";
}

void cmd_room_add(SqliteDb& db, const std::string& name, int capacity,
                  bool echo) {
  if (name.empty()) fail("room name must not be empty");
  if (capacity <= 0) fail("capacity must be > 0");
  Statement st(db,
               "INSERT INTO rooms (name, capacity, kind) VALUES (?1, ?2, ?3);");
  st.bind(1, name);
  st.bind(2, capacity);
  st.bind(3, echo ? "echo" : "conference");
  st.exec();
  std::cout << "added " << (echo ? "echo " : "") << "room " << name << "\n";
}

void cmd_room_list(SqliteDb& db) {
  Statement st(db, "SELECT id, name, enabled, capacity, kind FROM rooms "
                   "ORDER BY id;");
  while (st.step()) {
    std::cout << st.column_int(0) << "\t" << st.column_text(1) << "\t"
              << (st.column_int(2) ? "enabled " : "disabled") << "\t"
              << "cap " << st.column_int(3) << "\t" << st.column_text(4)
              << "\n";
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

// A 128-bit random token (32 hex chars) for the web client.
std::string random_token() {
  unsigned char buf[16];
  if (RAND_bytes(buf, sizeof(buf)) != 1) fail("RAND_bytes failed");
  static const char* hex = "0123456789abcdef";
  std::string s;
  s.reserve(32);
  for (unsigned char c : buf) {
    s += hex[c >> 4];
    s += hex[c & 0x0f];
  }
  return s;
}

void cmd_web_token_issue(SqliteDb& db, int client_id, int ttl_secs) {
  const std::string token = random_token();
  Statement st(db,
               "INSERT INTO web_tokens (token, client_id, expires_at) "
               "VALUES (?1, ?2, strftime('%s','now') + ?3);");
  st.bind(1, token);
  st.bind(2, client_id);
  st.bind(3, ttl_secs);
  st.exec();
  // The token is the only stdout output, so it is easy to pipe/scrape.
  std::cout << token << "\n";
}

void cmd_web_token_revoke(SqliteDb& db, const std::string& token) {
  Statement st(db, "DELETE FROM web_tokens WHERE token = ?1;");
  st.bind(1, token);
  st.exec();
  if (sqlite3_changes(db.get()) == 0) fail("no such token");
  std::cout << "revoked\n";
}

// Password from the terminal (twice, no echo), or one line from stdin.
std::string read_new_password(bool from_stdin) {
  auto check = [](const std::string& pw) {
    if (pw.size() < conf::kMinPasswordLength)
      fail("password too short (at least " +
           std::to_string(conf::kMinPasswordLength) + " characters)");
    if (pw.size() > conf::kMaxPasswordLength) fail("password too long");
  };
  if (from_stdin) {
    std::string pw;
    if (!std::getline(std::cin, pw)) fail("no password on stdin");
    if (!pw.empty() && pw.back() == '\r') pw.pop_back();
    check(pw);
    return pw;
  }
  const int fd = ::open("/dev/tty", O_RDWR | O_NOCTTY);
  if (fd < 0) fail("no terminal to ask the password on; use --password-stdin");
  auto ask = [fd](const char* prompt) {
    ::write(fd, prompt, std::char_traits<char>::length(prompt));
    termios old{};
    const bool tty = ::tcgetattr(fd, &old) == 0;
    if (tty) {
      termios no_echo = old;
      no_echo.c_lflag &= ~static_cast<tcflag_t>(ECHO);
      ::tcsetattr(fd, TCSAFLUSH, &no_echo);
    }
    std::string pw;
    char c;
    while (::read(fd, &c, 1) == 1 && c != '\n') pw += c;
    if (tty) ::tcsetattr(fd, TCSAFLUSH, &old);
    ::write(fd, "\n", 1);
    return pw;
  };
  const std::string a = ask("Password: ");
  const std::string b = ask("Again: ");
  ::close(fd);
  if (a != b) fail("the passwords do not match");
  check(a);
  return a;
}

int web_user_id(SqliteDb& db, const std::string& name) {
  Statement st(db, "SELECT id FROM web_users WHERE name = ?1;");
  st.bind(1, name);
  if (!st.step()) fail("no such web user: " + name);
  return st.column_int(0);
}

void end_logins(SqliteDb& db, int user_id) {
  Statement st(db, "DELETE FROM web_tokens WHERE user_id = ?1;");
  st.bind(1, user_id);
  st.exec();
}

void cmd_web_user_add(SqliteDb& db, const std::string& name, int client_id,
                      bool from_stdin) {
  if (!conf::is_valid_web_user_name(name))
    fail("invalid name: " + name + " (1-64 letters, digits, . _ -)");
  {
    Statement st(db, "SELECT 1 FROM web_users WHERE name = ?1;");
    st.bind(1, name);
    if (st.step()) fail("web user exists: " + name + " (use passwd)");
  }
  const std::string hash = conf::hash_password(read_new_password(from_stdin));
  Statement st(db,
               "INSERT INTO web_users (name, client_id, password) "
               "VALUES (?1, ?2, ?3);");
  st.bind(1, name);
  st.bind(2, client_id);
  st.bind(3, hash);
  st.exec();
  std::cout << "added web user " << name << " (client " << client_id << ")\n";
}

void cmd_web_user_passwd(SqliteDb& db, const std::string& name,
                         bool from_stdin) {
  const int id = web_user_id(db, name);
  const std::string hash = conf::hash_password(read_new_password(from_stdin));
  conf::Transaction txn(db);
  Statement st(db, "UPDATE web_users SET password = ?1 WHERE id = ?2;");
  st.bind(1, hash);
  st.bind(2, id);
  st.exec();
  end_logins(db, id);
  txn.commit();
  std::cout << "password changed for " << name << " (logged out everywhere)\n";
}

void cmd_web_user_list(SqliteDb& db) {
  Statement st(db,
               "SELECT u.name, u.client_id, u.enabled, "
               "(SELECT COUNT(*) FROM web_tokens t WHERE t.user_id = u.id "
               " AND t.expires_at >= strftime('%s','now')) "
               "FROM web_users u ORDER BY u.name;");
  while (st.step()) {
    std::cout << st.column_text(0) << "\tclient " << st.column_int(1) << "\t"
              << (st.column_int(2) ? "enabled " : "disabled") << "\t"
              << st.column_int(3) << " login(s)\n";
  }
}

void cmd_web_user_set_enabled(SqliteDb& db, const std::string& name,
                              bool enabled) {
  const int id = web_user_id(db, name);
  conf::Transaction txn(db);
  Statement st(db, "UPDATE web_users SET enabled = ?1 WHERE id = ?2;");
  st.bind(1, enabled ? 1 : 0);
  st.bind(2, id);
  st.exec();
  if (!enabled) end_logins(db, id);
  txn.commit();
  std::cout << (enabled ? "enabled web user " : "disabled web user ") << name
            << "\n";
}

void cmd_web_user_remove(SqliteDb& db, const std::string& name) {
  const int id = web_user_id(db, name);
  conf::Transaction txn(db);
  end_logins(db, id);
  Statement st(db, "DELETE FROM web_users WHERE id = ?1;");
  st.bind(1, id);
  st.exec();
  txn.commit();
  std::cout << "removed web user " << name << "\n";
}

void cmd_web_token_list(SqliteDb& db) {
  Statement st(db,
               "SELECT t.token, t.client_id, t.expires_at, "
               "COALESCE(u.name, '(admin)') FROM web_tokens t "
               "LEFT JOIN web_users u ON u.id = t.user_id "
               "ORDER BY t.expires_at;");
  while (st.step()) {
    std::cout << st.column_text(0) << "\tclient " << st.column_int(1)
              << "\texpires " << st.column_int(2) << "\t" << st.column_text(3)
              << "\n";
  }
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
        require_args(a, 5, "<network> <client.crt | pin>");
        if (a.size() > 5)
          fail("too many arguments (client names are not stored; set "
               "'name = ...' in the client's client.conf)");
        cmd_client_add(db, a[3], a[4]);
      } else if (a[2] == "list") {
        cmd_client_list(db);
      } else if (a[2] == "set-enabled") {
        require_args(a, 5, "<client> <0|1>");
        cmd_client_set_enabled(db, a[3], parse_bool(a[4]) != 0);
      } else if (a[2] == "set-network") {
        require_args(a, 5, "<client> <network>");
        cmd_client_set_network(db, a[3], a[4]);
      } else if (a[2] == "set-cert") {
        require_args(a, 5, "<client> <client.crt | pin>");
        cmd_client_set_cert(db, a[3], a[4]);
      } else if (a[2] == "remove") {
        require_args(a, 4, "<client>");
        cmd_client_remove(db, a[3]);
      } else {
        fail("unknown client subcommand: " + a[2]);
      }

    } else if (cmd == "room") {
      require_args(a, 3, "room subcommand");
      if (a[2] == "add") {
        require_args(a, 4, "name");
        bool echo = false;
        int cap = 20;
        for (std::size_t i = 4; i < a.size(); ++i) {
          if (a[i] == "--echo") {
            echo = true;
          } else {
            try {
              cap = std::stoi(a[i]);
            } catch (const std::exception&) {
              fail("invalid capacity: " + a[i]);
            }
          }
        }
        cmd_room_add(db, a[3], cap, echo);
      } else if (a[2] == "list") {
        cmd_room_list(db);
      } else if (a[2] == "set-enabled") {
        require_args(a, 5, "0|1");
        cmd_room_set_enabled(db, a[3], parse_bool(a[4]) != 0);
      } else {
        fail("unknown room subcommand: " + a[2]);
      }

    } else if (cmd == "web-token") {
      require_args(a, 3, "web-token subcommand");
      if (a[2] == "issue") {
        int client_id = -1;
        int ttl = 300;  // 5 minutes
        for (std::size_t i = 3; i < a.size(); ++i) {
          if (a[i] == "--client") {
            if (i + 1 >= a.size()) fail("--client needs a value");
            client_id = client_id_arg(db, a[++i]);
          } else if (a[i] == "--ttl") {
            if (i + 1 >= a.size()) fail("--ttl needs a value");
            try {
              ttl = std::stoi(a[++i]);
            } catch (const std::exception&) {
              fail("invalid ttl: " + a[i]);
            }
          } else {
            fail("unknown option: " + a[i]);
          }
        }
        if (client_id < 0) fail("--client ID is required");
        if (ttl <= 0) fail("ttl must be > 0");
        cmd_web_token_issue(db, client_id, ttl);
      } else if (a[2] == "revoke") {
        require_args(a, 4, "<token>");
        cmd_web_token_revoke(db, a[3]);
      } else if (a[2] == "list") {
        cmd_web_token_list(db);
      } else {
        fail("unknown web-token subcommand: " + a[2]);
      }

    } else if (cmd == "web-user") {
      require_args(a, 3, "web-user subcommand");
      bool from_stdin = false;
      int client_id = -1;
      std::vector<std::string> pos;  // positional arguments after the subcommand
      for (std::size_t i = 3; i < a.size(); ++i) {
        if (a[i] == "--password-stdin") {
          from_stdin = true;
        } else if (a[i] == "--client") {
          if (i + 1 >= a.size()) fail("--client needs a value");
          client_id = client_id_arg(db, a[++i]);
        } else {
          pos.push_back(a[i]);
        }
      }
      if (a[2] == "add") {
        if (pos.size() != 1) fail("usage: web-user add <name> --client <client>");
        if (client_id < 0) fail("--client is required");
        cmd_web_user_add(db, pos[0], client_id, from_stdin);
      } else if (a[2] == "passwd") {
        if (pos.size() != 1) fail("usage: web-user passwd <name>");
        cmd_web_user_passwd(db, pos[0], from_stdin);
      } else if (a[2] == "list") {
        cmd_web_user_list(db);
      } else if (a[2] == "set-enabled") {
        if (pos.size() != 2) fail("usage: web-user set-enabled <name> <0|1>");
        cmd_web_user_set_enabled(db, pos[0], parse_bool(pos[1]) != 0);
      } else if (a[2] == "remove") {
        if (pos.size() != 1) fail("usage: web-user remove <name>");
        cmd_web_user_remove(db, pos[0]);
      } else {
        fail("unknown web-user subcommand: " + a[2]);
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
