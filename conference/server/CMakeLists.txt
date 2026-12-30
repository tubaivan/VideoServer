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

add_library(conference-server-lib STATIC server.cpp room_manager.cpp session.cpp)
target_link_libraries(conference-server-lib PUBLIC conference-common)
target_include_directories(conference-server-lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Embed the web client so the WebSocket endpoint can serve it (single source of
# truth: web/index.html). Generates web_index.hpp in the build dir.
set(_web_src "${CMAKE_SOURCE_DIR}/web/index.html")
set(_web_hdr "${CMAKE_CURRENT_BINARY_DIR}/web_index.hpp")
# Re-run the configure step when the page changes (else a build keeps serving
# the old page).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_web_src}")
file(READ "${_web_src}" _web)
file(WRITE "${_web_hdr}"
     "// Generated from web/index.html by CMake — do not edit.\n"
     "#pragma once\n"
     "namespace conf {\n"
     "inline constexpr const char* kWebIndexHtml = R\"WEBCLIENT_HTML(\n"
     "${_web}"
     ")WEBCLIENT_HTML\";\n"
     "}  // namespace conf\n")
target_include_directories(conference-server-lib PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

add_executable(conference-server main.cpp)
target_link_libraries(conference-server PRIVATE conference-server-lib)
