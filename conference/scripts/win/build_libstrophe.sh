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
# Cross-compiles libstrophe (XMPP, chat) for Windows into the sysroot made by
# fetch_sysroot.py; MSYS2 has no package for it.
#
# Usage: build_libstrophe.sh [SYSROOT]      (default ~/win-sysroot)
#
# Source: Debian's orig tarball of the same version the Linux build uses. Its
# SHA-256 is the one in Debian's signed source index (apt-get source
# --print-uris libstrophe), so the download is checked against a signed value.

set -euo pipefail

VERSION=0.14.0
SHA256=4988cccc966f5028300c8de8864c04e49e36853c92bdc92672b1fc717a4c9383
URL="https://deb.debian.org/debian/pool/main/libs/libstrophe/libstrophe_${VERSION}.orig.tar.xz"
HOST=x86_64-w64-mingw32ucrt

SYSROOT="${1:-${WIN_SYSROOT:-$HOME/win-sysroot}}"
PREFIX=/ucrt64
[ -d "$SYSROOT$PREFIX/include" ] || { echo "no sysroot at $SYSROOT (run fetch_sysroot.py)" >&2; exit 1; }

SRC_DIR="$SYSROOT/_src"
mkdir -p "$SRC_DIR"
TARBALL="$SRC_DIR/libstrophe_${VERSION}.orig.tar.xz"
if [ ! -e "$TARBALL" ]; then
  curl -sfL -o "$TARBALL.part" "$URL"
  mv "$TARBALL.part" "$TARBALL"
fi
echo "$SHA256  $TARBALL" | sha256sum -c --quiet - || { rm -f "$TARBALL"; echo "checksum mismatch" >&2; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
tar -C "$WORK" -xJf "$TARBALL"
cd "$WORK/libstrophe-$VERSION"

# 0.14.0 includes <netinet/in.h> unconditionally in two files (a Windows
# build regression); use Winsock there.
for f in src/conn.c src/resolver.c; do
  sed -i 's|^#include <netinet/in.h>$|#ifdef _WIN32\n#include <winsock2.h>\n#else\n#include <netinet/in.h>\n#endif|' "$f"
done
# ...and its Windows DNS fallback still calls sock_error() without the
# argument it gained; on Windows it is WSAGetLastError().
sed -i 's|if (sock_error() == WSAEWOULDBLOCK)|if (WSAGetLastError() == WSAEWOULDBLOCK)|' src/resolver.c

# The tarball comes without a generated configure script.
autoreconf -fi >/dev/null 2>&1

export PKG_CONFIG_LIBDIR="$SYSROOT$PREFIX/lib/pkgconfig:$SYSROOT$PREFIX/share/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
export PKG_CONFIG_PATH=""

./configure --host="$HOST" --prefix="$PREFIX" \
  --disable-static --enable-shared --disable-examples \
  CPPFLAGS="-I$SYSROOT$PREFIX/include" LDFLAGS="-L$SYSROOT$PREFIX/lib" \
  > "$WORK/configure.log" 2>&1 || { tail -n 30 "$WORK/configure.log" >&2; exit 1; }
make -j"$(nproc)" > "$WORK/make.log" 2>&1 || { tail -n 30 "$WORK/make.log" >&2; exit 1; }
make install DESTDIR="$SYSROOT" > /dev/null

echo "libstrophe $VERSION installed in $SYSROOT$PREFIX"
ls "$SYSROOT$PREFIX/bin" | grep -i strophe
