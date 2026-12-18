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

add_library(conference-client-lib STATIC client.cpp client_settings.cpp
  chat_client.cpp)
target_link_libraries(conference-client-lib PUBLIC conference-common
  PkgConfig::STROPHE)
target_include_directories(conference-client-lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(conference-client main.cpp)
target_link_libraries(conference-client PRIVATE conference-client-lib)
target_compile_definitions(conference-client PRIVATE
  CONF_CLIENT_SERVER_IP="${CONF_CLIENT_SERVER_IP}"
  CONF_CLIENT_PORT="${CONF_CLIENT_PORT}"
  CONF_CLIENT_PIN="${CONF_CLIENT_PIN}"
  CONF_CLIENT_NAME="${CONF_CLIENT_NAME}"
  CONF_CLIENT_CERT="${CONF_CLIENT_CERT}"
  CONF_CLIENT_KEY="${CONF_CLIENT_KEY}"
  CONF_CLIENT_AUDIO_SOURCE="${CONF_CLIENT_AUDIO_SOURCE}"
  CONF_CLIENT_AUDIO_SINK="${CONF_CLIENT_AUDIO_SINK}")

# Qt5 GUI client (M5). Optional; skipped when Qt5 Widgets is unavailable.
if(Qt5_FOUND)
  add_executable(conference-client-gui gui_main.cpp gui_client.cpp)
  set_target_properties(conference-client-gui PROPERTIES AUTOMOC ON)
  if(WIN32)
    # A normal Windows program (no console window); it logs to a file.
    set_target_properties(conference-client-gui PROPERTIES WIN32_EXECUTABLE ON)
    target_link_libraries(conference-client-gui PRIVATE shell32)  # CommandLineToArgvW
  endif()
  target_link_libraries(conference-client-gui PRIVATE
    conference-client-lib
    Qt5::Widgets)
  target_compile_definitions(conference-client-gui PRIVATE
    CONF_CLIENT_SERVER_IP="${CONF_CLIENT_SERVER_IP}"
    CONF_CLIENT_PORT="${CONF_CLIENT_PORT}"
    CONF_CLIENT_PIN="${CONF_CLIENT_PIN}"
    CONF_CLIENT_NAME="${CONF_CLIENT_NAME}"
    CONF_CLIENT_CERT="${CONF_CLIENT_CERT}"
    CONF_CLIENT_KEY="${CONF_CLIENT_KEY}"
    CONF_CLIENT_AUDIO_SOURCE="${CONF_CLIENT_AUDIO_SOURCE}"
    CONF_CLIENT_AUDIO_SINK="${CONF_CLIENT_AUDIO_SINK}")
endif()
