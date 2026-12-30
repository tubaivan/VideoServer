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

add_library(conference-common STATIC
  version.cpp
  sqlite.cpp
  schema.cpp
  validation.cpp
  password.cpp
  frame.cpp
  message.cpp
  tls.cpp
  tls_transport.cpp
  net.cpp
  socket_compat.cpp
  thread_pool.cpp
  settings.cpp
  async_tls.cpp
  media/gst_runtime.cpp
  media/webrtc_peer.cpp
  media/pcm_mixer.cpp
  media/room_compositor.cpp
  media/dtls_policy.cpp
)
if(NOT WIN32)  # Wayland screen capture (XDG Desktop Portal)
  target_sources(conference-common PRIVATE media/portal_capture.cpp)
endif()

target_include_directories(conference-common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(conference-common
  PUBLIC
    OpenSSL::SSL
    OpenSSL::Crypto
    SQLite::SQLite3
    Threads::Threads
)

if(NLOHMANN_JSON_INCLUDE_DIR)
  target_include_directories(conference-common PUBLIC ${NLOHMANN_JSON_INCLUDE_DIR})
  target_compile_definitions(conference-common PUBLIC CONF_HAS_NLOHMANN_JSON=1)
endif()

if(Boost_FOUND)
  target_include_directories(conference-common PUBLIC ${Boost_INCLUDE_DIRS})
  target_compile_definitions(conference-common PUBLIC CONF_HAS_BOOST=1)
endif()

if(TARGET Boost::program_options)
  target_link_libraries(conference-common PUBLIC Boost::program_options)
endif()

# GStreamer (required for the media layer: webrtcbin, sdp, appsink).
if(GST_WEBRTC_FOUND AND GST_SDP_FOUND)
  target_link_libraries(conference-common PUBLIC
    PkgConfig::GST_CORE
    PkgConfig::GST_APP
    PkgConfig::GST_WEBRTC
    PkgConfig::GST_SDP
    PkgConfig::GST_VIDEO)
  if(NOT WIN32)
    target_link_libraries(conference-common PUBLIC PkgConfig::GIO)
  endif()
endif()

# Media-plane DTLS policy (no elliptic curves): every executable that links
# conference-common exports SSL_CTX_set_cipher_list so GStreamer's dtls plugin
# binds to the hook in media/dtls_policy.cpp. dlsym needs libdl on older glibc.
if(WIN32)
  # Winsock (our sockets, Boost.Asio); Windows 10 APIs (WSAPoll, inet_pton).
  target_link_libraries(conference-common PUBLIC ws2_32 mswsock)
  target_compile_definitions(conference-common PUBLIC
    _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
if(NOT WIN32)
  target_link_libraries(conference-common PUBLIC ${CMAKE_DL_LIBS})
  target_link_options(conference-common INTERFACE
    "LINKER:--dynamic-list=${CMAKE_CURRENT_SOURCE_DIR}/media/dtls_policy.dynlist")
endif()
