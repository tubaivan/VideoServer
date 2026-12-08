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

// Unit tests for settings.hpp: resolve_thread_count, SQLite-backed settings
// loading, boost::program_options parsing, and CLI override application.
#include "settings.hpp"
#include "test_support.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

int main() {
  using namespace conf;
  using namespace test_support;

  // resolve_thread_count
  {
    CHECK(resolve_thread_count(0) >= 1);
    CHECK_EQ(resolve_thread_count(5), 5u);
    CHECK_EQ(resolve_thread_count(1), 1u);
    CHECK_EQ(resolve_thread_count(4096), 4096u);
  }

  // parse_cli_options: defaults
  {
    CliOptions o;
    std::string err;
    CHECK(parse_cli_options({"server"}, o, err));
    CHECK(!o.help);
    CHECK_EQ(o.db_path, "");
    CHECK(!o.has_control_port);
    CHECK(!o.has_io_threads);
    CHECK_EQ(o.bind_ip, "");
  }

  // parse_cli_options: full set
  {
    CliOptions o;
    std::string err;
    CHECK(parse_cli_options({"server", "--db", "/tmp/x.db", "--bind-ip",
                             "127.0.0.1", "--control-port", "9000",
                             "--io-threads", "8", "--cert", "/c", "--key",
                             "/k"},
                            o, err));
    CHECK_EQ(o.db_path, "/tmp/x.db");
    CHECK_EQ(o.bind_ip, "127.0.0.1");
    CHECK(o.has_control_port);
    CHECK_EQ(o.control_port, 9000);
    CHECK(o.has_io_threads);
    CHECK_EQ(o.io_threads, 8u);
    CHECK_EQ(o.cert_path, "/c");
    CHECK_EQ(o.key_path, "/k");
  }

  // parse_cli_options: --help and -h
  {
    CliOptions o;
    std::string err;
    CHECK(parse_cli_options({"server", "--help"}, o, err));
    CHECK(o.help);
    CHECK(parse_cli_options({"server", "-h"}, o, err));
    CHECK(o.help);
  }

  // parse_cli_options: unknown option -> false + error
  {
    CliOptions o;
    std::string err;
    CHECK(!parse_cli_options({"server", "--bogus"}, o, err));
    CHECK(!err.empty());
  }

  // parse_cli_options: non-numeric io-threads -> false
  {
    CliOptions o;
    std::string err;
    CHECK(!parse_cli_options({"server", "--io-threads", "abc"}, o, err));
    CHECK(!err.empty());
  }

  // parse_cli_options: out-of-range control-port -> false
  {
    CliOptions o;
    std::string err;
    CHECK(!parse_cli_options({"server", "--control-port", "99999"}, o, err));
    CHECK(!parse_cli_options({"server", "--control-port", "0"}, o, err));
  }

  // parse_cli_options: out-of-range io-threads -> false
  {
    CliOptions o;
    std::string err;
    CHECK(!parse_cli_options({"server", "--io-threads", "4097"}, o, err));
  }

  // load_settings: defaults on an empty database
  {
    const char* db_path = "test_settings.db";
    std::remove(db_path);
    {
      SqliteDb db(db_path);
      db.exec(read_file(CONF_TEST_SCHEMA_PATH));
      ServerSettings s = load_settings(db);
      CHECK_EQ(s.control_port, kDefaultControlPort);
      CHECK_EQ(s.io_threads, 0u);
      CHECK_EQ(s.bind_ip, "");
      CHECK_EQ(s.cert_path, "");
      CHECK_EQ(s.key_path, "");
      CHECK_EQ(s.xmpp_domain, "");  // chat disabled by default
      CHECK_EQ(s.xmpp_muc_domain, "");
      CHECK_EQ(s.xmpp_port, 5222);
      CHECK(s.effective_thread_count() >= 1);
    }
    std::remove(db_path);
  }

  // load_settings: reads stored values
  {
    const char* db_path = "test_settings.db";
    std::remove(db_path);
    {
      SqliteDb db(db_path);
      db.exec(read_file(CONF_TEST_SCHEMA_PATH));
      auto set = [&](const char* k, const char* v) {
        Statement st(db,
                     "INSERT INTO server_config (key, value) VALUES (?1, ?2) "
                     "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
        st.bind(1, k);
        st.bind(2, v);
        st.exec();
      };
      set("bind_ip", "10.0.0.1");
      set("control_port", "9443");
      set("io_threads", "6");
      set("cert_path", "/srv/c.crt");
      set("key_path", "/srv/k.key");
      set("xmpp_domain", "conference.lan");
      set("xmpp_port", "15222");

      ServerSettings s = load_settings(db);
      CHECK_EQ(s.xmpp_domain, "conference.lan");
      CHECK_EQ(s.xmpp_muc_domain, "rooms.conference.lan");  // derived
      CHECK_EQ(s.xmpp_port, 15222);
      CHECK_EQ(s.xmpp_host, "");
      CHECK_EQ(s.bind_ip, "10.0.0.1");
      CHECK_EQ(s.control_port, 9443);
      CHECK_EQ(s.io_threads, 6u);
      CHECK_EQ(s.cert_path, "/srv/c.crt");
      CHECK_EQ(s.key_path, "/srv/k.key");
      CHECK_EQ(s.effective_thread_count(), 6u);
    }
    std::remove(db_path);
  }

  // apply_overrides: only explicitly-set fields are applied
  {
    ServerSettings s;
    s.control_port = 8443;
    s.io_threads = 0;

    CliOptions o;
    o.bind_ip = "127.0.0.1";
    o.has_control_port = true;
    o.control_port = 9000;
    o.has_io_threads = true;
    o.io_threads = 4;
    o.cert_path = "/x";

    apply_overrides(s, o);
    CHECK_EQ(s.bind_ip, "127.0.0.1");
    CHECK_EQ(s.control_port, 9000);
    CHECK_EQ(s.io_threads, 4u);
    CHECK_EQ(s.cert_path, "/x");
    CHECK_EQ(s.key_path, "");  // untouched
    CHECK_EQ(s.effective_thread_count(), 4u);
  }

  return finish();
}
