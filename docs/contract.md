# Dish ↔ Satellite protocol contract

Version: protocol 5 · 2026-12-13. This document is the single source of truth for the
client ↔ server contract. It replaces the former `protocol.md`, `connection-api.md`
(this repo) and `wire-format.md` (dish-android). Both ends implement against this file.

Principle: **control plane and data plane are split.**

- Control = HTTPS REST on **9443**, declarative full-state. The client PUTs its complete
  desired state; the server converges and returns the applied state. Retries are free,
  ordering is irrelevant. UDP never mutates topology.
- Data = UDP streams on **9876**: input, heartbeat, motion, battery, touchpad,
  session pointer, controller mic audio up; heartbeat ack, rumble, lightbar,
  trigger effects, player LEDs, controller speaker audio, mic LED, controller
  haptic audio, pointer refusal status, session-close notify down.

One user action = one call. Partial success rides in the response body (per-controller
results), never in HTTP error codes.

## Ports

| Port | Transport | Audience | Purpose |
|------|-----------|----------|---------|
| 9443 | HTTPS (TOFU-pinned self-signed TLS) | LAN clients | Pairing, sessions, controllers, catalog, capabilities |
| 9876 | UDP (ChaCha20-Poly1305) | LAN clients | Input/telemetry streams + authenticated notifications |
| 9877 | HTTP, loopback only | Operator | Admin web UI + admin API (never client-facing) |
| 9879 | UDP broadcast | LAN clients | Legacy discovery beacon (fallback; passive on the client) |
| 5353 | mDNS `_satellite._udp` | LAN clients | Primary discovery; TXT carries `mid` (machineId), `pair` (9443) |

There is no client-facing TCP pairing port and no client-facing HTTP API on 9877.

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
  "hostFeatures": { "mouseControl": true }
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
    "mouseControl": { "granted": true }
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
    "rumble": { "supported": true, "available": true }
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
is a different layer, whether the emulated pad has a motor.)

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
    "rumble": { "supported": true }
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
  `keyboardControl` (host keystroke injection, SEND), and `rumble` (the host streams
  feedback back to the client, RECEIVE). A feature the backend cannot do reports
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
| 0x0002 | HEARTBEAT | empty |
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
0x0012 back into that mic endpoint. General audio streaming is out of scope and
always will be.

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

## Liveness

- A fresh/rotated session has a **REST-open grace window of 15 s**: the PUT counts as
  provisional liveness so a half-open session (UDP blocked) doesn't flap while the
  client notices and surfaces the failure.
- After the grace window: a session is "not responding" after 4 s without a decrypted
  packet (2 heartbeat intervals) and reaped after 10 s (5 intervals). Reaping unplugs
  the session's pads (epoch/bitmap of other sessions unaffected).
- HTTPS requests do NOT refresh UDP liveness (they prove the wrong path).

## Admin API (loopback 9877, no auth, operator surface)

| Route | Purpose |
|-------|---------|
| `GET /api/devices` | Paired devices with link state (`paired` / `active` / `notResponding`) |
| `DELETE /api/devices/{deviceId}` | Unpair; closes any live session (notify `unpaired`) |
| `GET /api/connections` | Live sessions + per-controller truth (`pluggedIn` reflects the adapter, not `serialNo > 0`) |
| `DELETE /api/connections/{connectionId}` | Kick (notify `kicked`); transient, client may reconnect |
| `GET /api/backend/status` | Preferred backend plus the per-host `backends` array (identity, availability, driver/bundled version, lifecycle) |
| `GET /api/debug` | Wire, audio and host telemetry for the diagnostics page |
| `POST /api/connections/{connectionId}/controllers/{ctrlIdx}/test` | The Test button: one burst of existing feedback messages to that controller's client (see below) |
| `GET /api/diagnostics` | The `dish-diagnostics.v1` file the Debug page saves (see below) |
| `GET /api/controller-db/status` | Bundled and active controller database versions, source, the switch, and the last check's time and result |
| `POST /api/controller-db/check` | "Check now": wakes the check (nothing is sent while `controllerDbUpdates` is off) and answers with the status at once |
| `GET /api/version` | `{version, platformId}` |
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
| `pointer` | Host pointer injection for `TOUCHPAD_MODE_MOUSE` sessions: `injected` frames the OS accepted, `refused` frames it dropped. Windows refuses injected input while the foreground window belongs to a process with higher privileges than Satellite; the log names that window once per refusal run, and again when injection recovers |
| `auth` | Client-API 401s, split `notPaired` / `badProof` |
| `peakLoopUs` | True hot-path peak. `maxLoopUs` keeps its read-and-zero window semantics for benchmark tooling and reads 0 unless a new all-time record was set since the last read |
| `webPort`, `mdnsResponderActive`, `clientApiListening`, `uiAccess`, `connections`, `controllers`, `maxControllers`, `sessionsReaped` | Host gauges. `uiAccess` is true when the process holds Windows' UIAccess privilege (signed build installed under Program Files), which lets injected pointer input reach a foreground window of higher integrity; always false on Linux and macOS |


The admin surface never sets descriptor fields (single-writer rule). The former
`POST /api/devices/touchpad-mode` (both surfaces) and `POST /api/devices/remove` are
deleted; `connectedAtEpoch` in connection JSON is **steady-clock seconds (boot-
relative)**, not Unix epoch.

## Versioning

`protocolVersion` (integer, currently **5**) rides in every pairing/session request and
response. The server ACCEPTS the whole `[supportedMin, supported]` range (currently
**[1, 5]**), settles each session on the client's offer, and echoes that settled
version in the pairing/session responses; absent means 1 (a pre-versioning client).
The settled version keys the session's wire frames: a v1 session streams the 16-byte
TOUCHPAD frame, a v2 session the 19-byte POINTER frame, a v4 session the 17-byte
INPUT frame, and a v5 session can also send session-scoped 18-byte POINTER frames
(`0x0016`) and receive UIPI `POINTER_REFUSED` (`0x0017`) notices (the receiver also
disambiguates by length, so mixed generations coexist).

An offer OUTSIDE the range is rejected with 409
`{"error":"protocol version unsupported","supported":5,"supportedMin":1}`. `supported`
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

## Error model

- 400 malformed request (missing/invalid fields).
- 401 `{"error":"unauthorized","code":"NOT_PAIRED"|"BAD_PROOF"}`: terminal; re-pair.
- 404 unknown resource (or a session that isn't yours).
- 409 protocol version mismatch.
- 503 shutting down; retry later.
- 503 `{"error":"tooManySessions"}` from `PUT /api/connections` when the host already
  holds 32 sessions and the caller has none of them; retry later.
- Per-controller failures are 200s with per-controller result codes (partial success
  is normal, not an error).
