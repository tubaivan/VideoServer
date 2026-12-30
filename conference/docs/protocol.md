# Control protocol — wire format (M2)

Length-prefixed UTF-8 JSON over TLS/TCP. This is the authoritative framing and
message-envelope specification implemented in `common/frame.*` and
`common/message.*`.

## Framing

Each frame is:

```
uint32  length      big-endian, byte length of the JSON payload that follows
byte[]  payload     UTF-8 JSON document (the "envelope")
```

- `length` is the number of payload bytes, **not** including the 4-byte prefix.
- Maximum payload size is `kMaxFrameSize` = 256 KiB (256 * 1024).
  Frames whose declared length exceeds this bound are rejected.
- The receiver accumulates bytes and emits complete frames; a partial frame
  never yields a message.

## Envelope

```json
{
  "version": 1,
  "type": "hello",
  "request_id": "8f3a…",
  "session_id": "…",
  "payload": { }
}
```

| Field        | Type    | Required | Meaning                                          |
|--------------|---------|----------|--------------------------------------------------|
| `version`    | integer | yes      | Protocol version; must equal `kProtocolVersion`. |
| `type`       | string  | yes      | Message type (see below); unknown types rejected.|
| `request_id` | string  | no       | Client-chosen correlation id ("" if absent).     |
| `session_id` | string  | no       | Server-issued session id ("" if absent).         |
| `payload`    | object  | no       | Type-specific data; must be an object when present.|

Unknown versions and unknown message types are rejected (fail closed). The
`request_id` correlates a request with its response; the `session_id` ties the
control session to the authorized participant.

## Message types

Defined in `common/protocol.hpp` (`MessageType` / `to_string` / `from_string`):

`hello`, `welcome`, `room.list`, `room.join`, `room.leave`,
`participant.snapshot`, `participant.update`, `media.offer`, `media.answer`,
`media.ice`, `media.state`, `screen.request`, `screen.grant`,
`screen.release`, `ping`, `pong`, `error`.

### `welcome`

```json
{ "name": "alice", "server": "1.1.0",
  "chat": { "domain": "conference.lan", "muc": "rooms.conference.lan",
            "port": 5222, "host": "" } }
```

`participant.snapshot` (sent on `room.join`) also carries
`"presenter": {"id": ..., "name": ...}` when someone in the room holds the
screen-sharing lease; changes arrive as `participant.update` with event
`presenter` / `presenter_leave`.

`chat` is present only when the server has `xmpp_domain` configured. The
client logs in anonymously to `domain` on `host:port` (`host` empty = the
address it used for this control connection), verifies the XMPP server's
certificate with the same SPKI pin as the control channel, and joins
`<room>@<muc>` (nick = its display name) when it joins conference room
`<room>`.

A **web** session (WebSocket endpoint) also gets `"ws": "/xmpp"` and
`"ticket": "<64 hex>"` in `chat`, when `xmpp_ws_port` is not 0. The browser
opens `wss://<server>:<web_port>/xmpp?ticket=<ticket>` (subprotocol `xmpp`)
and speaks XMPP over WebSocket (RFC 7395); the server forwards the frames
unchanged to Prosody's WebSocket on 127.0.0.1. The ticket is valid once,
for 60 s, from the same address; any later `hello` on the session gets a new
one (chat reconnect).

### Web login (HTTPS on `web_port`)

`POST /login` with `{"user": "...", "password": "..."}` (JSON, at most 4 KiB)
answers `200 {"token": "<64 hex>", "user": "...", "expires": <unix time>}`;
the token then goes as the first WebSocket message, like an admin token, for
30 days. Errors: `401` wrong name or password (the same answer and time for
an unknown name), `403` disabled user or client, or an address outside the
client's networks, `429` too many failures (5 per name / 20 per address in 15
minutes), `503` busy (4 logins at once at most). `POST /logout` with
`{"token": "..."}` deletes the token. Both require `Origin: https://<Host>`
(same origin), else `403`.

## Trust

The framing and envelope are transport-neutral; authorization and integrity come
from the TLS 1.3 control channel (see `decisions.md` "No elliptic curves,
mutual TLS, client networks"):

- The client pins the server certificate's SPKI SHA-256 (compiled in).
- The server requires a client certificate and identifies the client by its
  SPKI SHA-256 pin; the connection must also come from the client's network
  (CIDR). An unauthorized client gets one `error {reason: "unauthorized"}`
  frame (or the TLS handshake fails) and is disconnected.
- Key exchange `ffdhe4096`, RSA-PSS signatures, RSA ≥ 3072 — no elliptic
  curves.

The server is authoritative for identity, room membership and permissions; the
client never reports its own identity for authorization (the `hello` name is a
display name only, taken from the client's configuration; the server stores no
names, and a `hello` without one gets `client-<id>`).
