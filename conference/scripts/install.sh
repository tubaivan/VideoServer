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
# Usage:
#   scripts/install.sh server [options]       conference server + chat (Prosody)
#                                             [+ a client on this machine]
#   scripts/install.sh client BUNDLE [opts]   a client machine, from a bundle
#                                             made by 'server' or 'add-client'
#   scripts/install.sh add-client NAME [opts] one more client certificate +
#                                             bundle (on the server)
#   scripts/install.sh update [options]       rebuild, reinstall, migrate the
#                                             database, restart (after git pull)
#   scripts/install.sh web-user NAME          a web login (name + password) for
#                                             the browser; again = new password
#   scripts/install.sh web-link [CLIENT]      a browser link with a fresh web
#                                             token (on the server; --ttl)
#
# Run it as your normal user from the repository; it asks for sudo when it
# needs it. It asks its questions interactively; every answer can also be given
# as an option (then it does not ask), and --yes takes the defaults.
#
# Options:
#   --listen IP[,IP...]     addresses the server and the chat listen on
#   --networks NET[,NET]    client networks allowed to connect (CIDR)
#   --local-client          also install the client on this machine
#   --no-local-client
#   --client-name NAME      certificate name (default: clients); with 'server'
#   --name NAME             your display name in client.conf
#   --server-address IP     address clients use to reach the server
#   --chat-domain DOMAIN    chat domain (default conference.lan)
#   --no-chat               do not install Prosody
#   --web / --no-web        the web client (browser: audio + chat) on
#                           https://<server address>:<web port>/
#   --web-port PORT         its port (default 8444)
#   --ttl SECONDS           web-link: how long the token is valid (default 1 day)
#   --client NAME           web-user: the client certificate it belongs to
#                           (its networks apply; default: the one from 'server')
#   --rooms LIST            rooms to create on a new database (default general)
#   --firewall / --no-firewall   add ufw rules for the client networks
#   --import / --no-import  take over certs/ + db of a manual setup (keeps
#                           the server pin, so existing clients keep working)
#   --yes                   do not ask; take the defaults
#   --jobs N                parallel build jobs
#
# Layout:
#   /usr/local/bin/conference-{server,admin,client-gui}
#   /usr/local/share/conference/   schema.sql, server.pin (client machines)
#   /var/lib/conference/           server key + certificate, db.sqlite,
#                                  clients/, install.conf (owner: conference)
#   ~/.config/conference/          client.conf + the client certificate
#   conference-server.service      systemd, runs as user 'conference'
#
# Testing hooks (not for production): CONF_INSTALL_NO_SYSTEM=1 skips apt,
# sudo, the system user, systemd, Prosody and ufw and installs under
# CONF_INSTALL_ROOT (prefix, data dir and HOME). CONF_INSTALL_BUILD_DIR
# overrides the build directory. CONF_INSTALL_UPDATE_HINT replaces the
# "after git pull" hint (the Linux client package sets it).

set -euo pipefail
umask 022

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$(cd "$SCRIPT_DIR/.." && pwd)"          # .../conference

# --- testing hooks / layout -------------------------------------------------
NO_SYSTEM="${CONF_INSTALL_NO_SYSTEM:-0}"
ROOT="${CONF_INSTALL_ROOT:-}"
if [ "$NO_SYSTEM" = 1 ] && [ -z "$ROOT" ]; then
  echo "CONF_INSTALL_NO_SYSTEM=1 needs CONF_INSTALL_ROOT" >&2; exit 2
fi
PREFIX="$ROOT/usr/local"
BIN_DIR="$PREFIX/bin"
SHARE_DIR="$PREFIX/share/conference"
DATA_DIR="$ROOT/var/lib/conference"
DB="$DATA_DIR/db.sqlite"
STATE="$DATA_DIR/install.conf"
SERVICE_USER="conference"
UNIT="/etc/systemd/system/conference-server.service"
BUILD_DIR="${CONF_INSTALL_BUILD_DIR:-$SRC/build}"
USER_HOME="${ROOT:+$ROOT/home}"
USER_HOME="${USER_HOME:-$HOME}"
CLIENT_CONF_DIR="$USER_HOME/.config/conference"
CONTROL_PORT=8443
XMPP_PORT=5222
# Prosody's XMPP-over-WebSocket listener for the web chat: 127.0.0.1 only
# (conference-server forwards to it; xmpp_ws_port in the database).
XMPP_WS_PORT=5280

# --- options ----------------------------------------------------------------
CMD="${1:-}"
[ $# -gt 0 ] && shift
ARG=""
OPT_LISTEN="" OPT_NETWORKS="" OPT_LOCAL="" OPT_CLIENT_NAME="" OPT_NAME=""
OPT_SERVER_ADDR="" OPT_DOMAIN="" OPT_CHAT="" OPT_ROOMS="" OPT_FIREWALL=""
OPT_IMPORT="" OPT_WEB="" OPT_WEB_PORT="" OPT_TTL="" OPT_CLIENT=""
YES=0 JOBS=""

usage() {
  sed -n '/^# Usage:/,/^# Testing hooks/p' "$0" | sed 's/^# \{0,1\}//' | head -n -1
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --listen) OPT_LISTEN="$2"; shift 2 ;;
    --networks) OPT_NETWORKS="$2"; shift 2 ;;
    --local-client) OPT_LOCAL=yes; shift ;;
    --no-local-client) OPT_LOCAL=no; shift ;;
    --client-name) OPT_CLIENT_NAME="$2"; shift 2 ;;
    --name) OPT_NAME="$2"; shift 2 ;;
    --server-address) OPT_SERVER_ADDR="$2"; shift 2 ;;
    --chat-domain) OPT_DOMAIN="$2"; shift 2 ;;
    --no-chat) OPT_CHAT=no; shift ;;
    --rooms) OPT_ROOMS="$2"; shift 2 ;;
    --firewall) OPT_FIREWALL=yes; shift ;;
    --no-firewall) OPT_FIREWALL=no; shift ;;
    --import) OPT_IMPORT=yes; shift ;;
    --web) OPT_WEB=yes; shift ;;
    --no-web) OPT_WEB=no; shift ;;
    --web-port) OPT_WEB_PORT="$2"; shift 2 ;;
    --ttl) OPT_TTL="$2"; shift 2 ;;
    --client) OPT_CLIENT="$2"; shift 2 ;;
    --no-import) OPT_IMPORT=no; shift ;;
    --yes|-y) YES=1; shift ;;
    --jobs) JOBS="$2"; shift 2 ;;
    -h|--help) usage ;;
    -*) echo "unknown option: $1" >&2; usage ;;
    *) [ -z "$ARG" ] || usage; ARG="$1"; shift ;;
  esac
done

# --- output and questions ---------------------------------------------------
if [ -t 1 ]; then B=$'\e[1m'; G=$'\e[32m'; Y=$'\e[33m'; R=$'\e[31m'; N=$'\e[0m'
else B="" G="" Y="" R="" N=""; fi
step() { echo; echo "${B}==> $*${N}"; }
info() { echo "    $*"; }
ok()   { echo "    ${G}$*${N}"; }
warn() { echo "    ${Y}warning:${N} $*" >&2; }
die()  { echo "${R}error:${N} $*" >&2; exit 1; }

# ask VAR "question" "default" — keeps an answer given by option (non-empty).
ask() {
  local __var="$1" __q="$2" __def="${3:-}" __ans
  if [ -n "${!__var:-}" ]; then return; fi
  if [ "$YES" = 1 ] || [ ! -t 0 ]; then
    printf -v "$__var" '%s' "$__def"; return
  fi
  read -r -p "    $__q${__def:+ [$__def]}: " __ans || true
  printf -v "$__var" '%s' "${__ans:-$__def}"
}
# ask_yn VAR "question" y|n
ask_yn() {
  local __var="$1" __q="$2" __def="$3" __ans
  if [ -n "${!__var:-}" ]; then return; fi
  if [ "$YES" = 1 ] || [ ! -t 0 ]; then
    [ "$__def" = y ] && printf -v "$__var" yes || printf -v "$__var" no; return
  fi
  local hint="[Y/n]"; [ "$__def" = n ] && hint="[y/N]"
  while :; do
    read -r -p "    $__q $hint: " __ans || true
    __ans="${__ans:-$__def}"
    case "$__ans" in
      [yY]*|[дД]*) printf -v "$__var" yes; return ;;
      [nN]*|[нН]*) printf -v "$__var" no; return ;;
    esac
  done
}

# --- privileges ---------------------------------------------------------------
if [ "$NO_SYSTEM" != 1 ] && [ "$(id -u)" = 0 ] && [ -n "${SUDO_USER:-}" ]; then
  die "run it as your normal user, without sudo (it asks for sudo itself,
       and the build and the client configuration belong to you)"
fi
as_root() {
  if [ "$NO_SYSTEM" = 1 ] || [ "$(id -u)" = 0 ]; then "$@"; else sudo "$@"; fi
}
# Run as the service user (owner of the data directory).
as_service() {
  if [ "$NO_SYSTEM" = 1 ]; then "$@"
  elif [ "$(id -u)" = 0 ]; then runuser -u "$SERVICE_USER" -- "$@"
  else sudo -u "$SERVICE_USER" "$@"; fi
}
admin() { as_service "$BIN_DIR/conference-admin" "$DB" "$@"; }

# --- state (answers of earlier runs; key=value, never sourced) -------------
state_get() {
  as_root test -e "$STATE" || return 0
  as_root sed -n "s/^$1=//p" "$STATE" | tail -n 1
}
state_write() {   # state_write key=value ...
  local tmp; tmp="$(mktemp)"
  { echo "# written by scripts/install.sh; read as defaults by later runs"
    for kv in "$@"; do echo "$kv"; done; } > "$tmp"
  as_root install -m 640 "$tmp" "$STATE"
  [ "$NO_SYSTEM" = 1 ] || as_root chown "root:$SERVICE_USER" "$STATE"
  rm -f "$tmp"
}

# --- validation helpers -------------------------------------------------------
valid_ipv4() {
  local ip="$1" IFS=. a
  [[ "$ip" =~ ^[0-9]{1,3}(\.[0-9]{1,3}){3}$ ]] || return 1
  read -r -a a <<< "$ip"
  for o in "${a[@]}"; do [ "$o" -le 255 ] && [[ "$o" =~ ^(0|[1-9][0-9]*)$ ]] || return 1; done
}
valid_ip_list() {
  local IFS=, x
  [ -n "$1" ] || return 1
  for x in $1; do x="${x// /}"; valid_ipv4 "$x" || return 1; done
}
valid_name() { [[ "$1" =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$ ]]; }
valid_domain() { [[ "$1" =~ ^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?(\.[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?)+$ ]]; }
trim_list() { echo "$1" | tr -d ' \t'; }
# The non-loopback entries of a comma-separated address list (may be empty).
non_loopback() { echo "$1" | tr ',' '\n' | { grep -v '^127\.' || true; } | paste -sd, -; }

# "10.10.0.5/24" -> "10.10.0.0/24"
network_of() {
  local ip="${1%/*}" p="${1#*/}" a b c d n m
  IFS=. read -r a b c d <<< "$ip"
  n=$(( (a << 24) | (b << 16) | (c << 8) | d ))
  if [ "$p" -eq 0 ]; then m=0; else m=$(( (0xFFFFFFFF << (32 - p)) & 0xFFFFFFFF )); fi
  n=$(( n & m ))
  echo "$(( (n >> 24) & 255 )).$(( (n >> 16) & 255 )).$(( (n >> 8) & 255 )).$(( n & 255 ))/$p"
}

# Local IPv4 addresses (not loopback): lines "ifname addr/prefix".
local_addresses() {
  ip -o -4 addr show 2>/dev/null | awk '$2 != "lo" { print $2, $4 }'
}

# --- packages -----------------------------------------------------------------
PKG_BUILD=(git build-essential cmake ninja-build pkg-config libssl-dev
  libsqlite3-dev nlohmann-json3-dev libboost-dev libboost-program-options-dev
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
  libgstreamer-plugins-bad1.0-dev libstrophe-dev openssl)
PKG_MEDIA=(gstreamer1.0-plugins-base gstreamer1.0-plugins-good
  gstreamer1.0-plugins-bad gstreamer1.0-nice gstreamer1.0-tools)
PKG_SERVER=(sqlite3 fonts-dejavu-core)
PKG_CHAT=(prosody)
PKG_CLIENT=(qtbase5-dev gstreamer1.0-pulseaudio gstreamer1.0-libav
  pulseaudio-utils)

install_packages() {
  [ "$NO_SYSTEM" = 1 ] && { info "(test mode: packages not installed)"; return; }
  command -v apt-get >/dev/null || die "apt-get not found: this script supports Debian/Ubuntu"
  local missing=() p
  for p in "$@"; do
    dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q "install ok installed" || missing+=("$p")
  done
  if [ ${#missing[@]} -eq 0 ]; then ok "all packages present"; return; fi
  info "installing: ${missing[*]}"
  as_root apt-get update -qq
  as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq "${missing[@]}"
}

# --- build ----------------------------------------------------------------------
# build PIN target...
build() {
  local pin="$1"; shift
  local jobs="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
  info "configuring in $BUILD_DIR"
  local gen=(-G Ninja)
  [ -e "$BUILD_DIR/CMakeCache.txt" ] && gen=()   # keep its generator
  mkdir -p "$BUILD_DIR"
  cmake -S "$SRC" -B "$BUILD_DIR" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
    -DCONF_CLIENT_PIN="$pin" > "$BUILD_DIR/install-configure.log" 2>&1 \
    || { tail -n 30 "$BUILD_DIR/install-configure.log" >&2; die "cmake configure failed (log: $BUILD_DIR/install-configure.log)"; }
  info "building $* (this takes a few minutes the first time)"
  cmake --build "$BUILD_DIR" -j "$jobs" --target "$@" > "$BUILD_DIR/install-build.log" 2>&1 \
    || { tail -n 30 "$BUILD_DIR/install-build.log" >&2; die "build failed (log: $BUILD_DIR/install-build.log)"; }
  ok "built"
}

install_binaries() {   # install_binaries target...
  as_root install -d -m 755 "$BIN_DIR" "$SHARE_DIR"
  local t path
  for t in "$@"; do
    case "$t" in
      conference-server) path="$BUILD_DIR/server/$t" ;;
      conference-admin) path="$BUILD_DIR/admin/$t" ;;
      conference-client-gui) path="$BUILD_DIR/client/$t" ;;
      *) die "unknown target $t" ;;
    esac
    as_root install -m 755 "$path" "$BIN_DIR/$t"
    ok "installed $BIN_DIR/$t"
  done
  as_root install -m 644 "$SRC/database/schema.sql" "$SHARE_DIR/schema.sql"
}

pin_of_cert() {
  openssl x509 -in "$1" -pubkey -noout | openssl pkey -pubin -outform der \
    | openssl dgst -sha256 -binary | od -An -v -tx1 | tr -d ' \n'
}

# --- client configuration (this user's ~/.config/conference) ----------------
# write_client_config server_addr crt key display_name
write_client_config() {
  local addr="$1" crt="$2" key="$3" name="$4" conf="$CLIENT_CONF_DIR/client.conf"
  mkdir -p "$CLIENT_CONF_DIR"; chmod 700 "$CLIENT_CONF_DIR"
  install -m 644 "$crt" "$CLIENT_CONF_DIR/$(basename "$crt")"
  install -m 600 "$key" "$CLIENT_CONF_DIR/$(basename "$key")"
  if [ -e "$conf" ]; then
    # Keep the user's settings (levels, devices, camera); update the rest.
    local tmp; tmp="$(mktemp)"
    grep -vE '^[[:space:]]*(server_ip|port|cert|key|name)[[:space:]]*=' "$conf" > "$tmp" || true
    { echo "server_ip = $addr"; echo "port      = $CONTROL_PORT"
      echo "name      = $name"; echo "cert      = $(basename "$crt")"
      echo "key       = $(basename "$key")"; cat "$tmp"; } > "$conf"
    rm -f "$tmp"
    ok "updated $conf (other settings kept)"
  else
    cat > "$conf" <<EOF
# Conference client settings (see docs/server-setup.md, section 9).
server_ip = $addr
port      = $CONTROL_PORT
name      = $name
cert      = $(basename "$crt")
key       = $(basename "$key")
EOF
    ok "wrote $conf"
  fi
  chmod 600 "$conf"
}

# The display name in an existing client.conf (empty if none).
current_client_name() {
  [ -r "$CLIENT_CONF_DIR/client.conf" ] || return 0
  sed -n 's/^[[:space:]]*name[[:space:]]*=[[:space:]]*//p' "$CLIENT_CONF_DIR/client.conf" | tail -n 1
}

install_desktop_entry() {
  local dir="$USER_HOME/.local/share/applications"
  mkdir -p "$dir"
  cat > "$dir/conference.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Conference
Comment=Internal audio/video conference and chat
Exec=$BIN_DIR/conference-client-gui
Icon=camera-web
Terminal=false
Categories=Network;AudioVideo;
EOF
  ok "menu entry: $dir/conference.desktop"
}

# --- client certificates and bundles (server) ---------------------------------
# issue_client NAME NETWORKS SERVER_ADDRS -> bundle path in $BUNDLE_OUT
issue_client() {
  local name="$1" nets="$2" addrs="$3" tmp
  tmp="$(mktemp -d)"; chmod 700 "$tmp"
  if as_root test -e "$DATA_DIR/clients/$name.key"; then
    info "client certificate '$name' exists: reusing it"
    as_root cat "$DATA_DIR/clients/$name.crt" > "$tmp/$name.crt"
    ( umask 077; as_root cat "$DATA_DIR/clients/$name.key" > "$tmp/$name.key" )
  else
    "$SRC/scripts/gen_client_cert.sh" "$name" "$tmp" >/dev/null
    as_root install -d -m 750 "$DATA_DIR/clients"
    as_root install -m 644 "$tmp/$name.crt" "$DATA_DIR/clients/$name.crt"
    as_root install -m 600 "$tmp/$name.key" "$DATA_DIR/clients/$name.key"
    as_root install -m 644 "$tmp/$name.pin" "$DATA_DIR/clients/$name.pin" 2>/dev/null || true
    [ "$NO_SYSTEM" = 1 ] || as_root chown -R "$SERVICE_USER:$SERVICE_USER" "$DATA_DIR/clients"
    ok "issued client certificate '$name'"
  fi
  local pin; pin="$(pin_of_cert "$tmp/$name.crt")"
  local listed; listed="$(admin client list 2>/dev/null || true)"
  if [[ "$listed" == *"$pin"* ]]; then
    admin client set-network "$pin" "$nets" >/dev/null
    ok "client '$name' allowed from: $nets"
  else
    admin client add "$nets" "$pin" >/dev/null
    ok "client '$name' added, allowed from: $nets"
  fi
  # Bundle: everything a client machine needs (contains the private key).
  local b="$tmp/bundle"
  mkdir -p "$b"
  cp "$tmp/$name.crt" "$tmp/$name.key" "$b/"
  as_root cat "$DATA_DIR/server.pin" > "$b/server.pin"
  { echo "name=$name"; echo "server_addresses=$addrs"; echo "port=$CONTROL_PORT"; } > "$b/bundle.conf"
  mkdir -p "$USER_HOME/conference-bundles"; chmod 700 "$USER_HOME/conference-bundles"
  BUNDLE_OUT="$USER_HOME/conference-bundles/$name.tar.gz"
  ( umask 077; tar -C "$b" -czf "$BUNDLE_OUT" . )
  chmod 600 "$BUNDLE_OUT"
  rm -rf "$tmp"
}

# --- service ------------------------------------------------------------------
write_unit() {
  [ "$NO_SYSTEM" = 1 ] && { info "(test mode: no systemd unit)"; return; }
  local tmp; tmp="$(mktemp)"
  cat > "$tmp" <<EOF
# Written by scripts/install.sh
[Unit]
Description=Conference server
After=network-online.target prosody.service
Wants=network-online.target
RequiresMountsFor=$DATA_DIR

[Service]
User=$SERVICE_USER
Group=$SERVICE_USER
Environment=HOME=$DATA_DIR
WorkingDirectory=$DATA_DIR
ExecStart=$BIN_DIR/conference-server --db $DB --verbose
Restart=on-failure
RestartSec=3
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
ReadWritePaths=$DATA_DIR

[Install]
WantedBy=multi-user.target
EOF
  as_root install -m 644 "$tmp" "$UNIT"
  rm -f "$tmp"
  as_root systemctl daemon-reload
}

restart_server() {
  [ "$NO_SYSTEM" = 1 ] && { info "(test mode: start it with: $BIN_DIR/conference-server --db $DB --verbose)"; return; }
  as_root systemctl enable conference-server >/dev/null 2>&1
  local since i line
  since="$(date '+%Y-%m-%d %H:%M:%S')"
  as_root systemctl restart conference-server
  for i in $(seq 1 30); do
    line="$(as_root journalctl -u conference-server --since "$since" --no-pager -o cat 2>/dev/null | grep 'listening on' | tail -n 1 || true)"
    if [ -n "$line" ]; then ok "$line"; return; fi
    sleep 0.5
  done
  as_root systemctl --no-pager status conference-server | tail -n 15 >&2 || true
  die "conference-server did not start (journalctl -u conference-server)"
}

# --- chat (Prosody) -----------------------------------------------------------
setup_prosody() {   # setup_prosody LISTEN DOMAIN WEB(yes|no)
  local listen="$1" domain="$2" web="${3:-no}" http_port=0
  [ "$web" = yes ] && http_port="$XMPP_WS_PORT"
  [ "$NO_SYSTEM" = 1 ] && { info "(test mode: Prosody not configured)"; return; }
  as_root install -d -m 755 /etc/prosody/certs
  as_root install -o root -g prosody -m 640 "$DATA_DIR/server.crt" /etc/prosody/certs/conference.crt
  as_root install -o root -g prosody -m 640 "$DATA_DIR/server.key" /etc/prosody/certs/conference.key
  as_root "$SRC/scripts/gen_prosody_config.sh" --system \
    --out /etc/prosody/conf.d/conference.cfg.lua \
    --cert /etc/prosody/certs/conference.crt --key /etc/prosody/certs/conference.key \
    --data /var/lib/prosody --domain "$domain" --interfaces "$listen" \
    --http-port "$http_port" >/dev/null
  as_root prosodyctl check config >/dev/null 2>&1 || warn "prosodyctl check config reported problems (sudo prosodyctl check config)"
  as_root systemctl enable prosody >/dev/null 2>&1
  as_root systemctl restart prosody
  ok "chat: $domain on ${listen//,/, } port $XMPP_PORT"
  [ "$web" = yes ] && ok "chat for the web client: 127.0.0.1:$XMPP_WS_PORT (local only)"
  return 0
}

# --- firewall -----------------------------------------------------------------
setup_firewall() {   # setup_firewall NETS CHAT(yes|no) [WEB_PORT]
  local nets="$1" chat="$2" web_port="${3:-}" n IFS=,
  if [ "$NO_SYSTEM" = 1 ]; then info "(test mode: no firewall rules)"; return; fi
  if ! command -v ufw >/dev/null || ! as_root ufw status 2>/dev/null | grep -q "Status: active"; then
    info "ufw is not active: no rules added. If you use another firewall, allow from"
    info "the client networks: tcp $CONTROL_PORT$([ "$chat" = yes ] && echo ", tcp $XMPP_PORT")$([ -n "$web_port" ] && echo ", tcp $web_port (web)") and udp (WebRTC media)."
    return
  fi
  for n in $nets; do
    case "$n" in 127.*) continue ;; esac
    as_root ufw allow from "$n" to any port "$CONTROL_PORT" proto tcp >/dev/null
    [ "$chat" = yes ] && as_root ufw allow from "$n" to any port "$XMPP_PORT" proto tcp >/dev/null
    [ -n "$web_port" ] && as_root ufw allow from "$n" to any port "$web_port" proto tcp >/dev/null
    as_root ufw allow from "$n" proto udp >/dev/null
    ok "ufw: allowed $n (tcp $CONTROL_PORT$([ "$chat" = yes ] && echo ", $XMPP_PORT")$([ -n "$web_port" ] && echo ", $web_port"), udp)"
  done
}

# ==============================================================================
cmd_server() {
  echo "${B}Conference server installation${N}"
  [ "$NO_SYSTEM" = 1 ] && warn "test mode: installing under $ROOT"

  # Earlier answers are the defaults now.
  local prev_listen prev_nets prev_domain prev_chat prev_local prev_client prev_addr
  prev_listen="$(state_get listen)"; prev_nets="$(state_get networks)"
  prev_domain="$(state_get chat_domain)"; prev_chat="$(state_get chat)"
  prev_local="$(state_get local_client)"; prev_client="$(state_get client_name)"
  prev_addr="$(state_get server_address)"
  local prev_web prev_web_port
  prev_web="$(state_get web)"; prev_web_port="$(state_get web_port)"

  # ---- 1. networks
  step "Networks"
  local addrs=() line i=0 default_sel=""
  while read -r line; do [ -n "$line" ] && addrs+=("$line"); done < <(local_addresses)
  local LISTEN="$OPT_LISTEN"
  if [ -z "$LISTEN" ]; then
    [ ${#addrs[@]} -gt 0 ] || die "no IPv4 address found (ip -4 addr); give --listen"
    info "Addresses of this machine:"
    for line in "${addrs[@]}"; do
      i=$((i + 1)); info "  $i) ${line#* }  (${line%% *})"
    done
    info "The server and the chat listen only on the ones you choose (plus"
    info "127.0.0.1 if a client runs on this machine). Never choose a public address:"
    info "the chat login is anonymous."
    if [ -n "$prev_listen" ]; then
      info "Last time: $prev_listen"
    fi
    local sel=""
    ask sel "Numbers to listen on (comma-separated, or 'all')" "${prev_listen:+keep}"
    [ -n "$sel" ] || sel=all
    if [ "$sel" = keep ]; then
      LISTEN="$(non_loopback "$prev_listen")"
    elif [ "$sel" = all ]; then
      LISTEN="$(for line in "${addrs[@]}"; do a="${line#* }"; echo "${a%/*}"; done | paste -sd, -)"
    else
      local IFS_=$IFS n; IFS=,; LISTEN=""
      for n in $sel; do
        n="${n// /}"
        [[ "$n" =~ ^[0-9]+$ ]] && [ "$n" -ge 1 ] && [ "$n" -le ${#addrs[@]} ] || { IFS=$IFS_; die "no address number $n"; }
        line="${addrs[$((n - 1))]}"; a="${line#* }"
        LISTEN="${LISTEN:+$LISTEN,}${a%/*}"
      done
      IFS=$IFS_
    fi
  fi
  LISTEN="$(trim_list "$LISTEN")"
  valid_ip_list "$LISTEN" || die "invalid listen addresses: '$LISTEN' (IPv4, comma-separated)"

  local LOCAL="$OPT_LOCAL"
  local local_def=n; [ "$prev_local" = yes ] && local_def=y
  ask_yn LOCAL "Also install the client on this machine (connects via 127.0.0.1)?" "$local_def"
  if [ "$LOCAL" = yes ] && ! echo ",$LISTEN," | grep -q ",127.0.0.1,"; then
    LISTEN="$LISTEN,127.0.0.1"
  fi

  # Client networks: the networks of the chosen addresses (+ 127.0.0.1).
  local nets_def="" a
  local IFS_=$IFS; IFS=,
  for a in $LISTEN; do
    if [ "$a" = 127.0.0.1 ]; then nets_def="${nets_def:+$nets_def,}127.0.0.1"; continue; fi
    line="$(printf '%s\n' "${addrs[@]}" | awk -v ip="$a" '{ split($2, p, "/"); if (p[1] == ip) { print $2; exit } }')"
    if [ -n "$line" ]; then nets_def="${nets_def:+$nets_def,}$(network_of "$line")"
    else nets_def="${nets_def:+$nets_def,}$a"; fi
  done
  IFS=$IFS_
  [ -n "$prev_nets" ] && [ -z "$OPT_LISTEN" ] && nets_def="$prev_nets"
  local NETS="$OPT_NETWORKS"
  info "Client networks: the addresses clients may connect from (CIDR). For a VPN"
  info "that is the VPN network, e.g. 10.10.0.0/24."
  ask NETS "Client networks allowed to connect" "$nets_def"
  NETS="$(trim_list "$NETS")"
  [ -n "$NETS" ] || die "no client networks"
  ok "listen on: $LISTEN"
  ok "clients from: $NETS"

  # Address clients use (goes into the bundle and client.conf).
  local first_public; first_public="$(non_loopback "$LISTEN")"; first_public="${first_public%%,*}"
  local SERVER_ADDR="$OPT_SERVER_ADDR"
  ask SERVER_ADDR "Address clients use to reach this server" "${prev_addr:-${first_public:-127.0.0.1}}"
  valid_ipv4 "$SERVER_ADDR" || die "invalid server address: $SERVER_ADDR"

  # ---- 2. chat
  local CHAT="$OPT_CHAT" DOMAIN="$OPT_DOMAIN"
  local chat_def=y; [ "$prev_chat" = no ] && chat_def=n
  ask_yn CHAT "Install the chat (Prosody: room chat, private messages, history)?" "$chat_def"
  if [ "$CHAT" = yes ]; then
    ask DOMAIN "Chat domain (internal name, not a DNS name you need to own)" "${prev_domain:-conference.lan}"
    valid_domain "$DOMAIN" || die "invalid chat domain: $DOMAIN"
  fi

  # ---- 2b. web client
  local WEB="$OPT_WEB" WEB_PORT="$OPT_WEB_PORT"
  local web_def=y; [ "$prev_web" = no ] && web_def=n
  info "Web client: people join from a browser (audio + chat, no installation),"
  info "with a link from 'scripts/install.sh web-link'. The browser connection"
  info "uses standard TLS (the browser cannot do the no-EC policy); the native"
  info "clients' channel is unchanged."
  ask_yn WEB "Enable the web client?" "$web_def"
  if [ "$WEB" = yes ]; then
    ask WEB_PORT "Web client port" "${prev_web_port:-8444}"
    [[ "$WEB_PORT" =~ ^[0-9]+$ ]] && [ "$WEB_PORT" -ge 1 ] && [ "$WEB_PORT" -le 65535 ] \
      && [ "$WEB_PORT" != "$CONTROL_PORT" ] && [ "$WEB_PORT" != "$XMPP_PORT" ] \
      && [ "$WEB_PORT" != "$XMPP_WS_PORT" ] || die "invalid web port: $WEB_PORT"
  fi

  # ---- 3. packages and build
  step "Packages"
  local pkgs=("${PKG_BUILD[@]}" "${PKG_MEDIA[@]}" "${PKG_SERVER[@]}")
  [ "$CHAT" = yes ] && pkgs+=("${PKG_CHAT[@]}")
  [ "$LOCAL" = yes ] && pkgs+=("${PKG_CLIENT[@]}")
  install_packages "${pkgs[@]}"

  # ---- 4. service user and data directory
  step "Data directory $DATA_DIR"
  if [ "$NO_SYSTEM" != 1 ]; then
    if ! id "$SERVICE_USER" >/dev/null 2>&1; then
      as_root useradd --system --home-dir "$DATA_DIR" --shell /usr/sbin/nologin "$SERVICE_USER"
      ok "created system user '$SERVICE_USER'"
    fi
    as_root install -d -m 750 -o "$SERVICE_USER" -g "$SERVICE_USER" "$DATA_DIR"
  else
    mkdir -p "$DATA_DIR"; chmod 750 "$DATA_DIR"
  fi

  # ---- 5. server certificate (new, or imported from a manual setup)
  step "Server certificate"
  if [ "$OPT_IMPORT" = yes ] && ! { [ -e "$SRC/certs/server.key" ] && [ -e "$SRC/certs/server.crt" ]; }; then
    die "--import: no $SRC/certs/server.key and server.crt to import"
  fi
  if as_root test -e "$DATA_DIR/server.key"; then
    ok "keeping the existing certificate (pin $(as_root cat "$DATA_DIR/server.pin"))"
  else
    local IMPORT="$OPT_IMPORT"
    if [ -z "$IMPORT" ] && [ -e "$SRC/certs/server.key" ] && [ -e "$SRC/certs/server.crt" ]; then
      info "Found a manual setup in $SRC/certs (server certificate$( [ -e "$SRC/certs/db.sqlite" ] && echo ' and database'))."
      info "Importing it keeps the server pin: existing clients keep working."
      ask_yn IMPORT "Import it?" y
    fi
    if [ "$IMPORT" = yes ]; then
      # The server refuses non-RSA keys (no elliptic curves); refuse here
      # rather than install a server that will not start.
      openssl pkey -in "$SRC/certs/server.key" -noout -text 2>/dev/null | grep -q '^modulus:' \
        || die "$SRC/certs/server.key is not an RSA key (the server accepts RSA >= 3072 only); answer 'n' to create a new certificate"
      as_root install -m 600 "$SRC/certs/server.key" "$DATA_DIR/server.key"
      as_root install -m 644 "$SRC/certs/server.crt" "$DATA_DIR/server.crt"
      local pinf; pinf="$(mktemp)"
      pin_of_cert "$SRC/certs/server.crt" > "$pinf"
      as_root install -m 644 "$pinf" "$DATA_DIR/server.pin"
      rm -f "$pinf"
      if [ -e "$SRC/certs/db.sqlite" ]; then
        as_root install -m 600 "$SRC/certs/db.sqlite" "$DB"
      fi
      if [ -d "$SRC/certs/clients" ]; then
        as_root install -d -m 750 "$DATA_DIR/clients"
        as_root cp -a "$SRC/certs/clients/." "$DATA_DIR/clients/"
      fi
      ok "imported from $SRC/certs (the originals are left in place)"
    else
      local tmp; tmp="$(mktemp -d)"
      CERT_DAYS=3650 "$SRC/scripts/gen_cert.sh" "$tmp" "$LISTEN" >/dev/null
      as_root install -m 600 "$tmp/server.key" "$DATA_DIR/server.key"
      as_root install -m 644 "$tmp/server.crt" "$DATA_DIR/server.crt"
      as_root install -m 644 "$tmp/server.pin" "$DATA_DIR/server.pin"
      rm -rf "$tmp"
      ok "new RSA-4096 certificate, valid 10 years"
    fi
    [ "$NO_SYSTEM" = 1 ] || as_root chown -R "$SERVICE_USER:$SERVICE_USER" "$DATA_DIR"
    ok "pin $(as_root cat "$DATA_DIR/server.pin")"
  fi
  local PIN; PIN="$(as_root cat "$DATA_DIR/server.pin")"
  [[ "$PIN" =~ ^[0-9a-f]{64}$ ]] || die "bad server pin in $DATA_DIR/server.pin"

  # ---- 6. build and install
  step "Build"
  local targets=(conference-server conference-admin)
  [ "$LOCAL" = yes ] && targets+=(conference-client-gui)
  build "$PIN" "${targets[@]}"
  install_binaries "${targets[@]}"

  # ---- 7. database
  step "Database $DB"
  local fresh=no
  if ! as_root test -e "$DB"; then
    admin init --schema "$SHARE_DIR/schema.sql" >/dev/null
    as_service chmod 600 "$DB"
    fresh=yes
    ok "created"
  else
    admin migrate | sed 's/^/    /'
  fi
  admin config set cert_path "$DATA_DIR/server.crt" >/dev/null
  admin config set key_path "$DATA_DIR/server.key" >/dev/null
  admin config set bind_ip "$LISTEN" >/dev/null
  if [ "$CHAT" = yes ]; then
    admin config set xmpp_domain "$DOMAIN" >/dev/null
  else
    admin config set xmpp_domain "" >/dev/null 2>&1 || true
  fi
  if [ "$WEB" = yes ]; then
    admin config set web_port "$WEB_PORT" >/dev/null
    admin config set xmpp_ws_port "$XMPP_WS_PORT" >/dev/null
  else
    admin config set web_port 0 >/dev/null
  fi
  ok "listen addresses, certificate, chat and web client set"
  if [ "$fresh" = yes ]; then
    local ROOMS="$OPT_ROOMS" r
    ask ROOMS "Rooms to create (comma-separated)" "general"
    local IFS_=$IFS; IFS=,
    for r in $ROOMS; do
      r="${r// /}"; [ -n "$r" ] || continue
      admin room add "$r" 20 >/dev/null && ok "room '$r'"
    done
    IFS=$IFS_
    admin room add echo-test 10 --echo >/dev/null && ok "room 'echo-test' (hear yourself: checks mic and levels)"
  else
    info "existing database: rooms and clients kept"
  fi

  # ---- 8. client certificate + bundle
  step "Client certificate"
  local CLIENT_NAME="$OPT_CLIENT_NAME"
  info "One certificate may be shared by several machines (they are then one client"
  info "for access control); 'add-client' issues more later."
  ask CLIENT_NAME "Name of the client certificate" "${prev_client:-clients}"
  valid_name "$CLIENT_NAME" || die "invalid name: $CLIENT_NAME (letters, digits, . _ -)"
  issue_client "$CLIENT_NAME" "$NETS" "$SERVER_ADDR"
  ok "client bundle: $BUNDLE_OUT"

  # ---- 9. chat, service, firewall
  if [ "$CHAT" = yes ]; then step "Chat (Prosody)"; setup_prosody "$LISTEN" "$DOMAIN" "$WEB"; fi
  step "Service"
  write_unit
  restart_server
  step "Firewall"
  local FIREWALL="$OPT_FIREWALL"
  if [ "$NO_SYSTEM" != 1 ] && command -v ufw >/dev/null && as_root ufw status 2>/dev/null | grep -q "Status: active"; then
    ask_yn FIREWALL "ufw is active: allow the client networks (control, chat, web, media)?" y
  fi
  if [ "$FIREWALL" = yes ] || [ -z "$FIREWALL" ]; then
    setup_firewall "$NETS" "$CHAT" "$([ "$WEB" = yes ] && echo "$WEB_PORT")"
  fi

  # ---- 10. local client
  if [ "$LOCAL" = yes ]; then
    step "Client on this machine"
    local NAME="$OPT_NAME"
    local prev_name; prev_name="$(current_client_name)"
    ask NAME "Your display name" "${prev_name:-$(id -un)}"
    local tmp; tmp="$(mktemp -d)"
    tar -C "$tmp" -xzf "$BUNDLE_OUT"
    write_client_config 127.0.0.1 "$tmp/$CLIENT_NAME.crt" "$tmp/$CLIENT_NAME.key" "$NAME"
    rm -rf "$tmp"
    install_desktop_entry
  fi

  if [ "$WEB" = yes ] && [ "$YES" != 1 ] && [ -t 0 ]; then
    step "Web login"
    local WEB_USER=""
    ask WEB_USER "Name of a web login to create now (empty = skip; later: scripts/install.sh web-user NAME)" ""
    [ -n "$WEB_USER" ] && make_web_user "$WEB_USER" "$CLIENT_NAME"
  fi

  state_write "listen=$(non_loopback "$LISTEN")" \
    "networks=$NETS" "server_address=$SERVER_ADDR" "chat=$CHAT" \
    "chat_domain=${DOMAIN:-}" "local_client=$LOCAL" "client_name=$CLIENT_NAME" \
    "web=$WEB" "web_port=${WEB_PORT:-}"

  step "Done"
  ok "server listening on $LISTEN port $CONTROL_PORT$([ "$CHAT" = yes ] && echo ", chat $DOMAIN")"
  info "Client machines: copy the bundle and run there (from the repository):"
  info "  scp $BUNDLE_OUT <machine>:"
  info "  scripts/install.sh client ~/$(basename "$BUNDLE_OUT")"
  info "The bundle contains the client's private key: delete the copies afterwards."
  [ "$LOCAL" = yes ] && info "Start the client here: conference-client-gui (or 'Conference' in the menu)"
  if [ "$WEB" = yes ]; then
    info "Web client: https://$SERVER_ADDR:$WEB_PORT/ (self-signed certificate: the"
    info "browser asks once to accept it). Log in with a web user:"
    info "  scripts/install.sh web-user NAME      (name + password; again = new password)"
    info "or send a link that logs in without a password: scripts/install.sh web-link"
  fi
  info "Admin: sudo -u $SERVICE_USER conference-admin $DB room list"
  info "Log:   journalctl -u conference-server -f"
  info "After git pull: scripts/install.sh update"
}

# ==============================================================================
cmd_client() {
  local bundle="$ARG"
  [ -n "$bundle" ] || die "usage: install.sh client BUNDLE.tar.gz"
  [ -r "$bundle" ] || die "cannot read $bundle"
  echo "${B}Conference client installation${N}"
  CLIENT_TMP="$(mktemp -d)"; chmod 700 "$CLIENT_TMP"
  trap 'rm -rf "$CLIENT_TMP"' EXIT
  local tmp="$CLIENT_TMP"
  tar -C "$tmp" -xzf "$bundle"
  [ -r "$tmp/bundle.conf" ] && [ -r "$tmp/server.pin" ] || die "$bundle is not a client bundle"
  local name addrs port pin
  name="$(sed -n 's/^name=//p' "$tmp/bundle.conf")"
  addrs="$(sed -n 's/^server_addresses=//p' "$tmp/bundle.conf")"
  port="$(sed -n 's/^port=//p' "$tmp/bundle.conf")"
  pin="$(tr -d ' \n' < "$tmp/server.pin")"
  valid_name "$name" || die "bad name in bundle"
  [[ "$pin" =~ ^[0-9a-f]{64}$ ]] || die "bad server pin in bundle"
  [ -r "$tmp/$name.crt" ] && [ -r "$tmp/$name.key" ] || die "bundle lacks the certificate"
  [[ "$port" =~ ^[0-9]+$ ]] && CONTROL_PORT="$port"

  step "Settings"
  local SERVER_ADDR="$OPT_SERVER_ADDR" NAME="$OPT_NAME" prev_name
  ask SERVER_ADDR "Server address" "${addrs%%,*}"
  valid_ipv4 "$SERVER_ADDR" || die "invalid server address: $SERVER_ADDR"
  prev_name="$(current_client_name)"
  ask NAME "Your display name" "${prev_name:-$(id -un)}"
  [ -n "$NAME" ] || die "empty name"

  step "Packages"
  install_packages "${PKG_BUILD[@]}" "${PKG_MEDIA[@]}" "${PKG_CLIENT[@]}"

  step "Build"
  build "$pin" conference-client-gui
  install_binaries conference-client-gui
  echo "$pin" > "$tmp/pin.out"
  as_root install -m 644 "$tmp/pin.out" "$SHARE_DIR/server.pin"

  step "Configuration"
  write_client_config "$SERVER_ADDR" "$tmp/$name.crt" "$tmp/$name.key" "$NAME"
  install_desktop_entry

  step "Done"
  ok "start it: conference-client-gui  (or 'Conference' in the menu)"
  info "This machine's address must be in the networks the server allows for '$name'."
  info "The bundle contains a private key: delete it ($bundle)."
  info "${CONF_INSTALL_UPDATE_HINT:-After git pull: scripts/install.sh update}"
}

# ==============================================================================
cmd_add_client() {
  local name="$ARG"
  [ -n "$name" ] || die "usage: install.sh add-client NAME"
  valid_name "$name" || die "invalid name: $name (letters, digits, . _ -)"
  as_root test -e "$DB" || die "no server installation here ($DB)"
  local NETS="$OPT_NETWORKS" SERVER_ADDR="$OPT_SERVER_ADDR"
  ask NETS "Networks '$name' may connect from" "$(state_get networks)"
  NETS="$(trim_list "$NETS")"; [ -n "$NETS" ] || die "no networks"
  ask SERVER_ADDR "Address clients use to reach the server" "$(state_get server_address)"
  valid_ipv4 "$SERVER_ADDR" || die "invalid server address: $SERVER_ADDR"
  issue_client "$name" "$NETS" "$SERVER_ADDR"
  ok "bundle: $BUNDLE_OUT (contains the private key; delete copies after use)"
  info "On the client machine: scripts/install.sh client $(basename "$BUNDLE_OUT")"
}

# ==============================================================================
cmd_update() {
  echo "${B}Update${N}"
  local server=no client=no pin=""
  [ -x "$BIN_DIR/conference-server" ] && server=yes
  [ -x "$BIN_DIR/conference-client-gui" ] && client=yes
  [ "$server" = yes ] || [ "$client" = yes ] || die "nothing installed in $BIN_DIR (run 'server' or 'client' first)"
  if [ "$server" = yes ]; then pin="$(as_root cat "$DATA_DIR/server.pin")"
  else pin="$(cat "$SHARE_DIR/server.pin" 2>/dev/null || true)"; fi
  [[ "$pin" =~ ^[0-9a-f]{64}$ ]] || die "server pin not found"
  local targets=()
  [ "$server" = yes ] && targets+=(conference-server conference-admin)
  [ "$client" = yes ] && targets+=(conference-client-gui)
  step "Packages"
  local pkgs=("${PKG_BUILD[@]}" "${PKG_MEDIA[@]}")
  [ "$server" = yes ] && pkgs+=("${PKG_SERVER[@]}")
  [ "$client" = yes ] && pkgs+=("${PKG_CLIENT[@]}")
  install_packages "${pkgs[@]}"
  step "Build"
  build "$pin" "${targets[@]}"
  install_binaries "${targets[@]}"
  if [ "$server" = yes ]; then
    step "Database"
    admin migrate | sed 's/^/    /'
    # The Prosody config is generated: regenerate it, so an update brings its
    # changes too (e.g. the web chat listener).
    local chat web listen
    chat="$(state_get chat)"; web="$(state_get web)"; listen="$(state_get listen)"
    if [ "$chat" = yes ] && [ -n "$listen" ] && [ "$NO_SYSTEM" != 1 ]; then
      [ "$(state_get local_client)" = yes ] && listen="$listen,127.0.0.1"
      step "Chat (Prosody)"
      setup_prosody "$listen" "$(state_get chat_domain)" "${web:-no}"
    fi
    step "Service"
    restart_server
    [ -z "$web" ] && info "web client: not set up yet; enable it with 'scripts/install.sh server' (earlier answers are the defaults)"
  fi
  step "Done"
  [ "$client" = yes ] && info "restart the client to use the new version"
  [ "$server" = yes ] || [ -z "${CONF_INSTALL_UPDATE_HINT:-}" ] || info "$CONF_INSTALL_UPDATE_HINT"
  return 0
}

# ==============================================================================
# A web login: name + password (the browser keeps the login for 30 days). The
# user belongs to a client certificate, whose networks the browser must be in.
# For an existing user: a new password (and its logins end).
make_web_user() {   # make_web_user NAME CLIENT
  local name="$1" client="$2" pw pw2
  valid_name "$name" || die "invalid web user name: $name (letters, digits, . _ -)"
  as_root test -e "$DATA_DIR/clients/$client.crt" || die "no client certificate '$client' (scripts/install.sh add-client $client)"
  [ -t 0 ] || die "web-user asks for the password: run it in a terminal"
  read -r -s -p "    Password for $name (at least 8 characters): " pw; echo
  read -r -s -p "    Again: " pw2; echo
  [ "$pw" = "$pw2" ] || die "the passwords do not match"
  [ ${#pw} -ge 8 ] || die "password too short (at least 8 characters)"
  if admin web-user list | cut -f1 | grep -qxF "$name"; then
    printf '%s\n' "$pw" | admin web-user passwd "$name" --password-stdin >/dev/null
    ok "new password for web user '$name' (its logins ended)"
  else
    printf '%s\n' "$pw" | admin web-user add "$name" --client "$DATA_DIR/clients/$client.crt" --password-stdin >/dev/null
    ok "web user '$name' (client '$client')"
  fi
}

cmd_web_user() {
  [ -x "$BIN_DIR/conference-admin" ] && as_root test -e "$DB" || die "no server installed here (run 'server' first)"
  [ -n "$ARG" ] || die "usage: scripts/install.sh web-user NAME [--client CLIENT]"
  make_web_user "$ARG" "${OPT_CLIENT:-$(state_get client_name)}"
  [ "$(state_get web)" = yes ] && info "log in at https://$(state_get server_address):$(state_get web_port)/"
  return 0
}

# ==============================================================================
# A browser link for the web client: a token for an existing client
# certificate (default: the one from 'server'). The browser must connect from
# one of that client's networks. The token logs in until it expires (--ttl).
cmd_web_link() {
  [ -x "$BIN_DIR/conference-admin" ] && as_root test -e "$DB" || die "no server installed here (run 'server' first)"
  [ "$(state_get web)" = yes ] || die "the web client is not enabled (scripts/install.sh server --web)"
  local name="${ARG:-$(state_get client_name)}" ttl="${OPT_TTL:-86400}"
  valid_name "$name" || die "invalid client name: $name"
  [[ "$ttl" =~ ^[0-9]+$ ]] && [ "$ttl" -ge 60 ] || die "invalid --ttl: $ttl (seconds, >= 60)"
  as_root test -e "$DATA_DIR/clients/$name.crt" || die "no client certificate '$name' (scripts/install.sh add-client $name)"
  local token
  token="$(admin web-token issue --client "$DATA_DIR/clients/$name.crt" --ttl "$ttl")"
  [[ "$token" =~ ^[0-9A-Za-z_-]+$ ]] || die "could not issue a token"
  echo "https://$(state_get server_address):$(state_get web_port)/?token=$token"
  info "valid $((ttl / 3600)) h $(( (ttl % 3600) / 60 )) min, for browsers in the networks of client '$name';" >&2
  info "revoke: sudo -u $SERVICE_USER conference-admin $DB web-token revoke <token>" >&2
}

case "$CMD" in
  web-user) cmd_web_user ;;
  web-link) cmd_web_link ;;
  server) cmd_server ;;
  client) cmd_client ;;
  add-client) cmd_add_client ;;
  update) cmd_update ;;
  *) usage ;;
esac
