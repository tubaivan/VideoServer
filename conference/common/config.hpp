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

// Compile-time client configuration.
//
// These values are generated per client by CMake (see scripts/) from
// non-secret deployment settings. They are NOT credentials: possession of the
// executable is not authentication (see architecture.md "Identity and trust").
#include "protocol.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>

namespace conf {

struct ClientConfig {
  // Local source address for the control connection. Empty (the default and
  // what the shipped clients use) = any (0.0.0.0 / ::): the kernel picks the
  // interface and address by route, so the client works from whatever network
  // reaches the server. Set only to force a specific source (tests); the
  // connect then fails closed if that address is not available.
  std::string source_ip;

  // Server VPN address to connect to.
  std::string server_vpn_ip;

  // Control port on the server.
  std::uint16_t control_port = kDefaultControlPort;

  // Hex-encoded SHA-256 SPKI pin of the server certificate (no ":" separators,
  // lowercase). Verified during the TLS handshake before any application data.
  std::string server_spki_sha256;

  // Human-readable name presented to other participants.
  std::string client_name;

  // This client's own certificate + private key (PEM, RSA >= 3072) for mutual
  // TLS. The server identifies the client by the certificate's SPKI pin. The
  // key is a secret: it lives in a 0600 file, never in the executable.
  std::string client_cert_path;
  std::string client_key_path;

  // PulseAudio source device for microphone capture (empty = system default).
  // Point this at the module-echo-cancel source to get server-side acoustic
  // echo cancellation (see deploy/).
  std::string audio_source;

  // PulseAudio sink device for speaker playback (empty = system default).
  // Point this at the module-echo-cancel sink so the canceller has the playback
  // reference.
  std::string audio_sink;

  // Microphone send level in percent (0-200, 100 = unchanged). Initial
  // position of the GUI slider.
  int mic_volume = 100;

  // Speaker playback level in percent (0-200, 100 = unchanged).
  int speaker_volume = 100;

  // Camera source preselected in the GUI ("" = none): "v4l2:/dev/video0",
  // "rtp:5004:h264", ... (see WebRtcPeer::set_video_source). Not started
  // automatically.
  std::string camera;

  // The client.conf in effect (set by configure_client; where the GUI's
  // "Save" writes levels and devices). May not exist yet.
  std::string config_file;

  // GUI: connect at start (--connect) and join this room once the room list
  // arrives (--join ROOM, implies --connect).
  bool auto_connect = false;
  std::string auto_join;
};

// Resolve a client credential path: `configured` if non-empty, otherwise
// $XDG_CONFIG_HOME/conference/<file> (default ~/.config/conference/<file>);
// on Windows %APPDATA%\conference\<file>.
inline std::string default_client_file(const std::string& configured,
                                       const std::string& file) {
  if (!configured.empty()) return configured;
#ifdef _WIN32
  if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata)
    return std::string(appdata) + "\\conference\\" + file;
  const char* profile = std::getenv("USERPROFILE");
  return std::string(profile ? profile : ".") + "\\conference\\" + file;
#endif
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  if (xdg && *xdg) return std::string(xdg) + "/conference/" + file;
  const char* home = std::getenv("HOME");
  return std::string(home ? home : ".") + "/.config/conference/" + file;
}

}  // namespace conf
