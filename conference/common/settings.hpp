#pragma once

// Server runtime settings. Canonical values come from the SQLite
// server_config table (load_settings); command-line options parsed with
// boost::program_options (parse_cli_options) may override them
// (apply_overrides).

#include "protocol.hpp"
#include "sqlite.hpp"
#include "thread_pool.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace conf {

struct ServerSettings {
  std::string bind_ip;           // empty = unset
  std::uint16_t control_port = kDefaultControlPort;
  std::size_t io_threads = 0;    // 0 = auto (hardware concurrency)
  std::size_t max_clients = 0;   // 0 = unset
  std::string cert_path;         // empty = unset
  std::string key_path;          // empty = unset

  // Effective I/O worker thread count (io_threads, or auto when 0).
  std::size_t effective_thread_count() const {
    return resolve_thread_count(io_threads);
  }
};

// Load settings from the server_config table. Missing keys keep their
// defaults; stored values are parsed defensively (invalid values are ignored
// rather than causing a crash — the admin CLI validates on write).
ServerSettings load_settings(SqliteDb& db);

// Command-line options that may override database settings.
struct CliOptions {
  std::string db_path;
  bool help = false;
  std::string bind_ip;
  bool has_control_port = false;
  std::uint16_t control_port = 0;
  bool has_io_threads = false;
  std::size_t io_threads = 0;
  std::string cert_path;
  std::string key_path;
  bool verbose = false;
};

// Parse argv (including argv[0]) into CliOptions. Returns false and sets
// `error` on an unknown option or an out-of-range value. --help sets help=true.
bool parse_cli_options(const std::vector<std::string>& args, CliOptions& out,
                       std::string& error);

// Apply command-line overrides onto a settings value. Only fields explicitly
// set on the command line are applied.
void apply_overrides(ServerSettings& s, const CliOptions& o);

}  // namespace conf
