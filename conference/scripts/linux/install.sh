#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Ivan Stoev
#
# Conference client for Linux (Debian/Ubuntu): install, or update an
# existing installation. Run it as your normal user; it asks for sudo.
#
#   ./install.sh                 with the bundle in this folder: install;
#                                without one: update this machine's client
#   ./install.sh BUNDLE.tar.gz   install with that client bundle
#   ./install.sh update          update (rebuild from this package; the
#                                settings and the certificate are kept)
#
# Other options go to src/scripts/install.sh (e.g. --name, --server-address,
# --yes, --jobs).

set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SETUP="$HERE/src/scripts/install.sh"
PIN="$(tr -d ' \r\n' < "$HERE/server.pin")"
INSTALLED_PIN_FILE="${CONF_INSTALL_ROOT:-}/usr/local/share/conference/server.pin"
export CONF_INSTALL_UPDATE_HINT="Update: unpack a newer package and run its ./install.sh"

die() { echo "error: $*" >&2; exit 1; }
bundle_pin() { tar -xzOf "$1" --wildcards '*server.pin' 2>/dev/null | tr -d ' \r\n'; }
is_bundle() { tar -tzf "$1" 2>/dev/null | grep -q 'bundle.conf$'; }

[[ "$PIN" =~ ^[0-9a-f]{64}$ ]] || die "$HERE/server.pin is missing or broken"

mode="" bundle=""
if [ $# -gt 0 ] && [[ "$1" != -* ]]; then
  if [ "$1" = update ]; then mode=update; else bundle="$1"; fi
  shift
fi

if [ -z "$mode" ] && [ -z "$bundle" ]; then
  found=()
  for f in "$HERE"/*.tar.gz; do
    [ -e "$f" ] && is_bundle "$f" && found+=("$f")
  done
  if [ ${#found[@]} -eq 1 ]; then bundle="${found[0]}"
  elif [ ${#found[@]} -gt 1 ]; then die "several bundles here; give one: ./install.sh BUNDLE.tar.gz"
  elif [ -r "$INSTALLED_PIN_FILE" ]; then mode=update
  else die "no client bundle: put it next to install.sh or run ./install.sh BUNDLE.tar.gz"
  fi
fi

if [ -n "$bundle" ]; then
  [ -r "$bundle" ] || die "cannot read $bundle"
  is_bundle "$bundle" || die "$bundle is not a client bundle"
  [ "$(bundle_pin "$bundle")" = "$PIN" ] \
    || die "$bundle is for another server than this package (server.pin differs)"
  exec "$SETUP" client "$bundle" "$@"
fi

installed="$(tr -d ' \r\n' < "$INSTALLED_PIN_FILE" 2>/dev/null || true)"
[ -n "$installed" ] || die "no client installed here: install with a bundle first"
[ "$installed" = "$PIN" ] \
  || die "the installed client is for another server; install with a bundle for this one"
echo "Updating the installed client from $(head -n 1 "$HERE/VERSION" 2>/dev/null || echo this package)"
exec "$SETUP" update "$@"
