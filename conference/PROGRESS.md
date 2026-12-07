# Progress — Internal Conference (compact resume)

> **READ THIS FIRST on restart.** Specs in parent dir `/mnt/Main/VideoServer/`:
> `architecture.md`, `technology.md`, `implementation_plan.md`. Decision log +
> gotchas: `docs/decisions.md`. Code root: `/mnt/Main/VideoServer/conference/`.

## Build & test

```sh
cd /mnt/Main/VideoServer/conference
cmake -B build -G Ninja && cmake --build build
ctest --test-dir build --output-on-failure   # 24 suites (test_sfu fails on GStreamer 1.26, see decisions.md)
```

## Status

| Milestone | State |
|---|---|
| M0 env / M1 SQLite+admin / M2 TLS+signaling / M3 WebRTC audio | DONE + tested |
| **M4 rooms + multi-party audio** | **DONE**: room membership, per-room mix-minus, mute, cross-room isolation, stale-participant cleanup — all tested |
| **M5 Qt5 client + audio quality** | **DONE (verified on hardware)**: Qt5 Widgets GUI (rooms, participants, name, device selection, mute, push-to-talk, speaking indicator), real mic/speaker, `webrtcdsp` echo cancellation, leave/rejoin/reconnect |
| **M6 screen sharing** | **in progress**: VP8 video path + **SFU relay spiked & feasible** (`test_video`, `test_sfu`) + **presenter lease** (`screen.request`/`grant`/`release`, one per room, auto-release on leave/disconnect — `test_presenter`); server SFU wiring next |
| M6 screen / M7 camera / M8 reliability / M9 deploy | not started |
| **Security update (2026-12-07)** | **DONE (tested in-process; not yet deployed to 10.10.0.5)**: no-EC TLS policy (ffdhe4096 + RSA-PSS, RSA ≥ 3072), mutual TLS with per-client certificates, per-client CIDR networks (schema v2 + `migrate`), client binds any address, `client.conf` + `--server-ip`. Media-plane DTLS: DHE ffdhe4096, RSA-4096 certificates, peer certificate checked against the SDP fingerprint (webrtcbin does not) — OpenSSL hooks in `common/media/dtls_policy`, `test_dtls_policy`; stays on OpenSSL |

Version `0.5.0-M4`. Loopback `127.0.0.1` = placeholder "VPN".

**Measured media scaling** (`tests/measure_media`): CPU is **O(N)** — ~0.085
cores/participant in-process (~0.04 server-side); threads O(N) ~10/participant
server-side (GStreamer-inherent). **No SFU needed at target scale.**

## Code layout

```
common/          shared lib: sqlite, schema (versions + migrations),
                 validation (incl. CIDR), frame, message, tls (no-EC policy,
                 mTLS), tls_transport, net, thread_pool, settings, protocol,
                 config, async_tls (full-duplex SSL coroutine adapter)
common/media/    gst_runtime (GLib thread) + webrtc_peer (webrtcbin wrapper)
                 + pcm_mixer (N-client mix-minus, frame-coalesced)
server/          conference-server: async coroutine TLS control + room_manager
                 + per-room mix-minus media (peer on room.join)
client/          conference-client: mutual TLS + control + WebRtcPeer answerer;
                 client_settings (client.conf + command line);
                 conference-client-gui (Qt5 Widgets, M5): gui_client.* + gui_main.cpp
admin/           conference-admin CLI (SQLite config/rooms/clients, migrate)
scripts/         gen_cert.sh (server, RSA-4096), gen_client_cert.sh (client)
tests/           24 CTest suites + measure_media (manual scaling tool)
docs/            decisions.md, protocol.md
spike/           webrtc_loopback.c (standalone spike)
```

## M4.2 mix-minus — status + remaining

Goal: per-recipient mix-minus (each client hears everyone else, not themselves).
**DONE for N clients, wired into the server** (`test_mixminus` and
`test_room_mixminus` pass: A=sine hears silence, B/C=silence hear A's tone).
`common/media/pcm_mixer.{hpp,cpp}` sums the other clients' latest frames
(saturating clip) and pushes each mix; `server/server.cpp` creates a `WebRtcPeer`
per connection on `room.join` and wires it into the room's `PcmMixer`.

- **Separate pipeline per peer** (a shared pipeline forms a graph cycle).
- **Relay/mix PCM in code**: `enable_audio_receive` gives each client's decoded
  PCM (`GstSample*`); `PcmMixer::on_pcm` pushes the mix to each peer's
  `enable_audio_send` appsrc.
- **`appsrc` caps must include `layout=interleaved`** (else `not-negotiated`).
- **Per-room mixers**: the server keeps a `map<room, shared_ptr<PcmMixer>>`;
  `room.join` adds the session's appsrc, `room.leave`/disconnect removes it
  (before the peer is destroyed, since the peer owns the appsrc).
- **Passive appsrc needs a silence bootstrap**: unlike `audiotestsrc`, the
  mix-minus appsrc produces nothing until the mixer pushes, so the webrtcbin
  never emits `on-negotiation-needed` → no offer. The server pushes a few
  silence buffers after `create_offer()` to establish caps and trigger the offer.
- **Frame coalescing (O(N) fix)**: `PcmMixer` emits at most one round of mixes
  per ~20 ms (wall-clock throttle) and computes `mix = total - own` (sum once).
  Without this, every incoming frame re-encoded N-1 peers → O(N²) CPU. Measured
  steady-state CPU is now O(N), ~0.085 cores/participant in-process.
- **Shared ownership**: cross-object callbacks hold `std::shared_ptr` (e.g. the
  mixer) so it stays alive exactly as long as it's referenced — do NOT rely on
  declaration order.

Remaining (later milestones): dynamic mid-room re-negotiation optimization
(currently a fresh peer per join), and per-recipient video.

## M4 mute + validation

- **Mute** (`media.state {muted: bool}`): `PcmMixer::set_muted` excludes a muted
  participant from everyone else's mix (they still hear others); `RoomManager`
  tracks and broadcasts the mute via `participant.update`. Tested by
  `test_room_mute` (b hears a → a mutes → b hears silence → a unmutes → b hears a).
- **Cross-room isolation**: one `PcmMixer` per room, so audio never leaks across
  rooms. Tested by `test_room_isolation` (a sine in `standup` is inaudible to the
  silence-only `general` room).
- **No stale participants**: leave/disconnect removes the session from the mixer
  before the peer is destroyed. Tested by the `test_room_mixminus` leave check.
- **Safe clipping**: saturating clip in `emit_mixes` (int32 accumulator → clamp to
  int16).

## M5 Qt5 GUI client — done

`client/gui_client.{hpp,cpp}` + `client/gui_main.cpp` build `conference-client-gui`
(Qt5 Widgets, guarded by `Qt5_FOUND`). `ClientController` (QObject) runs the
blocking `ConferenceClient` connect + receive loop on a worker thread and forwards
control events to the UI thread via queued signals; `MainWindow` shows connection
status, an editable name field, a room list + join/leave, a participant list (from
snapshot/update, with muted + 🔊, and a mute checkbox + push-to-talk button.
Device selection (mic/speaker combo boxes) enumerates PulseAudio devices via
`pactl`; the "Connect" button is user-triggered so devices can be chosen first.

**Real audio**: `WebRtcPeer::add_mic_source()` (autoaudiosrc → pulsesrc fallback)
replaces the synthetic send source, and `WebRtcPeer::enable_speaker()` links the
receive tee to `autoaudiosink`. `ConferenceClient::start_real_audio()` wires both
for the GUI. The console client still uses synthetic audio for tests.

**Echo cancellation** (`WebRtcPeer::enable_echo_cancellation()`): inserts
`webrtcdsp` (WebRTC AudioProcessing — AEC + noise suppression + gain + high-pass)
into the mic path, normalized to 48 kHz S16LE mono, with a `webrtcechoprobe` in
the playback path (`tee → probe → sink`) as the far-end reference. This is
cross-platform (works wherever GStreamer does), unlike PulseAudio's Linux-only
`module-echo-cancel`. The probe is created eagerly (before PAUSED) — the webrtcdsp
errors if it can't find its probe at startup. A compiled-in `audio_source`/
`audio_sink` override (`CONF_CLIENT_AUDIO_SOURCE`/`SINK`) still allows pointing at
a specific PulseAudio device where desired.

**Speaking indicator** is server-side (`RoomManager::update_speaking`), broadcasting
`participant.update {event:"speaking"}` to the room (including the speaker).

Remaining M5 (optional, not blocking):
- Two-machine echo-cancellation verification (mic near speaker; far end hears no
  self-echo).
- Per-participant speaking *levels* (currently a bool), Opus FEC.

## Key GStreamer gotchas (from decisions.md, non-obvious)

- `create-offer`/`create-answer`/`set-*-description` take `GstPromise` **by
  value**, not `&promise`.
- Promise reply is a `GstStructure`; extract via
  `gst_structure_get(reply,"offer"/"answer",GST_TYPE_WEBRTC_SESSION_DESCRIPTION,&d,NULL)`.
- `gst_webrtc_session_description_new()` takes ownership of the SDP message.
- Offer only carries codec caps/SSRC if the pipeline does a full NULL→PLAYING
  transition with media linked (build in NULL, then play).
- Answerer must be PLAYING before `set-remote-description`.
- `g_main_context_invoke()` does NOT block reliably → use idle `GSource` +
  `std::promise`/`future` (see `gst_runtime.cpp`).
- Concurrent SSL read (one thread) + write (callbacks): `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`
  + write mutex; `shutdown(fd,SHUT_RDWR)` before `SSL_free` to unblock a reader.

## Unresolved / needs user

- Target distro/desktop (Wayland vs X11), participant count, per-room ACLs,
  distribution/licensing. Server is at 10.10.0.5, first client alice at
  10.10.0.10; clients may also connect from the server's LAN (per-client CIDR).
- `test_sfu` failure on GStreamer 1.26.
