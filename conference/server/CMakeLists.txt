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

add_executable(conference-server main.cpp)
target_link_libraries(conference-server PRIVATE conference-server-lib)
