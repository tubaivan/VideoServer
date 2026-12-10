#!/usr/bin/env bash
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
#
# Runs the Windows build's tests under Wine (no Windows machine needed for
# the parts that do not touch audio/video devices).
#
# Usage: run_tests.sh [BUILD_DIR]      (default build-win)
# Env:   WIN_SYSROOT (default ~/win-sysroot), WINEPREFIX (default
#        ~/.wine-conference, created on first use)

set -uo pipefail
cd "$(dirname "$0")/../.."
BUILD="$(cd "${1:-build-win}" && pwd)"
SYSROOT="${WIN_SYSROOT:-$HOME/win-sysroot}"
export WINEPREFIX="${WINEPREFIX:-$HOME/.wine-conference}" WINEARCH=win64 WINEDEBUG=-all
[ -d "$WINEPREFIX/drive_c" ] || wineboot -i >/dev/null 2>&1

winpath() { echo "Z:${1//\//\\}"; }
export WINEPATH="$(winpath "$SYSROOT/ucrt64/bin")"
export GST_PLUGIN_SYSTEM_PATH="$(winpath "$SYSROOT/ucrt64/lib/gstreamer-1.0")"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$work"
pass=0 fail=0
for t in "$BUILD"/tests/*.exe; do
  name="$(basename "$t" .exe)"
  if out="$(timeout 300 wine "$t" 2>&1)"; then
    pass=$((pass + 1)); echo "PASS  $name"
  else
    fail=$((fail + 1)); echo "FAIL  $name"; echo "$out" | tail -n 15 | sed 's/^/      /'
  fi
done
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
