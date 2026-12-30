# Server setup and operation

How to install, configure, run and update the conference server (audio rooms
+ chat). Commands assume the repository at `/mnt/Main/VideoServer` and are run
from `/mnt/Main/VideoServer/conference` unless stated otherwise. Tested on
Ubuntu 22.04 (the production server, 10.10.0.5) and Debian 13.

## 0. Quick install (`scripts/install.sh`)

One script installs everything from this repository; the sections below
describe the same steps by hand. Run it as your normal user (it asks for sudo
itself), on Debian or Ubuntu:

```sh
git clone https://github.com/tubaivan/VideoServer
cd VideoServer/conference
scripts/install.sh server
```

It asks:

- **which addresses to listen on** — it lists the machine's IPv4 addresses
  (e.g. `1) 10.10.0.5/24 (wg0)`, `2) 192.168.88.10/24 (enp3s0)`); the
  conference server and the chat listen only on those. Never choose a public
  address: the chat login is anonymous.
- **whether a client runs on this machine** (adds 127.0.0.1);
- **which client networks may connect** — default: the networks of the chosen
  addresses, e.g. `10.10.0.0/24,192.168.88.0/24` (CIDR, comma-separated);
- the address clients use, the chat (yes/no, domain), the **web client**
  (yes/no, port, default 8444), the rooms (`general`; an `echo-test` room is
  always added), the client certificate name (one certificate may be shared
  by all machines).

Then it installs the packages, builds, and sets up:

| What | Where |
|---|---|
| programs | `/usr/local/bin/conference-{server,admin,client-gui}` |
| server key + certificate (RSA-4096, 10 years), `db.sqlite`, client certificates | `/var/lib/conference/` (user `conference`, private) |
| service | `conference-server.service` (runs as `conference`, started at boot) |
| chat | Prosody, `/etc/prosody/conf.d/conference.cfg.lua` |
| web client | `https://<server address>:8444/`, served by conference-server (in the binary); its chat goes through Prosody's WebSocket on 127.0.0.1:5280 |
| firewall | ufw rules for the client networks, if ufw is active |
| client bundle | `~/conference-bundles/<name>.tar.gz` |

**Client machines:** make an install package on the build machine
(Linux or Windows, optionally with the bundle inside:
`docs/client-packages.md`), or copy the bundle (it contains the client's
private key) and run, from a checkout of the repository on that machine:

```sh
scripts/install.sh client ~/clients.tar.gz     # asks the server address and your name
conference-client-gui                          # or "Conference" in the menu
```

**Other commands:**

```sh
scripts/install.sh add-client laptop   # one more certificate + bundle (on the server)
scripts/install.sh web-user ivan       # web login: name + password (again = new password)
scripts/install.sh web-link            # browser link with a login token (default: 1 day; --ttl SECONDS)
scripts/install.sh update              # after git pull: rebuild, install, migrate, restart
scripts/install.sh server              # again: change addresses/networks (answers are remembered)
```

Every question can be answered by an option (`--listen 10.10.0.5`,
`--networks 10.10.0.0/24`, `--local-client`, `--name Ivan`, `--yes`, ...;
`scripts/install.sh --help`).

**Web client** (browser: audio + chat, no installation). People log in on
`https://<server address>:8444/` with a **web user** (name + password); the
page shows only the login until then. `server` offers to create one;
`web-user NAME` adds more (or sets a new password). The browser keeps the
login for 30 days; "Log out" ends it. A web user belongs to a client
certificate (default: the one made by `server`; `--client laptop`), so the
browser must connect from that client's networks. Five wrong passwords lock
the name for 15 minutes (twenty lock the address).

Without a password: `web-link` prints `https://<server address>:8444/?token=...`
(valid 1 day, for this visit; revoke with `conference-admin ... web-token
revoke <token>`). The certificate is the server's self-signed one: the browser
asks once to accept it. An installation from before the web client gets it
with `scripts/install.sh server` again (the earlier answers are the defaults);
`update` alone keeps it off.

**Moving a manual setup to the installer** (e.g. the server set up with the
steps below, using `certs/` in the repository): `scripts/install.sh server`
offers to import `certs/` (server certificate, database, client
certificates). The server pin stays the same, so existing clients keep
working; the originals are left in place. The installer replaces
`conference-server.service` (now running as user `conference` from
`/usr/local/bin`) and the Prosody include.

Admin commands then run as the service user:
`sudo -u conference conference-admin /var/lib/conference/db.sqlite room list`.

## 1. What runs where

| Component | Program | Port | Purpose |
|---|---|---|---|
| Conference server | `conference-server` | 8443/tcp (control, TLS) + UDP (media, WebRTC/ICE, dynamic ports) | rooms, audio mixing, signaling |
| Chat server | Prosody (system service) | 5222/tcp (XMPP, TLS) | room chat, private messages, history |
| Admin tool | `conference-admin` | — | edits the SQLite database |

Everything is configured in one SQLite database (`certs/db.sqlite`) plus the
server certificate (`certs/server.crt`, `certs/server.key`). Clients are
identified by their client certificate and the network they connect from.

Cryptography: TLS 1.3 only, key exchange ffdhe4096, RSA certificates (≥ 3072
bits; we use 4096). No elliptic curves anywhere (control, media, chat).

## 2. Packages

```sh
sudo apt install git build-essential cmake ninja-build pkg-config \
  libssl-dev libsqlite3-dev nlohmann-json3-dev \
  libboost-dev libboost-program-options-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
  gstreamer1.0-nice gstreamer1.0-pulseaudio gstreamer1.0-tools \
  qtbase5-dev pulseaudio-utils libstrophe-dev \
  prosody sqlite3
```

`qtbase5-dev` and `pulseaudio-utils` are only needed if you also run the GUI
client on the server. Clients that receive H.264 RTP camera streams also need
`gstreamer1.0-libav` (see `docs/hardware-test.md`, Camera).

## 3. Get the code and build

```sh
git clone https://github.com/tubaivan/VideoServer /mnt/Main/VideoServer
cd /mnt/Main/VideoServer/conference
scripts/gen_cert.sh certs 10.10.0.5          # first time only, see section 4
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCONF_CLIENT_PIN=$(cat certs/server.pin)
cmake --build build --target conference-server conference-admin conference-client-gui
```

Binaries: `build/server/conference-server`, `build/admin/conference-admin`,
`build/client/conference-client-gui`. `CONF_CLIENT_PIN` is only needed for the
client; it is remembered in `build/` for later builds.

## 4. Certificates

### Server certificate (once)

```sh
scripts/gen_cert.sh certs 10.10.0.5
```

Creates `certs/server.key` (RSA-4096, mode 600), `certs/server.crt` and
`certs/server.pin` — the SHA-256 of the public key. **Every client is built
with this pin** and refuses any other server. Regenerating the server
certificate therefore means rebuilding every client; the same certificate is
also used by Prosody (section 6).

### Client certificates

```sh
scripts/gen_client_cert.sh tuba              # -> certs/clients/tuba.{crt,key,pin}
```

The name is only a file name; the server knows a client by the certificate.
Several machines may share one certificate (then they are one "client" for
access control: same networks, enabled/disabled together). Give each person or
machine its own certificate if you need to revoke them separately.

Copy `.crt` and `.key` to the client machine (section 9). The key never needs
to be on the server after that, but keeping `certs/` private is essential:
never commit it (it is in `.gitignore`).

## 5. Database

### Create

```sh
ADMIN=build/admin/conference-admin
DB=$PWD/certs/db.sqlite
$ADMIN "$DB" init --schema database/schema.sql
$ADMIN "$DB" config set cert_path $PWD/certs/server.crt
$ADMIN "$DB" config set key_path  $PWD/certs/server.key
```

Use absolute paths: the server may be started from another directory.

### Server settings (`config set <key> <value>`)

| Key | Default | Meaning |
|---|---|---|
| `cert_path`, `key_path` | — (required) | server certificate and key |
| `bind_ip` | all IPv4 addresses | address(es) to listen on, comma-separated, e.g. `10.10.0.5,127.0.0.1` (`--bind-ip` overrides) |
| `control_port` | 8443 | control port (`--control-port` overrides) |
| `io_threads` | 0 = number of CPUs | network worker threads |
| `max_clients` | unlimited | connections beyond this are refused at accept |
| `client_timeout` | 13 | seconds without any message (clients ping every 4 s) after which the server closes the connection and frees the client's media and room slot; 0 = never, else 5-3600 |
| `xmpp_domain` | empty = chat off | chat domain, e.g. `conference.lan` |
| `xmpp_muc_domain` | `rooms.<xmpp_domain>` | chat room domain |
| `xmpp_port` | 5222 | Prosody port |
| `xmpp_host` | empty | address clients use for chat; empty = the same address they use for the conference server |
| `web_port` | 0 = off | web client (WSS + the page, token login); the installer uses 8444 |
| `xmpp_ws_port` | 5280 | Prosody's XMPP-over-WebSocket port on 127.0.0.1; `wss://<server>:<web_port>/xmpp` is forwarded there for the web chat; 0 = no web chat |

Values are validated (`config set` refuses bad ones). `config get <key>` shows
a value.

### Clients

```sh
$ADMIN "$DB" client add "192.168.88.0/24,10.10.0.0/24,127.0.0.1" certs/clients/tuba.crt
$ADMIN "$DB" client list
```

A connection is accepted when its certificate belongs to an **enabled** client
**and** it comes from one of that client's networks (CIDR, single address =
/32, comma-separated list). Other commands, where `<client>` is the id from
`client list`, the `.crt` file or the pin:

```sh
$ADMIN "$DB" client set-network <client> "10.10.0.0/24"
$ADMIN "$DB" client set-enabled <client> 0       # block (1 = allow again)
$ADMIN "$DB" client set-cert <client> new.crt    # replace the certificate
$ADMIN "$DB" client remove <client>
```

Display names are not stored on the server: each client sets `name = ...` in
its own `client.conf`.

### Web users (web client login)

```sh
$ADMIN "$DB" web-user add ivan --client certs/clients/tuba.crt   # asks the password twice
$ADMIN "$DB" web-user list                    # name, client, enabled, active logins
$ADMIN "$DB" web-user passwd ivan             # new password; logs ivan out everywhere
$ADMIN "$DB" web-user set-enabled ivan 0      # block (and log out); 1 = allow again
$ADMIN "$DB" web-user remove ivan
```

`--password-stdin` reads the password as one line from stdin instead (scripts).
Passwords are stored as scrypt hashes (N = 2^15, r = 8, p = 1, 16-byte salt).

### Rooms

```sh
$ADMIN "$DB" room add general 20                 # name, capacity
$ADMIN "$DB" room add echo-test 10 --echo        # self-test room
$ADMIN "$DB" room list
$ADMIN "$DB" room set-enabled general 0
```

An **echo** room plays each participant's own audio back after ~2 s (they do
not hear each other) — for checking microphone, levels and speakers.

### When changes take effect

- **Clients** (add, network, enable, certificate): immediately, for new
  connections. Already connected clients stay connected until they reconnect.
- **Rooms and server settings**: when `conference-server` is restarted.

## 6. Chat server (Prosody)

```sh
sudo install -o root -g prosody -m 640 certs/server.crt certs/server.key /etc/prosody/certs/
sudo scripts/gen_prosody_config.sh --system \
  --out /etc/prosody/conf.d/conference.cfg.lua \
  --cert /etc/prosody/certs/server.crt --key /etc/prosody/certs/server.key \
  --data /var/lib/prosody \
  --interfaces "127.0.0.1,10.10.0.5,<LAN address of the server>"
sudo prosodyctl check config
sudo systemctl enable --now prosody
sudo systemctl restart prosody

$ADMIN "$DB" config set xmpp_domain conference.lan   # then restart conference-server
```

- Login to the chat is **anonymous**: whoever can reach port 5222 on the
  listed interfaces can chat. List only VPN / LAN addresses and `127.0.0.1`
  (for a client on the server itself) — never a public address.
- Each conference room has a chat room of the same name; history is kept for
  a year (`/var/lib/prosody`).
- After replacing the server certificate, copy it to `/etc/prosody/certs/`
  again and restart Prosody.
- Re-run `gen_prosody_config.sh` to change interfaces; then
  `sudo systemctl restart prosody`.
- The web client's chat: `gen_prosody_config.sh` also enables
  `mod_websocket` on **127.0.0.1:5280 only** (plain HTTP, no HTTPS listener;
  `--http-port 0` turns it off). Browsers never reach it directly:
  conference-server forwards `wss://<server>:<web_port>/xmpp` there, only
  with a one-time ticket from a web session that logged in with a token.

Check (both commands from any machine that can reach the server; use the
system `/usr/bin/openssl`, not one from conda):

```sh
echo | /usr/bin/openssl s_client -connect 10.10.0.5:5222 -starttls xmpp \
  -xmpphost conference.lan -groups ffdhe4096 2>&1 | grep -E 'Protocol|Cipher is'
#   -> TLSv1.3, TLS_AES_256_GCM_SHA384
echo | /usr/bin/openssl s_client -connect 10.10.0.5:5222 -starttls xmpp \
  -xmpphost conference.lan -groups X25519 2>&1 | grep -E 'alert|Cipher is'
#   -> handshake failure (elliptic curves refused)
```

## 7. Running the conference server

### In a terminal (testing)

```sh
build/server/conference-server --db $PWD/certs/db.sqlite --bind-ip 0.0.0.0 --verbose
```

`listening on 0.0.0.0:8443` means it is up; Ctrl+C stops it. To keep it
running after closing the terminal without systemd: `tmux new -s conf`, start
it, detach with Ctrl+B then D (`tmux attach -t conf` to return).

Options: `--db FILE` (required), `--bind-ip IP`, `--control-port N`,
`--io-threads N`, `--cert FILE`, `--key FILE`, `--verbose`.

### As a systemd service (production)

`/etc/systemd/system/conference-server.service`:

```ini
[Unit]
Description=Conference server
After=network-online.target prosody.service
Wants=network-online.target

[Service]
User=tuba
WorkingDirectory=/mnt/Main/VideoServer/conference
ExecStart=/mnt/Main/VideoServer/conference/build/server/conference-server --db /mnt/Main/VideoServer/conference/certs/db.sqlite --bind-ip 0.0.0.0 --verbose
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
```

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now conference-server
sudo systemctl status conference-server
journalctl -u conference-server -f          # live log
```

If `/mnt/Main` is a separate disk, make sure it is mounted before the service
starts (e.g. add `RequiresMountsFor=/mnt/Main` under `[Unit]`).

## 8. Firewall

Allow from the VPN / LAN only:

- 8443/tcp — conference control
- 5222/tcp — chat
- 8444/tcp — web client (if enabled; `web_port`). 5280 (Prosody WebSocket)
  listens on 127.0.0.1 only: no rule.
- UDP — WebRTC media. ICE uses dynamic UDP ports, so allow UDP from the
  client networks (e.g. `sudo ufw allow from 10.10.0.0/24 proto udp`).

## 9. Setting up a client machine

1. Packages: section 2 without `prosody`.
2. Build with the server's pin:
   ```sh
   git clone https://github.com/tubaivan/VideoServer ~/VideoServer
   cd ~/VideoServer/conference
   cmake -S . -B build-client -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DCONF_CLIENT_PIN=$(ssh tuba@10.10.0.5 cat /mnt/Main/VideoServer/conference/certs/server.pin)
   cmake --build build-client --target conference-client-gui
   ```
3. Certificate and configuration:
   ```sh
   mkdir -p ~/.config/conference
   scp tuba@10.10.0.5:/mnt/Main/VideoServer/conference/certs/clients/tuba.{crt,key} ~/.config/conference/
   chmod 600 ~/.config/conference/tuba.key
   cat > ~/.config/conference/client.conf <<'EOF'
   server_ip = 10.10.0.5
   port      = 8443
   name      = Ivan
   cert      = tuba.crt
   key       = tuba.key
   EOF
   ```
4. Run: `build-client/client/conference-client-gui --join general`
   (`--print-config` shows the effective settings).

The machine's address must be inside the client's networks (section 5).

## 10. Updating

```sh
cd /mnt/Main/VideoServer/conference
git pull
cmake --build build --target conference-server conference-admin conference-client-gui
build/admin/conference-admin $PWD/certs/db.sqlite migrate   # safe to run every time
sudo systemctl restart conference-server                     # or restart it in tmux
```

The server refuses to start on an out-of-date database and says to run
`migrate`. If a new library was added (the build says a package is missing),
install it and re-run `cmake -S . -B build`. Rebuild the clients too; old and
new versions are not always compatible.

## 11. Logs and troubleshooting

With `--verbose` the server logs every connection:

| Log line | Meaning |
|---|---|
| `authorized <ip> as client <id>` / `hello: <name> (...)` | client accepted |
| `REJECTED <ip> (unknown client certificate ...)` | certificate not in the database → `client add` / `set-cert` |
| `REJECTED <ip> (client N not allowed from this address (networks ...))` | address outside the client's networks → `set-network` |
| `REJECTED <ip> (client N is disabled)` | `set-enabled <client> 1` |
| `TLS handshake failed: <ip> (...)` | client without a certificate, or a client/server crypto mismatch |
| `disconnected: <name> (...) reason: ...; connected N s, last message N s ago` | why a client left (closed, network dropped, timed out, ...) |

The GUI client logs to its terminal (`connected`, `disconnected: <reason>`,
`chat: connected`, `chat: joined #room as 'name'`).

Common problems:

- **Client: "TLS handshake failed (pin mismatch ...)"** — the client was built
  with another server pin; rebuild it with the current `certs/server.pin`.
- **Client: "client built without a server SPKI pin"** — configure the build
  with `-DCONF_CLIENT_PIN=...` (section 3).
- **Server: "database schema version N, expected M ... run migrate"** — run `migrate`.
- **Chat: "not available on this server"** — `xmpp_domain` not set, or the
  server was not restarted after setting it.
- **Chat: disconnected / connection failed** — Prosody not running or not
  listening on that address: `sudo systemctl status prosody`,
  `sudo ss -ltnp | grep 5222`, `sudo journalctl -u prosody -n 30`.
- **Prosody: "Permission denied" on `conference.cfg.lua`** — the file must be
  readable by group `prosody`:
  `sudo chgrp prosody /etc/prosody/conf.d/conference.cfg.lua && sudo chmod 640 ...`
  (current versions of the script do this).
- **Audio one way / delayed / echo** — see `docs/hardware-test.md`; join an
  echo room to check your own path; two machines in the same room echo
  acoustically (use headphones).

## 12. Backup

Back up `certs/` (server key and certificate, client certificates,
`db.sqlite`) and `/var/lib/prosody` (chat history). Stop the server or use
`sqlite3 certs/db.sqlite ".backup certs/db-backup.sqlite"` for a consistent
database copy. Keep backups private: they contain private keys.
