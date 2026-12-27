# Dish ↔ Satellite protocol contract

Version: protocol 7 · 2026-12-27. This document is the single source of truth for the
client ↔ server contract. It replaces the former `protocol.md`, `connection-api.md`
(this repo) and `wire-format.md` (dish-android). Both ends implement against this file.

Principle: **control plane and data plane are split.**

- Control = HTTPS REST on **9443**, declarative full-state. The client PUTs its complete
  desired state; the server converges and returns the applied state. Retries are free,
  ordering is irrelevant. UDP never mutates topology.
- Data = UDP streams on **9876**: input, heartbeat, motion, battery, touchpad,
  session pointer, controller mic audio up; heartbeat ack, rumble, lightbar,
  trigger effects, player LEDs, controller speaker audio, mic LED, controller
  haptic audio, pointer refusal status, screen state notice, session-close notify down.
- Media = UDP on the **screen port** (default **9880**): the PC's picture and sound
  down, reports and clock probes up. Its own socket, keys, packet numbers and replay
  window; nothing of the 9876 lane is reused. See Screen, sound and apps.

One user action = one call. Partial success rides in the response body (per-controller
results), never in HTTP error codes.

## Ports

| Port | Transport | Audience | Purpose |
|------|-----------|----------|---------|
| 9443 | HTTPS (TOFU-pinned self-signed TLS) | LAN clients | Pairing, sessions, controllers, catalog, capabilities |
| 9876 | UDP (ChaCha20-Poly1305) | LAN clients | Input/telemetry streams + authenticated notifications |
| 9877 | HTTP, loopback only | Operator | Admin web UI + admin API (never client-facing) |
| 9880 | UDP (AES-256-GCM or ChaCha20-Poly1305) | LAN clients | The PC's picture and sound (`screenPort`, configurable; the stream offer names it) |
| 9879 | UDP broadcast | LAN clients | Legacy discovery beacon (fallback; passive on the client) |
| 5353 | mDNS `_satellite._udp` | LAN clients | Primary discovery; TXT carries `mid` (machineId), `pair` (9443) |

There is no client-facing TCP pairing port and no client-facing HTTP API on 9877.
Port 9878 was the protocol-0 pairing listener and is never reused.

## Identity

- **Satellite identity (as seen by clients): `machineId` only.** The stable id the
  satellite broadcasts in mDNS TXT / beacon. Clients MUST key remembered satellites on
  machineId alone, never on ip/port.
- **Client identity: `deviceId`.** A stable per-install UUID. Pairing plus `hmacProof`
  (below) make it more than a bearer id.

## Pairing: PairedDevice (trust relationship)

A PairedDevice is `{deviceId, deviceName, pairingKey}` persisted on the satellite.
The 32-byte `pairingKey` is minted by the server and handed to the client exactly once
over TLS.

### Create: `POST /api/pair`

Two paths, both PIN-gated. **There is no PIN-free path: a request for an
already-paired deviceId without a valid `hmacProof` is rejected** (the historical
"already paired → hand back the key" short-circuit allowed any LAN actor who learned a
deviceId to exfiltrate the key, and is deleted).

Path A, operator PIN (server-generated, typed into the client):

```json
{ "deviceId": "...", "deviceName": "...", "pin": "1234", "protocolVersion": 1 }
→ 200 { "ok": true, "message": "paired successfully", "sharedKey": "<64-hex>", "protocolVersion": 1 }
```

Path B, client PIN (client-shown, operator approves on the satellite):

```json
{ "deviceId": "...", "deviceName": "...", "clientPin": "5678", "protocolVersion": 1 }
→ 200 { "ok": false, "pending": true, "message": "awaiting approval on the satellite" }
```

The client then polls until the operator acts.

### Optional extension: X25519 pair-key agreement (Path A)

A Path-A request MAY additionally carry the client's X25519 public key; the
pairing key is then derived on both ends instead of being transported:

```json
{ "deviceId": "...", "deviceName": "...", "pin": "1234", "publicKey": "<64-hex>", "protocolVersion": 1 }
→ 200 { "ok": true, "message": "paired successfully", "serverPublicKey": "<64-hex>", "protocolVersion": 1 }
```

- Keypairs are libsodium `crypto_kx` (X25519). The server computes
  `crypto_kx_server_session_keys(rx, tx, serverPk, serverSk, clientPk)` and
  persists `rx` as the 32-byte `pairingKey`; the client computes
  `crypto_kx_client_session_keys(rx, tx, clientPk, clientSk, serverPk)` from
  the response's `serverPublicKey` and uses `tx` (client `tx` equals server
  `rx` by construction).
- On success the response carries `serverPublicKey` INSTEAD of `sharedKey`:
  the long-lived trust root itself never transits the wire.
- An unusable `publicKey` (malformed hex, wrong length, low-order point) fails
  the pair with `{"ok":false,"error":"invalid public key"}` without consuming
  the operator PIN; it is never silently downgraded to a server-minted key.
- Scope: honored on the operator-PIN path only. Path-B approval
  (`GET /api/pair/status`) and proof-based rotation always return `sharedKey`
  (a `publicKey` field is ignored there).
- Baseline unchanged: this extension is OPTIONAL and additive. Every shipping
  client pairs via the server-minted `sharedKey` over TLS (above), and the
  server serves exactly that whenever no `publicKey` is present.

### Read: `GET /api/pair/status?deviceId=...`

Path-B poll. Responses: `{"ok":true,"status":"approved","sharedKey":"<64-hex>"}` exactly
once (the staged key is single-use), else `{"ok":false,"status":"pending"|"none"}`.
There is no `denied` status: an operator deny erases the pending request, so a denied
client polls straight to `none` and must treat it as terminal for that attempt.

### Update (key rotation / re-pair): `POST /api/pair` with `hmacProof`

```json
{ "deviceId": "...", "deviceName": "...", "hmacProof": "<64-hex>", "protocolVersion": 1 }
→ 200 { "ok": true, "message": "key rotated", "sharedKey": "<64-hex new key>" }
```

The proof MUST verify against the **current** key. A failed proof falls through to the
PIN paths (i.e. behaves exactly like a fresh pairing attempt). Rotation closes any live
session for the device (close-notify reason `replaced` first).

### Delete

- Client self-unpair: **`DELETE /api/pair`** with headers `X-Device-Id` and
  `X-Hmac-Proof` (body `{"deviceId","hmacProof"}` also accepted). 200 `{"ok":true}`;
  401 on bad proof.
- Admin: **`DELETE /api/devices/{deviceId}`** (loopback 9877).

**Both close any live session for the device**, sending close-notify 0x000F
(reason `unpaired`) before teardown.

## hmacProof

```
hmacProof = hex( HMAC-SHA256( key = pairingKey, message = "satellite-proof:" + deviceId ) )
```

(libsodium `crypto_auth_hmacsha256`.) Sent on every authenticated REST call, in the
`X-Hmac-Proof` header (alongside `X-Device-Id`) or the JSON body field `hmacProof`
(header wins when both are present). TLS keeps it confidential; its purpose is proof of
key possession, so a client whose key diverged from the server's fails **at REST time**
with 401 instead of producing a silently-undecryptable UDP session.

401 body carries a machine-readable code the client maps to UI:

```json
{ "error": "unauthorized", "code": "NOT_PAIRED" | "BAD_PROOF" }
```

Either code is terminal: the client MUST stop retrying and surface "re-pair needed".
503 means the server is shutting down (retry later is acceptable).

## Session (connection)

At most one session per deviceId, enforced by construction (the session row is keyed on
deviceId). **Zero-controller sessions are valid:** a user sitting in menus is connected
with no pads.

### Create + Update: `PUT /api/connections` (idempotent upsert keyed on deviceId)

Connect and declare the full topology in ONE call; re-PUT converges. The connection row
never churns: `connectionId` is stable across reconnects, `token` rotates per PUT.

Request:

```json
{
  "deviceId": "...",
  "deviceName": "Pixel 9",
  "protocolVersion": 1,
  "hmacProof": "<64-hex>",
  "controllers": [
    {
      "ctrlIdx": 0,
      "type": 0,
      "caps": { "rumble": true, "motion": true, "analogTriggers": true, "lightbar": false,
                "triggerEffects": false, "playerLeds": false,
                "mic": false, "speaker": false, "hapticAudio": false,
                "extendedButtons": false },
      "touchpadMode": "off",
      "preferredBackend": null
    }
  ],
  "hostFeatures": { "mouseControl": true, "screen": true }
}
```

- `controllers` is the COMPLETE desired set. Slots present on the server but absent
  from the array are unplugged. An empty array (or absent key) means "zero controllers".
- `type` is a catalog id (see Catalog). `touchpadMode` ∈ `"ds4" | "mouse" | "off"`.
- `preferredBackend` (additive; `null` or absent = the host chooses) names a backend id
  from `capabilities.backends[]`. It is a **hint, not a mandate**: the host tries that
  backend first when it materializes the requested `type`, and otherwise falls through
  its normal preference order. There is deliberately no result code for "that backend
  refused" — `backend` in the response reports which one actually took the pad.
- `hostFeatures` is the requested set; absent = `{}`. Requests are client-owned desired
  state; grants are server policy. Different fields, not a two-master conflict.

Response (200):

```json
{
  "connectionId": "conn_ab12cd34",
  "token": "0007a1b2",
  "sessionSalt": "<16-hex (8 bytes)>",
  "epoch": 3,
  "maxControllers": 16,
  "protocolVersion": 1,
  "controllers": [
    {
      "ctrlIdx": 0,
      "result": "ok",
      "appliedType": 0,
      "backend": "vigem",
      "motion": { "sinkSupportedForType": true, "backendOk": true }
    }
  ],
  "hostFeatures": {
    "mouseControl": { "granted": true },
    "screen": { "granted": false, "reason": "disabledByHost" }
  }
}
```

Per-controller `result` codes (protocol constants, never localized):
`ok`, `noSlots`, `pluginFailed`, `replugFailed`, `backendUnavailable`, `invalidType`,
`invalidIndex`. On `replugFailed` the previous pad is left untouched and `appliedType`
reports the type still in force. Host-feature denials carry a structured reason the
client translates if it knows it: `{"granted": false, "reason": "notSupported" |
"backendUnavailable" | "disabledByHost"}`.

`backend` (additive) is the id of the backend that materialized this pad, or `null`
when the slot isn't plugged. This is the ONLY place the routing decision is observable:
the host picks per plug, so two slots in one session can legitimately sit on different
backends, and a client that sent `preferredBackend` learns here whether it got it.

Host-input grants are a real privilege step (a phone that can move the mouse owns the
PC). Satellite exposes an explicit host `"allowMouseControl"` toggle (default `true`);
turning it off immediately stops live pointer injection and denies `mouseControl`
requests with `"disabledByHost"`, distinct from `"notSupported"` on platforms without
relative mouse injection (such as macOS).

`screen` (protocol 6) is the larger step: a device that holds it can see the PC's
screen, hear its sound and start the apps the PC lists. Satellite exposes an explicit
host `"allowScreen"` toggle, **default `false`**: a pairing made for controllers does
not gain the screen until the operator turns it on. Off, a `screen` request is denied
with `"disabledByHost"`; a platform with no capture or encoder built in, or a PC with no
graphics card that can encode, answers `"notSupported"`, since neither passes by itself;
one whose capture or encoder cannot run now (a driver that failed, no display, a locked
session, a missing screen-recording permission) answers `"backendUnavailable"`.
Turning the toggle either way moves the `epoch` of every session that asked for
`screen`, and the reconcile read reports the grant as it stands, so a client follows
the change within one heartbeat without a new PUT. A client asks for `screen` only
while the PC's capabilities say `host.screen.supported`, and treats a denial as
settled: it never re-PUTs a session to ask again. See Screen, sound and apps.

Descriptor rules:

- **ControllerDescriptor is always sent WHOLE.** A rumble/motion/touchpad toggle is a
  re-send of the descriptor with one field changed; the server converges (replug only
  on a materialization-identity change, e.g. Xbox ↔ DS4 ↔ DualSense ↔ Switch Pro ↔
  DualSense Edge).
- **Single-writer: descriptor fields are client-owned.** The admin UI displays them but
  never sets them. Admin intent is session-level (kick) or trust-level (unpair) only.
- **The audio caps are promises the client keeps.** `mic`, `speaker` and `hapticAudio`
  ride the descriptor only while the client can and will carry that direction now: the
  pad's audio function reachable, the controller's own switch on, this host's
  `controllerAudio` block granting the direction as the client last read it, and no
  endpoint the client's platform refused to open. The host streams, or lights the mute
  lamp, on the strength of the cap alone, so a cap the client would not honour is one it
  never sends, and one it can no longer honour comes back off in a fresh descriptor.

### Read: `GET /api/connections/{connectionId}`

Client-scoped to its OWN session (`X-Device-Id` + `X-Hmac-Proof`; 404 for someone
else's id). This is the **reconcile endpoint**: applied descriptors, epoch, liveness.

```json
{
  "connectionId": "conn_ab12cd34",
  "deviceId": "...",
  "epoch": 3,
  "protocolVersion": 1,
  "maxControllers": 16,
  "controllers": [
    { "ctrlIdx": 0, "active": true, "appliedType": 0, "backend": "vigem",
      "caps": { "rumble": true, "motion": true, "analogTriggers": true, "lightbar": false,
                "triggerEffects": false, "playerLeds": false,
                "mic": false, "speaker": false, "hapticAudio": false,
                "extendedButtons": false },
      "touchpadMode": "off", "preferredBackend": null,
      "motion": { "sinkSupportedForType": true, "backendOk": true } }
  ],
  "hostFeatures": { "mouseControl": { "granted": true } }
}
```

### Read: `GET /api/connections/{connectionId}/diagnostics`

Client-scoped to its OWN session, authenticated exactly as the reconcile read (`X-Device-Id`
+ `X-Hmac-Proof`; 401 `NOT_PAIRED` or `BAD_PROOF` without a valid proof; 404 for an unknown
id or someone else's). Satellite 2.3.0 and later. A client asks for it when the person reports
a problem and puts the answer in its own `dish-diagnostics.v1` file as the host's `snapshot`
(`dish-website`, `docs/diagnostics-bundle.md` "The hosts, from both ends"); a Satellite that
answers 404 to a valid proof for a live session is older, and the client falls back to what it
already read from `/api/server/capabilities`. Not a wire change: nothing on UDP moves.

```jsonc
{
  "format": "satellite-connection-diagnostics.v1",
  "satellite": { "version": "2.3.0", "platform": "windows", "protocol": [1, 5], "uptimeS": 3600 },
  "backends": [ { "id": "hidmaestro", "available": true, "driver": "2.1.0.1716",
                  "bundled": "2.1.0.1716", "preferred": true, "lifecycle": "supported" } ],
  "controllers": [ {
    "ctrlIdx": 0, "requestedType": "dualsense", "appliedType": "dualsense",
    "backend": "hidmaestro", "composite": true, "pluggedIn": true,
    "caps": { "rumble": true, "...": false }, "touchpadMode": "ds4",
    "motion": { "sinkSupportedForType": true, "backendOk": true },
    "input": { "frames": 12345, "rateHz": 250, "lastAtMs": 1763586000000 },
    "output": {
      "rumble": { "count": 12, "last": { "strong": 32768, "weak": 0, "atMs": 1763586000000 } },
      "lightbar": { "count": 2, "last": { "r": 0, "g": 0, "b": 255, "atMs": 1763586000000 } },
      "triggerEffects": { "count": 1, "last": { "left": "<22 hex>", "right": "<22 hex>", "atMs": 1763586000000 } },
      "playerLeds": { "count": 1, "last": { "mask": "01", "atMs": 1763586000000 } },
      "micLed": { "count": 0, "last": null } },
    "lastGameOutput": { "kind": "rumble", "atMs": 1763586000000 } } ],
  "grants": { "controllerAudio": { "enabled": true, "mic": false, "speaker": true, "hapticAudio": false } },
  "counters": { "rx": { ... }, "tx": { ... }, "audio": { ... }, "rejected": { ... }, "scope": "process" },
  "controllerDb": { "bundledVersion": 1, "activeVersion": 1, "source": "bundled", "...": "..." },
  "log": [ { "atMs": 1763585900000, "level": "info", "tag": "service", "message": "..." } ]
}
```

| Field | Meaning |
|---|---|
| `satellite` | Version, `platform` (`windows` \| `macos` \| `linux`), the protocol range this server accepts, seconds since start |
| `backends` | The host's backends, most preferred first: availability, installed and bundled driver versions (null when unknown), `preferred` for the one the host picks now, the registry's `lifecycle` |
| `controllers` | This session's active controllers only. `requestedType` is what the client last asked for and `appliedType` what is in force, which differ after a failed replug. `composite` is true when the backend presented the persona that carries the pad's audio function (HIDMaestro's composite), false after its fallback to the input-only one and on every other backend |
| `input` | Frames the receiver handed to the backend for this pad since it was plugged, the rate over the last maintenance second, and `lastAtMs` (Unix ms) the second it last saw frames arrive, or null before the first |
| `output` | Per lane, how many output reports the game wrote to the virtual pad since it was plugged (before coalescing, with or without the cap) and the last value, or `last: null` before the first |
| `grants` | The host's `controllerAudio` block as `/api/server/capabilities` writes it |
| `counters` | `/api/debug`'s `rx`, `tx` and `audio`, and `rejected` (`decryptFail`, `replayDrop`, `malformed`, `unknownType`, `runt`, `unknownToken`, `authNotPaired`, `authBadProof`). Satellite keeps these per process, so `scope` is `process`; the per-session counts are each controller's `input` and `output` |
| `controllerDb` | As `GET /api/controller-db/status` writes it |
| `log` | Up to the last 200 lines of the recent ring that name this connection's id, device id, name or address, or one of its pads' serials since that pad was plugged, oldest first |

The document is built in `core/connection_diagnostics` and holds nothing about any other
client. In log text the requester's id, name and address become `this connection`, every
other connected or paired client's become `another client`, the host's name `this PC`, any
pairing key `[redacted]`, and any other dotted-quad IPv4 address `x.x.x.x`; every key named in
`DIAGNOSTICS_FORBIDDEN_KEYS` is removed from the embedded blocks.

### Delete: `DELETE /api/connections/{connectionId}`

- From the client (authed): graceful close. No notify (the closer already knows).
- From the admin API (loopback): **kick**, close-notify reason `kicked` first.
  Transient by design: a retrying client may re-PUT and reconnect. To keep a device
  out, unpair it.

## Controller (sub-resource; slot ≠ session)

- Create: via the session PUT `controllers[]`, or standalone upsert below.
- Read: via the session GET (covers all slots).
- Update: **`PUT /api/connections/{id}/controllers/{ctrlIdx}`** with the FULL
  descriptor (same JSON as one `controllers[]` element, `ctrlIdx` in the path wins).
  Converges exactly like the session PUT; response is that one controller's apply
  result plus the session `epoch`.
- Delete: **`DELETE /api/connections/{id}/controllers/{ctrlIdx}`** removes the SLOT
  only; the session lives on. Deleting the SESSION is what closes the connection.

Both standalone routes are authed (`X-Device-Id` + `X-Hmac-Proof`) and scoped to the
caller's own session.

## ServerInfo & Catalog (read-only; unauthenticated on 9443, so the UI renders BEFORE pairing)

### `GET /api/server/capabilities`: current DYNAMIC state

```json
{
  "protocolVersion": 1,
  "serverVersion": "1.6.0",
  "maxControllers": 16,
  "backend": { "id": "vigem", "supported": true, "available": true, "errorCode": null },
  "backends": [
    { "id": "vigem", "vendor": "Nefarius Software Solutions", "displayName": "ViGEmBus",
      "kernelMode": true, "audio": false, "available": true, "errorCode": null,
      "lifecycle": "eol", "eolDate": "2023-11-02", "driverVersion": "1.21.442.0",
      "bundledVersion": "1.21.442.0", "versionState": "current", "restartPending": false,
      "controllers": [
        { "type": 0, "name": "xbox", "latency": "lowest", "latencyRank": 0,
          "motion": false, "touchpad": false, "lightbar": false, "motionRequires": null,
          "submitLatency": { "tier": "lowest", "rank": 0, "score": 2,
                             "nominalUs": 2, "tailUs": 5, "submitPath": "kernel-direct",
                             "facts": { "kernelCrossings": 1, "threadWakeups": 0,
                                        "brokerHops": 0, "managedRuntime": false,
                                        "pollIntervalUs": 0 } } },
        { "type": 1, "name": "playstation", "latency": "lowest", "latencyRank": 0,
          "motion": true, "touchpad": true, "lightbar": true,
          "motionRequires": "vigembus>=1.17", "submitLatency": { "...": "…" } }
      ] },
    { "id": "hidmaestro", "vendor": "hifihedgehog", "displayName": "HIDMaestro",
      "kernelMode": false, "audio": true, "available": true, "errorCode": null,
      "lifecycle": "supported", "eolDate": null, "driverVersion": "2.1.0.1716",
      "bundledVersion": "2.1.0.1716", "versionState": "current", "restartPending": false,
      "controllers": [
        { "type": 0, "name": "xbox", "latency": "medium", "latencyRank": 2,
          "motion": false, "touchpad": false, "lightbar": false, "motionRequires": null,
          "submitLatency": { "tier": "medium", "rank": 2, "score": 87,
                             "nominalUs": 36, "tailUs": 515, "submitPath": "usermode-shm",
                             "facts": { "kernelCrossings": 3, "threadWakeups": 2,
                                        "brokerHops": 0, "managedRuntime": false,
                                        "pollIntervalUs": 0 } } },
        { "type": 1, "...": "…" }, { "type": 2, "...": "…" }, { "type": 3, "...": "…" },
        { "type": 4, "...": "…" }
      ] }
  ],
  "motion": { "available": true },
  "host": {
    "catalog": { "supported": true },
    "mouseControl": { "supported": true, "available": true },
    "keyboardControl": { "supported": false },
    "rumble": { "supported": true, "available": true },
    "screen": { "supported": true, "available": true },
    "sound": { "supported": true, "available": true }
  },
  "controllerAudio": { "enabled": true, "mic": true, "speaker": true, "hapticAudio": true }
}
```

`motion.available` reflects the motion backend right now (e.g. ViGEmBus new enough for
the DS4 EX report). `backend.errorCode` ∈ `DRIVER_MISSING`, `BUS_OPEN_FAILED`,
`HELPER_MISSING`, `MODULE_NOT_LOADED`, `DEVICE_MISSING`, `PERMISSION_DENIED`, or null.

`backends` (additive; absent on older servers) is the host's full backend option list,
most-preferred first — a host can carry more than one (Windows: `vigem` AND
`hidmaestro`; controllers route to the first available backend supporting the
requested type). The singular `backend` object stays the preferred-available backend
(or the most-preferred backend's error when none is available), so existing clients
keep working unchanged. `backend.available` and `backends[].available` are the
authoritative driver-availability probe (whether a virtual gamepad driver is installed
and usable on the host), independent of whether any controller is currently plugged —
by contrast, byte 0 (`backendAvailable`) of UDP `HEARTBEAT_ACK` (0x0003) reports only
whether the lazy virtual-pad bus is currently open (`isBusOpen()`), which is `0` while
`totalActiveControllers == 0`. Each entry's `controllers` lists the types that backend can
materialize, with its feature surface for that type (`motionRequires` is the structured
requires code for THAT backend, which is not necessarily the one the catalog quotes —
see the catalog layering rule below) and a derived submit-latency estimate.
`extendedButtons` (additive, protocol 4) lists the slugs of the extended buttons that
backend's persona for the type renders, in bit order, and is an empty list where it has
room for none (see Extended buttons). Ids `vigem`
/ `hidmaestro` / `uinput` / `machid` / `none` and all error codes are protocol
constants, never localized.

`kernelMode` describes that backend's INPUT submit path and nothing else. It stays
`false` for `hidmaestro` even when `audio` is true: input still goes through a user-mode
UMDF2 driver. `audio` (additive; absent on older servers) is the one runtime-switched
field on a backend entry, and it is what tells a reader a kernel component is in play.
It is true only when the backend has a controller type with audio endpoints AND the
host's `controllerAudio` setting is on, because materializing an audio-carrying
(composite) persona means the backend installs a bundled signed kernel USB transport on
first use. The per-controller `mic` / `speaker` columns are the static counterpart: what
that backend COULD materialize, unaffected by the setting (the catalog is cached on
server version + locale, so an install-time switch must not move it). A client that
reads only the columns would offer a microphone on a host that has switched audio off.

`controllerAudio` (top-level; additive, absent on older servers) is the host-level view
of the same switch, split by direction, so a client learns what will ACTUALLY flow
rather than what is merely configured. `enabled` is the host's `controllerAudio`
setting ANDed with whether ANY enumerated backend can carry audio at all, so a host
whose only backend has no audio-capable type reports false however the switches are
set. The per-backend `audio` field stays the place to learn WHICH backend can. `mic`
and `speaker` are the two per-direction settings ANDed with `enabled`, since neither
direction can flow through a persona that was never given audio endpoints. Those two gate the WIRE and not
the persona — the emulated pad keeps both Windows endpoints either way — which is why
they can change under a live stream, while `enabled` only takes effect at the next
plug. `hapticAudio` (additive, protocol 3) is the haptics switch ANDed with `enabled`
AND with whether a listed backend can build a DualSense composite, the one pad whose
endpoint carries the haptics lanes; it covers both renderings of the lane, the
waveform and its rumble reduction (see Controller haptics). The block lives here and deliberately NOT in `/api/catalog`: that response's ETag
is server version + locale and must stay static identity, so no runtime setting may
reach it.

`lifecycle` ∈ `supported` | `maintenance` | `eol` is the UPSTREAM maintenance state of
the driver, carried with `eolDate` (ISO date, or null) and `driverVersion` (the version
the host actually read, or **null when it cannot read one** — never inferred, never
back-filled from a shipped installer's version). All three are protocol constants; the
copy a client renders for them is the client's own. A backend being `eol` says nothing
about whether it works — `available` is the runtime truth, and an `eol` backend may
well be the preferred one.

`bundledVersion`, `versionState` and `restartPending` (additive; absent on older
servers) are the install-state companions to `driverVersion`. `bundledVersion` is the
driver version the running server's own installer ships for that backend (null where it
ships none: uinput, machid, and any build without a pin). `versionState` ∈ `current` |
`outdated` | `newer` | `unknown` is `driverVersion` compared numerically against
`bundledVersion`, derived server-side so a client never parses version strings; it is
`unknown` whenever either side is null, including a missing driver (whose `errorCode`
already says so). `restartPending` is true when the driver was replaced on disk but the
loaded one is still the old one and Windows needs a restart to finish (ViGEmBus reports
this on its bus device node); it is false everywhere else. On Windows `driverVersion` is
the `ViGEmBus.sys` file version for `vigem` and the driver-store INF `DriverVer` for
`hidmaestro`, and `bundledVersion` is pinned to match on both. Each driver's release
carries a different number than the driver inside it (ViGEmBus 1.22.0 ships
`ViGEmBus.sys` 1.21.442.0; HIDMaestro SDK 2.1.0 ships INF 2.1.0.1716), so the pin is
the inner one: it is what Device Manager shows, what a bumped pin changes, and the
only number `versionState` can compare against without lying.

`host` is the receiver's OWN capability inventory, readable before pairing or any
catalog round-trip so a client reflects the real receiver instead of an optimistic
default. Each entry's `supported` is the static fact (mirrors the catalog
`hostFeatures` / per-type features); `available` is a coarse runtime read. It means the
preferred backend probe passed (driver installed and usable), NOT a per-feature delivery
probe, so a client can show a feature present-but-currently-down (e.g. driver
missing). `catalog.supported` is the presence signal: a server emitting `host` always
sets it true, so a client treats its absence as "older satellite, fall back to the
default". The block is additive: an older server omits it and the client degrades
gracefully. (`host.rumble` is the host return-channel; the per-type `rumble` feature
is a different layer, whether the emulated pad has a motor.) For `host.screen` and
`host.sound` a client offers what is `supported` and never disables anything because
`available` is false: the operator's switch, an unplugged speaker and a failure a minute
ago all read so, and nothing says when that changes. The session's grant alone says
whether it may see the screen, and a write that asks for a sound the PC cannot give is
answered (see Write).

#### Submit-path latency

`submitLatency` — and the flat `latency` / `latencyRank` it backs — is **derived,
never typed.** Those two flat fields keep their original string/integer types, so an
older client parses this payload unchanged; everything new rides alongside them in
`submitLatency`. The registry stores primitive facts about each
backend × type submit path and the server scores them, so a new backend is a row of
facts rather than a judgement call — and a type whose path differs from its siblings'
scores differently with no special case. HIDMaestro signals two events per frame for
Xbox (the input section plus the GIP companion) and one for every Sony/Switch pad, so
its `xbox` row ranks a tier worse than its own `playstation` row.

| Fact | Meaning |
|------|---------|
| `kernelCrossings` | user→kernel transitions per submitted frame |
| `threadWakeups` | scheduler dispatches the frame waits on (the dominant tail term) |
| `brokerHops` | extra user-mode process hops on the hot path (0 for every current backend) |
| `managedRuntime` | GC/JIT anywhere on the per-frame path |
| `pollIntervalUs` | 0 = the consumer is signalled; otherwise its sampling period |

Weights, in microseconds, applied to a typical frame and to a bad one:

| Unit | → `nominalUs` | → `tailUs` |
|------|--------------|-----------|
| `kernelCrossings` | 2 | 5 |
| `threadWakeups` | 15 | 250 |
| `brokerHops` | 40 | 500 |
| `managedRuntime` | 5 | 2000 |
| `pollIntervalUs` | T / 2 | T |

`score = nominalUs + tailUs / 10`, in integer arithmetic (so HIDMaestro's Xbox row is
36 + 515/10 = 36 + 51 = 87). `tier` bands the score — `lowest` < 10 ≤ `low` < 60 ≤
`medium` < 250 ≤ `high` — and `rank` is that tier's ordinal (0–3), mirrored into the
flat `latencyRank`, so a client that only wants ordering keeps sorting on it exactly as
before. `submitPath` ∈ `kernel-direct` | `usermode-shm` | `usermode-broker` is the
structural shorthand, for display; it is derived from the same facts and so can never
disagree with the score.

**Stability rule.** `facts` describe the implementation and change only when the
implementation changes. `nominalUs`, `tailUs`, `score`, `tier`, `rank` and the flat
`latency` / `latencyRank` are DERIVED and MAY shift between server versions as the
weights are recalibrated against measurement. A client that needs a stable comparison sorts on `rank`, or re-derives
from `facts` with its own weights. It MUST NOT persist the absolute microsecond figures
or present them as measured on this host: they are a model of the code path, not a
benchmark of the machine.

For context when presenting them: a physical USB pad polls at ~1 ms, so every figure
these weights can produce for a signalled (non-polling) backend sits inside a single
poll interval. `lifecycle` and `available` are usually the more decision-relevant
fields, and a client that ranks backends by speed alone will be precisely comparing a
quantity the user cannot feel.

### `GET /api/catalog`: STATIC per server version, localized

Three-layer rule (a field lives in exactly one layer): **catalog** = what exists & how
to present it (static, localized) → **capabilities** = what is true right now
(dynamic) → **PUT/GET session responses** = what was actually applied per controller.

```json
{
  "locale": "en",
  "protocolVersion": 1,
  "serverVersion": "1.6.0",
  "catalogVersion": 2,
  "controllerTypes": [
    {
      "id": 0,
      "slug": "xbox360",
      "name": "Xbox 360 Controller",
      "shortName": "Xbox",
      "description": "Best compatibility. Works with virtually every PC game.",
      "image": { "href": "/api/catalog/images/xbox360", "etag": "\"1.6.0\"" },
      "features": {
        "rumble": { "supported": true },
        "analogTriggers": { "supported": true },
        "motion": { "supported": false },
        "lightbar": { "supported": false },
        "touchpad": { "supported": false },
        "triggerEffects": { "supported": false },
        "playerLeds": { "supported": false },
        "mic": { "supported": false },
        "speaker": { "supported": false },
        "hapticAudio": { "supported": false }
      },
      "emulates": { "sdlType": "xbox360", "usb": ["045e:028e"] }
    },
    {
      "id": 1,
      "slug": "ds4",
      "name": "DualShock 4",
      "shortName": "PlayStation",
      "description": "PlayStation controller with motion, touchpad and light bar.",
      "image": { "href": "/api/catalog/images/ds4", "etag": "\"1.6.0\"" },
      "features": {
        "rumble": { "supported": true },
        "analogTriggers": { "supported": true },
        "motion": { "supported": true, "requires": "vigembus>=1.17" },
        "lightbar": { "supported": true },
        "touchpad": { "supported": true, "modes": ["ds4"] },
        "triggerEffects": { "supported": false },
        "playerLeds": { "supported": false },
        "mic": { "supported": false },
        "speaker": { "supported": false },
        "hapticAudio": { "supported": false }
      },
      "emulates": { "sdlType": "ps4", "usb": ["054c:05c4"] }
    }
  ],
  "hostFeatures": {
    "mouseControl": { "supported": true, "modes": ["off", "ds4", "mouse"] },
    "keyboardControl": { "supported": false },
    "rumble": { "supported": true },
    "screen": { "supported": true },
    "sound": { "supported": true }
  }
}
```

- `catalogVersion` is the catalog SCHEMA version (integer), distinct from `protocolVersion`
  (the wire protocol) and `serverVersion` (the build). It increments when the payload shape
  evolves in a way a client may branch on: v2 offers more types than the legacy two and adds
  per-type `emulates`; a response OMITTING the field is the legacy **v1** catalog (xbox360 +
  ds4, no emulates) — a client reads absent as 1. Additive within protocolVersion 1; a client
  MAY substitute its own known representation for a recognized legacy version.
- `controllerTypes[].id` is the wire enum value used as descriptor `type` (0 xbox360,
  1 ds4, 2 dualsense, 3 switchpro, 4 dualsenseedge). The client renders its "Emulate"
  picker from this list instead of hardcoding the enum. Types are listed in id order, so
  the DualSense Edge comes last and is never the one a client defaults to.
- The offered set is the union of the host's configured backends — only identities
  the receiver can natively materialize. Linux/uinput offers all five; Windows offers
  all five (xbox360 + ds4 prefer ViGEm's kernel path, dualsense, switchpro and
  dualsenseedge materialize via HIDMaestro, which also covers xbox360 + ds4 when
  ViGEmBus is absent); macOS/IOHIDUserDevice offers ds4 (drops the fake Xbox; DualSense
  pending its report codec). The catalog is static per server version (its ETag is keyed on
  version + locale), so a type stays offered even while its backend's driver is
  missing — the plug then fails per-controller (`backendUnavailable` when no backend
  bus opened, else `pluginFailed`) and `capabilities.backends` names which driver to
  fix. A type the server does not offer at all returns per-controller `invalidType`.
- `requires` is a structured code (`"vigembus>=1.17"`, `"hidmaestro>=1.7"`), not
  prose. With multiple backends it names the requirement of the type's PREFERRED
  materializer.
- `controllerTypes[].emulates` is an OPTIONAL physical-pad identity hint —
  `{ "sdlType": …, "usb": [ "vid:pid", … ] }` — naming the physical controller this
  virtual type is the natural default for (e.g. `ds4` ← a `ps4` pad / USB `054c:05c4`).
  It lets a client later match a detected physical pad to a default emulation type with
  NO protocol change: the mapping policy lives on the server, not in each client's
  switch. `sdlType` mirrors the clients' `SDL_GameControllerType` vocabulary (`xbox360`,
  `ps4`, `ps5`, `switchpro`; the DualSense Edge is `ps5` with its own `054c:0df2`);
  `usb` is lowercase `vendor:product`, an array so more hardware revisions can be added
  later. Additive within protocolVersion 1; interim
  clients IGNORE it and default to the first offered type. Rides only offered types.
- Type-feature slugs are protocol constants: `rumble`, `analogTriggers`, `motion`,
  `lightbar`, `touchpad`, `triggerEffects` (DualSense adaptive-trigger passthrough,
  RECEIVE), `playerLeds` (player-indicator LEDs, RECEIVE), `mic` (the pad's own
  microphone endpoint, SEND), `speaker` (the pad's own speaker/headset endpoint,
  RECEIVE), `hapticAudio` (the DualSense HD-haptics lanes, RECEIVE; protocol 3) and
  `extendedButtons` (the INPUT extended buttons the type renders, SEND; protocol 4).
  `extendedButtons` carries a `buttons` array of their slugs in bit order (see Extended
  buttons); a type that renders none is `supported: false` and lists none.
  `triggerEffects` and `playerLeds` reflect whether the type's preferred
  materializer surfaces the game's raw output reports; `mic`/`speaker` reflect whether
  it can materialize a pad that carries real audio endpoints (see Controller audio);
  `hapticAudio` whether that endpoint carries the haptics lanes, which only the
  DualSense's and the DualSense Edge's do.
  A client advertises the matching descriptor caps only when it can actuate them on
  the physical pad.
- A type-feature MAY carry an explicit `modes` array of protocol-constant mode slugs so
  the client reads the offered modes rather than inferring them from the type id. The
  DS4 `touchpad` advertises `["ds4"]` (its pad-render mode); the relative-mouse path is
  host injection and lives under `hostFeatures.mouseControl`, not the type. A type with
  a touchpad but no `ds4` mode therefore gates the pad off while keeping host mouse.
  Absent `modes` = a pre-modes catalog; the client falls back to its prior assumption.
- `hostFeatures` is PURE capability data: what the HOST can be driven to do,
  independent of any controller slot. Inventory: `mouseControl` (the touchpad
  relative-mouse path; `modes` enumerates valid descriptor `touchpadMode` values),
  `keyboardControl` (host keystroke injection, SEND), `rumble` (the host streams
  feedback back to the client, RECEIVE), and from protocol 6 `screen` (the PC's
  picture, with its apps) and `sound` (the PC's own sound, which rides the screen
  grant). A feature the backend cannot do reports
  `supported: false` (e.g. `keyboardControl` until an injection backend ships) and the
  client leaves it unoffered. Future slugs when implemented: `mediaKeys`, …
- Scope: the catalog describes what the SATELLITE can create or do on the host. Which
  physical pads the client can read stays client-side knowledge.

**Localization boundary rule:** translate only what the client merely DISPLAYS.

- Localized: controller-type `name` / `shortName` / `description` (+ images). These are
  server-owned emulation targets; new types must render on old apps from
  server-provided content.
- NEVER localized (protocol constants): feature slugs (`rumble`, `motion`, …),
  host-feature slugs, touchpad modes, `requires` codes, `emulates` values (`sdlType` /
  `usb`), denial reasons, apply results.
  A client can only offer what it has code for and carries its own translations.
- Consequently: an unknown feature/hostFeature slug is NOT OFFERED (ignored
  gracefully, never an error); an unknown controller-TYPE id/slug DOES render, from
  server-provided name/description/image. Clients never show blank UI for a type newer
  than the app.
- The client MAY override type slugs it recognizes with bundled art/translations.

**Localization mechanics**: standard `Accept-Language`; fallback chain → `en`; the
response echoes the resolved `locale`. Locale set is kept in lockstep with dish-android
(`en`, `es`, `fr`, `de`, `bs`, `pt-BR`) with a CI completeness gate.

**Caching**: `ETag = "<serverVersion>+<locale>+db<dbVersion>"`; `If-None-Match` → 304.
Content changes on a server upgrade and when a newer controller database becomes active (the
`emulates.usb` lists are read from it), so a client fetches once per satellite version,
database version and language.

**`emulates.usb` comes from the controller database.** Each type's list is the ids the type
stands for, in this order, that a record of the type's physical twin family carries in the
active controller database (`xbox360` from family `xinput360`, `ds4` from `dualshock4`,
`dualsense` and `dualsenseedge` from `dualsense`, `switchpro` from `switchProUsb`). A record
can drop an id from a list, never add one: the lists above are the most a type ever claims,
and `tests/test_catalog.cpp` holds the lists generated from the bundled database to them byte
for byte.

### `GET /api/catalog/images/{slug}`: SVG, ETag'd

Theme-neutral SVG served by the satellite itself (works fully offline). `ETag =
"<serverVersion>"`, `If-None-Match` → 304. 404 for unknown slugs.

### `GET /api/controllers/v1/<file>`: the controller database mirror, ETag'd

Unauthenticated on 9443, like the catalog. Satellite serves the controller database it is
using (the copy it ships, or a newer verified download from
`https://dish.tinkernorth.com/controllers/v1/`), byte for byte, so a client on a network
without internet access can take it from the host it is paired with. REST only: no UDP
message changed.

| Route | Body |
|---|---|
| `GET /api/controllers/v1/manifest.json` | the active copy's manifest |
| `GET /api/controllers/v1/controllers.json` | its records |
| `GET /api/controllers/v1/strings/<locale>.json` | its strings for `en`, `bs`, `de`, `es`, `fr`, `pt-BR` |

`ETag` is the quoted SHA-256 of the body (the manifest's own digest for the manifest, the
digest the manifest pins for every other file); `If-None-Match` with it, a list holding it, a
weak copy of it or `*` → 304. A path the active manifest does not list → 404. The file shapes
are the fleet's controller database contract (`dish-website`, `docs/controller-db.md`).
Clients do not read the mirror in schema 1.

## Crypto

### Keys

- `pairingKey` (32 bytes): long-lived trust root, minted at pairing, stored both ends.
  **Never used to encrypt traffic.**
- `sessionKey` (32 bytes): per-session, derived on both ends after each session PUT:

```
sessionSalt = 8 random bytes, minted by the server per PUT (hex in the response)
sessionKey  = HKDF-SHA256( ikm  = pairingKey,
                           salt = sessionSalt,
                           info = "satellite-session-v1" || token(4 bytes BE) )
```

HKDF-SHA256 is RFC 5869 extract-then-expand built on HMAC-SHA256 (one 32-byte output
block: `T1 = HMAC(PRK, info || 0x01)`).

Because the key rotates with the token every PUT, counters restart at 1 with no
keystream reuse across sessions (the historical flaw: long-lived key + counter reset).

### Packet format (UDP 9876, both directions)

```
cleartext header : token(4 BE) | counter(4 BE)
ciphertext       : ChaCha20-Poly1305-IETF( sessionKey, nonce, AAD = token(4 BE) )
nonce (12 bytes) : dir(1) | 0×7 | counter(4 BE)
   dir = 0x00 client → server, 0x01 server → client
inner plaintext  : msgType(2 BE) | msgLen(2 BE) | payload
```

- Each direction keeps its own monotonically increasing counter, starting at 1. The
  direction byte ensures the two directions never share a nonce even under one key.
- **A datagram is at most 1500 bytes**, both directions: one Ethernet MTU, so a full
  packet crosses a LAN without fragmenting (a fragmented audio frame would be an
  all-or-nothing loss anyway). Overhead is header(8) + tag(16), leaving 1476 bytes for
  `msgType | msgLen | payload` and so 1472 bytes of payload. Everything but audio sits
  under 30 bytes; a 20 ms Opus packet is ~80 bytes (mic) to ~240 bytes (speaker), so
  the ceiling exists to absorb a VBR spike rather than to be approached. Senders MUST
  stay inside it; a larger datagram is truncated on read and fails the AEAD.
- Replay guard (receiver side, per direction): drop when `counter <= lastCounter`
  (first packet exempt while `lastCounter == 0`).
- **Counter exhaustion is impossible to wrap**: a counter can never go backwards, so a
  session that exhausts the 2^32 space goes silent and self-heals via re-PUT
  (fresh token, salt, key). Clients SHOULD proactively re-PUT when their send counter
  crosses 0xF0000000.

## UDP messages

Up (client → server):

| Opcode | Name | Payload |
|--------|------|---------|
| 0x0001 | INPUT (v1, 13B) | ctrlIdx(1) + GamepadReport(12, XUSB layout, LE) |
| 0x0001 | INPUT (v4, 17B) | ctrlIdx(1) + GamepadReport(12, XUSB layout, LE) + extButtons(u32 LE). See Extended buttons. |
| 0x0002 | HEARTBEAT | empty. A session settled at protocol 6 that holds the `screen` grant sends `screenEpoch(u32 BE)` instead: the screen epoch its client last read, 0 before its first read. The receiver reads HEARTBEAT by length. See Screen state notice. |
| 0x000A | MOTION | ctrlIdx(1) + gyroX/Y/Z(3×i16 LE) + accelX/Y/Z(3×i16 LE) + timestampDeltaUs(u32 LE) |
| 0x000B | BATTERY | ctrlIdx(1) + level(1: 0..100 or 0xFF unknown) + status(1: 0 unknown,1 discharging,2 charging,3 full,4 wired) |
| 0x000C | TOUCHPAD (v1, 16B) | ctrlIdx(1) + flags(1: b0 f0 active, b1 f1 active, b2 button) + f0 id(1)+x(i16 LE)+y(i16 LE) + f1 id(1)+x(i16 LE)+y(i16 LE) + eventTimeMs(u32 LE) |
| 0x000C | POINTER (v2, 19B) | ctrlIdx(1) + fingerFlags(1: b0 f0 active, b1 f1 active) + buttons(1: b0 left/click, b1 right, b2 middle) + f0 id(1)+x(i16 LE)+y(i16 LE) + f1 id(1)+x(i16 LE)+y(i16 LE) + eventTimeMs(u32 LE) + scrollV(i16 LE, 120 per wheel notch, an event: resends carry 0) |
| 0x0012 | MIC_AUDIO | ctrlIdx(1) + seq(u16 BE) + opusPacket(rest, >= 1 byte): one 20 ms Opus packet from the pad's microphone, mono 48 kHz. Accepted only from senders whose descriptor advertised `mic`. See Controller audio. |
| 0x0016 | POINTER (session-scoped, 18B) | fingerFlags(1: b0 f0 active, b1 f1 active) + buttons(1: b0 left/click, b1 right, b2 middle) + f0 id(1)+x(i16 LE)+y(i16 LE) + f1 id(1)+x(i16 LE)+y(i16 LE) + eventTimeMs(u32 LE) + scrollV(i16 LE, 120 per wheel notch, an event: resends carry 0). Identical to the 18-byte POINTER v2 payload without the leading `ctrlIdx`, so mouse control works with 0 bound controllers. Gated on the session's `mouseControl` grant and the host's `allowMouseControl` switch. Protocol 5. |

BATTERY carries the lower of the sending device's own battery (phone, tablet,
laptop) and the controller's battery. A controller with no battery, or an
unknown level, sends the device's; the on-screen pad sends the device's.
The server stores the sample as sent and does not compare the two.

Down (server → client):

| Opcode | Name | Payload |
|--------|------|---------|
| 0x0003 | HEARTBEAT_ACK | backendAvailable(1) + totalActiveControllers(1) + epoch(u16 BE) + activeBitmap(u16 BE). `backendAvailable` carries `isBusOpen()` on the lock-free UDP receive path, NOT a driver-installation probe: the virtual-pad bus opens lazily on first plug and closes whenever `totalActiveControllers == 0`, so `backendAvailable == 0` with `totalActiveControllers == 0` means the bus is **idle (closed)**, not missing or broken. See Enriched heartbeat ack below. |
| 0x0009 | RUMBLE | ctrlIdx(1) + strong(u16 BE) + weak(u16 BE) + durationMs(u16 BE). A command with a lifetime: the client runs the motors at this level for durMs, then stops. The satellite owns the motor's state (see Rumble lifetime below): it re-sends a held level every 200 ms, well inside the 500 ms it stamps, and sends the stop itself when the source goes away, so durMs is only the client's safety net against a dead host. |
| 0x000D | LIGHTBAR | ctrlIdx(1) + r(1) + g(1) + b(1) |
| 0x000F | SESSION_CLOSE | reason(1: 0 shutdown, 1 kicked, 2 replaced, 3 unpaired) |
| 0x0010 | TRIGGER_EFFECTS | ctrlIdx(1) + left block(11) + right block(11): raw DualSense trigger-effect fields (mode byte + 10 params each), forwarded verbatim from the game's output report. Sent only to senders whose descriptor advertised `triggerEffects`. Coalesced; both blocks always ride together (the server merges per-trigger writes). |
| 0x0011 | PLAYER_LEDS | ctrlIdx(1) + ledMask(1): player-indicator bitmask, bit 0 = leftmost LED (DualSense bits 0-4, Switch Pro bits 0-3). Sent only to senders whose descriptor advertised `playerLeds`. |
| 0x0013 | SPEAKER_AUDIO | ctrlIdx(1) + seq(u16 BE) + opusPacket(rest, >= 1 byte): one 20 ms Opus packet for the pad's speaker/headset output, stereo 48 kHz. Sent only to senders whose descriptor advertised `speaker`. See Controller audio. |
| 0x0014 | MIC_LED | ctrlIdx(1) + state(1: 0 off, 1 on, 2 pulse): the mic-mute lamp state the game asked for. Coalesced last-value-wins like LIGHTBAR. Sent only to senders whose descriptor advertised `mic` (a mute lamp with no microphone behind it has nothing to report). |
| 0x0015 | HAPTIC_AUDIO | ctrlIdx(1) + seq(u16 BE) + opusPacket(rest, >= 1 byte): one 20 ms Opus packet of the DualSense HD-haptics lanes, stereo 48 kHz, left actuator on channel 1. Own `seq`, independent of SPEAKER_AUDIO. Sent only to senders whose descriptor advertised `hapticAudio`; a sender with `rumble` but not `hapticAudio` gets the same windows reduced to RUMBLE 0x0009 instead. Protocol 3. See Controller haptics. |
| 0x0017 | POINTER_REFUSED | state(1: 1 = refused by OS/UIPI, 0 = cleared / injection succeeded again). Edge-triggered on transition (`0 -> 1` and `1 -> 0`) with a rate-limited resend every 2 seconds while refusal persists so clients surface a calm UIPI banner immediately and clear it automatically when focus leaves an elevated window. Sent only to sessions settled at protocol 5 or later. Protocol 5. |

| 0x0018 | SCREEN_STATE | screenEpoch(u32 BE): the PC's screen epoch now. Sent to sessions that hold the `screen` grant when the epoch moves, and in answer to a HEARTBEAT that carried another epoch. The client reads `GET /api/screen`. Protocol 6. See Screen state notice. |

Opcodes 0x0004 (ADD), 0x0005 (REMOVE), 0x0006 (ACK), 0x0007 (SERVER_STATUS) and
0x0008 (TYPE), 0x000E (CAPS_UPDATE) are **deleted**: topology mutation is REST-only,
and server status rides in every heartbeat ack. Deleted opcodes are never reused;
new messages claim fresh ids (0x0010+).

Corrected stream semantics (errors in the former docs, preserved here):

- INPUT frames are full-state snapshots per packet, loss-safe by construction. Never
  delta-encode them. Clients send them on change only; a backend whose pads are
  read as a stream rather than as state (HIDMaestro's Sony personas, which Sony's
  own pad library opens by waiting for the next report) re-publishes an idle
  pad's last frame itself, every 100 ms, with the pad's free-running clocks
  advanced. Clients never need to send keepalive input.
- Heartbeat cadence is **2000 ms** (not 250 ms), dead at 5 misses, "not responding"
  display state at 2 misses. Heartbeats stay UDP: their job is proving the DATA path
  works; REST can't.
- RUMBLE `durationMs` is stamped by the server (500 ms when the host API has no
  duration; refresh arrives before expiry). Stop = magnitudes 0,0.
- MOTION scale: gyro ±2000 deg/s, accel ±4 g over int16; right-handed frame, +X right,
  +Y up, +Z toward player. Senders apply the rotation; receivers do not.
- Telemetry streams stay lossy/incremental by design; do NOT add reliability layers.

### Extended buttons (0x0001, protocol 4)

`wButtons` is full (see the mic-mute button under Controller audio), so protocol 4 gives
INPUT a second word for the buttons an XInput pad does not have:

```
settled 1..3 : ctrlIdx(1) + GamepadReport(12)                       = 13 B
settled 4    : ctrlIdx(1) + GamepadReport(12) + extButtons(u32 LE)  = 17 B
```

- Sender: a session settled at 4 sends 17 B on every slot; the frame shape keys on the
  settled version, as 0x000C's does. The bits are levels, like `wButtons`: each frame
  carries every button held at that moment, so letting go of one clears its bit.
- Receiver: the frame is read by length. 17 B or more reads the word, 13..16 B reads it as
  0, and anything shorter is malformed. A satellite older than protocol 4 reads the first
  13 B and ignores the rest, so a client that sends the tail to one by mistake loses only
  the tail.
- Cap: `extendedButtons` (0x0200) is the client's claim that its pad sources the word, per
  the house rule. Like `motion`, it is not a receive gate: the word is read whatever the
  cap says, and the echo shows a client whether the server knows the cap.
- What a type renders is its own, and a type drops every bit it has nowhere to put.
  The catalog's `extendedButtons` type feature lists what each type's preferred
  materializer renders, and `capabilities.backends[].controllers[].extendedButtons`
  lists it per backend:

| Type | Backend | Renders |
|---|---|---|
| Switch Pro | HIDMaestro | `misc1` as Capture: bit 0x20 of the shared button byte of report 0x30 |
| Switch Pro | uinput | `misc1` as Capture: `BTN_Y`, which SDL numbers button 4 on this node and its Linux database row for the pad reads as `misc1:b4` (the row is quoted below) |
| DualSense Edge | HIDMaestro | the four paddles as its back buttons, input byte 10: `rightPaddle1` 0x80 and `leftPaddle1` 0x40 (the right and left back buttons), `rightPaddle2` 0x20 and `leftPaddle2` 0x10 (the right and left Fn buttons) |
| DualSense Edge | uinput | the four paddles as `BTN_GRIPR`, `BTN_GRIPL`, `BTN_GRIPR2`, `BTN_GRIPL2`, which SDL3's own device mapping (`SDL_sysjoystick_linux.c`) reads as `RIGHT_PADDLE1`, `LEFT_PADDLE1`, `RIGHT_PADDLE2`, `LEFT_PADDLE2` when no gamecontrollerdb row claims the pad. SDL ships no Linux row for the Edge on USB (its one row is the Bluetooth `050000004c050000f20d000000010000`, with no paddles), so the `BUS_USB` node is mapped that way unless a user's or distribution's row for it says otherwise; SDL2's device mapping reads no paddles from these keys. Awaiting hardware verification: no Linux Edge has met a game yet |
| every other type | every backend | nothing |

The uinput Switch Pro is a `BUS_USB` 057e:2009 node whose fourteen keys are the contiguous
codes from `BTN_A`, so SDL numbers `BTN_Y` button 4, and SDL's Linux row for the pad, the
same in SDL3 (`src/joystick/SDL_gamepad_db.h`) and SDL2 (`src/joystick/SDL_gamecontrollerdb.h`)
and taken on SDL's version-less match since the node's version is not the row's, reads:
`030000007e0500000920000011810000,Nintendo Switch Pro Controller,a:b0,b:b1,back:b9,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b11,leftshoulder:b5,leftstick:b12,lefttrigger:b7,leftx:a0,lefty:a1,misc1:b4,rightshoulder:b6,rightstick:b13,righttrigger:b8,rightx:a2,righty:a3,start:b10,x:b3,y:b2,hint:!SDL_GAMECONTROLLER_USE_BUTTON_LABELS:=1,`

| Bit | Slug | SDL | On a physical pad |
|---|---|---|---|
| 0x0001 | `rightPaddle1` | `RIGHT_PADDLE1` | Xbox Elite P1, DualSense Edge right back button, Steam Controller R4 (2015: right grip) |
| 0x0002 | `leftPaddle1` | `LEFT_PADDLE1` | Elite P3, Edge left back button, Steam L4 (2015: left grip) |
| 0x0004 | `rightPaddle2` | `RIGHT_PADDLE2` | Elite P2, Edge right Fn, Steam R5 |
| 0x0008 | `leftPaddle2` | `LEFT_PADDLE2` | Elite P4, Edge left Fn, Steam L5 |
| 0x0010 | `misc1` | `MISC1` | Switch Capture, Xbox Share, the Steam "…" button. Never the PS5 mic button, which stays `wButtons` 0x0800 |
| 0x0020 | `leftPadClick` | `TOUCHPAD` (2026 Steam Controller) | the Steam left trackpad's click, when the client's trackpad routing does not consume it |
| 0x0040 | `rightPadClick` | `MISC2` (2026 Steam Controller) | the Steam right trackpad's click, likewise |
| 0x0080 | `leftTriggerClick` | `MISC3` | the Steam left trigger's full-pull click |
| 0x0100 | `rightTriggerClick` | `MISC4` | the Steam right trigger's full-pull click |
| 0x0200 | `leftStickTouch` | capsense `LEFT_STICK` | a touch on the left stick (2026 Steam Controller) |
| 0x0400 | `rightStickTouch` | capsense `RIGHT_STICK` | a touch on the right stick |
| 0x0800 | `leftGripTouch` | capsense `LEFT_GRIP` | a hand on the left grip |
| 0x1000 | `rightGripTouch` | capsense `RIGHT_GRIP` | a hand on the right grip |

Bits 0x2000 and up are reserved: senders write 0 and receivers ignore them. Slugs are
protocol constants, never localized.

### Enriched heartbeat ack: the reconcile loop

Every 0x0003 carries the session `epoch` (u16, wraps) and a 16-bit bitmap of active
controller indices. The client compares both against its last-known applied state
(from the latest PUT/GET response): on mismatch → `GET /api/connections/{id}` →
re-PUT desired state. Involuntary server-side losses (replug failure, bus death, reap
of a sibling, kick racing a packet, a virtual device the host lost) are therefore
SELF-HEALING within one heartbeat (≤2 s) without REST polling. `epoch` increments on
every applied-topology change regardless of initiator.

**`backendAvailable` (byte 0) — idle bus vs. driver failure.** On the lock-free UDP
receive path, byte 0 carries whether the virtual-pad bus is currently open
(`isBusOpen()`), not a driver-installation probe. Satellite opens the bus lazily on
first plug (`ensureBusOpen()`) and closes it whenever `totalActiveControllers` across
all sessions drops to `0` (`closeBusIfIdle()`). Consequently:

- `backendAvailable == 0` with `totalActiveControllers == 0` means the bus is **idle
  (closed)** — normal for a zero-controller session or after all pads unplug, NOT that
  the virtual gamepad driver is missing or broken. Clients MUST NOT infer a missing or
  broken driver from this state alone.
- `backendAvailable == 0` indicates a live backend failure only when
  `totalActiveControllers > 0` (active controllers exist yet the bus is no longer open).
- Authoritative driver availability (whether a virtual gamepad driver is installed and
  usable) comes from `GET /api/server/capabilities` (`backend.available` /
  `backends[].available`) and from explicit `"backendUnavailable"` per-controller apply
  results on `PUT /api/connections` or `PUT /api/connections/{id}/controllers/{ctrlIdx}`.

A HIDMaestro pad (Windows) is given up when any one of its devices Windows removed or
failed stays so past its grace, even while another still takes input (an Xbox pad's
XInput device beside its HID game controller, a composite's audio function), or when
its helper stopped: its index leaves the bitmap and the epoch moves, so the client's
re-PUT plugs a fresh controller, whole, as often as that takes.
A pad disabled in Windows (Device Manager) is not a loss: its index stays in the
bitmap, and the client is not told. When every presentation of it that takes input is
disabled, the server holds its input until Windows enables one again; when one is
disabled while another still takes input (an Xbox pad's XInput device or its HID game
controller), the server writes on. The dashboard shows which.

### Session-close notify 0x000F: best-effort only

Sent encrypted with the session key BEFORE teardown on: server shutdown (broadcast,
reason `shutdown`), admin kick (`kicked`), session replacement by a new PUT
(`replaced`, to the OLD token), and unpair of a device with a live session
(`unpaired`). Best-effort ONLY: the reliable truth is ack silence → heartbeat death →
REST PUT → status code (401 unpaired / 503 shutting down).

**Security rule for server → client control signals**: they exist ONLY while the
session (and its key) exists, because they must be authenticated: an unauthenticated
"you're unpaired" datagram would be a trivially spoofable DoS. After teardown, silence
plus REST reason codes are the only safe channel; "unpaired" therefore CANNOT be
pushed to an un-keyed client and surfaces as 401 on the next REST contact.

### Feedback state on a session's first datagram

LIGHTBAR 0x000D, TRIGGER_EFFECTS 0x0010 and PLAYER_LEDS 0x0011 each carry a whole
state, last value wins, and the satellite sends one only when the game changes it. A
session can first be reached at its first authenticated datagram: a PUT drops the old
token's address, and the new one is learned from that datagram. Right then the
satellite sends each of these three states the game has set, for every pad of the
session whose caps admit it, so a client that relaunched and re-PUT (or a state the
game set before that datagram) shows the game's current state instead of waiting for
the game to change it. A client therefore treats a repeated value as the same state.

Three kinds are never replayed. MIC_LED 0x0014 is state too, but on a client the lamp
also mutes the pad's microphone, and the user's own mute writes the same lamp (last
writer wins on the pad): a replay is no new write from the game, and it would undo an
unmute the user made since. RUMBLE 0x0009 is a command with a lifetime and refreshes
on its own schedule (see Rumble lifetime), and the audio lanes are streams.

### Controller audio (0x0012 / 0x0013 / 0x0014)

Scope first, because the name invites the wrong reading: this carries the EMULATED
PAD's OWN audio endpoints, never the host's game audio. A DualSense (or DualShock 4
v2) materialized through a composite persona presents real Windows endpoints, named
after that persona's USB product string — the DualSense composite is
`Speakers (DualSense Wireless Controller)` out and `Headset Microphone (DualSense
Wireless Controller)` in, and the DualSense Edge's says "DualSense Edge Wireless
Controller" in their place; the DualShock 4 v2 composite carries the plain "Wireless
Controller" string, and its out terminal is a headset rather than a speaker, so
Windows may not label it "Speakers" at all. Whatever a game writes to that speaker
endpoint rides 0x0013 to the client; whatever the client's microphone captures rides
0x0012 back into that mic endpoint. The PC's own sound, what its speakers play, is a
different thing on a different lane: it rides the screen port under the `screen`
grant (see Screen, sound and apps) and never these three messages. Until protocol 6
this section said the PC's sound was out of scope for good; it is in scope now, and
the two stay separate so that a pad's speaker never carries the game's mix and the
PC's sound never needs a pad.

These three messages extended protocol 2 in place before it shipped (see Versioning);
every one is caps-gated, so a client that advertises neither audio cap sees exactly
the traffic it saw before.

| Property | MIC_AUDIO 0x0012 (up) | SPEAKER_AUDIO 0x0013 (down) |
|---|---|---|
| Payload | ctrlIdx(1) + seq(u16 BE) + one Opus packet | same |
| Rate | 48 kHz | 48 kHz |
| Frame | 20 ms = 960 samples per channel | 20 ms = 960 samples per channel |
| Channels | mono | stereo |
| Opus application | VOIP | AUDIO |
| Bitrate | ~32 kbps VBR, in-band FEC on | ~96 kbps VBR, in-band FEC on |
| Silence | Opus DTX on (encoder-side VAD) | all-zero windows not sent, `seq` not advanced |
| Cap gate | `mic` | `speaker` |

- The format is FIXED on the wire, never negotiated. Opus resamples to 48 kHz
  internally regardless, so pinning the rate costs nothing and spares both ends a
  resampler; 20 ms is also the pad's USB-audio service interval, so no side re-windows.
- One message carries exactly one Opus packet. Opus packets are self-delimiting, so
  the frame length IS the packet length; a frame with the 3-byte header and no Opus
  byte is malformed (a silence frame is a 1-byte DTX packet, not an empty one, and the
  mic encoder really does emit those — see the silence bullet below).
- `seq` is u16 and WRAPS. It exists only for gap detection and for late-drop inside the
  receiver's 2-frame (40 ms) reorder window. There are NO acks and NO retransmits: the
  lossy-telemetry rule above applies, and Opus conceals loss itself with in-band FEC
  (the next packet re-carries a coarse copy of the previous one) plus PLC on a gap.
  Adding a reliability layer here would trade a 20 ms hole for unbounded latency.
- Silence is handled differently in each direction, on purpose. The mic encoder runs
  Opus DTX: a live microphone never goes digitally silent, so a VAD is the only thing
  that can collapse a quiet room (measured on libopus 1.6.1: digital silence
  8.4 → 1.1 kbps; -50 dBFS room noise after speech gated 123 of 250 frames,
  30.0 → 16.4 kbps). The speaker encoder declines DTX — that gate cuts anything
  ~26-30 dB below the recent peak, which on game audio replaces a reverb tail or quiet
  ambience with comfort noise at -2.3 dB SNR — and the server instead drops any 20 ms
  window that is EXACTLY all-zero, which is what Windows renders into the endpoint
  whenever nothing is playing to it. That saves ~28 kbps of Opus and ~52 kbps on the
  wire, once the 59 bytes of per-packet framing are counted (IPv4 20 + UDP 8 +
  token/counter 8 + Poly1305 16 + inner header 4 + audio header 3).
- A suppressed speaker window does NOT advance `seq`, and a receiver MUST NOT read the
  resulting cadence as loss. A suppressed window is not a hole: nothing was lost, and
  concealing it would have Opus invent noise where the game wrote none. The opposite
  case, a window whose encode failed, DOES advance `seq` — that 20 ms really happened,
  so the client conceals it rather than playing the stream short and drifting against
  the game's clock.
- Speaker content is channels 1/2 of the DualSense 4-channel OUT stream (its speaker
  and headset jack). Channels 3/4 are the HD-haptics lanes and ride their own message,
  HAPTIC_AUDIO 0x0015 (see Controller haptics). DualShock 4 v2 headset stereo rides
  as-is, and its endpoint has no haptics lanes.
- Server-side sanity limit: MIC_AUDIO beyond ~75 packets/s per controller is dropped
  (nominal is 50). Audio for an unknown session, an unbound slot, or a slot that never
  advertised the cap is likewise dropped, silently on the wire, with one server log
  line per session per cause.

**Mic-mute button.** `GamepadReport.wButtons` is XINPUT-shaped and has exactly one free
bit left, `0x0800`, which is now the DualSense mic-mute button. Only the DualSense
identity maps it into the emulated pad's input report; every other identity ignores it
(no other emulated pad has a mute button). The bit is state, not an edge, like every
other button in the word. With it the word is full: every further button rides the
extended-buttons word (see Extended buttons).

**Mute is the client's to enforce (privacy invariant).** Muted means ZERO MIC_AUDIO
packets on the wire, not silent ones: the client stops delivering capture, and it also
sets `wButtons` bit `0x0800` so host-side software can see the state. A host cannot mute
a client's microphone, and a client that is muted cannot be talked into streaming.
MIC_LED 0x0014 is advisory in the other direction: it reports which lamp state the game
asked for, and the client renders it (last writer wins against its own local mute
state). Because the LED describes a microphone, it rides `mic`, not a cap of its own.

**Caps and catalog.** `mic` and `speaker` follow the house rule that a cap advertises
the CLIENT's actuator/source: the client claims a microphone it can capture from and a
speaker it can play to, and the server sends or accepts accordingly. They are
independent directions; one does not imply the other. The catalog advertises the
type-feature slugs `mic`/`speaker` only for the types whose preferred materializer can
build a pad with audio endpoints (the Sony types via HIDMaestro's composite
personas); every other type and backend reports `false`. The host's own per-direction
switches are a third, separate thing and live in `/api/server/capabilities`'s
`controllerAudio` block: a cap says what the CLIENT can do, the catalog says what the
host COULD build, and that block says what the host will actually carry right now.

### Rumble lifetime (0x0009)

A RUMBLE packet is a command, not a state: the client runs the motors at the
given level for `durMs` (0 = until the next packet; clients cap it at 1500 ms
against a hostile host) and then stops on its own. Only the satellite knows
whether the game still wants the level (it keeps writing it) or has stopped
(it wrote zeros, or its haptic stream ended), so the satellite owns the
motor's state:

- A level the game holds through HID is re-sent, unchanged, every 200 ms,
  well inside the 500 ms it is stamped with, so a client whose actuator runs
  per command never gaps. The game's own zero ends the refreshes.
- Identical back-to-back levels are coalesced only while the client can still
  be running the last command; once that command's `durMs` has elapsed the
  same level goes out again.
- A haptic reduction (see Controller haptics) is refreshed by its own stream.
  If the stream ends without a silent window, the satellite sends the stop
  itself once the level's short duration has passed, so a pad whose raw path
  ignores durations (a Direct-claimed pad runs until the next write) still
  stops.

A client therefore never has to refresh or time out a rumble on the
satellite's behalf; honouring `durMs` is enough.

### Controller haptics (0x0015)

A DualSense game authors its vibration as audio: channels 3/4 of the pad's OUT stream
drive two voice-coil actuators, and the waveform IS the effect. Games built on Sony's
own pad library use nothing else, so a pad that only ever receives HID motor bytes
never rumbles in them. HAPTIC_AUDIO carries those two lanes down to the client with
the speaker stream's exact shape and rules: one 20 ms stereo Opus packet per message
(left actuator on channel 1, right on channel 2), 48 kHz, ~96 kbps VBR with in-band
FEC, an all-zero window neither sent nor counted in `seq`, an encode failure counted
but not sent, no acks, no retransmits. It is a lane of its own, with its own `seq`,
so a client that plays one lane but not the other never pays for both. Nothing about
it is negotiated.

**Two renderings, never both.** The cap `hapticAudio` follows the house rule: a client
advertises it only when it can and will play the WAVEFORM into its pad's own audio
function right now: a DualSense on USB with that function reachable at four channels,
this host's `controllerAudio.hapticAudio` granting the lane as the client last read it
(independent of `controllerAudio.speaker` — turning speaker audio off does not gate
`hapticAudio` or its rumble reduction), and no output the client's platform refused to
open. The host opens the lane on the strength of the claim alone and sends no reduction
beside it, so a client never advertises a lane it has no player for; the moment one of
those facts stops holding, the client withdraws the cap in a fresh descriptor and the
host's next window goes out as the reduction. A client whose pad has plain motors,
or whose platform cannot reach the pad's audio function, leaves it off and advertises
`rumble` as it always has; the server then reduces each 20 ms window to one magnitude
per lane (RMS, scaled so a full-scale sine reads full magnitude, floored at -40 dBFS
so tails and dither read exactly zero) and sends it as RUMBLE 0x0009, left lane on
`strongMag`, right on `weakMag`, the mapping the pad's own compatible-vibration mode
uses. A client that advertises `hapticAudio` never receives that reduction: it is
already rendering the effect, and motors shaking alongside their own voice coils would
double it. A client advertising neither cap receives nothing.

The reduction rides the same RUMBLE path as the game's HID motor bytes, mixed per
motor by MAX so neither source cancels the other, and coalesced against the last send
like any rumble. Its `durMs` is short (100 ms, five windows of slack) while only
haptics contribute, so a stream that stops takes the motor with it within that; the
moment the HID motors contribute, the mixed value carries the HID duration (500 ms)
instead, so a game holding plain rumble under a haptic burst keeps it when the burst
ends. A steady non-zero level is re-sent at least every 50 ms so a sustained tone
whose window RMS happens to repeat does not coalesce away and let the client's timer
run out. A haptic level older than its duration is not mixed into later HID updates.

**Gates.** Host side: the `controllerAudioHaptics` switch (dashboard, `/api/config`)
stops BOTH renderings at once, since a host that turned haptics off wants no haptics
in whatever form the client would have given them; it gates the wire, not the
persona, so it applies to a live stream. `/api/server/capabilities`'s
`controllerAudio.hapticAudio` reports that switch ANDed with `enabled` and with a
listed backend being able to build the DualSense composite. Client side: the same
word gates the cap itself (see Descriptor rules, "The audio caps are promises the
client keeps"), and the clients read the block when they open a session, not
continuously, so a direction switched ON reaches a connected client at its next
session, while one switched OFF stops at this wire at once. Catalog: the type-feature
slug `hapticAudio` is true only on the DualSense and DualSense Edge types, and only when
the preferred materializer is HIDMaestro; the DualShock 4 v2 audio function is
headset-only.

### Host-input streams (reserved)

MIC_AUDIO 0x0012 is the first inhabitant of this slot: a stream that flows INTO the
host from the client, beyond the input reports themselves. It follows the rules below,
with the per-controller cap standing in for a hostFeature grant (audio belongs to one
emulated pad, not to the host).

When host features ship beyond touchpad-mouse (0x000C), their streams get new opcodes
and follow the loss-safety rule: state that must not stick goes FULL-STATE per frame
(keyboard = the complete pressed-key set every packet); deltas only where loss is
benign (mouse moves, audio frames). Streams are valid only for session-granted
hostFeatures; the server drops streams for ungranted features.

## Screen, sound and apps (protocol 6)

A PC can show its screen and play its sound on one device at a time, and start an app
first. Three things belong to the PC and to no controller: its **apps**, its **screen**
(the picture) and its **sound**. A controller has no relationship with any of them:
controllers and viewers meet at the PC, so a phone can carry the controllers while a
TV shows the picture, and neither knows the other.

- Control stays on HTTPS 9443: reading the apps, starting one, choosing where the
  picture and the sound go, stopping. All of it needs a live session that holds the
  `screen` grant (see the session PUT); without one every route here answers 403.
- The picture and the sound ride the **media lane**: sealed UDP on the screen port.
- One device shows the picture at a time. A second device that asks takes it over;
  the first is told why it stopped.
- No route here names another paired device. A client learns only whether the
  picture is on itself, on another device, on a Cast device (named, because the PC
  found it on the network and it is not a paired Dish device), or nowhere.

### Read: `GET /api/screen`

```json
{
  "epoch": 41,
  "apps": [
    { "id": "desktop", "kind": "desktop", "name": "Desktop", "running": true },
    { "id": "steamBigPicture", "kind": "steamBigPicture", "name": "Steam Big Picture", "running": false },
    { "id": "playnite", "kind": "playnite", "name": "Playnite", "running": false }
  ],
  "app": { "id": "steamBigPicture", "state": "running" },
  "video": { "on": "self" },
  "audio": { "on": "self", "route": "picture" },
  "stream": {
    "id": 2915131307,
    "port": 9880,
    "salt": "<32 hex (16 bytes)>",
    "viewerTag": "<16 hex (8 bytes)>",
    "aead": "aes256gcm",
    "video": { "codec": "hevc", "width": 1920, "height": 1080, "fps": 60 },
    "audio": { "codec": "opus", "channels": 2, "sampleRate": 48000, "frameUs": 5000 },
    "reportEveryFrames": 1,
    "maxFrameBytes": 4194304
  },
  "ended": null
}
```

- `epoch` (u32) moves on every change to anything in this document. It is the PC's
  screen epoch, one number for every client; it is not the session `epoch`.
- `apps` is what this PC can start now, in the order to show them. `id` is opaque
  and is the only thing a client sends back; a path or a command line never crosses
  the wire in either direction. `kind` is a protocol constant that picks the client's
  glyph and its own word where it has one: `desktop` (the PC as it is; nothing is
  started and nothing can exit), `steamBigPicture`, `playnite`. An app of a `kind` the
  client does not know is still offered, under `name` with a plain glyph: this is a
  list of things to start, not a feature the client must understand. `name` is the
  host's display text, localized with `Accept-Language` where it is a common word;
  product names are never translated. `running` is true while the PC sees that app
  running, whoever started it. `closing` is true while the PC has asked that app to
  close and waits for it to exit, at most 10 s; it is left out otherwise. `desktop`
  is always listed and always running; the other two are listed only while the PC
  finds them installed.
- `app` is the **current app**: the one the picture follows, or `null`. `state` is
  `starting` (asked to start, not seen running yet) or `running`. When the current
  app exits, the picture and the sound stop on every device, `app` becomes `null`
  and the epoch moves. `desktop` never exits; it stops being current when the last
  viewer leaves.
- `video.on` and `audio.on` say where the picture and the sound are: `none`, `self`
  (this device), `other` (another paired device, never named) or `cast` (a Cast
  device, with `target` and `name`: `{ "on": "cast", "target": "cast:8f3a", "name":
  "Living room TV", "sentBy": "self" }`). The sound is `cast` only together with the
  picture.
- `video.sentBy` is there only while `video.on` is `cast`: `self` when the picture on the
  Cast device is the viewing of the device that asks, `other` when another device sent it
  there. It names nobody. Unpairing the device that sent it ends the picture, and
  unpairing any other does not, so a client needs it to say truthfully what forgetting
  this PC does. A client that finds no `sentBy` beside `cast` reads `other`.
- `audio.route` is what a person last chose for the sound; see The sound's route.
- `stream` is present only while this device is where the picture or the sound is. It
  carries `video` only for the picture and `audio` only for the sound. `viewerTag` says
  which viewer the stream was made for, so a client knows from any read whether it is
  the viewer it holds; see Keys.
- `ended` says how this device's last viewing ended when the device did not end it
  itself, or `null`: `{ "reason": "takenOver", "what": "sound", "app": "playnite",
  "epoch": 40 }`. `what` says what ended: `picture` when this device showed the picture,
  with or without its sound, or had sent it to a Cast device; `sound` when it was a
  sound this device held alone and no picture of its own ended with it. A client
  explains a picture's ending where it explains pictures and a sound's where it explains
  sounds, and never one as the other. A device has one `ended`, the newest. `epoch` is
  the screen epoch at which the state first showed that ending. It is cleared when this
  device views again, and it lapses 10 minutes after the ending, which moves the epoch
  as any change does: a client shows what it reads and never has to judge an ending's
  age. An ending the device asked for is not recorded for it: when its own write leaves
  neither the picture nor the sound on it, or its own `DELETE` stops an app that was
  still starting, its `ended` stays `null`, so no client has to tell its own stop from
  another's. Reasons are the END reasons below, as strings. `disabledByHost`, read while
  the session holds the `screen` grant again, is an ending like `stopped`: only a
  refused grant says that the operator has the screen off.
- A client reads a value it does not know as if the field were absent: `video.on`,
  `audio.route`, `audio.on`, `ended.what`, and any `reason`, which then reads as
  `stopped`. A PC may add a value without a new protocol number, so a client never fails
  on one.

### Write: `POST /api/screen`

One user action is one call: play an app here, move the sound, take the picture over,
stop the picture. A write carries what the person changed and nothing else, because what
a client last read may be old by the time it writes. Playing an app on this device:

```json
{
  "app": "steamBigPicture",
  "video": "self",
  "keep": 2915131307,
  "viewer": {
    "port": 50734,
    "salt": "<32 hex (16 bytes)>",
    "video": [
      { "codec": "hevc", "maxWidth": 3840, "maxHeight": 2160, "maxFps": 120 },
      { "codec": "h264", "maxWidth": 1920, "maxHeight": 1080, "maxFps": 60 }
    ],
    "display": { "width": 2400, "height": 1080, "refreshHz": 120 },
    "audio": { "codecs": ["opus"], "maxChannels": 2 },
    "aead": ["aes256gcm", "chacha20poly1305"],
    "link": "wifi"
  }
}
```

| Field | Present | Left out |
|---|---|---|
| `app` | The app the person picked. It is started, or brought forward when it already runs, and becomes the current app. Picking another app does not close the previous one: starting is additive and closing is its own action (DELETE) | Nothing is started, nothing is brought forward, and the current app stays |
| `video` | Where the picture goes: `self`, `none` or `cast:<id>` from the targets list | The picture stays where it is |
| `audio` | The sound's new route: `picture` (wherever the picture is), `self` or `none` | The route stays, by the rules of The sound's route |

Each of the three is optional and at least one is there. A write that names none of them,
or gives one a value this contract does not list, is 400. What a person does, and what
the client writes:

| Action | Write |
|---|---|
| A tile, while the picture shows somewhere | `{"app":"playnite"}` |
| A tile, while the picture is nowhere | `{"app":"playnite","video":"self","viewer":{…}}` |
| Show it here | `{"video":"self","viewer":{…}}` |
| Show it on a TV | `{"video":"cast:8f3a"}` |
| Mute | `{"audio":"none"}` |
| The sound of a TV's picture on this device | `{"audio":"self","viewer":{…}}` |
| And back to the TV | `{"audio":"picture"}` |
| Stop | `{"video":"none"}`, with `"audio":"none"` only when a sound this device held for itself is to stop as well |

- **No current app, and none named.** When the last app has just exited, or nobody views
  anything, there is nothing whose picture or sound could go anywhere. Such a write
  changes nothing, does not move the epoch, and is answered 200 with the state, whose
  `ended` says what happened. A client that starts from nothing therefore names an app;
  `desktop` is the PC as it is.
- **A route of `none` lasts until the picture stops, or until a person brings the picture
  to the device in front of them.** So a write that brings the picture to the device that
  writes it adds `"audio":"picture"` when the client read the route `none`. No other write
  says anything about a sound the person did not touch.
- A device shows one PC's picture and plays one PC's sound at a time. When a person starts
  another PC's picture or sound on it, the client stops the first PC's: `"video":"none"`
  for a picture it showed, and `"audio":"none"`, never `picture`, for a sound it held
  alone.
- A viewer that cannot go on, because no decoder takes the stream, writes
  `"video":"none"` as for any other stop and says why on its own screen. The host is not
  told the reason, since it would do nothing else with it.
- `viewer` describes this device as a viewer. A write that asks for the picture or the
  sound with `self` carries it, unless `keep` names the stream this device has. `port`
  is the UDP port its media socket is bound to. `salt` is the viewer salt: 16 random
  bytes the client mints for this viewer, this one UDP socket, and keeps only in memory;
  see Keys. Every write from the same viewer carries the same one. The host never gives
  it back: no answer, log, diagnostics file or debug output holds a viewer salt. `video`
  lists what it can decode in its own order of preference: `codec` is `hevc` or `h264`,
  with the largest picture and rate its decoder takes. `display` is its panel in pixels
  and its refresh rate. `aead` lists the ciphers it can run; it lists `aes256gcm` only
  when its CPU has AES instructions. `link` is `wifi`, `ethernet` or `usb`; a host
  treats a value it does not know as `wifi`.
- `keep` (optional) is the id of the caller's current stream. With it, a write that
  leaves this device viewing keeps that stream, same id, keys and packet numbers, if the
  write names no viewer or the one the stream was made for: the same `port` and the same
  `salt`; the rest of `viewer` is then ignored. Another viewer replaces the stream: the
  host makes a new one and ends the old one with END `restarted`, and so does a `viewer`
  without `keep`, or with an id that is not the caller's live stream. A client that lost
  its packet numbers (a restart) therefore omits `keep`, and a retried write is always
  safe.
- A write that carries no `viewer` and asks for nothing with `self` never replaces a
  stream: the one this device has goes on, with `keep` or without, for as long as the
  picture or the sound is here. So a mute, a stop and a tile need no viewer.

An entry of `viewer.video` with a `codec` the host does not know is passed over, whatever
else it holds, and does not make the viewer malformed. A write that asks for the picture
or the sound with `self`, without `viewer` and without the `keep` of this device's
stream, or that names a `port` without a well-formed `salt`, is 400. An app or a Cast
device the PC does not list is 404 `{"error":"unknownApp"}` or
`{"error":"unknownTarget"}`. 422 `{"error":"nothingPlayable"}` is a write whose `viewer`
the host cannot serve: it can encode none of the listed codecs at a size that viewer
takes, or the write would leave this device with the sound alone and `opus` is not listed
or the PC has no sound to give. The host looks for its sound again whenever its sound
devices change and at every write that asks for the sound, so the same press can work a
moment later. A write that brings the picture to another place asks for the sound that
goes with it, whether it says so or not. A write that shows the picture on this device is served without a sound, and
its answer then has `audio.on` `none`. A refused write changes nothing.

The answer is 200 with the state as `GET` writes it. The host converges before it
answers in every respect but two that take time: an app that is starting shows
`"state": "starting"`, and the picture arrives on the media lane, where the viewer
watches the app come up. If the PC cannot start the app at all, the picture and the
sound stop with reason `launchFailed`. An app that was asked to start and is not
seen running within 120 s is no longer waited for: `desktop` becomes the current
app and the picture stays, since what is on the screen says why better than an
error would.

What the host picks for a stream, from `viewer` and what it can encode:

- **Codec:** the first entry of `viewer.video` the host can encode.
- **Size:** the PC's picture scaled down to fit inside both that entry's
  `maxWidth` × `maxHeight` and `display`, aspect ratio kept, both sides even, never
  scaled up. A viewer letterboxes what does not fill its panel.
- **Rate:** the lowest of the PC's refresh rate, the entry's `maxFps` and
  `display.refreshHz`.
- **Colour:** 8 bits, 4:2:0, BT.709, limited range. Nothing else in this version.
- **Cipher:** `aes256gcm` when the viewer lists it and the host's CPU has AES
  instructions, otherwise `chacha20poly1305`.

A stream has one picture for its whole life: its codec, size and rate never change. When
the PC's picture changes shape (a game switches the display mode), the host ends the
stream with END `restarted` and offers a new one in the state; the client reads it and
opens it. A stream does gain or lose its sound as the sound moves between devices: the
host starts or stops AUDIO on it, and `stream.audio` in the state says which. In the same
way a stream gives its picture away and takes it back. One made for the sound alone takes
its codec, size and rate when it first gains a picture, from the `viewer` it was made
with; one that would take back a picture of another codec, size or rate is replaced, as
for any other change of shape.

### The sound's route

The sound has a **route**: what a person last chose for it. Only a person's choice in
a client moves the sound onto a device. A loss, an error or another device leaving
never does, so a TV does not start to play aloud because a phone's battery died.

| `audio.route` | Means | `audio.on` is |
|---|---|---|
| `picture` | The sound goes where the picture is. The route a PC starts with | Where the picture is: `none`, `self`, `other` or `cast` |
| `device` | A device took the sound for itself and the picture is not on it | `self` or `other`, never `none` |
| `none` | Off while a picture shows | `none` |

A write sets it:

| `audio` in the write | The route becomes |
|---|---|
| `picture` | `picture` |
| `self` | `picture` when the same write leaves the picture on this device, where the two are one thing; otherwise `device`, this device |
| `none` | `none` when the write leaves the picture showing somewhere; otherwise `picture`, since there is nothing to silence |
| left out | What it was, but for the three cases below |

It moves by itself in three cases, and never onto a device:

- The picture stops everywhere while the route is `none`: `picture`, so the next app
  played has its sound.
- The device that holds the sound for itself loses it without asking, whatever the
  reason (`viewerLost`, its session ends, the operator disconnects or removes it):
  `none` while a picture shows somewhere, `picture` when none does. A person puts the
  sound back with one write of `picture` or `self`, from any client.
- The picture comes to the device that holds the sound for itself: `picture`.

When the PC cannot capture or encode its sound, `host.sound` in capabilities says
`"available": false`, and the next write that asks for the sound tries again. With the
route `picture`, `audio.on` is then `none`, the route stays, and the picture goes on
silent; `audio.on` is `none` in the same way while the picture's viewer cannot play
sound. With the route `device`, the device that held the sound has lost it, as in any
other loss: it reads `ended` with `"what": "sound"` and `captureFailed` or
`encoderFailed`, and the route moves as above. So a route of `device` always has a device
that hears it.

A device whose viewing another device ended reads why: `takenOver` when what it had went
to another device, `stopped` when it was turned off. A device that showed the picture is
`stopped` when another device stops the picture, also when that device takes or keeps the
sound: nobody has the picture. A device that held the sound alone reads the same with
`"what": "sound"`, and `stopped` too when the operator turned it off.

A client that stops playing the PC's sound for a reason that is not a choice in its
own screens (headphones unplugged, another app took the device's sound for good, the
system's media controls) writes `none`, never `picture`, which could start another
device.

### Close an app: `DELETE /api/screen/apps/{id}`

Asks that app to close. 200 with the state. Nothing else changes: the picture and the
sound stay where they are, so a person can see and answer what the app asks before it
goes. The app is asked, never killed. While the PC waits for it the app's entry carries
`"closing": true`; one that is still running 10 s later loses the flag and stays
`running`, and may be asked again. Asking while it is closing changes nothing and does
not move the epoch, so the 10 s run from the first ask. When the app exits, what follows
is what follows any exit: if it was the current app, the picture and the sound stop on
every device (END `appExited`), the asking device included.

An app that is still `starting` stops being the current app at once, and the picture
and the sound stop (END `closed`); nothing is recorded for the device that asked.
Closing an app that is not running changes nothing. An id the PC does not list is 404
`{"error":"unknownApp"}`, which is checked first; `desktop` is always listed and cannot
be closed: 400.

### Cast devices: `GET /api/screen/targets`

```json
{ "searching": true,
  "targets": [ { "id": "cast:8f3a", "kind": "cast", "name": "Living room TV", "model": "Chromecast" } ] }
```

The Cast devices the PC sees on its network. The PC looks only while asked: each read
starts or extends a search of a few seconds, and `searching` says whether one is
running, so a picker reads again every 2 s while it is open. `id` is opaque and
stable for a device. The PC is the Cast sender: it starts the Dish Cast receiver on
the device and sends the picture to it. A client only names the target.

The list leaves out a Cast device whose address is the asking device's own. A TV with
Dish on it is often a Cast device as well, and its own page would otherwise offer one
screen twice. Every other device finds it in the list, because choosing it there is how
the picture gets to it. The list is a courtesy, not a check: a write from that TV that
names it is served as from any other device.

Before it starts anything on a device, the PC makes it prove that it is a genuine
Cast device (Cast device authentication). One that cannot is sent nothing, and the
picture ends with `viewerFailed`.

A picture on a Cast device is the viewing of the device that sent it there. When it
ends for a reason that device did not ask for, that device's `ended` says so, by the
rules of a viewing of its own: nothing is recorded for an ending the device asked
for, the record is cleared when the device views again, and it lapses after 10
minutes. The picture does not depend on that device's session: the PC is the sender,
so the device may sleep, roam or leave and the TV keeps playing, until the app
exits, a device or the operator stops the picture or takes it over, the PC's capture
or encoder fails, the TV is lost or says it cannot play, or the person at the TV
leaves the receiver (`stopped`). The device being removed ends it too (`stopped`):
the operator disconnects or unpairs it, or it unpairs itself. A stream of its own ends
`sessionClosed` then, and `ended` says `stopped`, for the picture on the Cast device.
Every other way its session ends leaves the TV
playing.

A write that names the Cast device the picture is already on leaves it there, and it
stays the viewing of the device that sent it. When a picture on a Cast device ends
while the device that sent it still holds the sound, that device reads `ended`, with
`"what": "picture"`, beside its live `stream`.

### Screen state notice (0x0018) and the heartbeat

A client learns that the screen changed (an app exited, another device took the
picture, a stream was offered or ended) in two ways, both on the session's 9876 lane:

- **At once:** when the screen epoch moves, the host sends SCREEN_STATE with the new
  epoch to every session that holds the `screen` grant. Best effort, like every
  notice.
- **Within one heartbeat:** such a session's HEARTBEAT carries the epoch its client
  last read. When that differs from the PC's, the host answers the usual
  HEARTBEAT_ACK and one SCREEN_STATE. A lost notice therefore heals in at most 2 s.

On an epoch it has not read, the client reads `GET /api/screen`. REST is the truth;
the notice only says when to read it.

### The media lane

One UDP socket on the screen port serves every stream. A stream is one viewer's
picture, sound, or both. Everything below is per stream.

**Opening.** The client binds a UDP socket, names its port in `viewer.port`, and on
the answer derives the keys and sends PING to the host's address and `stream.port`
every 50 ms until the first datagram arrives, then every second. The host, from the
moment it offers the stream, sends PROBE with no padding to the address the write came
from and `viewer.port` every 50 ms, for at most 5 s or until an address is proven.
Both ends send first so that a firewall that blocks unsolicited packets on either side
still lets the answer through. The viewer answers every PROBE at once with PROBE_ACK,
from the socket it receives on. A stream with no proven address within 10 s ends
(`viewerLost`).

**The proven address.** An address is proven for a stream when a PROBE_ACK arrives from
it that carries the token of a PROBE the host sent to that address. Picture, sound,
PONG, IDLE, END and padded PROBEs go only to the stream's proven address. To any other
address the host sends nothing but an unpadded PROBE, so a stream cannot be pointed at a
machine that does not hold its keys.

- A token is 8 random bytes, fresh for each PROBE. The host accepts one once, from the
  address it sent that PROBE to, for 2 s after sending it.
- The address the write came from is the only one the host sends to unasked: the write's
  own connection vouches for it.
- When an authenticated datagram arrives from an address that is not the proven one,
  the host answers it with at most one unpadded PROBE to that address, and never sends
  more bytes there than came from there. It remembers only the newest such address.
- When that address proves itself, it becomes the proven one and the stream moves;
  until then everything keeps going to the address proven before. A viewer whose
  address changes is therefore followed after one round trip.

**Keys.** One key for each direction, derived on both ends, with fresh randomness
from each:

```
streamSalt = 16 random bytes, minted by the host for each stream (hex in the offer)
viewerSalt = 16 random bytes, minted by the client for each viewer (hex in the write)
mediaKey(dir) = HKDF-SHA256( ikm  = pairingKey,
                             salt = streamSalt || viewerSalt      (32 bytes),
                             info = "satellite-media-v1" || dir(1) || streamId(4 BE) )
   dir = 0x00 client → host, 0x01 host → client; one 32-byte output block
viewerTag  = the first 8 bytes of SHA-256( "satellite-viewer-tag" || viewerSalt )
```

The viewer salt never leaves the one viewer it was minted for, so no other process of
the same device, and no later one, can derive the keys of a stream offered to it.

- The host uses the salt of the viewer's write for every stream it offers that viewer, a
  replacement after `restarted` included.
- A client opens an offered stream only when its `viewerTag` is that of its own
  viewer, and a viewer opens a stream at most once. Nothing else decides it, and both
  are checked where the keys are derived.
- A viewer that must send from another socket, because its network changed, goes on
  numbering where it was, or the client makes a new viewer, with a new salt, and gets
  a new stream. It never opens the old stream a second time.
- A state that puts the picture or the sound on this device for a viewer the client
  does not hold (an earlier process of the app held it) is put right by the client: with
  no write of its own in flight, it writes `{"video":"none"}`, `{"audio":"none"}` or both,
  for what the state has on this device. With the route `picture` that is `video` alone.

The session key and its counters are never used here, and a session PUT, which
rotates them, does not touch a stream.

**Datagram.**

```
cleartext header : streamId(4 BE) | packetNumber(8 BE)
ciphertext       : AEAD( mediaKey(dir), nonce, AAD = the 12 header bytes ), tag 16 bytes
nonce (12 bytes) : 0×4 | packetNumber(8 BE)
AEAD             : AES-256-GCM or ChaCha20-Poly1305-IETF, as `stream.aead` says
```

- Each direction numbers its datagrams from 0, by one, for the life of the stream,
  whatever socket sends them. A number is never used twice under a key and never
  wraps: 2^64 is out of reach.
- **Replay window:** the receiver keeps the highest number it accepted and a window
  of the 16,384 below it. It drops a datagram numbered below the window or already
  marked in it, and marks a number only after its tag verified. Reordering inside
  the window is therefore harmless, which the 9876 lane's rule is not.
- A datagram is at most 1,472 bytes of UDP payload and is sent with don't-fragment.
  Overhead is 12 + 16 bytes, plus the message header inside.
- All integers are big-endian. A receiver ignores a message kind it does not know,
  flag bits it does not know, and bytes after the fields it knows in PING, PONG,
  REPORT, IDLE, END and PROBE_ACK.
- Only IPv4, as everywhere in this contract.

**Messages.** The first byte inside is the kind; the high bit marks client → host.

| Kind | Name | Direction | Layout after the kind byte |
|------|------|-----------|----------------------------|
| 0x01 | VIDEO | down | flags(1) + 0(2) + frame(u32) + refFrame(u32) + frameBytes(u32) + dataShards(u16) + parityShards(u16) + shard(u16) + 0(2) + sendTimeUs(u32) + captureAgeUs(u32) + shard bytes. 32 bytes before the shard |
| 0x02 | AUDIO | down | flags(1) + primaryBytes(u16) + seq(u32) + sendTimeUs(u32) + captureAgeUs(u32) + primary packet + optional copy of the packet before it. 16 bytes before the packets |
| 0x03 | PROBE | down | 0(1) + probeId(u16) + token(8 bytes) + zero padding up to the size probed. 40 bytes of UDP payload with none |
| 0x04 | PONG | down | 0(3) + seq(u32) + clientTimeUs(u64) + hostReceiveUs(u64) + hostSendUs(u64) |
| 0x05 | IDLE | down | state(1: 0 nothing new to show, 1 the PC is showing a screen that cannot be captured) + 0(2) + newestFrame(u32) + sendTimeUs(u32) |
| 0x06 | END | down | reason(1) + 0(2) |
| 0x81 | PING | up | 0(3) + seq(u32) + clientTimeUs(u64) |
| 0x82 | REPORT | up | see Reports |
| 0x83 | PROBE_ACK | up | 0(1) + probeId(u16) + datagramBytes(u16) + token(8 bytes): the token of the PROBE it answers |

VIDEO flags: `0x01` KEYFRAME, `0x02` REPAIR. AUDIO flags: `0x01` REDUNDANT.

**Clocks.** Each end has a stream clock: microseconds since it made the stream, 64-bit,
from a steady clock. A 32-bit `…Us` field carries the low 32 bits and is compared only
by difference modulo 2^32. `captureAgeUs` is how long before `sendTimeUs` the frame or
the sound was captured, so the capture time is one subtraction away. PING and PONG give
the client the offset between the two clocks (it keeps the exchange with the shortest
round trip); nothing on the lane needs the clocks to agree. The host answers at most 25
PINGs a second on a stream and drops the rest.

**Frames, shards and parity.** A frame is one encoded picture: an Annex B byte stream
for both codecs, with its parameter sets in front of every keyframe, no B-frames and no
reordering, so decode order is display order. The stream says so itself, because a
decoder that is not told holds pictures back: an H.264 sequence parameter set carries
bitstream restrictions with `max_num_reorder_frames` 0 and `max_dec_frame_buffering` no
larger than the reference frames in use, which is the set's own `max_num_ref_frames`,
and an HEVC one carries `sps_max_num_reorder_pics` 0. What counts is the parameter sets
in front of the picture, and for HEVC those of the base layer. A viewer may rely on it.
`frame` starts at 1 and rises by one for each frame sent. The host cuts a frame into
`dataShards` equal shards and adds parity shards computed over them:

```
S = the sender's shard limit: 1,140 at first, up to 1,412 once the path is probed
K = dataShards   = ceil(frameBytes / S)            1 <= K <= 4096
s = shard size   = ceil(frameBytes / K)
data shard i     = bytes [i·s, min((i+1)·s, frameBytes))       only shard K-1 may be short
B = blocks       = ceil(K / 128)
data shard i     → block i mod B, position i div B
parity shard K+p → block p mod B, row p div B                   p = 0, 1, 2, …
```

Parity is Reed-Solomon over GF(2^8) with the polynomial x^8+x^4+x^3+x^2+1 (0x11D).
For a block of k data shards D_0 … D_(k-1), each padded with zeros to s bytes, row r is

```
P_r[x] = XOR over i of  D_i[x] · inverse( (255 - r) XOR i )       0 <= r <= 255 - k
```

Any k shards of a block rebuild it, whichever they are. `parityShards` is how many
parity shards the first flight carries; the receiver needs it only to know when the
flight is over. A parity shard is always s bytes; a data shard is s bytes except the
last. The shard's length is the datagram's length minus 60, and a datagram whose
length does not fit `frameBytes` and `dataShards` is dropped.

The host sends a frame as one flight, data shards in order and then parity, and finishes
it before the next frame's flight starts. The first 32 datagrams of a flight leave in
one burst. What follows them leaves no faster than a quarter more than the most the path
was seen to carry lately, so that a switch with a small buffer in front of a slower port
does not overflow; where nothing was measured, or the path is as fast as the PC's own
port, the whole flight is one burst. Consecutive shards sit in different blocks, so a
run of lost datagrams spreads over the blocks. `refFrame` is the frame this one needs:
`frame - 1` in the usual chain, 0 on a KEYFRAME, or an older frame the client reported
decoded when the host repairs the chain without a keyframe.

**What a viewer does with frames.** These rules are the contract; how it is built is
not.

1. A frame is **complete** when every block holds enough shards. It is **decodable**
   when it is complete and it is a KEYFRAME or `refFrame` was decoded.
2. A decodable frame goes to the decoder at once, in frame order. A viewer never
   holds a decodable frame back, for another frame or for anything else, and shows
   each picture as soon as the decoder returns it. Between pictures it keeps
   showing the last one.
3. A frame is **late** when it is still not complete at least 1,000 µs after a
   datagram of a newer frame arrived, or after an IDLE arrived that names that frame
   or a newer one: an IDLE says every datagram of the frames up to the one it names
   has left the host, so the lost tail of the last frame before a still picture is
   late too. The viewer then reports the gap at once (see Reports) and goes on
   reporting it while it blocks.
4. When a KEYFRAME, or any frame whose `refFrame` was decoded, becomes decodable,
   every older frame that is not decoded is dropped.
5. A viewer whose decoder holds nothing it can predict from (at the start, after a
   decoder error or reset) says so in every report until it decodes a KEYFRAME.
6. A viewer whose decoder is slower than the stream says that it is **behind** (see
   below), so that it loses frames before it loses time.
7. A decoder that was given a frame and has returned no picture for 2 s since has
   stopped: that is a decoder error, and the viewer starts it again. The 2 s run from
   the first frame given after the last picture left, or after the decoder started.

**A viewer that is behind.** Frames **wait** when the decoder holds more of them than
it holds when it keeps up; the frames waiting are that many more. A decoder that
returns each picture before the next frame arrives holds none when it keeps up. One
that needs later frames before it returns a picture holds those, and they do not wait.
What a decoder holds when it keeps up is the smallest number of frames seen in it just
after a picture left, since it started. Until it has returned its first picture nothing
waits in it.

- A viewer turns behind when two frames wait as a picture leaves the decoder, or when
  four wait at any time. It stops being behind when at most one waits as a picture
  leaves the decoder.
- A viewer is never behind for longer than 100 ms without a picture leaving its
  decoder. When that happens the viewer takes what the decoder holds then as what it
  holds when it keeps up, and is not behind. That number is a guess, and is given up when
  a picture leaves a decoder that was given nothing new in the meantime: it was slow, not
  holding back.
- Every report says BEHIND while it is.
- The viewer measures how long its decoder takes for one picture, because only it sees
  the decoder. When a picture leaves and a frame was already waiting as the picture
  before it left, the time between the two is what one picture takes. `decode10us` is
  the mean of the last four such times, each forgotten after 2 s.

What the host does about it:

- While the newest report says BEHIND it orders no frame and sends IDLE as for a still
  picture. Frames already sent stand, a repair of one is still sent, and
  NEED_KEYFRAME is still answered.
- When BEHIND is off again it orders frames no closer together than the newest
  `decode10us` other than 0 that a report gave since BEHIND came on, plus a tenth, and
  never closer than the stream's own frame interval. When no report gave one it orders as
  before. Each frame keeps the budget of a frame at the stream's rate: fewer frames are
  not larger ones.
- It tries the stream's own interval again once BEHIND has been off for a wait, because
  a decoder is more often slow for a moment than for good. The wait is 1 s at first.
  When BEHIND returns within 5 s of a try, the next wait is twice as long, up to 32 s;
  when it does not, the next wait is 1 s again. When BEHIND returns before the try, the
  wait starts again at the same length.

`fps` in the state does not change: it is the most the host sends.

**A decoder that is starting** says nothing about waiting until its first picture leaves,
and that can take it 400 ms. A decoder is starting from the stream's first frame until a
report's `ackFrame` reaches it, and from a KEYFRAME that answers NEED_KEYFRAME until
`ackFrame` reaches that KEYFRAME. Meanwhile the host orders eight frames as it otherwise
would, that first one among them, and each one after them no sooner than 50 ms after the
one before. A decoder that holds pictures back therefore still gets what it needs, and
one that is slow to start does not begin with a pile of old pictures. A KEYFRAME for any
other reason starts nothing, since the decoder runs. The viewer does nothing for this.

**A path that is behind.** A frame that would wait behind others on the way is better not
sent: the next one shows a newer picture. How **late** a datagram is: its arrival on the
client's stream clock less its `sendTimeUs`, over the smallest such difference of the last
10 s. That is how long it waited on the way.

- A viewer of a stream with a picture reports at once when a datagram arrives that is
  late by more than a frame interval and by more than 10 ms. From then on it reports with
  each frame it completes, and with a datagram that arrives that late a frame interval or
  more after its last report; and at once with the first one that is no longer that late.
- The host orders no frame, a KEYFRAME included, while the reports show that its own
  datagrams queue on the way because the path is slower than the stream. It goes on as
  soon as they no longer do, or as soon as everything it sent has arrived. Meanwhile it
  sends IDLE as for a still picture. Sound is not held.
- A wait that is not of the host's making (another access point, another route, somebody
  else's download) holds no frame back. The host tells the two apart by how long the path
  takes for one flight, which `timing` says, and by whether the wait goes when it sends
  less.

**Whether a frame may go** the host decides in this order: reports come (see below); the
path keeps up; the viewer keeps up, which a KEYFRAME that was asked for passes; the
spacing for a decoder that is starting or slower than the stream; the spacing of
KEYFRAMEs; whether a still picture is due again.

**What the host does about loss.**

- It answers a reported gap at most once per frame, and only while the measured
  round trip plus 2 ms fits inside one frame interval, with fresh parity: REPAIR
  shards on rows never sent before, as many per block as the report asked for. They
  are useful whichever datagrams were lost, so nothing is identified or resent. A
  REPAIR shard carries the frame's own fields: KEYFRAME beside REPAIR when the frame is
  one, `parityShards` of the first flight, unchanged, and for row r of block b the
  shard number K + r·B + b. The rows of block b begin after those the first flight
  carried.
- An encoder that can predict from an older frame makes the next frame a repair:
  `refFrame` names a frame the client reported decoded. One that cannot sends a
  KEYFRAME, when the repair did not arrive in time or could not be sent.
- It sends a KEYFRAME when a report asks for one, never more often than every
  250 ms, and never repeats one for reports that have not yet seen it
  (`highestFrame` below that keyframe).
- It sizes parity from what reports measure: at least 2 shards per block, at least
  the longest run of lost datagrams divided by the blocks, and more as the loss rate
  rises. When loss comes with rising delay it lowers the bitrate instead: parity
  cannot repair a link that is too slow. It lowers the bitrate as well when loss
  stays high with no delay to show for it, because a path whose buffer is shorter
  than a frame shows that it is too slow only as loss.
- The frame number rises only for frames it sends.
- **No reports, no frames.** When it has accepted no REPORT for 250 ms plus the
  measured round trip (250 ms while none is measured), it orders no more frames for
  that stream and sends IDLE as for a still picture. It orders again at the next
  REPORT, predicting from a frame that report says was decoded, or with a KEYFRAME
  when it holds none of them. Sound is not held. Before a stream's first REPORT the
  same clock runs from the moment its address is proven.

**Sound.** `opus`, 48 kHz, restricted low delay, constant bitrate, one AUDIO
datagram for each `frameUs` (5,000 µs). `seq` starts at 1 and rises by one for each
datagram sent. With REDUNDANT, the packet of `seq - 1` follows the primary and fills
the rest of the datagram; the host adds it on `wifi` and when reports show loss. A
viewer plays the primary packet whatever follows it: bytes after the primary without
REDUNDANT are ignored, and REDUNDANT with nothing after the primary is the primary
alone. The
host sends nothing while the PC is silent: a pause in AUDIO is silence, and only a
jump in `seq` is loss. The viewer plays sound as it arrives through a short buffer
and never delays a picture to match it. The PC's own speakers keep playing.

**Reports.** REPORT is everything the host learns about the path and the decoder.
Each one stands alone and repeats what matters, so a lost report costs nothing and
nothing about a report is ever resent.

```
off  size  field
0    1     kind = 0x82
1    1     flags: 0x01 GAP, 0x02 NEED_KEYFRAME, 0x04 BEHIND
2    1     timingCount (0..4)
3    1     neededCount (0..32; 0 unless GAP)
4    4     ackFrame: the newest frame whose picture left the decoder, 0 for none
8    4     ackMask: bit i set = frame (ackFrame - 1 - i) left the decoder too
12   4     highestFrame: the newest frame number seen in a VIDEO or IDLE
16   4     highestPacket: low 32 bits of the highest packet number accepted
20   4     receivedPackets: datagrams accepted so far, modulo 2^32
24   4     echoSendTimeUs: sendTimeUs of the VIDEO, AUDIO or IDLE accepted most recently
28   4     echoArrivalUs: when that datagram arrived, on the client's stream clock
32   2     holdUs: time from its arrival to sending this report
34   2     maxLossRun: the longest run of missing packet numbers in the last second
36   2     pipelineUs: for the newest decoded frame, from complete to picture shown; 0 for
           not measured yet
38   2     decode10us: how long the decoder takes for one picture, in units of 10 µs; 0
           for not measured, as when nothing waited in the last 2 s
40   12×   timing[timingCount]: frame(u32) + firstArrivalUs(u32) + spanUs(u16) + packets(u16)
..   4+n   only with GAP: gapFrame(u32) + needed[neededCount] (one byte per block)
```

- `holdUs`, `maxLossRun`, `pipelineUs`, `decode10us` and `spanUs` stop at 65,535. At
  that value a field is a bound, "at least this much", and the host never reads it as a
  measurement: a saturated `spanUs` may lower its estimate of the path's capacity and
  never raises it.
- A viewer that has accepted no VIDEO, AUDIO or IDLE yet has nothing to echo and sends
  `echoSendTimeUs` 0, `echoArrivalUs` 0 and `holdUs` 65,535. The host takes neither a
  round trip nor a delay from a report with that `holdUs` and an `echoArrivalUs` of 0. One
  that held its echo for so long gives no round trip, and its delay counts.
- `echoArrivalUs` less `echoSendTimeUs` moves with the delay of the newest datagram one
  way, without the way back, and also when no frame is ever completed.
- From a `pipelineUs` or a `decode10us` of 0 the host takes no estimate and no pace.
- `timing` lists the frames completed most recently, newest first, at most 4:
  when the first datagram of the frame arrived (client stream clock), how long until
  it was complete, and how many of its datagrams arrived. The host reads delay from
  how `firstArrivalUs` moves against its own send times, and the path's capacity
  from `spanUs`: the first 32 datagrams of a flight leave together, and what follows them
  leaves faster than the path was seen to carry.
- With GAP, `gapFrame` is the oldest late frame and `needed[b]` is how many more
  shards block b needs. `neededCount` 0 with GAP means the viewer saw no datagram of
  that frame and does not know its blocks: it needs all of it.
- The host derives the round trip from `echoSendTimeUs` and `holdUs`, and loss from
  `highestPacket` and `receivedPackets` between two reports.
- **When:** after every `reportEveryFrames`-th completed frame (the host sets 1 on
  `ethernet` and `usb` and 4 on `wifi`, where each report costs air time the picture
  needs), at once when a frame turns late or NEED_KEYFRAME turns on, at once when BEHIND
  turns on or off and, while it is on, each time a picture leaves the decoder, while
  datagrams arrive late as "A path that is behind" says, and at least every 100 ms. A
  sound-only stream reports every 100 ms with the frame fields 0.

**Path size.** Every datagram is at most 1,200 bytes until the path is probed. The host
sends PROBE padded to 1,472 bytes, a few times in the first second after the address is
proven; the client answers each with PROBE_ACK naming the size that arrived, and the
host may then send datagrams up to the largest size acknowledged. A series that none
answers is sent again after 5 s, then after twice as long each time, up to 60 s. When
reports show full-size datagrams vanishing while small ones arrive, it falls back to
1,200 and probes again. A viewer accepts any size up to 1,472 at any time.

**Quiet and silence.**

- When the PC's picture stops changing, the host goes still once the viewer has the
  last picture out of its decoder. Until a report says that the frame with the last
  change left it (`ackFrame` is that frame or a later one), the host sends the same
  picture again as a new frame at each frame interval, at most 16 times for each time the
  viewer's chain starts; such a frame predicts everything from the one before it and is a
  few datagrams. The count starts again with the next change, and with every KEYFRAME or
  frame whose `refFrame` is older than `frame - 1`. A decoder that returns a picture only
  when later frames arrive therefore still shows the last one, also after it started
  over. This says which frame is due; whether one is ordered at all is decided first (see
  "Whether a frame may go").
- A still host sends no frames. From one frame interval after its last frame it sends
  IDLE every 100 ms, naming the newest frame, so a viewer notices a lost tail and knows
  the stream is alive. IDLE state 1 says the PC is showing a screen that cannot be
  captured (a secure desktop or a lock screen); the picture returns by itself.
- A stream that carries no picture is sent IDLE every 100 ms for its whole life,
  with `newestFrame` 0: the PC's silence sends nothing, and a viewer must still be
  able to tell silence from a stream that has stopped.
- A viewer that accepted nothing for 1 s treats the stream as stalled and says so;
  after 5 s it reads `GET /api/screen`.
- A host that accepted nothing from the viewer's proven address for 2 s stops sending and
  encoding for it, and starts again with a KEYFRAME at the next REPORT; after 10 s it
  ends the stream (`viewerLost`). A viewer that can send from a new address and never
  answers there does not keep a stream alive that nobody receives. Before an address is
  proven, any datagram of the viewer's counts for the 2 s.

**Ending.** The host sends END three times, 20 ms apart, to the proven address, and
accepts nothing more on that stream. A stream that never had a proven address ends
without END. REST is the truth: `ended` in the state carries the same reason, except
on the device that asked for the ending, where it stays `null`.

| Reason | String | Meaning |
|--------|--------|---------|
| 1 | `appExited` | The current app exited |
| 2 | `launchFailed` | The app could not be started |
| 3 | `closed` | A device closed the app before it had started |
| 4 | `stopped` | A device or the operator stopped the picture or the sound |
| 5 | `takenOver` | Another device took it |
| 6 | `disabledByHost` | The operator turned `allowScreen` off |
| 7 | `captureFailed` | The PC could not capture its screen or its sound |
| 8 | `encoderFailed` | The PC's encoder failed |
| 9 | `viewerLost` | The host stopped hearing the viewer, or it never opened the stream |
| 10 | `sessionClosed` | The viewer's session ended |
| 11 | `shutdown` | Satellite is shutting down |
| 12 | `restarted` | The stream was replaced; the state holds the new one |
| 13 | `viewerFailed` | The viewer said it cannot play the picture, or a Cast device did not prove it is one |

A client that meets a reason it does not know treats it as `stopped`.

**Limits.** `frameBytes` is at most `stream.maxFrameBytes`, which is at most
4,669,440 (4096 shards of 1,140 bytes); a frame the encoder returns larger is not
sent, and the host asks for a smaller keyframe. The first flight carries at most as
many parity shards as data shards, or 2 for each block where that is more: a frame
of one shard travels with two more that each rebuild it. At most 4 streams are live
on a host: in this version one picture, and one sound that plays elsewhere.

**Marking.** A client, and a host with macOS or Linux, marks the lane's datagrams DSCP
AF41 (TOS 0x88). Windows gives a program no such option: there the host asks the system's
own quality-of-service interface for the class of video, which marks CS5 (DSCP 40). Wi-Fi
puts both in its video class. The 9876 lane keeps EF. Marking is best effort and nothing
depends on it.

### Test vectors

`tests/fixtures/screen-vectors/screen-v1.json` holds the lane's bytes for fixed inputs:
both keys from a pairing key, the two salts and a stream id; sealed PING, PONG, PROBE,
PROBE_ACK, IDLE, END, AUDIO and REPORT datagrams under both ciphers, a report with
nothing to echo, one with BEHIND and a decode time, and one whose decode time stands at
the field's end among them; the tag of the viewer salt; the shard
plan (K, s, B, each block's shards) for a range of frame sizes; parity rows for fixed
blocks; whole VIDEO flights; a repair, from the report that asks for it to the REPAIR
shards that answer; and rebuilt blocks after chosen losses. `tools/screen-reference/`
holds the reference that wrote them, in plain Python with no dependency, and `--check`
proves the file is what the reference writes. Satellite and every client that speaks the
lane test against this one file, so two implementations that pass agree byte for byte.

## Liveness

- A fresh/rotated session has a **REST-open grace window of 15 s**: the PUT counts as
  provisional liveness so a half-open session (UDP blocked) doesn't flap while the
  client notices and surfaces the failure.
- After the grace window: a session is "not responding" after 4 s without a decrypted
  packet (2 heartbeat intervals) and reaped after 10 s (5 intervals). Reaping unplugs
  the session's pads (epoch/bitmap of other sessions unaffected).
- HTTPS requests do NOT refresh UDP liveness (they prove the wrong path).
- A stream on the screen port has its own liveness and never refreshes the session's:
  the session lives by its heartbeats on 9876, with or without a picture. A session
  that ends by any door (DELETE, kick, unpair, replacement, reap, shutdown) ends
  the streams it was viewing, reason `sessionClosed` or `shutdown`; the app keeps
  running.

## Admin API (loopback 9877, no auth, operator surface)

| Route | Purpose |
|-------|---------|
| `GET /api/devices` | Paired devices with link state (`paired` / `active` / `notResponding`) |
| `DELETE /api/devices/{deviceId}` | Unpair; closes any live session (notify `unpaired`) |
| `GET /api/connections` | Live sessions + per-controller truth (`pluggedIn` reflects the adapter, not `serialNo > 0`), and what each session may use now (`mouseControlGranted`, `screenGranted`) |
| `DELETE /api/connections/{connectionId}` | Kick (notify `kicked`); transient, client may reconnect |
| `GET /api/backend/status` | Preferred backend plus the per-host `backends` array (identity, availability, driver/bundled version, lifecycle) |
| `GET /api/debug` | Wire, audio and host telemetry for the diagnostics page |
| `POST /api/connections/{connectionId}/controllers/{ctrlIdx}/test` | The Test button: one burst of existing feedback messages to that controller's client (see below) |
| `GET /api/diagnostics` | The `dish-diagnostics.v1` file the Debug page saves (see below) |
| `GET /api/controller-db/status` | Bundled and active controller database versions, source, the switch, and the last check's time and result |
| `POST /api/controller-db/check` | "Check now": wakes the check (nothing is sent while `controllerDbUpdates` is off) and answers with the status at once |
| `GET /api/version` | `{version, platformId}` |
| `GET /api/screen` | Operator view of the screen: the `allowScreen` switch, the current app, who is viewing (devices by name: this is the operator's own PC), codec, size, rate and loss of each stream, `sentFps`, `sentBitsPerSecond`, `orderedFps` and `behind` as in the `screen` entry of `/api/debug`, where the picture and the sound are (`video` and `audio`: `on` `none`, `device` or `cast`, with the device's or the Cast device's `name`, the `deviceId` it is on or was sent by, and for the sound its `route`), `reason` and `soundReason` (why the screen or the sound cannot be had now, or how the last start failed, as one code each; empty when nothing is in the way: `notOnThisSystem`, `noEncoder`, `portInUse`, `notResponding`, `noDisplay`, `notPermitted`, `graphicsFailed` of the screen, and `notOnThisSystem`, `portInUse`, `notResponding`, `noOutput`, `notPermitted`, `captureFailed` of the sound), `unavailable` and `soundUnavailable` (the same in the platform's own words), `soundOutput` (the device the PC plays its sound on), `portInSettings`, `lookedFor` (the apps Satellite looks for and whether each was found), `sendBufferBytes`, Cast devices found |
| `POST /api/screen/stop` | Stop the picture and the sound on every device (END `stopped`); the app keeps running |
| `POST /api/screen/restore-displays` | Immediately restore any blanked physical monitors, cancel any pending blanking confirmation, clear `screenBlankPhysicalMonitors`, and return the updated `GET /api/screen` overview |
| `POST /api/screen/confirm-blank-monitors` | Confirm physical monitor blanking within the 15-second first-enable rollback window (alias: `POST /api/screen/confirm-blanking`), returning the updated `GET /api/screen` overview |
| `POST /api/screen/choose-screen` | Trigger interactive OS screen-capture consent (Wayland `xdg-desktop-portal` ScreenCast picker) and refresh host screen support |
| `POST /api/screen/selftest` | Run capture and encode for one second with no viewer, listen for the first of the PC's sound, and ask whether the screen port is free. The answer is what worked: `ok`, `source` (size and rate), `encoder`, `codec`, `frames`, `meanEncodeUs`, `sound` (`sampleRate`, `channels`) and `sendBufferBytes`; and of the first step that did not, `failedStep` (`capture`, `encode`, `sound` or `send`), its `reason` as in `GET /api/screen`, and the platform's words and error code. What did not work has no figure. A picture or a sound that a device has now is taken as it is and left alone. While a call into the system does not come back the answer is `notResponding` at once. Nothing leaves the PC |
| `POST /api/screen/open-system-settings` | Open, on the PC, the system's own page where recording its screen and sound is permitted, which is what `notPermitted` needs (macOS; 503 where the system asks for no such permission) |
| `GET /api/updates/status` | The updater's full `UpdateStatusSnapshot` |
| `POST /api/updates/check` | Check for a new release now |
| `POST /api/updates/download` | Fetch the artifact |
| `POST /api/updates/install` | Apply the downloaded artifact (restarts Satellite) |
| `POST /api/updates/repair` | Fetch and re-run the current version's installer (Windows: the drivers) |
| `POST /api/updates/retry` | Retry the step that failed: check, download or install |
| `POST /api/updates/cancel` | Cancel a download in flight |
| `POST /api/updates/dismiss` | "Remind me later" / "Install later": hides the banner until the next check |
| `POST /api/updates/skip` | `{version}`: never offer this version again |
| `POST /api/updates/preferences` | `{channel, autoCheck, autoDownload, autoInstall}` |

Every `POST /api/updates/*` answers with the snapshot as it stands right after
the request, so an accepted action already shows its new state (`checking`,
`downloading`, `installing`) and a refused one shows why. The `/api/events`
stream carries an `update` event with the same snapshot on every tick, so the
dashboard does not poll. The updater itself is described in
[ARCHITECTURE.md](ARCHITECTURE.md), "Updater".

### `POST /api/connections/{connectionId}/controllers/{ctrlIdx}/test`

Body `{ "lanes": [ ... ] }`, any subset of `rumble`, `lightbar`, `playerLeds`,
`triggerEffects`. For each requested lane the controller's applied descriptor
claimed, the server sends the existing message once, over the session's normal path:

| Lane | Gate | Message |
|---|---|---|
| `rumble` | `rumble` | RUMBLE 0x0009, strong and weak 0x8000, `durationMs` 500 |
| `lightbar` | `lightbar` | LIGHTBAR 0x000D, 255, 255, 255 |
| `playerLeds` | `playerLeds` | PLAYER_LEDS 0x0011, mask 0x01 |
| `triggerEffects` | `triggerEffects` | TRIGGER_EFFECTS 0x0010, both blocks mode 0x01 (continuous resistance), start 0x00, force 0x40, the rest 0 |

Lanes the descriptor did not claim are skipped and never sent, the same gate the game's own
writes pass. Answer: `{ "sent": [...], "skipped": [...] }`, both in the table's order. 400 when
`lanes` is absent, not an array or names another lane (`micLed` among them), nothing sent; 404
when the session or an active controller at `ctrlIdx` is not there. The `tx` counters of `/api/debug` count the burst like
any other send. The burst leaves the game's own feedback state alone: the light bar a game set
is still the one the dashboard shows, and the test's messages are not counted as the game's.
The light bar, player LEDs and trigger effects are the game's state, so the burst holds each
lane it sent for 2 s: a game write meanwhile is recorded and cached, not sent. When the hold
ends, the maintenance tick sends each held lane once more with the game's last value, or off
(black, no LEDs, all-zero effect blocks) where the game never set it. The mic lamp is no lane
of the burst for the reason "Feedback state on a session's first datagram" never replays it: a
test's lamp write is no write from the game, and it would undo a mute the user made on the pad.
The game's own MIC_LED writes go out as always, during a test too. Rumble is not held:
its 500 ms run out on their own. No wire change: every message is one a client already handles.

### `GET /api/connections`: `caps` and `lastGameOutput`

Each controller carries `caps` (the descriptor's caps object, as a client sends it) and
`lastGameOutput`: `{ "kind": "rumble" | "lightbar" | "triggerEffects" | "playerLeds" |
"micLed", "atMs": <Unix ms> }` for the last output report the game wrote to that virtual
controller, recorded where the backend hands it to the service (before coalescing, with or
without the cap), or `null` until the game writes one. A replug clears it.

### `GET /api/diagnostics`

The fleet's `dish-diagnostics.v1` file (`dish-website`, `docs/diagnostics-bundle.md`) with
`app.name` `satellite`: `controllerDb` as `/api/controller-db/status` writes it,
`controllers` (host alias, `ctrlIdx`, `type`, `backend`, `pluggedIn`, `caps`,
`lastGameOutput`, `record` null, and `input` and `output` exactly as
`GET /api/connections/{connectionId}/diagnostics` writes them), `hosts` (`alias` "Host 1", "Host 2" in connection order,
`kind` `dish`, `protocol`, `link`), `debug` and `backends` as `/api/debug` and
`/api/backend/status` write them, `config` the settings, and `log` the last 500 lines of the
recent ring. Before anything is written every key named in
`DIAGNOSTICS_FORBIDDEN_KEYS` (`core/diagnostics_bundle.h`: pairing keys, PINs, proofs,
addresses, device ids and names, the network interface) is removed at any depth; the paired
list becomes `pairedDeviceCount` and the interface `networkInterfaceChosen`; in log lines each
client's id, name and address become its alias, the host's name `this PC`, and every other
dotted-quad IPv4 address becomes `x.x.x.x`. The dashboard adds the person's
`report: { category, text, controller: null }` to the file it downloads; the server never
writes it.

### `GET /api/debug`

Counters are cumulative since the receiver bound its socket (once per process in
practice) and are **not** part of the client contract: this is an operator surface and
fields may be added at any time. Alongside the long-standing scalars (`listening`,
`packets`, `submitOk`, `submitFail`, `lastLoopUs`, `senderIP`, `udpPort`, `decryptFail`,
`replayDrop`, `backendAvailable` — lazy bus-open flag, false while idle with 0 active
controllers — and `backend` — probed driver availability) it carries:

| Field | Meaning |
|-------|---------|
| `rx` | Accepted inbound messages by type (`input` = `submitOk + submitFail`, `heartbeat`, `motion`, `battery`, `pointer`, `micAudio`) and the rejections that never reached a decoder (`malformed` = known opcode whose length guard failed, `unknownType`, `runt` = datagram under 28 bytes, `unknownToken`) |
| `tx` | Outbound datagrams (`packets`, `bytes`) and their split by message (`heartbeatAck`, `rumble`, `lightbar`, `triggerEffects`, `playerLeds`, `speakerAudio`, `hapticAudio`, `micLed`, `pointerRefused`, `sessionClose`), plus the four send failures (`unroutable`, `encryptFailed`, `oversize`, `sendFailed`) |
| `audio` | Controller-audio stream health: `micAccepted` / `micLate` / `micDropped` partition every inbound frame, `micDecoded` + `micFecRecovered` + `micConcealed` count what reached the pad, `speakerSent` / `speakerSilenceSuppressed` / `speakerEncodeFailed` / `speakerLockContended` the speaker lane, and `hapticSent` / `hapticSilenceSuppressed` / `hapticEncodeFailed` / `hapticLockContended` the haptic lane plus `hapticReducedToRumble` for the windows that went out as RUMBLE instead; `speakerLockContended` and `hapticLockContended` stay in the object for compatibility and are always 0, since neither lane takes a lock to send |
| `screen` | The PC's screen: `available` and `soundAvailable` (what capabilities answers now); `streams`, one entry per live stream with `opened` (an address is proven), `aead`, `video` and `audio` as in the screen state (each left out when the stream does not carry it), `bitsPerSecond` (the rate it is held to), `roundTripUs` (0 until measured), `lossPerMillion` (left out until a report measured it), `framesSent`, `bytesSent` and `encodeUs` (the newest frame's), `sentFps` (measured: the frames of this stream sent in the last second, which falls by itself while the screen is still), `sentBitsPerSecond` (measured: the bits of those frames, their parity and headers with them), `orderedFps` (not measured: the most frames a second the PC orders now, which is the stream's own `fps` unless it spaces them out for a viewer that was behind; 0 without a picture) and `behind` (the viewer's decoder is slower than the stream: true from when the PC spaces frames out for it until the stream's own interval was tried again and kept for 5 s, so a single stall that spaced nothing out is not behind), and never a device's id or name; and `lane`, the counters of all streams since Satellite started: `framesSent`, `keyframesSent`, `bytesSent`, `datagramsSent`, `datagramsNotSent` (the system did not take them), `parityShardsSent`, `repairShardsSent`, `framesSkipped` (encoded and not sent), `soundPacketsSent`, `reportsReceived`, `datagramsReceived`, and why a datagram was refused: `refusedMalformed`, `refusedUnknownStream`, `refusedReplay`, `refusedTag`, `refusedNoRoom` (the send thread was too far behind), and `pingsUnanswered` (over the 25 PONGs a stream sends in a second); and `sendBufferBytes`, the room for unsent datagrams the system gave the lane's socket (0 while it is closed) |
| `pointer` | Host pointer injection for `TOUCHPAD_MODE_MOUSE` sessions: `injected` frames the OS accepted, `refused` frames it dropped. Windows refuses injected input while the foreground window belongs to a process with higher privileges than Satellite; the log names that window once per refusal run, and again when injection recovers |
| `auth` | Client-API 401s, split `notPaired` / `badProof` |
| `peakLoopUs` | True hot-path peak. `maxLoopUs` keeps its read-and-zero window semantics for benchmark tooling and reads 0 unless a new all-time record was set since the last read |
| `webPort`, `mdnsResponderActive`, `clientApiListening`, `uiAccess`, `connections`, `controllers`, `maxControllers`, `sessionsReaped` | Host gauges. `uiAccess` is true when the process holds Windows' UIAccess privilege (signed build installed under Program Files), which lets injected pointer input reach a foreground window of higher integrity; always false on Linux and macOS |


The admin surface never sets descriptor fields (single-writer rule). The former
`POST /api/devices/touchpad-mode` (both surfaces) and `POST /api/devices/remove` are
deleted; `connectedAtEpoch` in connection JSON is **steady-clock seconds (boot-
relative)**, not Unix epoch.

## Versioning

`protocolVersion` (integer, currently **6**) rides in every pairing/session request and
response. The server ACCEPTS the whole `[supportedMin, supported]` range (currently
**[1, 6]**), settles each session on the client's offer, and echoes that settled
version in the pairing/session responses; absent means 1 (a pre-versioning client).
The settled version keys the session's wire frames: a v1 session streams the 16-byte
TOUCHPAD frame, a v2 session the 19-byte POINTER frame, a v4 session the 17-byte
INPUT frame, and a v5 session can also send session-scoped 18-byte POINTER frames
(`0x0016`) and receive UIPI `POINTER_REFUSED` (`0x0017`) notices, and a v6 session can
ask for the `screen` grant, send the 4-byte HEARTBEAT and receive `SCREEN_STATE`
(`0x0018`) (the receiver also disambiguates by length, so mixed generations coexist).

An offer OUTSIDE the range is rejected with 409
`{"error":"protocol version unsupported","supported":6,"supportedMin":1}`. `supported`
is the newest version the server speaks: a client seeing `supported` above its own
current version must tell the user to update the app; below its own minimum, to update
the satellite. Version negotiation happens ONLY on pairing and the session PUT;
sub-resource writes (`/controllers/{idx}`) inherit their session's settled version and
carry no `protocolVersion` field.

An in-range but older session works fully at its own version; both ends surface a soft
"update for the newest features" hint (the app's satellite chip, the dashboard's
Update Dish chip + a server log line), never an error.

Version history:

- **1**: initial contract.
- **2**: 0x000C reshaped into the POINTER frame: the click moved out of the finger
  flags into a buttons byte (left/right/middle) and a signed vertical wheel was added.
  Added the controller-feedback return paths: TRIGGER_EFFECTS 0x0010 and PLAYER_LEDS
  0x0011 with their descriptor caps (`triggerEffects`, `playerLeds`) and catalog
  type-feature slugs. Both are caps-gated, so a client that never advertises them
  never sees them; no frame shape changed.
  Then controller audio: MIC_AUDIO 0x0012, SPEAKER_AUDIO 0x0013 and MIC_LED 0x0014 with
  the caps `mic`/`speaker`, the matching catalog slugs, and `wButtons` bit 0x0800 as the
  DualSense mic-mute button. The datagram ceiling rose to 1500 bytes to fit an Opus
  packet. Version 2 was never released, so all of this EXTENDS 2 IN PLACE rather than
  claiming a 3: there is no deployed client to migrate, and every addition is caps-gated
  or additive, so an interim protocol-2 client that advertises neither audio cap sees
  exactly the traffic it saw before.
  Catalog/capabilities documents advertise the server's newest version so clients can
  offer it directly.
- **3**: HAPTIC_AUDIO 0x0015 with the descriptor cap `hapticAudio`, the catalog
  type-feature slug of the same name, the `controllerAudio.hapticAudio` capabilities
  field and the `controllerAudioHaptics` host switch (see Controller haptics). No frame
  shape changed, so a version-2 session sees byte-identical traffic; the bump exists
  because 2 shipped, and a released version is not extended in place. A version-2
  client still gains from a version-3 host: it never advertises `hapticAudio`, so the
  host reduces the lanes to RUMBLE 0x0009 for it, which is a version-2 message.
- **4**: INPUT 0x0001 gains the extended-buttons word, 17 B instead of 13, and the
  descriptor gains the cap `extendedButtons` (see Extended buttons). The receiver reads
  INPUT by length, so a client at 1..3 keeps sending 13 B and keeps working; nothing the
  server sends changed shape.
- **5**: Adds session-scoped POINTER 0x0016 (18-byte v2 pointer payload without
  `ctrlIdx`, enabling mouse control with 0 bound controllers), server-to-client
  POINTER_REFUSED 0x0017 (1-byte UIPI refusal status: 1 = refused, 0 = cleared,
  edge-triggered plus 2 s rate-limited resend while refused, sent only to protocol 5+
  sessions), and the explicit host `allowMouseControl` toggle with deny reason
  `"disabledByHost"`. Sessions settled at 1..4 see byte-identical traffic.
- **6**: The PC's screen, sound and apps (see Screen, sound and apps): the
  `hostFeatures.screen` request and grant with the host `allowScreen` toggle (default
  off), `host.screen` and `host.sound` in capabilities and the catalog, the routes
  `GET`/`POST /api/screen`, `DELETE /api/screen/apps/{id}` and
  `GET /api/screen/targets`, the 403 answer, the
  media lane on the screen port (default 9880) with its own keys and packet format,
  HEARTBEAT 0x0002 carrying the client's screen epoch for sessions that hold the
  grant, and SCREEN_STATE 0x0018. Nothing a session at 1..5 sends or receives changed:
  a session that never asks for `screen` sees byte-identical traffic, and the bump
  exists so the host knows which sessions read the new notice. Protocol 5 had not
  shipped when 6 was written, so the two reach the first clients together.

## Error model

- 400 malformed request (missing/invalid fields).
- 401 `{"error":"unauthorized","code":"NOT_PAIRED"|"BAD_PROOF"}`: terminal; re-pair.
- 403 `{"error":"forbidden","code":"SCREEN_NOT_GRANTED"}` from the `/api/screen`
  routes when the caller has no live session holding the `screen` grant. Not terminal:
  the session PUT's grant names the reason, and the grant can change.
- 404 unknown resource (or a session that isn't yours). `/api/screen` answers
  `{"error":"unknownApp"}` or `{"error":"unknownTarget"}` for an id it does not list.
- 409 protocol version mismatch.
- 422 `{"error":"nothingPlayable"}` from `POST /api/screen` when the host can serve
  nothing the `viewer` it was given can play, or has no sound for a write that would leave
  the device with the sound alone. Not terminal: another description may
  be served.
- 503 shutting down; retry later.
- 503 `{"error":"tooManySessions"}` from `PUT /api/connections` when the host already
  holds 32 sessions and the caller has none of them; retry later.
- Per-controller failures are 200s with per-controller result codes (partial success
  is normal, not an error).
