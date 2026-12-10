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

# Generate a self-signed TLS 1.3 server certificate and extract its SPKI
# SHA-256 pin (hex) for embedding into client builds.
#
# Key type: RSA-4096 (no elliptic curves; see docs/decisions.md). The server
# refuses EC keys and RSA keys under 3072 bits.
#
# Usage: ./gen_cert.sh [output-dir] [server-ip]
set -euo pipefail

# Usage: gen_cert.sh [out-dir] [ip[,ip...]]   (CERT_DAYS=N, default 365)
# The addresses go into subjectAltName. Clients check the key pin, not the
# name, so the addresses are informational.
OUT="${1:-certs}"
IP="${2:-127.0.0.1}"
DAYS="${CERT_DAYS:-365}"
case "$DAYS" in ''|*[!0-9]*) echo "invalid CERT_DAYS: $DAYS" >&2; exit 2 ;; esac
SAN=""
IFS=',' read -r -a _ips <<< "$IP"
for a in "${_ips[@]}"; do
  a="${a// /}"
  case "$a" in ''|*[!0-9a-fA-F:.]*) echo "invalid address: '$a'" >&2; exit 2 ;; esac
  SAN="${SAN:+$SAN,}IP:$a"
done
mkdir -p "$OUT"

KEY="$OUT/server.key"
CERT="$OUT/server.crt"
PIN="$OUT/server.pin"

openssl req -x509 -newkey rsa:4096 -sha384 \
  -keyout "$KEY" -out "$CERT" -days "$DAYS" -nodes \
  -subj "/CN=conference-server" \
  -addext "subjectAltName=${SAN}" \
  -addext "keyUsage=digitalSignature" \
  -addext "extendedKeyUsage=serverAuth" >/dev/null 2>&1

chmod 600 "$KEY"

openssl x509 -in "$CERT" -pubkey -noout \
  | openssl pkey -pubin -outform der \
  | openssl dgst -sha256 -binary \
  | od -An -v -tx1 \
  | tr -d ' \n' > "$PIN"

echo "key:  $KEY"
echo "cert: $CERT"
echo "pin:  $(cat "$PIN")"
