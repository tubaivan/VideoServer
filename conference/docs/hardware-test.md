# Real-hardware test guide

Verifies the audio path end-to-end with a real microphone and speaker — the
parts the headless CI cannot cover: echo cancellation, device selection,
push-to-talk and the speaking indicator.

Trust model (since 2026-12-07, see `decisions.md` "No elliptic curves, mutual
TLS, client networks"): the server and every client have their own RSA-4096
certificate. The client pins the server's certificate (compiled in); the server
identifies each client by its certificate pin and only accepts it from the
client's network (CIDR). Key exchange is `ffdhe4096`; no elliptic curves are
used on the control channel.

## 0. Packages (Debian 13 / Ubuntu 22.04+)

```sh
sudo apt install \
  build-essential cmake ninja-build pkg-config \
  libssl-dev libsqlite3-dev nlohmann-json3-dev \
  libboost-dev libboost-program-options-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
  gstreamer1.0-nice gstreamer1.0-pulseaudio gstreamer1.0-tools \
  qtbase5-dev pulseaudio-utils libstrophe-dev
```

`libstrophe-dev` is the XMPP library for the chat. On the server also
`prosody` (section 5a); with it installed the `chat` test runs against a real
Prosody (otherwise it is skipped).

`pulseaudio-utils` provides `pactl`, which the GUI uses to list microphones and
speakers (works with PipeWire via `pipewire-pulse`). Without it the device
lists are empty.

## 1. Build

```sh
cd conference
cmake -B build -G Ninja && cmake --build build
```

## 2. Server certificate + pin (on the server)

```sh
scripts/gen_cert.sh certs 10.10.0.5      # the server's address
PIN=$(cat certs/server.pin)
```

The server refuses EC keys and RSA keys under 3072 bits, so a certificate made
by an older `gen_cert.sh` (P-256) must be regenerated, and every client rebuilt
with the new pin.

## 3. Client certificates (one per participant)

```sh
scripts/gen_client_cert.sh alice         # -> certs/clients/alice.{crt,key,pin}
```

Copy `alice.crt` and `alice.key` to alice's machine as
`~/.config/conference/client.crt` and `~/.config/conference/client.key`
(`chmod 600` the key). The key never goes to the server; the server only needs
the `.crt` (or the pin).

## 4. Database (clients + rooms)

```sh
ADMIN=build/admin/conference-admin
DB=$PWD/certs/db.sqlite
$ADMIN "$DB" init --schema database/schema.sql
$ADMIN "$DB" config set cert_path $PWD/certs/server.crt
$ADMIN "$DB" config set key_path  $PWD/certs/server.key
$ADMIN "$DB" client add 192.168.0.0/24 certs/clients/alice.crt
$ADMIN "$DB" room add general 20
$ADMIN "$DB" room add echo-test 10 --echo   # self-test room
$ADMIN "$DB" client list
```

An `--echo` room plays each participant's own audio back after ~2 s (they do
not hear each other): join it, speak, and listen to yourself as others hear
you; adjust the Mic / Speaker level sliders, then "Save levels and devices"
(writes `mic_volume`, `speaker_volume`, `audio_source`, `audio_sink` to
`client.conf`). Existing databases get the room kind with `migrate`.

`client add <network> <client.crt | pin>` — a client is a certificate plus the
networks it may connect from. `<network>` is CIDR (`192.168.0.0/24`,
`fd00::/64`), a single address (`10.10.0.10` = `/32`), or a comma-separated
list (`192.168.88.0/24,10.10.0.0/24,127.0.0.1` — LAN, VPN and the server
itself). Several clients may share a network; several machines may share one
certificate.

The server stores **no client names**: each participant's display name is
`name = ...` in its own `client.conf` (section 6), sent in hello.

Other client commands: `set-network`, `set-cert`, `set-enabled`, `remove`.
They take `<client>` = the id from `client list`, the client's `.crt` file, or
its pin (e.g. `client set-enabled certs/clients/alice.crt 0`).

**Existing database from before 2026-12-07** (clients keyed by IP):

```sh
$ADMIN "$DB" migrate                      # prints "<id>  <old name>" per client
$ADMIN "$DB" client set-cert 1 certs/clients/alice.crt   # id from that list
```

`migrate` converts ip -> network (/32), drops the stored names (printing which
id belonged to whom) and keeps rooms. Clients migrated from the IP-only schema
have no certificate and cannot connect until `set-cert`. The
server refuses to start on an un-migrated database.

## 5. Server

```sh
build/server/conference-server --db "$DB" --bind-ip 0.0.0.0
# or with flags: --cert certs/server.crt --key certs/server.key
```

With `--verbose` the server logs every connection: rejected ones with the
reason (no client certificate, unknown certificate, address outside the
client's networks, disabled), and every disconnect with the reason (peer
closed, closed without TLS close, timed out, connection reset, bad message,
server shutting down), how long it was connected and how long since its last
message. The GUI client logs the same on stderr (run it from a terminal) and
shows the reason in the status line.

## 5a. Chat server (Prosody, on the server)

```sh
sudo apt install prosody
sudo install -o root -g prosody -m 640 certs/server.crt certs/server.key /etc/prosody/certs/
sudo scripts/gen_prosody_config.sh --system \
  --out /etc/prosody/conf.d/conference.cfg.lua \
  --cert /etc/prosody/certs/server.crt --key /etc/prosody/certs/server.key \
  --data /var/lib/prosody --log /var/log/prosody/conference.log \
  --interfaces "10.10.0.5,<LAN IP of the server>"
sudo prosodyctl check config
sudo systemctl restart prosody

# tell conference-server about it (sent to clients in welcome; restart it)
$ADMIN "$DB" config set xmpp_domain conference.lan
# optional: xmpp_muc_domain (default rooms.<domain>), xmpp_port (5222),
#           xmpp_host (default: the address clients use for conference-server)
```

- Login is **anonymous**: anyone who can reach port 5222 on those interfaces
  can chat. Only list the VPN / LAN addresses, never a public one.
- TLS 1.3 only, ffdhe4096 only, the conference server's RSA certificate — no
  elliptic curves. Generic XMPP clients with OpenSSL defaults cannot connect
  (OpenSSL does not offer ffdhe4096 by default); ours does.
- Check: `openssl s_client -connect 10.10.0.5:5222 -starttls xmpp
  -xmpphost conference.lan -groups ffdhe4096` must succeed, and the same with
  `-groups X25519` must fail.
- Each conference room has a chat room of the same name on
  `rooms.conference.lan`, persistent, with history (MUC + MAM, kept 1 year).

## 6. GUI clients (one per participant)

Build the GUI client with the server's pin:

```sh
cmake -B build-client -G Ninja \
  -DCONF_CLIENT_PIN="$PIN" \
  -DCONF_CLIENT_NAME=alice \
  -DCONF_CLIENT_SERVER_IP=10.10.0.5 \
  -DCONF_CLIENT_PORT=8443
cmake --build build-client --target conference-client-gui
build-client/client/conference-client-gui
```

The client connects from any local address (the kernel picks the interface),
so no local IP is configured. The same binary can be used by every participant;
what differs is the certificate in `~/.config/conference/` and, optionally, the
config file below.

### Client config file (optional)

`~/.config/conference/client.conf` overrides the compiled-in defaults; the
command line overrides both:

```ini
server_ip    = 192.168.0.5       # e.g. the server's LAN address instead of VPN
port         = 8443
name         = alice
cert         = client.crt        # relative to this file's directory
key          = client.key
audio_source = echo-cancel-source
audio_sink   = echo-cancel-sink
```

```sh
conference-client-gui --server-ip 192.168.0.5   # one-off override
conference-client-gui --config other.conf
conference-client-gui --print-config            # show the effective settings
```

The server pin cannot be set in the config file; it stays compiled in.

### Screen sharing

The middle of the window shows the room view (1280x720, 10 fps), the same
for everyone in the room. **Share screen** asks the server for the presenter
lease (one presenter per room); when granted, your X11 screen is captured and
shown to the room, and the button becomes **Stop sharing**. The label above
the view says who is sharing. Leaving the room or disconnecting stops it.
Capture uses `ximagesrc` (X11; Wayland is not supported yet).

### Camera

Pick the camera in the box above the video (built-in / USB cameras are
listed, plus "Test pattern" and "RTP stream...") and press **Start camera**.
Cameras that are on appear in the room view as a grid (1, 2x1, 2x2, 3x2,
3x3, ...) with each person's name; while someone shares the screen, the
cameras move to a strip below it. Changing the selection while the camera is
on switches it live. **Stop camera** removes you from the grid.

- **RTP stream**: enter `PORT` or `PORT:CODEC` (`h264` default, `vp8`,
  `jpeg`); the client listens on that UDP port for plain RTP (e.g. an IP
  camera, `ffmpeg ... -f rtp rtp://<client>:5004`, or
  `gst-launch-1.0 ... ! rtph264pay config-interval=1 ! udpsink host=<client>
  port=5004`).
- H.264 needs `gstreamer1.0-libav` (`avdec_h264`); without it only the
  baseline profile decodes (`openh264dec`). If `gst-inspect-1.0 avdec_h264`
  fails although the package is installed, delete
  `~/.cache/gstreamer-1.0/registry.*.bin` (a stale blacklist).
- `camera = v4l2:/dev/video0` (or `rtp:5004:h264`) in `client.conf`
  preselects the camera; "Save levels and devices" stores the selection. The
  camera is never started automatically.

### Chat

When the server has chat configured (section 5a, `xmpp_domain`), the right
half of the window is the chat. Joining a conference room also enters its
chat room (recent history is shown); leaving leaves it.

- **Room tab** (`#general`): messages to everyone in the room.
- **Private**: double-click a name in "In chat" to open an `@name` tab;
  incoming private messages open one automatically. Tabs with unread
  messages are marked `*`.
- Your chat name is `name` from `client.conf` (or the name field; it is
  applied when you finish editing). If it is taken, you appear as
  `name (2)`.
- The client logs chat events on stderr (`chat: connected`, `chat: joined
  #general as 'alice'`, `chat: in #general: alice, bob`, errors).

Start options: `--connect` (connect at start), `--join ROOM` (connect and join
ROOM), e.g. `conference-client-gui --join general`.

## 7. What to check

1. **Connect** — click Connect; status shows "Connected as …".
2. **Rooms** — room list populates; Join "general"; participant list shows
   everyone with muted indicators.
3. **Device selection** — the Microphone/Speaker dropdowns list PulseAudio
   devices; selecting one routes capture/playback through it.
4. **Speaking indicator** — when someone talks, a 🔊 prefix appears next to
   their name (driven by the server's per-participant energy broadcast).
5. **Mute / push-to-talk** — the mute checkbox silences you; holding the
   "Push to Talk" button (or spacebar) unmutes only while held.
6. **Echo cancellation** — with the mic near the speaker, the far end should
   **not** hear their own voice echoed back (`webrtcdsp` AEC on the mic path).
   Speak in one room, two clients on separate machines for the cleanest test.
7. **Leave / reconnect** — leaving drops your audio from the mix; rejoining
   re-negotiates cleanly.
8. **Idle connection** — stay connected without joining a room for a minute;
   the client must not disconnect (it pings every 4 s).
9. **Access control** — a client without a certificate, with an unregistered
   certificate, or from outside its network is refused (see the server log).

## Known limitations

- Echo cancellation and the speaking indicator need a real mic + speaker; the
  headless suite exercises only the synthetic-audio path.
- Device selection enumerates PulseAudio devices (`pactl`); the default path
  (autoaudiosrc/autoaudiosink) is cross-platform.
- The media plane (WebRTC DTLS-SRTP inside `webrtcbin`) is forced to DHE
  ffdhe4096 with RSA-4096 certificates, and the peer certificate must match
  the SDP fingerprint (hooks in our executables; see `decisions.md`). Each
  handshake is logged:
  `[dtls] client DTLSv1.2 DHE-RSA-AES256-GCM-SHA384 DH/4096 peer-cert RSA/4096`.
  `ECDHE`, `NOT ALLOWED`, `BELOW POLICY` or `REJECTED` there means a problem
  (or an attack) — no media flows for a rejected handshake.
