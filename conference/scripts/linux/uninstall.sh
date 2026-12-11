#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Ivan Stoev
#
# Removes the Conference client installed by install.sh. With --purge it also
# deletes your settings and certificate (~/.config/conference). The server,
# if this machine runs one, is not touched.

set -euo pipefail
ROOT="${CONF_INSTALL_ROOT:-}"
PREFIX="$ROOT/usr/local"
HOME_DIR="${ROOT:+$ROOT/home}"; HOME_DIR="${HOME_DIR:-$HOME}"
PURGE=0
[ "${1:-}" = --purge ] && PURGE=1

as_root() {
  if [ -n "$ROOT" ] || [ "$(id -u)" = 0 ]; then "$@"; else sudo "$@"; fi
}

as_root rm -f "$PREFIX/bin/conference-client-gui"
# server.pin is the client's; the server keeps its own in /var/lib/conference.
if [ ! -e "$PREFIX/bin/conference-server" ]; then
  as_root rm -f "$PREFIX/share/conference/server.pin" "$PREFIX/share/conference/schema.sql"
  as_root rmdir "$PREFIX/share/conference" 2>/dev/null || true
fi
rm -f "$HOME_DIR/.local/share/applications/conference.desktop"
echo "removed the client program and the menu entry"

if [ "$PURGE" = 1 ]; then
  rm -rf "$HOME_DIR/.config/conference"
  echo "removed $HOME_DIR/.config/conference (settings, certificate, key)"
else
  echo "kept $HOME_DIR/.config/conference (settings, certificate, key); --purge deletes it"
fi
