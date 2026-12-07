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

# Generate a client identity for mutual TLS: a self-signed RSA-4096
# certificate + private key, and its SPKI SHA-256 pin. The server identifies
# the client by this pin (conference-admin <db> client add <name> <network> <crt>).
#
# Install on the client machine as ~/.config/conference/client.crt and
# ~/.config/conference/client.key (mode 0600), or point CONF_CLIENT_CERT /
# CONF_CLIENT_KEY at them. Only the .crt (or the pin) goes to the server; the
# .key never leaves the client.
#
# Usage: ./gen_client_cert.sh <client-name> [output-dir]
set -euo pipefail

NAME="${1:?usage: gen_client_cert.sh <client-name> [output-dir]}"
OUT="${2:-certs/clients}"
mkdir -p "$OUT"

KEY="$OUT/$NAME.key"
CERT="$OUT/$NAME.crt"
PIN="$OUT/$NAME.pin"

if [ -e "$KEY" ]; then
  echo "error: $KEY already exists (remove it to re-issue)" >&2
  exit 1
fi

( umask 077
  openssl req -x509 -newkey rsa:4096 -sha384 \
    -keyout "$KEY" -out "$CERT" -days 730 -nodes \
    -subj "/CN=$NAME" \
    -addext "keyUsage=digitalSignature" \
    -addext "extendedKeyUsage=clientAuth" >/dev/null 2>&1 )
chmod 644 "$CERT"   # public; only the .key is secret (0600)

openssl x509 -in "$CERT" -pubkey -noout \
  | openssl pkey -pubin -outform der \
  | openssl dgst -sha256 -binary \
  | od -An -v -tx1 \
  | tr -d ' \n' > "$PIN"

echo "key:  $KEY"
echo "cert: $CERT"
echo "pin:  $(cat "$PIN")"
