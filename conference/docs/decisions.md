# Decision log

Recorded decisions, deviations, and open questions. Update as implementation
proceeds. See implementation_plan.md "Agent workflow and acceptance".

## Resolved decisions (2026-11-29)

- **Chat is in scope**, delivered via a **self-hosted XMPP server (Prosody)**,
  decoupled from the WebRTC media plane. Chat-only integration (no Jingle): the
  custom pinned-TLS control protocol remains authoritative for media signaling
  (SDP/ICE), authorization, and room membership.
- **Client auth to Prosody = per-peer SASL accounts** (username/password or
  SCRAM), one per VPN peer, managed in Prosody config. This relaxes the spec's
  "no user login" rule, scoped strictly to the chat channel; the media control
  plane keeps its IP-allowlist + SPKI-pin model. *(Superseded 2026-12-07: the
  control plane now uses mutual TLS with client certificates + per-client
  networks; see "No elliptic curves, mutual TLS, client networks".)*
- **XMPP client library = QXmpp (Qt5)** via the packaged `libqxmpp-dev`.
- **GUI toolkit = Qt5 Widgets**, not Qt6. Rationale: makes the entire dependency
  set apt-installable on Ubuntu 22.04 (packaged QXmpp, no from-source builds);
  the Widgets API is source-compatible with Qt6 for our needs; GStreamer does
  the heavy media lifting; screen capture is portal/ximagesrc (Qt-version
  independent). Qt 5.15 is in maintenance but Ubuntu backports security fixes —
  acceptable for an internal tool.

## Environment (M0)

- **Date:** 2026-11-29
- Actual build host is **Ubuntu 22.04.5 LTS (jammy)**, not Debian 13 / Ubuntu
  24.04 as assumed in technology.md.
- Compiler: g++ 12.3.0 (C++20 OK). The `clang++` on PATH is a ComputeCpp fork
  and is not used.
- Missing dev packages detected: `libgstreamer-plugins-bad1.0-dev`
  (gstreamer-webrtc-1.0), `qtbase5-dev`, `nlohmann-json3-dev`.
- GStreamer 1.20.3, OpenSSL 3.0.2, SQLite 3.37.2, Boost.Asio present.

### Blockers
1. Install missing packages (or document a container/other host) before M2/M3.
   `sudo` currently requires a password, so the agent cannot install them.
2. Confirm the real target distro/desktop and VPN interface/IPs (see
   "Decisions requiring confirmation" in implementation_plan.md).

### Missing packages (present in Ubuntu 22.04 repos, not installed)
- `libgstreamer-plugins-bad1.0-dev` (gstreamer-webrtc-1.0)
- `qtbase5-dev` (Qt5 Widgets)
- `nlohmann-json3-dev` (JSON)
- `libqxmpp-dev` (QXmpp, Qt5)
- `prosody` (XMPP server)

## Design review highlights (2026-11-29)

Top engineering risks to resolve early, before committing to the media
architecture:

1. **Encoded forwarding (screen share + audio SFU fallback) is the #1 risk and
   is currently deferred to M6.** `webrtcbin` owns one peer connection; it has
   no first-class RTP-relay API. Must be spiked in the M0/M1 timeframe, not M6.
2. **Mix-minus fallback is circular**: the "SFU forwarding" escape hatch for M4
   is itself the same unsolved hard problem as M6. Resolve via the same spike.
3. *(Resolved 2026-12-07: mutual TLS + per-client networks.)* **Access control reduces to "VPN IP allowlist only"** — no login/secret means
   any device on the VPN speaking the protocol is authorized. Requires explicit
   sign-off.
4. **Compiled-in SPKI pin cannot rotate without redeploying every client.** Decide
   whether that's acceptable or clients embed a pin set + version.
5. **GLib / Boost.Asio / Qt three-way threading** (M3/M5) is the classic
   deadlock/use-after-free source; needs careful executor marshaling design.
6. **Wayland vs X11 determines the entire screen-capture path** (portal vs
   ximagesrc); still undeferred, blocks M6.
7. **"Verify selected ICE pair / reject non-VPN" has no implemented mechanism**
   in `webrtcbin`; must be specified, not assumed (firewall is the real control).

Recommended first vertical slice (before anything else): loopback Opus via
`webrtcbin` between two processes with hardcoded SDP over a local socket — no
TLS, SQLite, or UI. If that fails, the whole media architecture is in question.

## Open decisions requiring user confirmation

- VPN technology / interface / IPs (anti-spoofing is a hard requirement).
- Target distro + desktop environment (Wayland vs X11 affects M6 capture).
- Desired participant count (spec: 10–20 test target, not a guarantee).
- Whether per-room ACLs are required.
- Distribution / licensing policy (Qt LGPL vs commercial).

## Defaults in use (until confirmed)

- Mix-minus audio (server decode/mix/encode) — proposed, not yet benchmarked.
- VP8 video, 1080p 10–15 fps for screen share.
- C++20 baseline.
- Control port default 8443 (per-deployment, pinned per client).

## Media-plane DTLS without elliptic curves — 2026-12-07

**Measured before the change** (instrumented `test_webrtc_peer`, GStreamer
1.26 + OpenSSL 3.5): webrtcbin's DTLS-SRTP negotiated DTLS 1.2
`ECDHE-RSA-AES256-GCM-SHA384` over **X25519**, with a per-session
auto-generated RSA-2048 certificate; SRTP profile `AES128_CM_SHA1_80`. So the
media keys came from an elliptic curve even after the control channel was
fixed.

**Why it needed a hook.** GStreamer's dtls plugin (`libgstdtls`, linked to
OpenSSL) creates its own `SSL_CTX` with
`SSL_CTX_set_cipher_list("ALL:!ADH:!LOW:!EXP:!MD5:@STRENGTH")` and sets no
groups and no DH parameters; there is no API to change that. Tried and
rejected:

- A process-wide OpenSSL config (`system_default`, `Groups = ffdhe4096`)
  removes ECDHE, but the plugin's server has no DH parameters (`DHParameters`
  is not allowed in the system section; `dh_auto` is off), so it fell back to
  plain RSA key transport (`AES256-GCM-SHA384`): no forward secrecy, RSA-2048.
- Replacing OpenSSL with MbedTLS: the plugin is written against OpenSSL (89
  OpenSSL symbols); replacing it means maintaining a forked DTLS plugin.
  **Decision: stay on OpenSSL** — GStreamer depends on it in-process anyway.

**Implementation** (`common/media/dtls_policy.{hpp,cpp}`). Every executable
that links `conference-common` exports `SSL_CTX_set_cipher_list`
(`-Wl,--dynamic-list=common/media/dtls_policy.dynlist`), so the dynamically
loaded plugin binds to our definition. For DTLS contexts (`DTLS_method`
family) it ignores the requested list and sets:

- ciphers `DHE-RSA-AES256-GCM-SHA384:DHE-RSA-CHACHA20-POLY1305`,
- groups `ffdhe4096` (also covers a future DTLS 1.3),
- `dh_auto` off + ffdhe4096 DH parameters,
- an info callback that logs every completed handshake (`[dtls] ...`) and
  records it (`dtls_policy::handshakes()`).

Other contexts are passed through to OpenSSL unchanged (our control channel
never calls it). `GstRuntime` calls `dtls_policy::install()` first, which
throws if the executable does not export the hook — fail closed rather than
silently using X25519.

**Result** (measured): `DHE-RSA-AES256-GCM-SHA384`, server DH key 4096 bits,
on both ends; media flows. `test_dtls_policy` asserts this on a real
webrtcbin handshake and fails if GStreamer stops going through
`SSL_CTX_set_cipher_list` or negotiates anything else.

**Certificates and fingerprint check (option 3, same day).**

- Measured: **webrtcbin does not verify the peer's DTLS certificate against
  the SDP `a=fingerprint`.** With the offer's fingerprint corrupted, the
  handshake still completed and media flowed. So the media plane was not bound
  to the authenticated control channel: anyone on the network path could have
  terminated DTLS with their own certificate (man in the middle).
- Fix: `WebRtcPeer` stores the remote SDP's fingerprints (the SDP arrives over
  the mutual-TLS control channel). `SSL_set_verify` is interposed for DTLS
  connections: our wrapper runs GStreamer's verify callback, during which the
  dtls element emits `notify::peer-pem` synchronously; our handler checks the
  certificate (sha-256/384/512 fingerprint match, RSA ≥ 3072) and reports the
  verdict on that thread; the wrapper then fails the handshake on a mismatch
  (or if no verdict was reported — fail closed). No SRTP keys exist yet at that
  point, so nothing is sent to an impostor.
- GStreamer's auto-generated DTLS certificate was RSA-2048. Setting our own
  certificate through the `pem` property does not work: webrtcbin builds the
  SDP fingerprint before the dtlssrtpdec is reachable, so the SDP advertised
  GStreamer's certificate while the handshake used ours (measured). Instead
  `RSA_generate_key_ex` (deprecated; called only by the plugin) is interposed
  to raise the size to 4096; GStreamer generates and fingerprints the
  certificate itself, so the SDP and the handshake agree. One certificate per
  process, generated on first use (~0.2–0.5 s).
- Measured result: `DHE-RSA-AES256-GCM-SHA384`, DH 4096, peer certificate
  RSA/4096 on both ends; a tampered fingerprint → `[dtls] REJECTED: peer
  certificate does not match the SDP fingerprint`, no media.
  `test_dtls_policy` covers all of it.

**Limits / follow-ups.**

- Linux/ELF-specific (symbol interposition of `SSL_CTX_set_cipher_list`,
  `SSL_set_verify`, `RSA_generate_key_ex`; `common/media/dtls_policy.dynlist`).
  Re-check on every GStreamer/OpenSSL upgrade; `test_dtls_policy` is the guard.
- Clients from before this change cannot connect anyway (mutual TLS on the
  control channel); their RSA-2048 DTLS certificate would also be refused.
- SRTP itself is AES-128-CM / HMAC-SHA1-80 (symmetric; not affected by the
  ECC question).

## No elliptic curves, mutual TLS, client networks — 2026-12-07

**Why.** In early December 2026 the NSA published an advisory about "recent
discoveries that impact the security of some cryptographic systems currently in
use", widely read as concerning elliptic-curve cryptography (P-256 in
particular). As of 2026-12-07 no break has been published and experts disagree
(some report P-256 broken; a former NSA cybersecurity director says ECC is
solid and RSA is unaffected). Decision: stop depending on elliptic curves on the
control channel now, without waiting for details.

**Crypto policy** (`common/tls.cpp` `apply_crypto_policy`, server + client):

- TLS 1.3 only.
- Key exchange: `ffdhe4096` only. The previous default was X25519 (an elliptic
  curve) — replacing only the certificate would not have been enough.
- Signatures: RSA-PSS only (SHA-512/384/256). Certificates: RSA-4096 from the
  scripts; anything that is not RSA ≥ 3072 bits is refused when loading our
  own key, on `client add`, and from the peer (`require_rsa_key`).
- OpenSSL security level 3.
- Chosen over post-quantum ML-DSA/ML-KEM because it works on OpenSSL 3.0
  (Ubuntu 22.04) as well as 3.5, and because recent theoretical results on
  lattices make a pure lattice scheme a less conservative choice today.
  Revisit when the advisory's details are public.

**Mutual TLS.** Every client has its own self-signed RSA-4096 certificate
(`scripts/gen_client_cert.sh`). The server requires a client certificate,
accepts self-signed ones at the TLS layer (TLS 1.3 CertificateVerify still
proves key possession) and identifies the client by its SPKI SHA-256 pin in
`clients.cert_pin`. The client key lives in `~/.config/conference/client.key`
(0600), never in the executable. Because TLS 1.3 completes the client side
before the server has checked the client certificate, a rejected client sees
the failure on its first read, not in `SSL_connect`.

**Client networks.** `clients.ip` (exact address) became `clients.network`
(CIDR; a bare address = /32 or /128). A connection is accepted when the
certificate pin belongs to an enabled client **and** the source address is
inside that client's network. Host bits must be zero (`192.168.0.5/24` is
rejected with a suggestion) so a typo cannot silently widen access.
IPv4-mapped IPv6 peers are matched against IPv4 networks.

**Schema version 2** (`common/schema.{hpp,cpp}`): `clients(name UNIQUE,
network, cert_pin UNIQUE NULL, enabled)`. `database/schema.sql` creates v2 on a
fresh database; `conference-admin <db> migrate` (also run by `init`) upgrades
v1 in place with the create-copy-drop-rename procedure, foreign keys off during
the copy so `room_members` survives. Duplicate names get a `-<id>` suffix;
migrated clients have no pin and cannot connect until `client set-cert`. The
server and the admin CLI refuse to work on an out-of-date schema.

**Schema version 3 — no client names on the server (2026-12-07).**
`clients(network, cert_pin UNIQUE NULL, enabled)`. A participant's display
name is client configuration (`name = ...` in `client.conf`, sent in hello),
not server state; the server identifies a client only by certificate pin (logs
say `client <id>`; a hello without a name gets `client-<id>`). Admin commands
take `<client>` = id, certificate file or pin; `client add <network> <crt|pin>`.
Migration 2 -> 3 keeps ids (so `room_members` is untouched) and
`conference-admin migrate` prints the old id -> name mapping first.

**Schema version 4 — echo rooms (2026-12-08).** `rooms.kind` is
`'conference'` (mix-minus) or `'echo'`: the mixer sends each participant only
their own audio, delayed 100 frames (2 s), silence during warm-up and while
muted. It lets a user check microphone, levels and speakers through the real
server path. `room add <name> [cap] --echo`.

**Mixer timestamps (2026-12-08).** Mixed buffers are pushed without a PTS; the
recipient's appsrc (`do-timestamp`) stamps them. Copying the PTS of the frame
that triggered the round mixed time origins of different participants'
pipelines (each starts at its join), so playback lagged or dropped by the
difference in join times (observed: ~1 minute).

**Client side.** The client connects from any local address (no
`CONF_CLIENT_LOCAL_IP`; the kernel picks the interface by route), so it works
from the server's LAN as well as over the VPN. Runtime settings come from
`~/.config/conference/client.conf` and the command line (`--server-ip`,
`--port`, `--config`, `--print-config`) over the compiled-in defaults. The
server pin is deliberately not configurable at runtime.

**Breaking changes.** Old clients cannot talk to a new server and vice versa.
Deploy order: new server certificate (`gen_cert.sh`), `migrate` the database,
issue client certificates and `set-cert`, rebuild clients with the new pin.

**Media plane** — see "Media-plane DTLS without elliptic curves" above.

**Other findings during this work.**

- `test_sfu` fails 3/3 on Debian 13 (GStreamer 1.26) — "viewer received 0
  frames". It is a pure GStreamer test with no TLS, unaffected by these
  changes; likely a GStreamer 1.20 → 1.26 behaviour difference. Open.
- The GUI client disconnected after ~10 s idle: the socket has a 10 s receive
  timeout and the GUI never sent `ping`. Fixed with a 4 s keepalive ping.
- The GUI's device lists were empty without `pactl` (`pulseaudio-utils`).

## Shared-ownership hardening (2026-11-29)

Two lifetime fixes applied across the codebase:

- **Server control writes** are now owned by a `common::tls_transport` `SslWriter`
  (a `shared_ptr` that owns the `SSL*` and a write mutex). The RoomManager and
  the media peer's callbacks capture the `shared_ptr`, so the SSL object lives
  exactly as long as any writer — independent of teardown order. This also
  fixed a latent bug where a send-failure path freed the SSL without
  unregistering the participant.
- **`WebRtcPeer` inherits `std::enable_shared_from_this`** and is owned by
  `shared_ptr` everywhere. GStreamer **promise** callbacks (`offer/answer/remote
  set`) and the **appsink** `new-sample` callback (which run on the webrtcbin's
  internal thread / the streaming thread, not the GLib thread) now receive a
  heap-allocated `std::weak_ptr` (freed via the promise's `GDestroyNotify` or the
  signal's `GClosureNotify`), and `lock()` it first:
  `if (auto self = weak->lock()) { ... }`. This closes the in-flight-callback
  use-after-free during teardown.
- The GLib-thread signal handlers (`on-negotiation-needed`, `on-ice-candidate`,
  `pad-added`) keep raw `this`: they are dispatched on the same GLib thread as
  the teardown `rt_.invoke`, so they cannot race it. Also, `weak_from_this()` is
  only valid *after* the `shared_ptr` is constructed, so it cannot be used from
  the constructor (`do_init`).

## Async control plane (coroutines) — 2026-11-29

Converted `server.cpp` from blocking thread-per-connection to C++20 coroutines.
Rationale: thread-per-connection scales poorly and the user objects to the cost.

- **Full-duplex SSL vs `asio::ssl::stream`.** `asio::ssl::stream` documents "all
  async ops in the same strand" (read+write serialized), which breaks the
  required concurrent read (blocked awaiting client) + proactive write
  (`media.offer`/`media.ice`). Boost 1.74 has no `experimental::channel` and no
  `awaitable_operators`, so no await-any. **Decision:** a small raw-OpenSSL async
  adapter (`common/async_tls.{hpp,cpp}`) over an Asio `tcp::socket`, with
  `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE`, driving
  `SSL_read`/`SSL_write` off `socket.async_wait(read|write)`. This is the correct
  full-duplex path (mirrors what the blocking client already does).
- **Writer queue without `channel`.** Each connection runs a dedicated writer
  coroutine draining a `WriteQueue` (`std::deque` + mutex); wakeup is a 5 ms
  `steady_timer` poll (no lost-wakeup race). The read loop and the writer run as
  independent coroutines on the same `io_context`.
- **Connection registry + clean shutdown (use-after-free fix).** `stop()` must
  **close** every live connection (tracked in `conns_`) so the read/write
  coroutines wake with an error and finish, destroying their `WebRtcPeer` while
  `rt_` (GstRuntime) is still alive. The earlier `io().stop()` abandoned frames,
  which were then destroyed during `~io_context` **after** `rt_` was gone — a
  use-after-free in `WebRtcPeer::~WebRtcPeer` → `rt_.invoke`. This is the raw-
  reference lifetime hazard the shared-ownership rules warn about; the registry
  fixes it by draining before member teardown.
- **SIGPIPE must be ignored.** A write to a peer that already closed its
  connection returns `EPIPE`, not a process-killing `SIGPIPE` (SSL writes use
  `write()`, so `MSG_NOSIGNAL` is unavailable). Added `signal(SIGPIPE, SIG_IGN)`
  in `net::tcp_connect`/`tcp_listen` (covers client + tests) and in
  `server/main.cpp` (the server uses Asio, not `net::`).
- `std::exchange` bug: `#include <utility>` must precede the Asio headers.
- **`g_main_loop_quit` startup race (GLib).** `g_main_loop_quit` is a *no-op* if
  it runs before `g_main_loop_run` has set `is_running` — so a runtime created
  and destroyed quickly (e.g. a client that fails to connect) left its GLib
  thread running forever, hanging the destructor's `join()`. Replaced
  `g_main_loop_run`/`quit` with an explicit `std::atomic<bool> stop_` +
  `g_main_context_iteration(context, TRUE)` loop + `g_main_context_wakeup`,
  which is race-free: the flag is checked before every blocking iteration.
- **`io_context` never drains if any coroutine keeps a timer armed.** The
  per-connection writer polls a 5 ms timer; an abandoned writer (e.g. the
  authorize-fail path used to spawn a writer and `co_return` without closing
  its queue) kept `run()` alive forever. Spawn the writer only after
  authorization, and always `queue->close()` on the way out.

## Media-plane scaling measurement — 2026-11-29

Measured the mix-minus media plane with `tests/measure_media.cpp` (N server +
N client `webrtcbin`s in-process, `run build/tests/measure_media N`).

- **Threads are O(N), ~20.5/participant in-process** (~10/participant for the
  real server, since it only runs the server half). This is GStreamer-inherent
  (DTLS/ICE/streaming threads per `webrtcbin`) and unaffected by the async
  control-plane refactor.
- **CPU looked O(N²) initially — that was a measurement artifact.** Cumulative
  CPU included the one-time DTLS/ICE negotiation. Measuring the steady-state
  delta (sleep 3 s, then delta over 5 s) shows **CPU is O(N), ~0.085
  cores/participant in-process** (~0.04/participant server-side): 0.078 → 0.093
  cores/participant from N=1 → 10.
- **The real media-inefficiency was O(N²) re-encoding in `PcmMixer`.** The
  original `on_pcm` pushed N-1 mixes *per incoming frame* (i.e. N-1 re-encodes
  per participant per 20 ms round). Fixed two things:
  1. Sum once (`total`), then per-recipient mix = `total - own` (O(N) sample
     adds, was O(N²); reusable `scratch_` buffer, no per-call alloc).
  2. **Frame coalescing**: emit at most one round of mixes per ~20 ms
     (wall-clock throttle), so each participant is encoded once per round, not
     N-1 times. This is what actually made CPU O(N).
- **Conclusion: no SFU forwarding needed at target scale.** Mix-minus CPU is
  linear (~0.04 cores/participant server-side); the limiting factor is thread
  count (~10/participant), which only matters at hundreds of participants — a
  different architecture anyway. The encoded-forwarding/SFU spike (M6) can stay
  deferred.

## M6 SFU (encoded forwarding) spike — 2026-11-30

**Result: FEASIBLE.** Relayed the presenter's VP8 RTP through the server without
re-encoding (`tests/test_sfu.cpp`, 59 frames → viewer).

- **`webrtcbin`'s `pad-added` exposes the *decrypted RTP* (`application/x-rtp`),
  not decoded media.** This is the hook for the relay: don't depayload/decode it,
  link it straight into another peer's send pad. Added `WebRtcPeer::set_on_rtp_pad`.
- **The send side is `request_pad("sink_%u")`** (`WebRtcPeer::request_rtp_sink`),
  which accepts `application/x-rtp` and creates the send transceiver. The opaque
  `GstWebRTCRTPTransceiver`/`Receiver`/`Sender` in GStreamer 1.20 have no public
  RTP access, so the pad-level relay is the only clean route.
- **The relay peers must share one pipeline**: linking RTP pads across separate
  pipelines fails with `GST_PAD_LINK_WRONG_HIERARCHY`. The two server-side peers
  (`server-in`, `server-out`) use a shared `GstPipeline`.
- **SSRC is currently passed through unchanged.** The spike works because the
  viewer's `webrtcbin` doesn't validate the incoming SSRC. A production SFU needs
  SSRC rewriting, payload-type remapping (if they differ), keyframe/PLI handling
  for late joiners, and RTCP forwarding — all follow-on work, not blockers.

## M6 screen sharing — 2026-11-30

Video path added to `WebRtcPeer` (alongside audio):

- `add_video_source("screen" | "test")` — `ximagesrc` (or `videotestsrc`) →
  `videoconvert` → `videoscale` → 1080p10 → `vp8enc` → `rtpvp8pay` → `webrtcbin`.
- `enable_video_receive(fn)` — `webrtcbin` → `rtpvp8depay` → `vp8dec` →
  `videoconvert` → `appsink`.
- `do_on_pad_added` now dispatches audio vs. video m-lines. `tests/test_video.cpp`
  verifies presenter→viewer VP8 (60 frames).

## M5 UI refinements — 2026-11-29

- **Speaking indicator** is server-side: the server computes the RMS of each
  participant's decoded frame in the receive callback and calls
  `RoomManager::update_speaking` (hysteresis: on above 0.05, off below 0.01),
  which broadcasts `participant.update {event:"speaking", speaking:bool}` only on
  state change. The client highlights the speaker in the participant list. This
  is necessary because mix-minus delivers a single mixed stream, so a client
  cannot tell who is speaking from the audio alone.
- **Push-to-talk**: a hold-to-talk button (spacebar) sends `media.state
  {muted:false}` on press and `{muted:true}` on release.
- **Device selection**: enumerated via `pactl list sources/sinks` (PulseAudio
  name + description) because GStreamer 1.20's `GstDeviceMonitor` exposes the
  display name but not the `pulsesrc`/`pulsesink` device string
  (`gst_device_get_name` only landed in 1.22). The selected `device-name` is
  passed via `ConferenceClient::set_audio_devices`. Connect is now user-triggered
  (a "Connect" button) so devices can be chosen before the media peer is created.
  The default (empty device) stays cross-platform (autoaudiosrc/autoaudiosink).

## M5 echo cancellation — webrtcdsp (cross-platform) — 2026-11-29

- **Decision: `webrtcdsp` (WebRTC AudioProcessing) for AEC/NS/AGC/high-pass**, not
  PulseAudio's `module-echo-cancel`. Rationale: `webrtcdsp` is cross-platform (it
  ships with GStreamer wherever GStreamer runs), self-contained (no system config),
  and consistent across platforms — important if the client ever targets
  non-Linux desktops. PulseAudio's `module-echo-cancel` is Linux-only and needs a
  loaded module + a specific `*.echo-cancel` source/sink.
- Wiring: mic path is `autoaudiosrc → audioconvert → audioresample → capsfilter
  (48 kHz S16LE mono) → webrtcdsp → encode`; playback path is `decode tee →
  webrtcechoprobe → autoaudiosink`. The `webrtcdsp.probe` property names the
  `webrtcechoprobe` (assigned before PAUSED; the probe element itself is created
  later, on the receive pad-added).
- A compiled-in `audio_source`/`audio_sink` (`CONF_CLIENT_AUDIO_SOURCE`/`SINK`)
  still allows pointing at a specific PulseAudio device (or `module-echo-cancel`
  source) as an override; empty = cross-platform auto default.
- **Not yet e2e-tested** (needs a real mic/speaker); the headless test suite only
  exercises the synthetic-audio path.

## M4.2 per-room mixer wiring — 2026-11-29

Wired the (already unit-tested) `PcmMixer` into the server: media-peer creation
moved from `hello` to `room.join`, and each room has its own mixer.

- **`PcmMixer` is now keyed by a stable string id** (the control session id),
  with `add_participant`/`remove_participant`/`on_pcm`. This supports dynamic
  room membership; the old index-based API couldn't survive a remove.
- **The server owns a `map<room, shared_ptr<PcmMixer>>`** and wires each
  connection's `WebRtcPeer` into its room's mixer on join; `room.leave`/
  disconnect removes the appsrc from the mixer *before* the peer (which owns the
  appsrc) is destroyed — otherwise the mixer would hold a dangling `GstElement*`.
- **Passive appsrc needs a silence bootstrap, and the offer needs an SSRC.** The
  mix-minus `enable_audio_send()` appsrc produces nothing until data is pushed,
  so (unlike `audiotestsrc`) the webrtcbin never emits `on-negotiation-needed`
  until the server pushes silence. Worse, the offer must be created only *after*
  the send chain has produced RTP (assigned an SSRC); creating it on the first
  buffer yields an SDP missing `a=ssrc` that the answerer silently fails to
  negotiate (a ~40%-flaky one-client-lost in a 3-client join). Fix (server
  `create_media`): `play()` → push a steady ~400 ms stream of silence →
  `create_offer()`.
- **A fresh peer per join.** Re-negotiating a peer across room changes is not
  worth the complexity at this stage; leave tears the peer down and the next
  join creates a new one.
- **Mute is server-enforced** via `media.state {muted: bool}`. `PcmMixer::set_muted`
  excludes the muted participant's audio from others' mixes (they still receive
  a mix); `RoomManager` mirrors the flag in `participant.snapshot`/`update`
  (`event: "mute"`). Client-side mute (not sending) is orthogonal and optional.

## M4 mix-minus audio — status and findings (2026-11-29)

Room membership is done (`room_manager.*`, tested). **Mix-minus audio mixing
works for 2 clients** (verified in-process by `tests/test_mixminus.cpp`: A hears
B's silence (RMS≈0, no own voice), B hears A's tone (RMS≈0.4)). The approach is
the architecture's "shared PCM mixing": separate pipelines per peer + relay PCM
in code (`WebRtcPeer::enable_audio_receive` → `GstSample` PCM → the other peer's
`enable_audio_send` appsrc).

Findings (all previously blocking, now resolved or understood):

- **`appsrc` caps must include `layout=interleaved`** (the missing field made
  `audioconvert` reject them → `not-negotiated` → no offer). This was the root
  cause of the earlier failures.
- **Graph cycle**: one shared pipeline with N webrtcbins + mixers creates a
  cycle (`loop detected`). Fix: separate pipelines per peer + code relay.
- **Mixer waits for all inputs**: `adder`/`audiomixer` stall until every sink
  pad has data. Avoid them; relay/mix PCM in code instead.
- **Offer needs send-side caps**: satisfied once the appsrc caps are valid (the
  `caps` property makes the src pad emit them, even before data). A silence
  filler still helps keep a quiet recipient's stream flowing.

Remaining for M4.2: wire the relay into the server as a per-room mixer (tie
media-peer creation to `room.join`), and generalize N=2 relay to N>2 (sum +
saturating clip).

## M4 room membership (2026-11-29)

Added `server/room_manager.{hpp,cpp}` — an authoritative, thread-safe in-memory
registry of rooms (loaded from the `rooms` table) and participants. The server
registers each control connection as a participant (on connect) and delegates
`room.join`/`room.leave`; joins broadcast a `participant.snapshot` to the joiner
and `participant.update` to existing members. Capacity limits and cross-room
isolation are enforced. Verified by `tests/test_rooms.cpp`.

- Payloads: `room.join` `{room}`; `room.leave` `{}`; `room.list` →
  `{rooms:[{name,capacity,participants}]}`; `participant.snapshot`
  `{room, participants:[{id,name}]}`; `participant.update`
  `{room, event:join|leave, participant:{id,name}}`.
- The registry holds each connection's `send` function and broadcasts under its
  own mutex (send→write-mutex lock order is one-directional, no deadlock).
- **Observation (for mix-minus):** media-peer creation currently happens on
  `hello`; it should move to `room.join`, since the mix-minus topology is
  determined by room membership.

## M3 media signaling over the control channel (2026-11-29)

Wired `WebRtcPeer` into `conference-server` and `conference-client`: the server
becomes the offerer (synthetic `audiotestsrc` source) and sends
`media.offer`/`media.ice`; the client answers (`media.answer`/`media.ice`) and
decodes. Verified by `tests/test_server_client_media.cpp` (13/13 CTest green).

- Media message payloads: `media.offer`/`media.answer` = `{sdp}`; `media.ice` =
  `{mline, candidate}`. Server is the negotiation owner (offerer).
- The control connection's SSL object is used **concurrently**: a blocking read
  loop (one thread) plus writes from GStreamer callback threads. Enable
  `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER` + a write mutex.
- To stop a blocked read from another thread, `shutdown(fd, SHUT_RDWR)` first,
  let the reader exit, then `SSL_free` + `close`. Calling `SSL_free` while
  another thread is in `SSL_read` is a use-after-free.
- **Bidirectional** audio: both peers call `add_audio_source()` (send) and
  `enable_audio_receive()` (receive). The offer/answer negotiate `sendrecv`.
  Measured: client 252 / server 234 buffers over ~5s; control RTT ~40 ms.
- **Reconnect**: a fresh connection re-negotiates media cleanly (the server
  tears down the old peer on disconnect). Verified in the same test.

## M3 media layer — `WebRtcPeer` + `GstRuntime` (2026-11-29)

Converted the spike into reusable C++: `common/media/gst_runtime.{hpp,cpp}`
(dedicated GLib main loop thread) and `common/media/webrtc_peer.{hpp,cpp}`
(encapsulates `webrtcbin` offer/answer/ICE). Test: `tests/test_webrtc_peer.cpp`
(two peers, Opus flows; 12/12 CTest green).

Additional GStreamer gotchas found (beyond the spike notes):

- **`gst_init()` must be called** before any `gst_element_factory_make`
  (`gst_is_initialized()` asserts otherwise). Done in the `GstRuntime` ctor.
- **`gst_webrtc_session_description_new()` takes ownership** of the SDP
  message — do not `gst_sdp_message_free()` it afterward (use-after-free).
- **Create the offer only after media flows.** Build the pipeline in NULL and
  do a single full transition to PLAYING; otherwise the offer is missing
  `a=rtpmap`/`a=ssrc` (codec caps not yet negotiated) and the answerer sees
  "offer caps EMPTY".
- **The answerer must be PLAYING before `set-remote-description`**, otherwise
  `create-answer` fails (promise resolves with an error structure).
- **GLib `g_main_context_invoke()` does not block reliably** for cross-thread
  marshaling (the callback can run after the caller's stack frame is gone).
  Use an idle `GSource` + `std::promise`/`std::future` instead.

## M3 spike — loopback Opus over `webrtcbin` (2026-11-29)

**Result: SUCCESS.** Two in-process `webrtcbin` peers (offerer:
`audiotestsrc → opusenc → rtpopuspay`; answerer: `rtpopusdepay → opusdec →
appsink`) negotiated SDP/ICE, completed DTLS-SRTP, and flowed Opus on loopback
with no external ICE server (199 audio buffers in ~4s). This de-risks the media
architecture: `webrtcbin` does what we need. See `spike/webrtc_loopback.c`.

**Key API learnings (GStreamer 1.20.3)** — these cost debugging time and are
non-obvious, so record them:

- `create-offer`/`create-answer`/`set-local-description`/`set-remote-description`
  take the `GstPromise` **by value**, not `&promise`. Passing `&promise`
  corrupts the promise refcount (`gst_mini_object_unref` assertion) and the
  change function never fires.
- The promise reply is a `GstStructure` with an `"offer"`/`"answer"` field;
  extract via `gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
  &desc, NULL)`, **not** a cast to `GstWebRTCSessionDescription *`.
- `set-local-description`: plain promise + `gst_promise_interrupt` + unref
  (fire-and-forget). `set-remote-description`: promise with a change function
  that then emits `create-answer`.
- The answerer must **not** connect `on-negotiation-needed` (that would create
  an offer); it answers via `set-remote-description → create-answer`.
- Buffer ICE candidates until the remote description is set (candidates can
  arrive early and be dropped).

## Milestone M1 — SQLite and administration (2026-11-29)

Implemented the M1 slice:

- **RAII SQLite layer** (`common/sqlite.{hpp,cpp}`): connection, prepared
  statement, and transaction wrappers with foreign keys on and a busy timeout.
- **Shared validation** (`common/validation.{hpp,cpp}`): strict IPv4/IPv6
  parsing (no leading zeros, no trailing dot, "::" rules), port range, strict
  `parse_u64`, and typed `validate_server_config` (fail closed: unknown keys
  rejected). Known keys: `control_port` (1-65535), `bind_ip` (valid IP),
  `max_clients` (1-100000), `cert_path`/`key_path` (non-empty).
- **Admin CLI** (`admin/main.cpp`): `init`, `seed` (placeholder RFC 5737
  addresses only), `config get/set` (validated), `client add/list/set-enabled`,
  `room add/list/set-enabled`.
- **Tests** (`tests/`, wired into CTest): `test_validation` (address/port/config
  parsing), `test_sqlite` (migration idempotence, transaction rollback/commit,
  uniqueness), `admin_cli_smoke` (end-to-end CLI guards + seed idempotence).

**Result:** build clean (g++ 12.3.0, `-Wall -Wextra -Wpedantic`); all 3 CTest
tests pass. One defect found and fixed during testing: `is_valid_ipv4` accepted
a trailing dot ("1.2.3.4.") — the empty final octet was not validated.

Remaining M1 items deferred (not required by the gate): optional per-room ACL
commands and the server-side config cache/loader (that belongs to M2 when the
server target is introduced).

## Chat over XMPP (Prosody) — 2026-12-08

Text chat uses an existing XMPP server instead of our own protocol: Prosody
(Debian package, light, MUC + MAM built in) next to conference-server, and
libstrophe (C, OpenSSL, no Qt change) in the client.

- **Login: anonymous** (SASL ANONYMOUS), chosen for simplicity. Access control
  is the listening interfaces (VPN / LAN only); anyone on those networks with
  an XMPP client that offers ffdhe4096 can chat without a client certificate.
  Upgrade path if that becomes a problem: a one-time token issued by
  conference-server after mutual TLS.
- **TLS**: same policy as the control channel — TLS 1.3 only, `curveslist =
  ffdhe4096` (LuaSec `curves_list`), RSA-4096 certificate (the conference
  server's, so clients verify it with the same compiled-in pin). Verified:
  ffdhe4096 accepted; X25519, ffdhe2048/3072 and TLS 1.2 refused.
- **Rooms**: one MUC room per conference room (same name), persistent, history
  50 messages on join, archived with mod_muc_mam for a year. Private messages
  are MUC private messages between occupants of the same room; with anonymous
  accounts they are not archived server-side.
- No federation (s2s disabled), no HTTP.
- **Client TLS policy without an API**: libstrophe does not expose its
  SSL_CTX, and OpenSSL's default client groups do not include ffdhe4096, so
  the handshake with our Prosody fails ("no suitable key share"). The
  executable interposes `SSL_CTX_set_default_verify_paths` (called by
  libstrophe on each TLS context it creates; not used by our code, GStreamer,
  libnice or Qt) and applies `apply_crypto_policy` there — same mechanism as
  the DTLS hooks. The server certificate is accepted only if its SPKI matches
  the pin (certfail handler, and again on connect).
- **Rooms are not locked on creation** (`muc_room_locking = false`; the client
  also submits the "instant room" form when it creates one): otherwise the
  first person in a conference room locks everyone else out of its chat.
- Config is generated (`scripts/gen_prosody_config.sh`), standalone for tests
  or as a conf.d include for the packaged Prosody (`--system`).


## Video: fixed channels, server-side room view — 2026-12-09

Screen sharing first, cameras next; both are just video sources on the same
infrastructure. Codec VP8 (already used, plugins-good everywhere, no patent
or GPL-x264 questions); H.264 only as an *input* (RTP cameras), decoded in
the client.

- **Fixed m-line layout per peer connection**, negotiated once per room join:
  0 audio, 1 room view (server -> client), 2 screen (client -> server),
  3 camera (later). Video payload type = 96 + m-line. Sources switch with an
  `input-selector` (black placeholder <-> real source): no renegotiation, no
  audio interruption.
- webrtcbin gotchas (GStreamer 1.26):
  - an answerer that requests `sink_N` *before* the offer gets a new
    transceiver, which the answer maps to the first free video m-line — attach
    answerer senders after the offer is applied (`attach_video_sender`);
  - webrtcbin refuses a send pad for a transceiver the offer created as
    recvonly — set it to sendonly first;
  - an incoming pad nobody consumes must still be terminated (fakesink):
    NOT_LINKED in the bundled transport can stop the audio too.
- **Room view composited on the server** (`media/RoomCompositor`, one per
  room, like `PcmMixer`): black background + the presenter's screen (fitted,
  aspect kept) -> 1280x720 @ 10 fps -> VP8 encoded **once** -> every viewer's
  send appsrc. New viewers get the last keyframe at once (picture + caps
  before the offer) and a forced keyframe; keyframe every 2 s otherwise.
  Frames are re-stamped by the receiving appsrc (`do-timestamp`), as for
  audio. A room's compositor is dropped with its last viewer.
- Only the holder of the presenter lease (`screen.request`/`grant`/`release`)
  is shown; the lease is cleared on release, leave or disconnect.
- Tests: `video_channels` (m-line layout + source switching),
  `room_compositor` (layout, presenter, keyframe for late viewers),
  `screen_share` (two clients through the real server).

## Cameras — 2026-12-10

- **Sources** (`WebRtcPeer::set_video_source`, also for the screen):
  `v4l2:/dev/videoN` (v4l2src ! decodebin: MJPEG/YUYV/H.264 cameras),
  `rtp:PORT[:h264|vp8|jpeg]` (udpsrc with fixed caps ! rtpjitterbuffer
  200 ms ! depay [! h264parse] ! decodebin), `test[:PATTERN]`. decodebin's
  pad is linked to the normalizer on pad-added.
- **H.264 decoding needs gst-libav (`avdec_h264`)**: `openh264dec` decodes
  only the baseline profile, IP cameras and x264 send main/high. On the dev
  machine the libav plugin had been blacklisted in the GStreamer registry
  cache although it loads fine; deleting
  `~/.cache/gstreamer-1.0/registry.*.bin` fixed it.
- **Camera = m-line 3**, 640x360 @ 20 fps from the client.
- **Room view layout** (`RoomCompositor`): one compositor input per
  participant (appsrc ! scale to 640x360 ! textoverlay name ! compositor pad,
  added/removed dynamically). Only cameras that are *on* are shown:
  grid 1 / 2x1 / 2x2 / 3x2 / 3x3 ... (16:9 per cell, last row centered);
  while someone presents, the screen is on top (1024x576) and cameras in a
  strip below (up to 256x144). Layout = compositor pad xpos/ypos/width/height
  /alpha, so no renegotiation and no pipeline rebuild.
- **`media.state {"camera": bool}`** switches a participant's camera into or
  out of the view; the server keeps it across joins (like `muted`). Fields of
  `media.state` are now independent: a message without `muted` no longer
  unmutes.
- Tests: `room_compositor` (grid, strip, on/off, removal), `camera` (two
  clients through the server), `video_channels` (RTP VP8 + H.264 inputs).
- The intermittent test hang (seen as ~2 in 8 `test_camera` runs) was a
  deadlock, fixed 2026-12-10: see below.

## Video on GStreamer 1.20 (Ubuntu 22.04) — 2026-12-10

- **Symptom on the real setup:** the client running on the server machine
  (Ubuntu 22.04, GStreamer 1.20) never showed the room view ("No video"),
  while its own screen/camera reached everybody; a 1.26 client was fine.
- **Cause:** webrtcbin 1.20 maps a bundled incoming stream to its m-line
  *only* through the remote SDP's `a=ssrc` lines (`on_rtpbin_pad_added`);
  an unknown SSRC falls back to m-line 0 (audio) and the video is lost.
  1.20 writes `a=ssrc` into its own SDP only from caps that have already
  flowed into the send pad (or from codec-preferences), so a sender whose
  first frame comes after the offer/answer is announced without one. 1.22+
  assigns SSRCs itself.
- **Fix:** on GStreamer < 1.22, every video sender pins its payloader's
  SSRC and puts the same SSRC in the transceiver's codec-preferences, so the
  SDP always carries it (`pin_video_ssrc`; `CONF_PIN_SSRC=1` forces it on
  newer versions, the full suite passes both ways). As a second line, the
  receiver also maps a stream by payload type (PT = 96 + m-line).
- **Logs:** each incoming video stream (`incoming video ... -> channel N` or
  `not used`) and the first decoded frame per channel are always logged;
  `CONF_MEDIA_DEBUG=1` on the client also prints the offer and answer SDP.

## Deadlock: peer released on a GStreamer thread — 2026-12-10

- A callback (appsink new-sample, promise) locks its `weak_ptr` to the peer.
  If the owner drops the peer meanwhile, the callback holds the last
  reference and `~WebRtcPeer` ran on that streaming thread: it stops the
  pipeline, which waits for the streaming threads, including itself. Seen
  as the intermittent test hang (gdb: `~WebRtcPeer` on an `rtpjitterbuffer`
  thread); would also hang the real server when someone leaves.
- Fix: callbacks hold a `CallbackRef`; a reference that may be the last is
  posted to the GLib thread and released there. `GstRuntime::invoke` runs
  inline once the GLib thread has stopped (a dropped post at shutdown).
  `test_camera`: 30/30 runs pass (was hanging 2 in 8).

## Install script (M9) — 2026-12-10

- **One script, from source** (`scripts/install.sh`), not .deb packages: the
  client must be built with the server pin compiled in, so a binary package
  per server would be needed anyway; building on the target also matches its
  library versions (Ubuntu 22.04 vs Debian 13).
- **Layout:** programs in `/usr/local/bin`; server data in
  `/var/lib/conference` owned by a system user `conference` (the service no
  longer runs as a login user; systemd hardening: ProtectSystem=strict,
  ProtectHome, ReadWritePaths=the data dir only).
- **Networks are asked, not guessed:** the script lists the machine's
  addresses; the server (`bind_ip`, now a comma-separated list — one acceptor
  per address) and Prosody listen only on the chosen ones (+127.0.0.1 for a
  local client); client networks default to the chosen addresses' networks.
- **Client bundle** (`tar.gz`, mode 600): server pin, client certificate +
  key, server addresses. A client machine needs only the repository and the
  bundle.
- **Server certificate validity 10 years** (was 1): clients pin the key, so
  renewing means rebuilding every client; `gen_cert.sh` takes several
  addresses and `CERT_DAYS`.
- **Import of a manual setup** (`certs/`): keeps the pin, migrates the DB.
- Answers are stored in `/var/lib/conference/install.conf` (key=value, read
  with sed, never sourced) and are the defaults of the next run.
- Tested with `CONF_INSTALL_NO_SYSTEM=1 CONF_INSTALL_ROOT=...` (no apt, sudo,
  systemd, Prosody, ufw): fresh install, import, add-client, update, client
  from bundle, both clients connect to the installed server on two listen
  addresses. The system parts (apt, useradd, systemd, Prosody, ufw) are not
  covered by that test.

## Windows client: cross-compiled on Linux — 2026-12-11

- **Toolchain:** Debian's `g++-mingw-w64-ucrt64` (GCC 14) against the MSYS2
  UCRT64 packages (`scripts/win/fetch_sysroot.py`, checked against the
  repository index's SHA-256; ~2.7 GB in `~/win-sysroot`). libstrophe is not
  packaged there: `scripts/win/build_libstrophe.sh` builds Debian's tarball
  (checksum from the signed apt index) with two small Windows build fixes.
  `cmake/mingw-ucrt64.cmake`; Qt's moc/uic/rcc come from the Linux Qt 5.15.
- **libstdc++ is linked statically** into our executables: with MSYS2's
  newer `libstdc++-6.dll`, code compiled by GCC 14 aborted in
  `std::promise::set_value` (std::call_once internals differ). Only Qt and C
  types cross between our code and the MSYS2 DLLs.
- **Sockets:** `common/socket_compat.*` (Winsock / POSIX), sockets stay `int`.
  Config in `%APPDATA%\conference`; `C:\...` and `\\server\...` paths.
- **DTLS no-EC policy on Windows:** no symbol interposition, so the hooks are
  patched into the import tables of `libgstdtls.dll` (SSL_CTX_set_cipher_list,
  SSL_set_verify, EVP_PKEY_new, EVP_PKEY_assign) and `libstrophe-0.dll`
  (SSL_CTX_set_default_verify_paths); entries are found by the resolved
  address. Same hook bodies as on Linux.
- **GStreamer 1.28 generates an ECDSA P-256 DTLS certificate** (1.20/1.26:
  RSA-2048). In the dtls plugin, EVP_PKEY_new returns an RSA-4096 key and the
  EC assignment onto it is dropped, so the certificate is RSA-4096 and the SDP
  fingerprint (computed by GStreamer from it) matches. When Debian moves to
  GStreamer 1.28 the Linux RSA_generate_key_ex hook will need the same.
- **Self-test at start** (`install()`): a `dtlsdec` creates the process-wide
  certificate and its context; media is refused unless the certificate is
  RSA >= 4096 and the context got the policy.
- **DTLS 1.3:** OpenSSL 4 negotiates it between two Windows peers; the policy
  now names its suites explicitly (`kCipherSuites13`: AES-256-GCM,
  ChaCha20-Poly1305), key share still ffdhe4096 only. Against the Linux
  server (OpenSSL 3, no DTLS 1.3) it is DTLS 1.2 DHE-RSA as before.
- **Tests under Wine** (`scripts/win/run_tests.sh`): 9 tests including a real
  DTLS-SRTP call between two webrtcbins (RSA/4096 certificates, DH/4096 key
  exchange, tampered fingerprint refused) and TLS 1.3 ffdhe4096 control
  channel with OpenSSL 4. End to end: `conference-client.exe` under Wine
  connected to a Linux server (pin, client certificate, hello/welcome/ping).
  Audio/camera devices and the GUI are not covered by Wine runs.
- **Devices on Windows (step 4):** microphone/speaker `wasapi2src` /
  `wasapi2sink` with `device` = the WASAPI device id (`audio_source` /
  `audio_sink` in client.conf hold that id there; Linux keeps PulseAudio
  names); default device via autoaudiosrc/autoaudiosink as on Linux. Cameras
  `mf:<device path>` (mfvideosrc ! decodebin); screen sharing
  `d3d11screencapturesrc` (primary monitor, cursor shown, system-memory BGRA
  into the same normalizer). The GUI lists WASAPI endpoints (wasapi2
  provider, speaker loopbacks left out) and Media Foundation cameras with
  GstDeviceMonitor. Element and property names were checked under Wine.
- **Device enumeration runs off the GUI thread** (both platforms): device
  providers can block (under Wine the Windows ones never return), which froze
  the window at start. The lists arrive via a queued call; until then the
  selectors are empty / "Camera: none".

## Client packages and installers — 2026-12-17

- **Windows: an NSIS `setup.exe`**, replacing the first version (a zip with
  `install.bat` + PowerShell):
  - A `.bat` starting `powershell -ExecutionPolicy Bypass` is what antivirus
    heuristics and AppLocker flag.
  - PowerShell could not be tested under wine.
  - A zip is not a normal Windows install.
  NSIS is built here by `makensis` (Debian `nsis`) and uses only the plugins
  NSIS ships with (nsDialogs, nsExec, MUI2, FileFunc). The installer is per
  user (HKCU uninstall entry, no admin rights) and needs nothing on Windows 10/11
  besides `tar.exe` and `icacls.exe`, which are part of Windows. It is about
  67 MB (LZMA solid) instead of the 94 MB zip.
- **The program writes `client.conf` for the installer**
  (`--apply-setup FILE`, `conf::apply_setup`). NSIS strings are UTF-16, and
  NSIS cannot read or write UTF-8 files without System-plugin byte handling,
  so names in Cyrillic would break. NSIS writes the five installer keys as
  UTF-16LE, and the program converts them and merges them with
  `save_client_settings`, keeping every other line. It also checks the
  result loads. An empty name keeps the current one, so the installer never
  has to read the UTF-8 file.
- **Updates without a bundle** (both platforms): the installation keeps the
  server pin (`Programs\Conference\server.pin`,
  `/usr/local/share/conference/server.pin`), and a newer package for the same
  pin replaces only the program. So the user can delete the bundle (the
  private key) after the first install.
- **Linux packages carry sources** (git HEAD) and build on the target with
  `scripts/install.sh client`. Binaries from Debian 13 do not run on
  Ubuntu 22.04, and an AppImage-style bundle of Qt + GStreamer would be a
  second packaging system to maintain.

## Dead clients and stuck teardowns — 2026-12-19

- **Keepalive timeout.** The server never noticed a client that vanished
  without closing the connection (power off, VPN or Wi-Fi gone). Its session,
  WebRTC peer and room slot stayed until TCP gave up, which can take minutes,
  or hours when nothing is written. Now:
  - clients ping every 4 s on a fixed schedule (`kClientPingIntervalMs`).
    Before, they pinged only when nothing arrived for 4 s, so a chatty server
    would have looked like a silent client;
  - the server closes a connection that sent nothing for `client_timeout`
    (default 13 s = three missed pings + 1 s) and tears down as on a normal
    disconnect. The log says "no message for 13 s (keepalive missed)".
  Old clients ping only when the server is quiet. The server sends nothing
  periodically, so they are still kept alive in practice.
- **Pipeline teardown off the GLib thread** (`GstRuntime::retire`).
  `gst_element_set_state(NULL)` waits for every streaming thread and has no
  timeout. It ran on the one GLib thread all peers share, so one stuck
  element froze media for every room. Now the destructor detaches the peer
  on the GLib thread, and a thread of its own stops and unrefs the pipeline.
  A watchdog on the GLib thread logs a teardown that runs longer than 5 s
  ("[media] teardown of pipelineN still running after N s"). Then
  `gdb -p <pid> -batch -ex "thread apply all bt"` shows the element. A stuck
  teardown now costs one thread, not the server.
  - This needs every callback to survive the peer: the pipeline can still
    run after `~WebRtcPeer`. The appsink and promise handlers already used
    weak references. The three webrtcbin signals connected in the
    constructor (negotiation-needed, ice-candidate, pad-added), where
    `weak_from_this()` is empty, now get a shared `SignalCtx` (mutex + raw
    pointer) that the destructor clears. So a running handler either finishes
    first or sees nullptr.

## Room compositor: no GStreamer teardown under its lock — 2026-12-22

Seen on 10.10.0.5. A participant with the camera on switched rooms, and the
connection never got its new media: there was no `create_media` after
`room.join`, and the old peer's audio kept arriving. The room view froze
for everyone. The cycle:

1. `remove_camera` held the compositor's `mutex_` while it set the camera
   branch to NULL.
2. That waits for the branch's streaming thread, which was blocked in the
   `compositor` sink pad until the aggregator took its buffer.
3. The aggregator's thread encodes and ends in `on_encoded`, which waited for
   `mutex_`.

Now the lock only covers the camera list. `remove_camera` takes the camera
out and relayouts under it, then stops the branch without it. `add_camera`
builds and starts the branch without it.

Rule: no GStreamer call that can wait for a streaming thread (state changes,
pad release, `gst_bin_remove`) while holding a lock that a streaming-thread
callback also takes. `tests/test_compositor_camera_teardown` removes cameras
while their frames stream: it deadlocked 3 of 3 runs before the fix.

## Audio mixer with its own clock — 2026-12-23

Browser clients (`web/`) heard choppy audio, their own microphone noise
included, while the standalone clients did not. The mixer had no clock of its
own:

- it kept only each participant's latest frame;
- it emitted a round when a frame arrived, at most once per 20 ms by the
  wall clock.

With jittery input (a browser on Wi-Fi: frames 15/25/19/21 ms apart), a
frame arriving under 20 ms after the last round was lost if another came
before the next. A window with no new frame re-mixed the stale one. Fewer
than 50 frames/s went out, so the audio was chopped and repeated. GStreamer
clients pace RTP evenly, which hid it. Raising the jitter buffer `latency`
to 500 ms did not help: the loss was after the jitter buffer.

Now `PcmMixer` runs a 20 ms clock thread:

- each participant has a sample FIFO;
- consumption starts at 3 frames buffered (60 ms jitter reserve);
- an underrun gives that participant silence until the reserve is back;
- above 6 frames (a sender whose clock runs fast) the oldest frame is
  dropped, so the delay stays bounded;
- echo rooms use the same clock;
- a participant gets frames only after its first audio arrived (its media
  is up). Earlier pushes would queue in the not-yet-playing appsrc and
  become a permanent delay.

Tests use `PcmMixer::ManualClock` and `tick()`.


## Web client chat: XMPP over WebSocket, forwarded by the server — 2026-12-25

The web client (browser, audio only) gets the same chat as the desktop client:
the same MUC rooms, history and private messages. The browser cannot reach
Prosody itself:

- a browser has no raw TCP (port 5222); it speaks XMPP only over WebSocket
  (RFC 7395), which needs Prosody's `mod_websocket` on HTTP(S);
- browser TLS has no ffdhe4096 (only X25519 / P-256 / P-384), so a direct
  connection would mean an elliptic-curve TLS listener on Prosody, a second
  certificate prompt in the browser and an anonymous chat port open to the
  whole network.

So conference-server forwards it:

- Prosody: `mod_websocket` on **127.0.0.1:5280 only**, plain HTTP (loopback;
  `consider_websocket_secure`), no HTTPS listener. Port 5222 and its no-EC
  TLS are unchanged. Nothing new is reachable from the network.
- A web session (already logged in with a web token) gets a one-time
  **ticket** in `welcome.chat` (32 random bytes, 60 s, same address, single
  use). The browser opens `wss://<server>:<web_port>/xmpp?ticket=...` on the
  web endpoint (the TLS it already accepted). The server checks the ticket
  *before* the WebSocket handshake (403 otherwise), connects to Prosody
  (502 if it is down), then copies frames both ways unchanged. Web chat is
  thus gated by the web token, not only by the network.
- Each web user has a second connection, which also counts against
  `max_clients`. A hello on the main session issues a fresh ticket, so the
  page reconnects the chat without logging in again.
- Every stanza from the browser carries `xmlns="jabber:client"`: over
  WebSocket there is no stream-level default namespace, and Prosody closes
  the stream (`unsupported-stanza-type`) otherwise.
- Test: `test_web_chat`. It runs a real Prosody, the server's web endpoint,
  a WSS "browser" speaking XMPP through the forwarding, and a native
  libstrophe client in the same room. It checks messages both ways, refused
  and reused tickets, and leaving.


## Web users: name + password login on the web page — 2026-12-30

Until now a web token came only from the admin (`web-token issue`, or
`install.sh web-link`). Now people log in on the page themselves:

- **web_users** (schema 6): name, scrypt hash, client, enabled. The client
  ties the user to the existing access control (networks, enabled, room
  ACL); the browser's address must be in the client's networks at login and
  at each connection.
- **Hash**: scrypt via OpenSSL `EVP_PBE_scrypt`, N = 2^15, r = 8, p = 1
  (~32 MiB, tens of ms), 16-byte random salt, stored with its parameters
  (`scrypt$15$8$1$salt$hash`) so the cost can be raised later. Constant-time
  compare; an unknown name costs the same scrypt (no timing difference).
- **Login** = `POST /login` on the web port. It gives a 64-hex token for
  30 days in `web_tokens` with `user_id`. The page keeps it in
  `localStorage` and shows only the login while it has none (or the server
  says `unauthorized`). `POST /logout` deletes it. Disabling, removing or a
  new password for a user deletes its tokens; a token of a disabled user is
  refused at once (join in `authorize_token`).
- **Brute force**: 5 failures per name or 20 per address in 15 minutes lock
  that name / address for the rest of the window (in memory). At most 4
  scrypt computations at once (503 otherwise), so a flood cannot exhaust
  memory or the io threads.
- **CSRF**: login and logout require `Origin: https://<Host>`. A JSON POST
  from another site needs a CORS preflight, which the server never answers.
  The Origin check also covers browsers or tools that skip the preflight.
- The password goes over the web endpoint's TLS (browser policy, EC allowed).
  The native clients' mutual TLS is unchanged; they need no password.
- Not done: no self-service registration or password change in the page
  (the admin sets passwords); no "forgot password".
- Tests: `test_password` (hash/verify/malformed), `test_web_login`. The login
  test covers origin, wrong and unknown names, token to session, logout,
  disabled user, the client's networks and the lock. A further case covers
  the migration of a version-5 database.

