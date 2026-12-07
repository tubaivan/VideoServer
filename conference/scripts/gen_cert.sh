#!/usr/bin/env bash
# Generate a self-signed TLS 1.3 server certificate and extract its SPKI
# SHA-256 pin (hex) for embedding into client builds.
#
# Key type: RSA-4096 (no elliptic curves; see docs/decisions.md). The server
# refuses EC keys and RSA keys under 3072 bits.
#
# Usage: ./gen_cert.sh [output-dir] [server-ip]
set -euo pipefail

OUT="${1:-certs}"
IP="${2:-127.0.0.1}"
mkdir -p "$OUT"

KEY="$OUT/server.key"
CERT="$OUT/server.crt"
PIN="$OUT/server.pin"

openssl req -x509 -newkey rsa:4096 -sha384 \
  -keyout "$KEY" -out "$CERT" -days 365 -nodes \
  -subj "/CN=conference-server" \
  -addext "subjectAltName=IP:${IP}" \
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
