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

cmake_minimum_required(VERSION 3.22)
project(conference LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CONFERENCE_ENABLE_SANITIZERS "Build with AddressSanitizer + UBSan" OFF)

# Windows builds only the client (the server is Linux-only).
if(WIN32)
  option(CONF_CLIENT_ONLY "Build only the client" ON)
else()
  option(CONF_CLIENT_ONLY "Build only the client" OFF)
endif()

# ---------------------------------------------------------------------------
# Common warning / hardening flags
# ---------------------------------------------------------------------------
add_compile_options(-Wall -Wextra -Wpedantic)

if(CONFERENCE_ENABLE_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Dependencies (declared here so all targets share the discovery logic)
# ---------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

# nlohmann/json: single-header, may be present without a pkg-config file.
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp)
if(NLOHMANN_JSON_INCLUDE_DIR)
  message(STATUS "nlohmann/json found at ${NLOHMANN_JSON_INCLUDE_DIR}")
else()
  message(WARNING "nlohmann/json.hpp not found; JSON protocol support will be disabled")
endif()

# Boost: Asio (header-only) and program_options (CLI parsing for the server).
find_package(Boost QUIET COMPONENTS program_options)

# Qt5 is client-only and optional for the initial console/headless milestones.
# Cross-compiling: the code generators must be host programs (see
# cmake/mingw-ucrt64.cmake); Qt5's CMake files keep targets defined first.
if(CONF_HOST_QT_BIN)
  foreach(_tool moc uic rcc)
    if(NOT TARGET Qt5::${_tool})
      add_executable(Qt5::${_tool} IMPORTED)
      set_target_properties(Qt5::${_tool} PROPERTIES
        IMPORTED_LOCATION "${CONF_HOST_QT_BIN}/${_tool}")
    endif()
  endforeach()
endif()
find_package(Qt5 QUIET COMPONENTS Widgets)
if(Qt5_FOUND)
  message(STATUS "Qt5 Widgets found: ${Qt5_VERSION}")
else()
  message(WARNING "Qt5 Widgets not found; GUI client target will be skipped")
endif()

# GStreamer: core is required for media; webrtc/sdp/app/audio/video used per-target.
pkg_check_modules(GST_CORE REQUIRED IMPORTED_TARGET gstreamer-1.0)
pkg_check_modules(GST_APP IMPORTED_TARGET gstreamer-app-1.0)
pkg_check_modules(GST_AUDIO IMPORTED_TARGET gstreamer-audio-1.0)
pkg_check_modules(GST_VIDEO IMPORTED_TARGET gstreamer-video-1.0)
pkg_check_modules(GST_WEBRTC IMPORTED_TARGET gstreamer-webrtc-1.0)
pkg_check_modules(GST_SDP IMPORTED_TARGET gstreamer-sdp-1.0)

# XMPP chat client (Prosody server): libstrophe (C, OpenSSL).
pkg_check_modules(STROPHE REQUIRED IMPORTED_TARGET libstrophe)

# GIO (GDBus + Unix fd list): the Wayland screen-capture portal. GStreamer
# already depends on it; declared explicitly so the portal helper links it by
# name. gio-unix-2.0 adds GUnixFDList (the PipeWire fd from the portal).
# Unix only (the portal is a Linux desktop service; Windows captures with
# d3d11screencapturesrc).
if(NOT WIN32)
  pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-unix-2.0)
endif()

if(NOT GST_WEBRTC_FOUND)
  message(WARNING "gstreamer-webrtc-1.0 not found; media targets will be skipped")
endif()

# ---------------------------------------------------------------------------
# Per-client build configuration (compiled in; see architecture.md). These are
# non-secret deployment settings; override with -D on the cmake command line.
# ---------------------------------------------------------------------------
set(CONF_CLIENT_SERVER_IP "127.0.0.1" CACHE STRING "Server VPN IP")
set(CONF_CLIENT_PORT "8443" CACHE STRING "Server control port")
set(CONF_CLIENT_PIN "" CACHE STRING "Server SPKI SHA-256 pin (hex)")
set(CONF_CLIENT_NAME "console-client" CACHE STRING "Client display name")
set(CONF_CLIENT_CERT "" CACHE STRING "Client certificate (PEM) for mutual TLS (empty = ~/.config/conference/client.crt)")
set(CONF_CLIENT_KEY "" CACHE STRING "Client private key (PEM) for mutual TLS (empty = ~/.config/conference/client.key)")
set(CONF_CLIENT_AUDIO_SOURCE "" CACHE STRING "PulseAudio source device (empty = default); set to the module-echo-cancel source for AEC")
set(CONF_CLIENT_AUDIO_SINK "" CACHE STRING "PulseAudio sink device (empty = default); set to the module-echo-cancel sink for AEC")

# ---------------------------------------------------------------------------
# Subdirectories
# ---------------------------------------------------------------------------
enable_testing()
add_subdirectory(common)
if(NOT CONF_CLIENT_ONLY)
  add_subdirectory(admin)
  add_subdirectory(server)
endif()
add_subdirectory(client)
add_subdirectory(tests)   # client-only builds get the portable subset
