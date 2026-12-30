# Progress — Internal Conference (compact resume)

> **READ THIS FIRST on restart.** Specs in parent dir `/mnt/Main/VideoServer/`:
> `architecture.md`, `technology.md`, `implementation_plan.md`. Decision log +
> gotchas: `docs/decisions.md`. **Server install / config / operation:
> `docs/server-setup.md`.** Hardware test steps: `docs/hardware-test.md`. Wire
> format: `docs/protocol.md`.
>
> Paths: dev machine `~/VideoServer/conference/` (build dir `build-dev`,
> local GUI build `build-client`); server 10.10.0.5 `/mnt/Main/VideoServer/conference/`
> (build dir `build`). Repo: https://github.com/tubaivan/VideoServer
> (GPL-3.0-or-later). Tags: `V0.1` (security + audio milestone), `V0.2` (chat), `V1.0` (video:
> screen sharing + cameras; first complete release).

## Build & test

```sh
cd ~/VideoServer/conference
cmake -B build-dev -G Ninja -DCONF_CLIENT_PIN=$(cat certs/server.pin) && cmake --build build-dev
ctest --test-dir build-dev -j4 -E sfu --output-on-failure   # 29 suites pass
```

- `test_sfu` fails on GStreamer 1.26 (pre-existing, pure GStreamer; excluded).
- `chat` needs a `prosody` binary (starts its own instance); skipped (exit 77)
  without one.
- The client needs `CONF_CLIENT_PIN` (server SPKI pin) at configure time, or it
  refuses to start.

## Status

| Milestone | State |
|---|---|
| M0 env / M1 SQLite+admin / M2 TLS+signaling / M3 WebRTC audio | DONE + tested |
| **M4 rooms + multi-party audio** | **DONE**: membership, per-room mix-minus, mute, isolation, stale cleanup |
| **M5 Qt5 client + audio quality** | **DONE (on hardware)**: GUI, real mic/speaker, `webrtcdsp` AEC, leave/rejoin/reconnect |
| **Security (2026-12-07)** | **DONE, deployed**: no elliptic curves anywhere (control TLS 1.3 ffdhe4096 + RSA-PSS, RSA ≥ 3072; DTLS DHE-RSA ffdhe4096 + RSA-4096 certs + SDP fingerprint check), mutual TLS with client certificates, per-client network lists |
| **Stability + audio UX (2026-12-08)** | **DONE, deployed**: keepalive, strand per connection (no concurrent SSL), disconnect reasons in logs, mixer timestamp fix, mic/speaker sliders, push-to-talk mode, mute kept across joins, echo self-test rooms, saved levels/devices |
| **Chat (2026-12-08)** | **DONE, deployed (`V0.2`)**: XMPP via Prosody + libstrophe, room chat, private messages, history |
| **M6 screen sharing (2026-12-09)** | **DONE, deployed**: fixed m-lines, switchable VP8 senders (no renegotiation), presenter lease, room view composited on the server (one VP8 encode per room) |
| **M7 cameras (2026-12-10)** | **DONE, deployed (`V1.0`)**: V4L2 / RTP (h264, vp8, jpeg) / test sources, camera grid + presenter strip with names, GUI camera controls, `camera` in client.conf |
| **GStreamer 1.20 + deadlock (2026-12-10)** | **DONE**: SSRC pinned in SDP on GStreamer < 1.22 (room view on Ubuntu 22.04 clients), peer released off streaming threads (fixed the intermittent test hang) |
| **M9 install script (2026-12-10)** | **DONE (tested in test mode, not yet on a real machine)**: `scripts/install.sh server / client BUNDLE / add-client / update`; asks listen addresses + client networks; `/usr/local/bin`, `/var/lib/conference` (user `conference`), systemd unit, Prosody, ufw, client bundles; imports a manual `certs/` setup (same pin). `bind_ip` takes a list of addresses |
| M8 reliability | not started |
| **Client packages (2026-12-11)** | **DONE (Windows: wine; Linux: test mode)**: Windows client cross-compiled with mingw (`docs/windows-client.md`); `scripts/win/package.py` (NSIS `setup.exe`, uninstaller, Apps & features) and `scripts/linux/package.py` (sources + `install.sh`, built on the target), optionally with the client bundle inside (`--with-key`, git-ignored output only); installers update an installation for the same server without a bundle (`docs/client-packages.md`) |
| **Web client (2026-12-25)** | **DONE (tested locally; not yet in a real browser on 10.10.0.5)**: `web/index.html` served by conference-server on `web_port` (token login), audio (browser NS/EC on, AGC off) + chat (XMPP over WebSocket forwarded by the server to Prosody on 127.0.0.1:5280, one-time ticket); `install.sh server` asks for it, `install.sh web-link` prints a login link; no video / screen sharing in the browser |
| **Web login (2026-12-30)** | **DONE (tested locally)**: web users (name + scrypt password, belong to a client), `POST /login` -> 30-day token kept in the browser, the page shows only the login without one, logout, brute-force lock; `conference-admin web-user ...`, `install.sh web-user NAME`; schema 6 |

Server version string: `1.1.0` (`common/version.cpp`), sent in `welcome`.

**Deployed on 10.10.0.5** (Ubuntu 22.04: Qt 5.15.3, GStreamer 1.20, Prosody
0.11/0.12 on Lua 5.2, libstrophe < 0.12): conference-server + Prosody (system
service, `conf.d/conference.cfg.lua`, listening on 127.0.0.1 and 10.10.0.5;
add the LAN address to `--interfaces` if clients come via 192.168.88.x).
Clients use one shared certificate `tuba` (networks
`192.168.88.0/24,10.10.0.0/24,127.0.0.1`); names come from each `client.conf`.

**Measured media scaling** (`tests/measure_media`): CPU **O(N)**, ~0.085
cores/participant in-process; threads ~10/participant server-side. No SFU needed
at target scale for audio.

## Code layout

```
common/          sqlite, schema (v4 + migrations), validation (CIDR lists,
                 host names), frame, message, tls (no-EC policy, mTLS),
                 tls_transport (failure reasons), net, thread_pool, settings
                 (incl. xmpp_*), protocol, config, async_tls (coroutine SSL,
                 last_error)
common/media/    gst_runtime, webrtc_peer (mic/speaker volume elements),
                 pcm_mixer (mix-minus + echo mode), dtls_policy (OpenSSL hooks:
                 DTLS policy, SDP fingerprint check, 4096-bit DTLS certs, and
                 the chat TLS policy for libstrophe)
server/          conference-server: coroutine TLS control on a strand per
                 connection, room_manager (room kinds), per-room mixers,
                 welcome.chat
client/          client (mTLS control + WebRtcPeer answerer), client_settings
                 (client.conf, --server-ip/--port/--config/--connect/--join,
                 save_client_settings), chat_client (libstrophe XMPP),
                 conference-client-gui (Qt5): gui_client.* + gui_main.cpp
admin/           conference-admin (config, clients by id/cert/pin, rooms
                 incl. --echo, migrate)
scripts/         gen_cert.sh (server RSA-4096 + pin), gen_client_cert.sh,
                 gen_prosody_config.sh (standalone or --system conf.d include)
tests/           26 CTest suites (25 run; sfu excluded) + measure_media
docs/            decisions.md, protocol.md, hardware-test.md
```

## Database (schema v4)

- `clients(id, network, cert_pin UNIQUE, enabled)` — no names (display names
  come from `client.conf`); `network` is a comma-separated CIDR list. Admin
  commands take `<client>` = id, certificate file or pin.
- `rooms(id, name, enabled, capacity, kind)` — `kind` = `conference`
  (mix-minus) or `echo` (each participant hears only themselves, 2 s later).
- `server_config`: bind/port/threads/cert/key + `xmpp_domain`,
  `xmpp_muc_domain`, `xmpp_port`, `xmpp_host` (empty `xmpp_domain` = no chat).
- `conference-admin <db> migrate` upgrades 1 → 4 in place (prints old client
  names with their ids); the server refuses an out-of-date schema.

## Audio pipeline notes

- **Separate pipeline per peer**; PCM relayed/mixed in code (`PcmMixer`), mix
  = total − own, at most one round per ~20 ms (O(N)).
- **Mixed buffers have no PTS** — the recipient's appsrc (`do-timestamp`)
  stamps them. Copying the triggering frame's PTS mixed different
  participants' time origins (join times) → playback lagged up to ~1 minute.
- **Echo rooms**: `PcmMixer(echo=true, 100 frames)` — own audio back after 2 s,
  silence during warm-up and while muted.
- **Mute**: server keeps the client's last `media.state` across joins and
  applies it when the peer is added to a mixer.
- **Client levels**: `volume` element after `webrtcdsp` on the mic path (so AGC
  doesn't undo it) and before the echo probe on the playback path; 0–200 %,
  `mic_volume` / `speaker_volume` in `client.conf`, "Save levels and devices".
- **Push-to-talk**: Space via an application event filter (auto-repeat
  ignored, not while typing); "Push-to-talk mode" = muted unless held.
- Two machines in one room still echo a little (AEC only cancels its own
  speaker) — use headphones / separate rooms.

## Chat (XMPP)

- Prosody: anonymous login, MUC rooms named like conference rooms
  (persistent, history 50, MAM 1 year, `muc_room_locking = false`), TLS 1.3 /
  ffdhe4096 / RSA only, no s2s. Access control = listening interfaces only.
- `conference-server` sends `welcome.chat {domain, muc, port, host}`; the
  client connects to `host` (default: the control server's address), checks the
  certificate against the same SPKI pin, and joins `<room>@<muc>` when it joins
  the conference room (nick = display name, conflicts → "name (2)").
- libstrophe exposes no SSL_CTX: the `SSL_CTX_set_default_verify_paths` hook
  applies the control-channel TLS policy (OpenSSL's default groups lack
  ffdhe4096). Works with libstrophe 0.11 (server) and 0.14 (dev).
- Private messages are MUC private messages within a room; not archived
  server-side (anonymous accounts).
- GUI: right half of the window — room tab, `@nick` private tabs, unread `*`.

## Key gotchas (see decisions.md for more)

- GStreamer: `create-offer`/`set-*-description` take `GstPromise` by value;
  offers need a full NULL→PLAYING with media linked; answerer PLAYING before
  `set-remote-description`; `g_main_context_invoke()` doesn't block reliably.
- **OpenSSL forbids concurrent SSL_read/SSL_write on one SSL.** Server: reader
  and writer coroutines of a connection run on one strand. Client: one I/O
  mutex, and `receive()` polls for data before taking it. Interleaving caused
  bogus "read failed: timed out" disconnects under load.
- Server sends no TLS session tickets (a client reading under its lock would
  block on a non-application record).
- `gen_prosody_config.sh --system` must leave the file readable by the
  `prosody` group (fixed in the script).
- GCC `-Wmismatched-new-delete` warning on Boost.Asio coroutines in
  `server.cpp` is a known false positive.

## Open items / ideas

- Prosody on 10.10.0.5: add the LAN address to `--interfaces` if needed.
- Mic level meter in the GUI (see what you send without the echo room).
- Chat login by a one-time token from conference-server instead of anonymous,
  if open access on the VPN/LAN becomes a problem.
- Optionally disable AGC in `webrtcdsp` if background noise is boosted.
- `test_sfu` failure on GStreamer 1.26; M6 SFU wiring.
- Target distro/desktop (Wayland vs X11), participant count, per-room ACLs.
