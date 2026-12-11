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

# Cross-compiling the Windows client on Linux (Debian: g++-mingw-w64-ucrt64)
# against the MSYS2 UCRT64 libraries unpacked by scripts/win/fetch_sysroot.py.
#
#   cmake -S . -B build-win -G Ninja \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-ucrt64.cmake \
#     -DCONF_CLIENT_PIN=<server pin>
#
# The sysroot is ~/win-sysroot, or WIN_SYSROOT (cache variable or environment).

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(_triple x86_64-w64-mingw32ucrt)
set(CMAKE_C_COMPILER ${_triple}-gcc)
set(CMAKE_CXX_COMPILER ${_triple}-g++)
set(CMAKE_RC_COMPILER ${_triple}-windres)

if(NOT WIN_SYSROOT)
  if(DEFINED ENV{WIN_SYSROOT})
    set(WIN_SYSROOT "$ENV{WIN_SYSROOT}")
  else()
    set(WIN_SYSROOT "$ENV{HOME}/win-sysroot")
  endif()
endif()
set(WIN_SYSROOT "${WIN_SYSROOT}" CACHE PATH "Windows sysroot (fetch_sysroot.py)")
set(WIN_PREFIX "${WIN_SYSROOT}/ucrt64")
if(NOT EXISTS "${WIN_PREFIX}/include")
  message(FATAL_ERROR "No Windows sysroot at ${WIN_SYSROOT}: run scripts/win/fetch_sysroot.py")
endif()

# Libraries, headers and CMake packages only from the sysroot; programs
# (moc, pkg-config, ...) from the host.
set(CMAKE_FIND_ROOT_PATH "${WIN_PREFIX}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# pkg-config: only the sysroot's .pc files. --define-prefix takes the prefix
# from each file's location (WIN_SYSROOT/ucrt64); PKG_CONFIG_SYSROOT_DIR does
# not work with MSYS2's OpenSSL files ("prefix=${prefix}").
set(PKG_CONFIG_EXECUTABLE /usr/bin/pkg-config CACHE FILEPATH "")
set(PKG_CONFIG_ARGN --define-prefix CACHE STRING "")
set(ENV{PKG_CONFIG_LIBDIR} "${WIN_PREFIX}/lib/pkgconfig:${WIN_PREFIX}/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")
unset(ENV{PKG_CONFIG_SYSROOT_DIR})

# Qt's code generators must run on the host: use the Linux Qt 5.15 tools
# (qtbase5-dev-tools); the MSYS2 ones are Windows executables. Read by
# CMakeLists.txt before find_package(Qt5).
set(CONF_HOST_QT_BIN /usr/lib/qt5/bin CACHE PATH "Host Qt 5 tools (moc, uic, rcc)")

# Our code is compiled with Debian's GCC 14, the MSYS2 DLLs with a newer GCC,
# and libstdc++'s internals differ between them: with MSYS2's
# libstdc++-6.dll, std::promise::set_value aborts (std::call_once). Link our
# own libstdc++/libgcc statically; Qt and the other MSYS2 DLLs keep theirs.
# Only Qt and C types cross between them, never std:: objects.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static-libstdc++ -static-libgcc")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-static-libstdc++ -static-libgcc")
