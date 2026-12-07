# Internal Conference — Implementation plan for development agent

Read architecture.md and technology.md before coding. These are coordinated specifications. Implement incrementally; do not replace the chosen stack without documenting a blocker and requesting approval. Prefer working minimal vertical slices over speculative abstractions. No browser, custom media protocol, custom crypto, external services or Go. Do not claim tests passed unless executed.

## Repository and deliverables
```text
conference/
  CMakeLists.txt
  common/       # protocol, TLS, config types, GStreamer RAII
  server/       # headless daemon, rooms, media, SQLite
  client/       # console prototype then Qt GUI
  admin/        # configuration CLI
  database/     # SQL migrations
  tests/        # unit, integration, network impairment
  scripts/      # build, test, cert generation, client config
  deploy/       # systemd and firewall examples
  docs/         # build, operations, protocol, decisions
```
Targets: conference-server, conference-client, conference-admin, conference-common library. Temporary console client target acceptable. Each milestone must build, include tests and update documentation. Keep generated files out of source tree. No secrets committed.

## M0 — Environment and technical spikes
Inventory OS/compiler/GStreamer/Qt versions and plugins; create CMake skeleton and CI/local test commands. Test local audio capture/playback and Opus pipeline. Verify VPN interface binding and available ICE controls. Spike Wayland portal screen capture early, but do not implement GUI yet. Deliver dependency report and explicit missing components. Gate: clean build on target Linux and verified plugins.

## M1 — SQLite and administration
Implement migrations, typed config validation, RAII SQLite connection/statements, admin CLI: init, config get/set, client add/list/disable, room add/list/disable, optional ACL commands. Seed sample DB using placeholder addresses only. Transactional edits, foreign keys, uniqueness, range checks. Tests: migration idempotence, invalid addresses/ports, duplicate clients, invalid config, failed transaction rollback. Server loads config cache; no DB work in streaming threads. Gate: persistent config survives restart; invalid DB prevents startup.

## M2 — Pinned TLS and signaling
Implement framed JSON protocol, bounds, version negotiation, request correlation, deadlines, heartbeat, session lifecycle. Generate self-signed test cert with script; extract SPKI pin. Compile client with expected local IP/server IP/pin. Bind and enforce VPN policy; authorize actual peer address against DB. Test correct/wrong pin, wrong local IP, disabled client, malformed/oversize frame, disconnect, VPN loss, non-VPN connection. Gate: authorized console client connects, all negative cases rejected, no application data before pin validation.

## M3 — Two-endpoint WebRTC audio
Use one webrtcbin per peer. Exchange SDP and ICE over existing TLS, serialize negotiation, handle asynchronous promises and GLib context. Establish bidirectional Opus audio between console client and server test source/sink, then two clients via server. Use synthetic audio for repeatable tests; real microphone/speaker smoke test. Verify selected VPN ICE pair, DTLS-SRTP, clean shutdown and no external network traffic. Gate: intelligible two-way audio, measured latency, stable reconnect. No Qt yet.

## M4 — Rooms and multi-party audio
Implement authoritative room membership, snapshots, join/leave, capacity, mute state and per-recipient mix-minus. Prototype 3 clients first, then 10–20 simulated participants. Validate no own audio, no cross-room leakage, no stale participants, safe clipping, bounded queues and stable clocks. Compare mixing CPU/latency against forwarding if necessary; record decision. Gate: concurrent rooms and dynamic membership without pipeline leaks or deadlocks.

## M5 — Native Qt5 client and audio quality
Minimal UI: room selector, participant list, speaking indicator, mute, push-to-talk, device selection, leave, connection status. Camera off by default; microphone permission/intent explicit. Integrate GLib and Qt via thread-safe queued notifications. Add webrtcdsp/echo probe, noise suppression, gain control and optional Opus FEC where supported. Test headphones and speakers, hotplug, device failure, reconnect, UI responsiveness. Gate: usable audio conference without echo under representative conditions.

## M6 — Screen sharing
Implement one presenter lease per room, explicit start/stop, release on disconnect. Capture X11 or Wayland via portal as applicable. VP8, initial 1080p 10–15 fps, configurable bitrate; prioritize text. Implement encoded forwarding with per-peer RTP/RTCP handling; validate keyframe requests, late join, loss recovery, negotiated payload types and bandwidth behavior. If forwarding fails, document alternatives before changing architecture. Gate: readable shared desktop, audio remains intelligible under video load, no capture after stop.

## M7 — Optional camera
Add camera device selection, preview, on/off controls, separate track negotiation, rendering. Camera never starts automatically. Test simultaneous screen/audio/camera and resource limits. Gate: toggling camera does not disrupt audio or screen share.

## M8 — Reliability and security
Test tc netem in isolated test namespace or dedicated test interface (never impair production VPN): 0/1/3/5% loss, variable delay, constrained bandwidth, reconnect, server restart, abrupt termination. Collect mouth-to-ear latency, CPU/RAM, bitrate, packet loss, jitter, reconnect time and screen readability. Suggested initial goals: <200 ms one-way audio on healthy VPN, 20 audio participants plus one screen, reconnect within 10 s after route recovery; these are targets, not guarantees. Tune based on evidence. Test 1-hour soak, sanitizers, repeated joins/leaves, malformed signaling, room isolation, revocation on reload, firewall leakage. Ensure no private key or sensitive media in logs.

## M9 — Deployment
Provide reproducible build instructions, native install/package, systemd unit, DB initialization/migration, certificate generation and rotation, per-client build instructions, firewall examples, backup/restore and rollback. Document VPN anti-spoofing requirement and trust limitations. Admin CLI and server reload behavior documented. Deliver tested release artifacts only after acceptance tests.

## Chat (XMPP MUC) — add-on to M5

Deliver text chat via a self-hosted Prosody XMPP server with per-peer SASL
accounts. Client uses QXmpp (Qt5, Qt-native) for MUC group chat; chat rooms
mirror conference rooms. Chat stays off the media control plane. Gate: text
flows within a room without crossing the control channel; presence reflects
authoritative room membership.

## Agent workflow and acceptance
For each milestone: inspect existing repository, plan minimal changes, implement, build, run tests, report exact commands/results and unresolved issues. Maintain docs/decisions.md and protocol specification; do not invent successful test output. Prefer standard C++ and simple ownership; no unnecessary framework or abstraction. Keep media and control independent, SQLite off real-time threads, Qt off server. Treat hardcoded IP and pin as deployment configuration, not secret credentials. Do not implement account/password login, public discovery, recording or cloud features unless requested.

## Decisions requiring confirmation
Actual VPN technology/interface/IPs, target distro and desktop environment, desired participant count, whether room ACLs are required, distribution/licensing policy. Use clearly labeled local test defaults until provided. Mix-minus, VP8, C++20 baseline, CLI and proposed performance targets are engineering proposals, not user-confirmed requirements. No code has yet been implemented or tested.
