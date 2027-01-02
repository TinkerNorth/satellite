# Server Architecture

## Discovery Beacon

The server broadcasts a UDP beacon every 2 seconds on the discovery port
(default 9879) to enable LAN auto-discovery by clients.

### Beacon Format

```json
{"service":"satellite","name":"MyPC","udpPort":9876,"pairPort":9443,"httpPort":9443,"machineId":"<32-hex>"}
```

| Field       | Type   | Description                                          |
|-------------|--------|------------------------------------------------------|
| `service`   | string | Always `"satellite"` (identifies the protocol)       |
| `name`      | string | Computer hostname                                    |
| `udpPort`   | int    | Port for the encrypted UDP data streams              |
| `pairPort`  | int    | HTTPS client API (pairing), always 9443              |
| `httpPort`  | int    | HTTPS client API (sessions, catalog), always 9443    |
| `machineId` | string | Stable per-install id; clients key remembered satellites on it |

`pairPort` and `httpPort` both carry the single HTTPS client-API port:
everything client-facing rides HTTPS 9443. There is no client-facing TCP
pairing port, and the admin UI on 9877 is loopback-only and never advertised.

### Default Ports

| Port  | Purpose                                   | Config key      |
|-------|-------------------------------------------|-----------------|
| 9876  | UDP data streams                          | `udpPort`       |
| 9877  | Admin web UI + admin API (loopback only)  | `webPort`       |
| 9880  | Media lane: the PC's screen and sound (UDP; bound while the operator allows the screen and this PC can show it, and for a moment by the operator's check and before it becomes the port in the settings) | `screenPort` |
| 9443  | HTTPS client API (pairing, sessions, catalog) | (fixed `DEFAULT_CLIENT_PORT`) |
| 9879  | UDP discovery (legacy beacon)             | `discPort`      |
| 5353  | mDNS (`_satellite._udp.local.`)           | (RFC 6762 fixed)|

`screenPort` is refused when it equals any other port in this table, or 9878,
the retired pairing port, and `udpPort` when it equals `screenPort` or 5353.
Both are refused while another program holds the number: the settings take it
for a moment to find out. A config that already used 9880 for something else
keeps that port and gets the next free one as its screen port.

## mDNS / Bonjour Service Discovery

In parallel with the legacy UDP broadcast beacon (above), the server
advertises a Bonjour service so senders on subnets that block broadcast
(corporate VLANs, many IoT segments) and Apple devices using the native
Bonjour stack can still find it.

* **Service type:** `_satellite._udp.local.`
* **Multicast group / port:** 224.0.0.251:5353 (per RFC 6762)
* **TXT records:** `udp=<udpPort>`, `pair=9443`, `http=9443`,
  `mid=<machineId>` (the stable per-install id clients dedupe on)
* **SRV target:** `<host-label>.local.` on `<udpPort>`

On startup the responder first **probes** for its instance name per
RFC 6762 §8.1: after a random 0-250 ms delay it multicasts three ANY
probe queries 250 ms apart, each carrying its proposed unique records
(SRV/TXT/A) in the authority section. A conflicting response means
another host already owns the name, so the instance label is
disambiguated (`<host>`, `<host> (2)`, `<host> (3)`, …, RFC 6762 §9)
and the probe sequence restarts. Conflict rate-limiting (15 conflicts
within 10 s triggers a 5 s backoff before each probe) is applied, and
renaming is capped at ten attempts. A simultaneous probe from a peer for
the same name is not treated as an outright conflict; it is resolved by
the RFC 6762 §8.2 / §8.2.1 lexicographic record-set tiebreak, and the
loser defers one second and re-probes. Once three probes complete cleanly the
name is claimed and the §8.3 announcement (below) uses that final name.

After probing, the responder answers PTR / ANY queries for the service
type with PTR + SRV + TXT (+ A) records, and also answers ANY/SRV/TXT/A
queries for its own instance and host names. The latter is how it
defends its name against a later peer probe (RFC 6762 §8.1). It
multicasts the full answer set three times ~1 s apart at startup
(RFC 6762 §8.3 unsolicited announcement). On shutdown it multicasts a
goodbye announcement (every record at TTL 0, RFC 6762 §10.1) so resolver
caches on the segment drop the entry immediately. Its live state is
published read-only as `mdnsResponderActive` in `GET /api/status` and
shown in the web UI (Settings → Discovery).

Senders SHOULD prefer the mDNS path when available. The legacy UDP
broadcast beacon stays in place as a fallback for senders that predate
the mDNS responder. It is gated behind `Config::discoveryBroadcastEnabled`
(default `true`, toggleable at runtime from the web UI Settings →
Discovery panel via `POST /api/config`) and is slated for removal in 2027.
Disabling it does not stop the `discoveryThread` worker: the thread keeps
running and skips the broadcast send, so re-enabling hot-resumes the
beacon without a restart.

The encoder / parser surface for the mDNS protocol records lives in
`src/net/mdns_protocol.{h,cpp}` and is exercised by
`tests/test_mdns_protocol.cpp` (DNS name encoding, compression-pointer
decoding, query-packet parsing, response building, cache-flush bits, the
TTL-0 goodbye path, §8.1 probe-query shape with the authority-section
proposed records, inbound-probe authority parsing, the §8.2.1
lexicographic tiebreak comparator, and the §9 rename-suffix increment).
The probing state machine, multicast group join / socket bind + recv
loop live in `src/net/mdns_responder.{h,cpp}`.

## Architecture: Hexagonal (Ports & Adapters)

The server follows hexagonal architecture. All business logic lives
in `SessionService` (the domain core). External infrastructure (ViGEm
driver, UDP sockets, config files) is accessed through port interfaces,
implemented by concrete adapters.

```
Inbound Adapters          Core Domain           Outbound Adapters
─────────────────     ──────────────────     ──────────────────────
receiver.cpp  ─────►                    ────► GamepadMux (IGamepadPort)
  (UDP recv)         SessionService           ├─► ViGEmAdapter (Windows)
                     upsertSession()          ├─► HidMaestroAdapter (Windows)
webserver.cpp ─────►  applyController() ────► ClientAdapter (IClientPort)
  (HTTPS/admin)      removeController()      sendHeartbeatAck, sendSessionClose
                     closeSessionById()
                     handleGamepadData()  ──► LogAdapter (ILogPort)
                     handleHeartbeat()        logMsg → log queue
                     getConnectionsSnapshot()
```

On Windows the composition root wires BOTH gamepad backends behind one
`core/gamepad_mux.h` composite: `SessionService` keeps a single
`IGamepadPort` reference and a single serial pool, and the mux records
which child owns each serial at plug time (preference order: ViGEm's
kernel path first, HIDMaestro for the identities ViGEm cannot
materialize — DualSense, DualSense Edge, Switch Pro — and as the fallback when ViGEmBus
is absent). Linux (uinput) and macOS (IOHIDUserDevice) keep their single
adapter; the mux is pure and would take a second adapter there
unchanged. `core/backend_registry.{h,cpp}` is the data-driven identity /
vendor / per-type capability + latency-tier table both the
`/api/server/capabilities` `backends` array and the catalog traits fold
derive from.

### Project structure

```
├── src/
│   ├── core/          pure domain logic: types, ports, the session service,
│   │                  the catalog, the controller database, the updater state
│   │                  machine, the codecs (no platform dependency; see
│   │                  scripts/check_core_purity.sh)
│   ├── net/           the shared transport: the UDP receiver and inner
│   │                  dispatch, the HTTPS client API and the loopback admin
│   │                  server and their routes, the media lane, session
│   │                  crypto, pairing,
│   │                  mDNS and the legacy beacon
│   ├── app/           what wires the core to the ports for all three mains,
│   │                  the owner of the PC's screen among it
│   ├── adapters/      portable adapters (the encrypted downstream, logging,
│   │                  audio, crash reporting, the synthetic screen)
│   └── platform/
│       ├── windows/   main, tray, config, the ViGEm and HIDMaestro backends
│       ├── linux/     main, tray, config, the uinput backend, the updater
│       ├── macos/     main, tray, config, the IOHIDUserDevice DS4 backend
│       └── posix/     config, crypto and the file log shared by Linux and macOS
├── helper/            satellite-hm-helper (the HIDMaestro helper and broker
│                      service, C#), its core library and its tests
├── tests/             one self-contained suite per area, no framework
├── tools/bench/       the frame-path benchmarks and the XInput monitor
├── tools/screen-reference/  the media lane's reference, which writes the
│                      vectors in tests/fixtures/screen-vectors
├── docs/              ARCHITECTURE.md (this file), contract.md, threading.md,
│                      PACKAGING.md, WINDOWS.md
├── packaging/         Debian/RPM files, the pacman PKGBUILD, the APT, DNF
│                      and pacman repository scripts, AppStream metainfo, and
│                      the unpublished Flatpak and Snap templates
├── scripts/           every build, package, check and CI-local script
├── redist/            the pinned ViGEmBus and HIDMaestro redistributables
├── web/               the dashboard, its locales and the bundled controller
│                      database
├── lib/               vendored cpp-httplib, nlohmann/json, MinGW libsodium
└── vigem/include/     the hand-maintained ViGEm client header subset
```

### Key Design Principles

- `core/` contains no Win32, Winsock, ViGEm, or `httplib` `#include`s, and the
  invariant is enforced literally. Process-wide infrastructure globals
  (config, the log writer, telemetry atomics, the HTTP server handle, sockets)
  live in `src/app/app_state.h`, a separate infra layer, never in `core/`.
- `SessionService` is the sole owner of connection state, serial pool,
  and controller lifecycle, so teardown logic lives in one place.
- Adapters are injected via constructor (dependency injection).
- `main.cpp` is the composition root: it instantiates adapters and
  wires them to the service.

### Where a port belongs

A port exists for what the domain core needs, not for every piece of
infrastructure. `SessionService` needs gamepad, client, and log I/O, so those
are ports (`IGamepadPort` / `IClientPort` / `ILogPort`, and `IScreenNoticePort`
for the one message the screen lane sends down the control lane); `UpdateService` adds
`IUpdaterPort`, and `ControllerDbService` adds `IControllerDbPort`. Configuration is not a port: the core never reads it. The
webserver and `UpdateService` are themselves adapters/infrastructure and touch
`g_configStore` directly. Inverting that behind a
port would add a seam with no domain consumer. (An earlier unused `IConfigPort` /
`ConfigAdapter` pair was removed for exactly this reason.)

A third-party library the core needs is a seam of its own, not a port: the core
declares the shape and `main.cpp` supplies the implementation. HKDF arrives that
way (`SessionService::KeyDeriver`, a `std::function` wired to
`net/session_crypto.h`), and so does the controller-audio codec
(`core/audio/audio_codec.h` declares `IAudioDecoder`/`IAudioEncoder` and a
factory; `adapters/audio/opus_codec.*` implements them over libopus). The core
purity gate is what forces this: `src/core` may include no third-party header,
so anything that links one lives outside it. A null factory is a supported
state — the audio paths still validate, gate and rate-limit, they just have
nowhere to put the samples.

### Pattern: a pure codec, separate from its I/O

Every wire format or derived value is split into a pure, socket-free core
and a thin I/O shell, so the format is unit-testable without a socket or driver:

| Pure core (tested directly)            | I/O shell                          |
|----------------------------------------|------------------------------------|
| `net/mdns_protocol.{h,cpp}` (encode/parse) | `net/mdns_responder.cpp` (multicast loop) |
| `net/inner_dispatch.cpp` (length guards)   | `net/receiver.cpp` (recvfrom loop) |
| `net/discovery_beacon.h` (`buildDiscoveryBeacon`) | `net/discovery.cpp` (broadcast loop) |
| `net/machine_id.h` (`isValidMachineId`)    | `net/machine_id.cpp` (file + RNG)  |
| `vigem_submit_policy.h` (`ds4ExSubmitLanded`) | `vigem.cpp` (`DeviceIoControl`)  |
| `core/ds4_report.h` (DS4 v2 pack/parse/descriptor; shared by two shells) | `platform/macos/mac_hid_gamepad_adapter.cpp` (IOHIDUserDevice), `platform/windows/hidmaestro_adapter.cpp` |
| `platform/windows/hidmaestro_wire.{h,cpp}` (seqlock frames + output ring) | `platform/windows/hidmaestro_adapter.cpp` (mapped sections, doorbells) |
| `platform/windows/hidmaestro_report.h` (per-profile packers + output decode) | `platform/windows/hidmaestro_adapter.cpp` |
| `core/screen/media_wire.{h,cpp}`, `net/media_crypto.{h,cpp}` (the media lane's messages, keys and seals) | `net/screen_sender.cpp`, `net/screen_receiver.cpp`, `net/udp_media_socket.cpp` (UDP `:9880`, shared with Cast via RFC 7983) |
| `core/screen/frame_parity.{h,cpp}` (shard plan, parity rows) | `adapters/screen/gf_kernel.cpp` (the CPU's fastest kernel) |
| `core/cast/cast_message.{h,cpp}`, `platform_messages.{h,cpp}`, `receiver_messages.{h,cpp}`, `cast_session.{h,cpp}` (what is said to a Cast device, and when) | `net/cast_link.cpp` (TLS), `net/cast_visit.cpp` |
| `core/cast/device_auth.{h,cpp}`, `net/cast_certificates.{h,cpp}`, `net/cast_device_auth.{h,cpp}` (a Cast device's proof) | None: `net/cast_visit.cpp` hands over the bytes and the time |
| `core/cast/webrtc_sdp.{h,cpp}`, `stun_wire.{h,cpp}`, `ice_lite.{h,cpp}`, `rtp_packetizer.{h,cpp}`, `rtcp_wire.{h,cpp}`, `cast_feedback.{h,cpp}`, `srtp_math.{h,cpp}` (Cast WebRTC offer/answer, STUN/ICE-lite, H.264/Opus RTP, RTCP feedback, SRTP key/IV/index math) | `net/dtls_transport.cpp` (passive OpenSSL DTLS on `ScreenWorker`), `net/srtp_session.cpp`, `net/screen_sender.cpp`, `net/screen_receiver.cpp` |
| `net/mdns_records.{h,cpp}`, `net/cast_directory.{h,cpp}` (who announces a Cast device, when to ask) | `net/cast_querier.cpp` (multicast sockets) |
| `core/audio/audio_jitter.h` (u16 reorder window, gap/late decisions) | `adapters/audio/opus_codec.cpp` (libopus), `core/mic_worker.cpp` |
| `platform/windows/screen/win_pcm_convert.{h,cpp}` (ITU-R BS.775 downmix, float32 polyphase resampler, 240-frame chunker) | `platform/windows/screen/wasapi_sound.cpp` (WASAPI loopback) |
| `core/screen/win_apps_decision.{h,cpp}` (snapshot offer/running table, Steam localization parser, hysteresis) | `platform/windows/screen/win_apps_port.cpp` (`SetWinEventHook`, registry, process watch) |
| `net/udp_send_batch.h` (equal-size USO run planner) | `net/udp_media_socket.cpp` (`WSASendMsg` USO, System32 `qwave.dll`) |

When adding a wire format, follow this split: put the byte-shaping in a pure
function and give it a `tests/test_*.cpp` suite.

## Testing

`ctest` (driven by `cmake`) is the single entry point; `build-tests.bat` is a
thin wrapper around it. Each pure unit gets its own portable suite under
`tests/` using the in-repo `TEST`/`EXPECT` macros (no external framework).
Domain logic is tested against mock ports (e.g. `MockViGem : IGamepadPort`,
`MockUpdater : IUpdaterPort`), so the core is exercised with zero platform code.
The `httplib` servers' own loops are not unit-tested; their pure cores (above)
are the tested seams, and the routes run on a loopback server.

### Suites by area

Each name is a `tests/test_<name>.cpp` (or `.mm`) registered in `CMakeLists.txt`;
`ctest -N` with the host's preset lists the ones it builds (a suite of one system
builds only there). The list is whole: `scripts/check_architecture_laws.py` (A11)
fails for a suite that is not in it.

| Area | Suites |
|---|---|
| Sessions and the hot path | `session_service`, `session_hot_path`, `session_topology`, `session_collaborators`, `hot_table`, `lock_laws`, `allocation_laws`, `tracked_mutex`, `gamepad_mux`, `receiver`, `udp_receive`, `idle_wakeups`, `input_report`, `pointer_frame`, `unknown_token_log`, `wire_stats`, `bits` |
| Wire and crypto | `secret`, `session_crypto`, `pairing`, `pin_rotation`, `sha256_util`, `byte_order`, `byte_boundaries`, `hex`, `codecs`, `sony_buttons`, `descriptor_json`, `origin_guard`, `protocol7_golden_vectors` |
| The PC's screen | `screen_domain`, `screen_subdomains`, `screen_service`, `screen_collaborators`, `screen_self_check_runner`, `picture_pipeline_supervisor`, `audio_pipeline_supervisor`, `screen_pure_helpers`, `media_reasons`, `routes_screen`, `screen_sign`, `screen_words` |
| Picture and sound on their way | `media_wire`, `media_crypto`, `frame_parity`, `proven_address`, `path_wait`, `send_controller`, `frame_pace`, `stream_life`, `stream_headers`, `picture_link`, `screen_lanes`, `screen_sender`, `screen_hot_threads`, `multistream_fanout`, `udp_send_batch`, `udp_media_socket`, `sound_route` |
| Capture and encoding | `bitstream_vui`, `mac_bitstream`, `mac_pattern`, `mac_sound_resampler`, `mac_screen_ports`, `win_picture_policy`, `win_vpl_lookup`, `win_color_math`, `win_bitstream`, `win_pcm_convert`, `win_d3d11_warp`, `win_capture_encode_unit`, `win_screen_ports`, `linux_picture_policy`, `linux_bitstream`, `linux_pixel_convert`, `linux_screen_runtime` |
| Monitors | `display_strategy_policy`, `display_topology_journal`, `display_rect_mailbox`, `vdisplay_mode_policy`, `vdisplay_recovery`, `vdisplay_wire`, `satdisplay_protocol`, `satdisplay_ring`, `linux_vdisplay_policy`, `linux_vdisplay`, `mac_vdisplay_policy`, `mac_vdisplay` |
| Apps and games | `app_table`, `library_index`, `steam_vdf`, `screen_app_close_reliability`, `win_apps_decision`, `linux_apps_policy`, `protocol7_steamos` |
| GameStream | `gamestream_trust_store`, `gamestream_pairing`, `gamestream_http`, `gamestream_rtsp`, `gamestream_media`, `gamestream_control`, `gamestream_adapter` |
| Cast devices | `cast_message`, `cast_auth_messages`, `cast_certificates`, `cast_device_auth`, `cast_platform_messages`, `cast_receiver_messages`, `cast_session`, `cast_session_supervisor`, `mdns_records`, `cast_directory`, `cast_roster`, `socket_wait`, `cast_querier`, `cast_search`, `cast_link`, `cast_visit`, `cast_control`, `cast_development`, `cast_host`, `screen_cast`, `webrtc_sdp`, `stun_ice`, `rtp_packetizer`, `rtcp_wire`, `sctp_codec`, `cast_feedback`, `dtls_transport`, `srtp`, `cast_media` |
| Discovery and identity | `mdns_protocol`, `mdns_rejoin`, `discovery`, `machine_id`, `tls`, `network_info`, `ipv4_util`, `net_compat`, `single_instance` |
| Routes and the dashboard | `routes_client`, `routes_admin`, `catalog`, `status_json`, `event_stream`, `event_broadcaster`, `dashboard_contract`, `debug_ui_contract`, `update_ui_contract`, `web_tokens_contract`, `httplib_idle` |
| Configuration, Satellite's own files and logging | `config_json`, `config_io`, `config_store`, `config_patch`, `config_effects`, `own_file_policy`, `own_files`, `journal_file`, `file_notice`, `patient_start`, `json`, `atomic_file`, `xdg_base_dir`, `log_queue`, `log_ring`, `log_writer`, `crash_reporting` |
| Controller database and diagnostics | `controller_db`, `controller_db_adapter`, `controller_db_service`, `controller_db_future`, `controller_activity`, `connection_diagnostics`, `diagnostics_bundle`, `firewall_status` |
| Updater | `update_service`, `github_release`, `semver`, `linux_upgrade_commands`, `package_format` |
| Controller audio | `audio_resampler`, `audio_jitter`, `audio_mix_matrix`, `polyphase_resampler`, `audio_guard_worker`, `audio_default_guard`, `opus_codec`, `haptic_envelope`, `client_adapter` |
| Backends | `backend_registry`, `backend_probe_cache`, `vigem_adapter`, `hidmaestro_adapter`, `hidmaestro_helper_client`, `hidmaestro_report`, `hidmaestro_version`, `hidmaestro_wire`, `hidmaestro_audio_wire`, `hidmaestro_device_watch`, `driver_inf`, `driver_install`, `windows_devnode_probe`, `macos_ds4_report`, `mac_hid_lockfree`, `mac_hid_smoke`, `uinput_smoke` |
| Platforms | `windows_platform`, `win_registry`, `autostart_policy`, `run_entry`, `autostart_entry`, `linux_platform`, `macos_platform`, `tray_indicator`, `tray_status` |
| Tools | `pause_detector` |
| The tests themselves | `hermetic`, `hermetic_refusals`, `watch`, `stuck_on_purpose` |

The PowerShell suites `tests/test_fetch_redist.ps1` and
`tests/test_measurements_report.ps1`, and the helper's xunit suite under
`helper/hidmaestro-core.tests/`, run on the Windows lanes.

## Data Model

### Connection vs. Controller (Device)

Connections and controllers are separate concepts:

- A connection is a network session between a paired client and the
  server, keyed on `deviceId` and stable across reconnects: a re-PUT
  rotates the token/salt/session-key in place, and the row (and its pads)
  never churns. It carries a stable `connectionId`, the per-session key, the
  reconcile `epoch`, and the host-feature grants. Zero-controller sessions
  are valid.
- A controller (slot) is an individual virtual gamepad plugged into the
  backend. Slots are declared via `ControllerDescriptor`s in the session PUT
  (or the standalone controller PUT/DELETE); the service converges the
  backend to the declared set and reports per-slot apply results. UDP never
  mutates this set.

```cpp
// core/types.h: pure data, no platform dependencies (abridged)
struct Controller {
    uint8_t  index    = 0;       // 0-based within connection
    uint32_t serialNo = 0;       // backend serial (1-16), 0 = not plugged
    bool     active   = false;
    uint8_t  controllerType;     // device family actually plugged
    uint16_t caps;               // CAP_* word from the descriptor
    uint8_t  touchpadMode;       // per-slot routing (client-owned)
};

struct Connection {
    std::string connectionId;    // stable across reconnects
    uint32_t    token = 0;       // rotates on every session PUT
    std::string deviceId;
    std::string deviceName;
    HotSlot*    hot = nullptr;   // the receive thread's view (core/hot_table.h)
    int         slot = -1;       // index of `hot` in the service's hot table
    std::string clientIP;        // the address the PUT came from
    uint8_t     sessionKey[32];  // HKDF(pairingKey, salt, token); senders' copy
    uint8_t     sessionSalt[8];
    uint16_t    epoch = 0;       // bumps on every applied-topology change
    std::chrono::steady_clock::time_point graceUntil; // REST-open liveness grace
    std::array<Controller, 16> controllers;
    bool mouseControlGranted = false;
    bool screenRequested = false; // only ever at protocol 6 or later
    ScreenGrant screen;           // granted, or the reason it is not
};
```

What the gamepad path needs per datagram is not in `Connection`: the
replay counter, the last-packet time and the client's address live in
the session's `HotSlot`, next to a published copy of the token, the key
and one word per controller (see "Thread Safety"). The dashboard shows
the slot's address once a datagram has taught it one, and the PUT's
address until then.

### State Ownership

All connection and controller state is owned by `SessionService`: the
cold state behind a mutex, with topology changes serialized by a
second one; the per-session and per-pad state every datagram reads, in a
fixed table of slots that the cold path publishes; and the state each
thread that runs the streams keeps for itself, the receive thread's
stream caches, the pointer thread's pointer state, the mic worker's
decoders and each backend audio worker's outbound lanes (see "Thread
Safety"). There are no global connection maps or
serial arrays. The remaining globals are:

- `g_configStore`: application configuration, published as immutable
  snapshots (see "Configuration")
- Atomic telemetry counters (`g_packetCount`, `g_submitOk`, etc.)
- `satellite::g_wire` (`app/wire_stats.h`): per-message wire counters, all
  incremented off the gamepad hot path (see "Hot-path discipline")
- The log writer (`logWriter()`): its queue, its recent ring and the file
  it writes (see "Logging Infrastructure")
- Win32 plumbing (`g_hwnd`, `g_httpServer`, `g_appRunning`)

## Receiver Thread (Inbound UDP Adapter)

`receiver.cpp` is a thin infrastructure layer that owns the UDP socket
and runs a `recvfrom` loop. It delegates all business logic to
`SessionService`.

### Why UDP?

TCP's reliability guarantees cause head-of-line blocking: if one packet is
lost, every later packet waits until it is retransmitted. For controller
input only the latest state matters, so a lost packet is better than a late
one. A picture is the same: the media lane covers a loss with parity, sends a
piece again only while it can still arrive in time, and goes on with the next
picture otherwise. Moonlight, Parsec and Steam Remote Play make the same choice.

### Packet Processing Pipeline

```
recvfrom()
  │
  ├─ n < 28 → drop (too small for header+inner+tag) [g_wire.rxRunt]
  │
  ├─ Extract token (bytes 0-3), counter (bytes 4-7)
  │  └─ svc.getDecryptInfo(token) → not found, or mid-change → drop [g_wire.rxUnknownToken]
  │  └─ counter <= lastCounter → drop (replay) [g_replayDrop]
  │
  ├─ Decrypt (ChaCha20-Poly1305)
  │  └─ Fail → drop [g_decryptFail]
  │
  ├─ svc.updatePostDecrypt(token, counter, ip, port)
  │
  ├─ Parse inner message: type (2B) + length (2B) + payload
  │
  ├─ 0x0001 → svc.handleGamepadDataAndUpdate(...)   (fused hot path)
  ├─ 0x0002 → svc.handleHeartbeat(token)            (enriched ack out)
  ├─ 0x000A/B/C → motion / battery / touchpad streams
  └─ unknown (incl. the deleted registration opcodes) → drop
```

Topology mutation is REST-only (see `contract.md`); the registration
opcodes 0x0004/0x0005/0x0008/0x000E no longer exist, so a spoofed or
stale datagram can never plug, unplug, or retype a controller.

Unknown-token drops are the one rejection that also reaches the log.
The maintenance thread feeds the counter and the last sender into
`core/unknown_token_log.h` once a second, which yields one line when a
stretch of such datagrams begins (with the sender's address) and one when
it has been quiet for the reaper's horizon (with how many were dropped).
A dish still sending to a session from before a Satellite restart, or to
one the reaper removed, therefore shows up in the log and not only on the
diagnostics page. A session whose own topology changes lands here too, for
a moment (see "A session during its own change"), so a stretch can open
and close around a PUT.

### Hot-path discipline

The gamepad packet path runs at controller-polling rate, so the receive
loop is kept allocation-free and takes no lock. If you touch
`receiver.cpp`, `core/hot_table.h` or the `SessionService` hot functions,
preserve:

- No heap on the hot path. `recvfrom` writes into a stack buffer, and
  decryption runs in place (`ciphertext == plaintext`, relying on
  libsodium's overlapping src/dst support), so the plaintext reuses the
  ciphertext bytes minus the 16-byte tag.
- No lock for gamepad packets, and no atomic read-modify-write inside
  `SessionService` (the receiver's own telemetry counters are the only
  ones on the path). `getDecryptInfo` and `handleGamepadDataAndUpdate`
  read the session's slot in the hot table, never `connections_`, so a
  gamepad frame does not touch `mtx_` whatever the cold path is doing.
  Per frame that is a
  scan of the packed tokens, two seqlock reads of a few words, two plain
  stores to the receive epoch, two to the slot (counter and time), one
  relaxed load and store to the serial's input count (`inputFrames_`,
  which the connection diagnostics read; not a read-modify-write, since
  the receive thread is its only writer), and the submit. On ViGEm, HIDMaestro and uinput the submit takes no
  adapter-wide mutex either (see "Backend locking"); HIDMaestro's takes
  its slot's input flag, one uncontended test-and-set unless the idle
  re-publish is writing that slot. The receive side runs no fence on
  Windows or Linux: the cold side pays for the barrier instead (see
  "Grace"). Where no process barrier is injected (macOS, every test, the
  bench) the receive thread runs one full fence per frame.
- One receive thread. `getDecryptInfo`, `handleGamepadDataAndUpdate`,
  `handleGamepadData`, `updatePostDecryptV4`, `updatePostDecrypt` and the
  handlers the cold dispatch calls (`handleHeartbeat`, `handleMotionData`,
  `handleBatteryUpdate`, `handleTouchpadData`, `handleMicAudio`) may be
  called by exactly one thread: the receive epoch, the slot fields that
  thread owns and its pad state have a single writer, and the pointer
  and mic rings a single producer. In production that thread is the
  receiver; a test plays it.
- A refused frame is dropped, never retried. A failed seqlock read means
  the session is changing under the frame; the call returns false and
  the receiver counts the drop like any other. Nothing on the frame path
  spins or waits.
- No per-packet string work. The sender's IPv4 address and port are
  packed into one 64-bit word and stored only when they change; the
  dashboard formats the string when it asks, once a second, under the
  cold lock.
- Lock-free loop telemetry. `g_maxLoopUs` uses a thread-local
  high-water-mark so the atomic CAS loop is skipped on the ~99% of
  packets below the running per-second peak. Because that mark never
  resets, a reader that zeroes `g_maxLoopUs` only sees it rise again on a
  new all-time record; `/api/debug` folds each windowed read into
  `g_wire.peakLoopUs` and reports that as the true peak.
- No new counters on the accepted-packet path. The per-message counters in
  `app/wire_stats.h` are incremented only in the receiver's rejection
  branches and in its cold (non-gamepad) dispatch branch, in
  `ClientAdapter::sealAndSend` (no outbound message is reachable from the
  gamepad path), and in the audio paths, which run at 50 Hz per
  controller on the mic worker and the backend's audio workers.

The conceptual pipeline above lists `getDecryptInfo` /
`updatePostDecrypt` / `handleGamepadData` as distinct steps; on the
gamepad hot path the last two are the single fused call, and every other
message records its datagram through `updatePostDecryptV4` before it is
dispatched. Those other messages (motion, touchpad, battery, mic audio,
the heartbeat) take no lock either: each handler reads what the topology
commit published for the pad and its session, through the same seqlock
and inside the same epoch, and either finishes there or hands the frame
to the thread that owns the rest of its work (see "Threads and what they
own").

### Reaper

Runs once per second via `svc.reapTimedOut()`. Teardown logic is
inside SessionService, not in the receiver. Every 100 ms tick of the same
thread also runs `svc.recheckDrivers()`, which lets a backend read again
what it checked at plug (see "The version contract"), and then vacates
every pad the backend has lost for good (`IGamepadPort::lostSerials`, see
"The device watch"), a topology change that takes `topoMtx_` with
`try_lock` as the reaper does and reads the list under it.

## HTTP Threads (Inbound HTTP Adapters)

`webserver.cpp` runs two servers, the loopback admin UI (9877) and the
HTTPS client API (9443), both calling into SessionService. No connection
or controller state is managed here. Route semantics, auth (`hmacProof`),
and body shapes are specified in [`contract.md`](contract.md); the notes
below are server-internal.

### PUT /api/connections (client API)

1. `clientAuthed()`: resolve the paired device by `X-Device-Id`, COPY the
   `PairedDevice` by value out of the current config snapshot, verify
   `X-Hmac-Proof` against the pairing key
2. Parse the full descriptor set (`core/json.h`, nlohmann/json)
3. `svc.upsertSession(...)`: converges topology, rotates token/salt/key,
   derives the session key via the injected HKDF, returns applied state.
   New pads are plugged first, the rotation and the new topology are
   published together, and retired pads are unplugged last, so the old
   token's pads keep working until the PUT publishes (see "Topology
   changes")
4. Serialize per-controller results + host-feature grants

The session upsert succeeds independently of ViGEm. Per-controller
failures (`backendUnavailable`, `noSlots`, …) ride in the response body;
partial success is normal, not an HTTP error. The one refusal is the
session cap: with every hot-table slot taken, a device without a session
gets 503 `{"error":"tooManySessions"}` (see "Session cap").

### DELETE /api/connections/:id

Client API: authed, scoped to the caller's own session, no close-notify.
Admin API kick: `svc.closeSessionById(..., CLOSE_REASON_KICKED, notify)`
sends the encrypted 0x000F before teardown.

### GET /api/connections (admin)

`svc.getConnectionsSnapshot()` returns a thread-safe copy of all
connections, controllers (with adapter-truth `pluggedIn`), and backend
status, so the caller needs no locking.

### GET /api/events (admin)

The dashboard's stream used to build its snapshot on its own pool thread,
once a second per open tab, and each build took `service.state` and a config
snapshot. `EventBroadcaster` (`core/event_broadcaster.h`) now builds the tick
once a second on one thread with the Background role, holding no lock, and
publishes it as an immutable frame under a generation number. A stream
(`net/event_stream.cpp`) waits on its subscription for a generation newer than
the one it last wrote and writes the shared frame, so a stream held up by a
slow client wakes to the latest frame and skips the ones it missed, and the
broadcaster never waits for a stream. The thread runs only while a stream is
attached: the first stream after an idle spell waits for a fresh build rather
than being handed the last one, and a stream that joins mid-flow is handed the
current frame at once. At most 8 streams run at once; a ninth `GET` gets 503
`{"error":"too many event streams"}`, which the dashboard answers by retrying
after 2 s. The broadcaster's one lock, `events.broadcast`, guards the frame and
the count and nests with nothing. The route also replaces the server's task
queue, so that the server stopping closes the broadcaster and wakes every
waiting stream; `listen` would otherwise wait for streams that have no reason
to end.

### Idle wakeups and bounded HTTP pools

When Satellite sits idle in the system tray with zero active controllers,
every long-lived thread obeys an event-driven near-0 Hz idle discipline:

- **UDP receiver (`net/receiver.cpp`)**: blocks indefinitely in `recvfrom` on
  both Windows and POSIX (no `SO_RCVTIMEO` spin) and wakes immediately on
  shutdown via `ReceiveWake` (`net/receive_wake.cpp`).
- **Windows system timer (`platform/windows/main.cpp`)**: `timeBeginPeriod(1)`
  is acquired dynamically via an RAII guard only while at least one virtual pad
  is active (`0 -> >0`) and released immediately when the last pad unplugs
  (`>0 -> 0`), keeping the host OS timer at its default tick while idle.
- **Maintenance thread (`net/receiver.cpp`)**: sleeps indefinitely on a
  counting semaphore (`wakeMaintenance()`) when zero sessions exist and no
  unknown-token burst is active, waking immediately on session creation or
  shutdown.
- **Log writer (`core/log_writer.cpp`)**: when the queue is empty and flushed,
  blocks until the next local midnight rotation boundary and wakes immediately
  on log submission, flush, or stop.
- **Legacy discovery beacon (`net/discovery.cpp`)**: waits indefinitely on a
  condition variable when disabled (0 Hz), or sleeps in a single 2 s `wait_for`
  when enabled, woken immediately via `wakeDiscovery()` on config toggle or
  shutdown.
- **mDNS responder (`net/mdns_responder.cpp`, `net/datagram_receiver.cpp`)**:
  waits on socket + wake-pipe/event with timeout set to the next 30 s rejoin
  deadline (~0.03 Hz idle), caching the resolved local IPv4 until rejoin or
  network change.
- **The screen's threads (`net/screen_sender.cpp`, `net/screen_receiver.cpp`,
  `app/screen_service.cpp`)**: with no stream the send thread and the worker
  block with no time limit and the receive thread blocks in the socket. While
  the screen is not allowed or not supported the port is closed and the two lane
  threads do not run.
- **The Cast sender (`adapters/cast/cast_control.cpp`)**: has no thread before the
  first question for TVs. A few seconds after the last one, with no picture on a
  TV, it closes its sockets and blocks with no time limit.
- **Network-change watchers (`platform/windows/main.cpp`,
  `platform/linux/main.cpp`)**: block indefinitely on `[ov.hEvent, stopEvent]`
  (`WaitForMultipleObjects(..., INFINITE)`) on Windows and
  `[netlinkFd, wakePipe]` (`poll(..., -1)`) on Linux (0 Hz idle).
- **Native system trays (`platform/*/tray*`)**: driven by state-change
  notifications (`ConfigStore`, `SessionService`, `ScreenService`,
  `UpdateService`, pairing,
  listening state, and Windows `WM_SETTINGCHANGE`), with zero periodic timers
  while idle (a temporary 2 s countdown timer runs only while a pairing prompt
  is actively pending).
- **HTTP servers (`net/webserver.cpp`, `net/event_stream.cpp`, `CMakeLists.txt`)**:
  on Windows, `CPPHTTPLIB_IDLE_INTERVAL_SECOND=0` /
  `CPPHTTPLIB_IDLE_INTERVAL_USECOND=500000` sets a 500 ms (2 Hz) safety bound
  on `select` — 5× quieter than the prior 100 ms interval while staying strictly
  inside the 1 s shutdown budget even when `closesocket()` does not interrupt
  `WSAPoll`; off Windows, the default 0 uses a blocking `accept`. Both servers
  install bounded thread pools
  (`ADMIN_HTTP_BASE_THREADS=2..ADMIN_HTTP_MAX_THREADS=16` on admin;
  `CLIENT_HTTP_BASE_THREADS=1..CLIENT_HTTP_MAX_THREADS=8` on client) so idle
  thread count and virtual stack reservation stay minimal while bursting cleanly
  for concurrent SSE streams and API traffic.
- **Windows backend probe cache (`core/backend_probe_cache.h`,
  `platform/windows/gamepad_backend.cpp`)**: caches `SetupDi` + `ViGEmBus`
  probe results for 15 s (`TimedProbeCache`) and invalidates explicitly on
  `WM_DEVICECHANGE`, backend open/plug/unplug failure, driver install, or
  `/api/backend/status?refresh=1`, eliminating 1–3 Hz kernel driver scans while
  the dashboard is open.

`tests/test_httplib_idle.cpp`, `tests/test_idle_wakeups.cpp`,
`tests/test_log_writer.cpp`, `tests/test_backend_probe_cache.cpp`, and
`tests/test_event_stream.cpp` enforce these invariants.

## Thread Safety

[`threading.md`](threading.md) gives the history of this design, release by
release, and the threads, locks and lock laws as one reference, and says how
each is measured and enforced.

Two kinds of thread reach `SessionService`. The stream threads take no
service lock: the receive thread handles every message, the frame path
described under "Hot-path discipline" and the cold dispatch alike, and
hands what it cannot finish in place to a pointer thread and a mic
worker, and the backend's audio workers encode and send controller audio
the same way, taking `mtx_` only to mix a haptic window into rumble.
Everything else is the cold path: the HTTP threads (PUT, DELETE,
snapshots), the dashboard broadcaster (the snapshot its event streams
share), the maintenance thread (rumble tick, reaper) and backend
callbacks. The cold path's state lock is a mutex (`mtx_`), which owns
`connections_`, the serial pool and every controller field; a second one
(`topoMtx_`) serializes topology changes from start to finish. The two
kinds share state only through the hot table and the rings and queues
below, and no cold operation holds `mtx_` while Plug and Play runs (see
"Topology changes").

### Threads and what they own

Outside what the cold path changes under `mtx_` (its own state and what
it publishes) and the senders' gate, every piece of mutable state has
exactly one thread that writes it.

| Thread | Owns | Takes |
| --- | --- | --- |
| Receive (`receiver.cpp`, or a test) | The receive-owned slot fields (see "The hot table"), and the receive pad state: per serial, the stream caches the dashboard shows and the mic rate window; per slot, the mic drop-log flags (see "Receive-owned pad state"). It is the only producer of the pointer and mic rings, and it sends the heartbeat ack and, for a heartbeat that names another screen epoch, the screen state notice. | No lock |
| Pointer (`core/pointer_worker.cpp`) | All pointer state: per serial, the held buttons, the last touchpad sample and the sub-pixel remainder; per session, the refusal run and its log lines; and the retry a refused injection leaves. It is the only caller of `submitRelativeMouse`. | No lock |
| Mic (`core/mic_worker.cpp`) | Per serial, the reorder window and the Opus decoder, with its FEC and concealment; per session, the missing-endpoint log line. It is the only caller of `submitMicAudioPcm`. | No lock |
| Screen send, screen receive, screen worker | See "Screen", "Who owns what". | No lock for the two lane threads; `screen.state` for the worker |
| Cast control | The search for Cast devices and the links to them (see "The Cast sender"). | `cast.control`, to take a message or leave a report |
| Backend audio workers (HIDMaestro's speaker and haptic drains, one per pad and lane) | Per serial and lane, the outbound lane: its encoder, its partial window and its `seq` (`speakerLanes_`, `hapticLanes_`). | `mtx_`, only to mix a haptic window into rumble |
| Cold: HTTP, maintenance, backend callbacks, the dashboard broadcaster | The cold state, under `mtx_`; topology changes, under `topoMtx_`. | `topoMtx_`, `mtx_` |

The receive thread reaches the pointer thread through a single-producer
ring of mouse-mode touchpad frames, and the mic worker through a
single-producer ring of the mic packets its gate accepted; a full ring
drops the frame, as the network would. A topology change posts the
pointer thread a release for the buttons a departing pad held, and the
maintenance tick posts it the retry, through a bounded multi-producer
queue (`core/mpsc_queue.h`, the log queue's queue made a template); a
poster that finds it full yields until there is room, so neither command
is lost. Each worker sleeps on a counting semaphore that a producer
releases only after it sees the worker asleep (`core/worker_wake.h`), so a
busy stream costs its producer one load per frame and no system call.
The pointer thread takes the commands queued ahead of a frame before the
frame.

### The hot table

`core/hot_table.h` holds `MAX_SESSIONS` (32) fixed slots and a packed
array of their tokens. A session takes a slot at its first PUT and keeps
it, across re-PUTs, until teardown. The receive thread finds a token by
scanning the packed array (128 bytes, two cache lines) and never touches
a `Connection`. Each `HotSlot` is three parts, each starting on a cache
line of its own, so the stores the receive thread makes every frame
never share a line with the published fields it reads, and the senders'
gate never shares one with either.

Published: written only by the cold path, under `mtx_`, inside a seqlock
write; read by the receive thread and the workers.

| Field | Meaning |
| --- | --- |
| `gen` | Seqlock generation: even is stable, odd is being changed. |
| `token` | The session's current token; 0 in a free slot. |
| `keyEpoch` | Bumps on every key or token change (allocation, re-PUT), never on a topology-only change. |
| `key[4]` | The 32-byte session key, as four words. |
| `ctrl[16]` | One word per controller index: bit 31 is active, the low 8 bits the backend serial. |
| `padInfo[16]` | Per controller index: the caps word (bits 0-15), the controller type (16-23) and the touchpad mode (24-31). |
| `padGen[16]` | Per controller index: the pad's plug generation (see "Receive-owned pad state"). |
| `padStamp[16]` | Per controller index: the pointer stamp, renewed whenever the pad's held buttons must be let go (see "The rest of the cold path"). |
| `session` | The session's topology epoch (bits 0-15), its mouse grant (bit 16), whether it settled at protocol 5 or later (bit 17) and its screen grant (bit 18). |
| `row` | The number the session's row took when it was created, kept across re-PUTs, so a worker's per-session state can tell the next session in the slot from this one. |
| `name[16]`, `nameLength` | The device name, cut at 128 bytes on a UTF-8 boundary, for the lines the workers log. |

Two published values are not per slot. `padOwners` holds, per backend
serial, the slot and controller index of the pad it belongs to (0 when
none); the commit rewrites a session's entries inside that session's
seqlock write, and the audio workers read it to find a serial's session.
A serial's owner word is only a hint: a reader goes on to read that slot
under its seqlock and accepts the owner only if the pad there still holds
the serial. The count of active pads across every session is an atomic
the commit adjusts under `mtx_`, and the heartbeat ack reports it.

Receive-owned: written by the receive thread, read by the cold path with
acquire loads.

| Field | Meaning |
| --- | --- |
| `replayKeyEpoch` | The `keyEpoch` the replay state belongs to. Equal to `keyEpoch` once the current key has carried a datagram; until then `getDecryptInfo` reports no counter seen. |
| `lastCounter` | The last accepted counter under that key. |
| `lastPacketTicks` | `steady_clock` time of the last authenticated datagram, for link state and the reaper. |
| `clientAddr` | The last datagram's IPv4 address (network order) shifted left 16 and or'ed with its port. 0 is unknown, and a send to it counts as unroutable. |
| `feedbackPending` | Set by the first datagram under a key; the maintenance tick takes it (see "First datagram"). |
| `txCounter` | The server-to-client nonce counter. A sender claims the next one while it holds the send gate; a new key resets it, so the first send under it goes out as counter 1. |

Send gate: taken by every sender to the session (see "Sending").

| Field | Meaning |
| --- | --- |
| `txGate` | Held by one sender at a time, from claiming a counter to its `sendto`, so the session's datagrams leave in counter order. |
| `txDeferredAck` | A heartbeat ack the receive thread left because the gate was taken: the ack's six bytes and a present bit (bit 63). Whoever holds the gate sends it before letting go. |
| `txDeferredScreen` | The same for a screen state notice: the epoch and a present bit (bit 63). It goes out after the ack, and a newer epoch replaces one still waiting. |

### Seqlock

A cold write, with `mtx_` held:

```cpp
gen.fetch_add(1, std::memory_order_acq_rel);         // odd: readers refuse the slot
std::atomic_thread_fence(std::memory_order_release);
/* relaxed stores to the published fields */
gen.fetch_add(1, std::memory_order_release);          // even: the new state, whole
```

A read, on the receive thread or a worker:

```cpp
g1 = gen.load(std::memory_order_acquire);             // odd: refuse
/* relaxed loads of the fields this call needs */
std::atomic_thread_fence(std::memory_order_acquire);
g2 = gen.load(std::memory_order_relaxed);             // g1 != g2: refuse
/* and the loaded token must be the token looked up */
```

A refused read drops the frame. The receive thread never retries, so no
writer can starve it and it can never spin; a worker that retries a read
(a lane's endpoint, a device name for a log line) yields between tries
and gives up after a bounded number. The release fence after the opening
increment is what keeps a reader that loaded a new field from also
loading the old even generation; the increment alone does not order the
stores that follow it on every architecture.

### Grace

A frame can pass its seqlock read just before a cold operation opens a
write, then spend 15 µs in `submitReport` on a serial that operation is
about to unplug. The receive epoch (`RxEpoch`) closes that window. The
receive thread brackets every call that may submit or record a datagram:

```cpp
enter(): epoch = e + 1 (odd, release); compiler barrier; full fence only if no barrier was injected
exit():  compiler barrier; epoch = e + 2 (even, release)
```

and every cold write waits for it straight after making the generation
odd:

```cpp
waitQuiescent(): process barrier (or a full fence); e = epoch (acquire);
                 if e is odd, yield until epoch != e
```

It is Dekker's pattern. The cold side stores the odd generation and then
loads the epoch; the receive side stores the odd epoch and then loads
the generation. With a full barrier between each side's store and load,
at least one sees the other: either the cold side sees the frame in
progress and waits for it to leave, or the frame sees the odd generation
and refuses itself. Waiting for the epoch to change rather than to turn
even means a steady stream of frames cannot starve the wait. The enter
store is a release so that a cold thread that next sees a later frame's
entry still synchronizes with the earlier frame's exit.

The barrier is asymmetric because the two sides run at very different
rates: the receive thread enters thousands of times a second, the cold
side waits a few times a minute. `FlushProcessWriteBuffers` (Windows)
and `membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` (Linux, registered at
startup) interrupt every processor running a thread of the process and
drain its store buffer, which makes the receive thread's plain epoch
store as good as fenced at the one moment the cold side needs it, so
the receive side gets by with a compiler barrier. The platform mains pass
the function as the last `SessionService` constructor argument
(`ProcessBarrierFn`, from `platform/windows/process_barrier.h` and
`platform/linux/process_barrier.h`); core includes neither header. Where
none is passed (macOS, a kernel that refuses the membarrier
registration, every test, the bench) the receive thread pays one full
fence per frame instead.

The receive thread is one participant of several. The mic worker
brackets each submit to the backend, and each serial's speaker lane and
haptic lane bracket each send, with an epoch of their own
(`enter(participant)`, `exit(participant)`, each epoch on a cache line of
its own: `RX_MIC_PARTICIPANT`, then two per serial,
`rxAudioParticipant(serial, lane)`), and `waitQuiescent` waits out every
participant after the one barrier. So the publish ahead of an unplug,
or a re-key, waits for a mic submit to that pad, or an audio send under
the old key, already in flight, and one that starts after the write
began reads the odd generation and backs off: the mic worker drops what
is left of the packet, and an audio lane leaves its bracket, yields and
reads again, a bounded number of times, before it drops the window.
Inside its bracket neither waits for anything but, for an audio send,
the send gate, which its holder keeps for one `sendto` at a time.

### Receive-owned pad state

Besides its slot fields, the receive thread keeps, per backend serial, an
`RxPad` (the last motion, battery and touchpad sample and whether the
backend took each, which the dashboard shows, and the mic rate window)
and, per slot, an `RxSession` (one bit per mic drop cause, so each cause
is logged once per session key). Nothing else writes them. The dashboard
snapshot reads an `RxPad` through a seqlock of its own (`seq`, with the
receive thread its one writer).

The generation rule. Every plug and replug gives its pad a new plug
generation (`Controller::plugGen`, never 0), which the commit publishes
in `padGen`. Everything kept per pad outside the cold state is tagged with
the generation it was recorded under: the receive thread's `RxPad`, the
mic worker's window and decoder, and each audio lane. An owner that reads
a different generation for the pad than its tag starts that state over
before it uses it, so nothing recorded for a pad that was unplugged, or
whose serial moved to another session, reaches the next pad on that
serial, and the cold path never reaches into another thread's state to
clear it. The touchpad cache also carries the touchpad mode and the
session's key epoch it was recorded under, and a change of either starts
it over, as a mode change or a re-key always did; the snapshot shows
nothing for state whose generation is not the pad's current one. The
pointer thread keys its per-serial state to the pad's pointer stamp
instead, which every new generation also renews (see "The rest of the
cold path"), and the mic worker frees the decoder of a pad that is gone
the next time it runs out of packets.

### Sending

Every datagram Satellite sends to a session goes through
`ClientAdapter`, sealed with the session key and a counter from the
slot's `txCounter`, and the client drops any counter at or below the last
one it accepted. Senders run on several threads at once (the cold path
under `mtx_`, the receive thread for the heartbeat ack, the audio
workers), so a sender holds the slot's send gate from claiming its
counter to its `sendto`, and the session's datagrams leave in counter
order. A sender that finds the gate taken yields until it is free, except
the receive thread: it stores the ack in `txDeferredAck` and moves on, and
the holder sends that ack before it releases the gate. A screen state
notice always takes that way (`txDeferredScreen`), whoever sends it.

The cold path sends from the `Connection` under `mtx_`. The receive thread
and the audio workers send from a `SessionEndpoint`: the token, the key
and the slot, read from the slot under its seqlock inside their grace
bracket, so a re-key or a close never overlaps a send under the key it
retires, and the counter a new key resets is never reused under the old
one. An audio worker finds the slot through `padOwners` and sends only
while the pad there still holds its serial under the generation its lane
was built for.

### The rules

- Exactly one thread calls the receive functions (see "Hot-path
  discipline"), and every worker's state has the one owner "Threads and
  what they own" names.
- Cold code never touches a published field outside a seqlock write, and
  every seqlock write starts with the grace wait.
- Cold code never writes a receive-owned field, with one exception and
  two hand-offs. The exception: a new key (allocation or re-PUT) re-seeds
  `clientAddr` to 0, `lastPacketTicks` to the PUT, `feedbackPending` and
  `txCounter`, inside the seqlock write, after the grace wait, where no
  frame can be writing them. That is what makes a send before the new
  key's first datagram unroutable, as the address the old token learned
  is no longer valid, and what keeps a fresh session from inheriting its
  slot's previous liveness. The hand-offs: senders claim `txCounter`
  under the send gate, and the maintenance tick takes `feedbackPending`
  with an exchange. (The test seam `backdateForTest` also writes
  `lastPacketTicks`, standing in for a receive thread that went quiet.)
- Cold code never writes the receive pad state or a worker's state. It
  changes what it publishes (a pad's generation, its pointer stamp, the
  session's key epoch or row), and the owner starts its own state over
  when it next reads the change; the one message the cold path sends a
  worker is a command on the pointer thread's queue.
- The receive thread writes a slot only after a successful read and
  inside its bracket, so a datagram that arrives mid-change is never
  recorded into the slot's next owner. `getDecryptInfo` writes nothing
  and needs no bracket.
- Every operation that changes a slot's published fields or a serial's
  owner keeps one order: plug what is new, publish in one seqlock write
  under `mtx_` (open the write, wait for grace, store the new published
  fields, close the write), then unplug what was retired (see "Topology
  changes"). No backend work happens inside a write. A PUT stores the
  session's packed token last, once the write has closed (a re-PUT
  replaces the old token there); a session being torn down has its
  packed token cleared first, before the write opens.

### Topology changes

Eight operations change topology: `upsertSession`, `applyController`,
`removeController`, `closeSessionById`, `closeSessionsForDevice`,
`closeAllSessions`, `reapTimedOut` and `vacateLostPads`, the maintenance
tick's for a pad the backend lost. Each holds `topoMtx_` from start
to finish, so they run one at a time, and `topoMtx_` is the only lock any
of them holds across `ensureBusOpen`, `closeBus`, `pluginDevice`,
`pluginDevicePreferring` or `unplugDevice`. `mtx_` stays the state lock
and is held only for short sections between those calls: never across a
backend lifecycle call, a thread join, a sleep or a wait, with one
exception, the grace wait inside a publish, which lasts at most one
in-flight frame, mic submit or audio send, because none of them
blocks. The lock order is `topoMtx_`, then `mtx_`; nothing acquires
`topoMtx_` while holding `mtx_`. Nothing else takes `topoMtx_` at all:
not the receive thread, not a backend callback, not a snapshot or a
view, not the rumble or the idle-input tick. The reaper and the vacate of
lost pads take it with `try_lock` and do nothing on a tick when another
topology change is running, so the maintenance thread never waits behind a
plug; the session goes a second later, and the lost pad a tick later.

Each operation runs in the same phases, in read-copy-update order: build
the new state where no reader can see it, publish it in one step, wait
until no reader can still be using the old state, and only then reclaim
what it retired. A plug therefore never touches a serial a reader can
reach, and an unplug never touches one a reader might still be using.

1. Plan, under `mtx_`. Validate the request and its owner, dedup the
   descriptors, and decide for every controller index whether its pad is
   kept, updated in place, added, replugged or removed. Serials for adds
   and replugs are allocated here, a first PUT reserves its hot slot (the
   session cap and `tooManySessions` are decided before anything is
   plugged), and a PUT mints its token, salt and key.
2. Plug, under `topoMtx_` only. Open the bus if the plan plugs anything,
   then plug every new serial. No other thread can reach these serials
   yet: the cold state does not name them and the hot table does not
   publish them.
3. Commit and publish, in one hold of `mtx_`. Apply the outcomes to the
   cold state: a failed add releases its serial and reports
   `pluginFailed`, a failed replug releases the new serial, leaves the old
   pad untouched and reports `replugFailed`, the epoch bumps, a PUT sends
   the close-notify to the old token and re-keys the row, and every pad
   that leaves posts the pointer thread a release for the buttons it held.
   Then one seqlock write publishes the slot: begin, grace wait, the
   receive-owned reset if the key rotated, the stores (the serials' owners
   among them), end. From here no thread can reach a serial the change
   retired: the receive thread, the mic worker and the audio lanes because
   of the grace wait, and the cold path because it reads the cold state
   under `mtx_`.
4. Unplug, under `topoMtx_` only: the removed pads and the old serial of
   every replug.
5. Settle, under `mtx_`. Release each retired serial whose unplug was
   confirmed and quarantine the rest, each under the backend that owned it,
   decide whether the bus is now idle, and build the result from the
   applied state and epoch.
6. Close, under `topoMtx_` only: `closeBus` if the bus is idle, then,
   under `mtx_`, clear the quarantine and log.

Teardown (close, kick, unpair, reap, a lost pad, shutdown) has nothing to
plug. Its commit sends the close-notify while the key and the address still exist,
deactivates the pads, frees the slot through the seqlock (packed token
first) and erases the row; phases 4 to 6 follow. A change that touches
nothing a pad depends on, such as a PUT that only rotates the key, plugs
and unplugs nothing.

Two cases take a second round, both on a full bus. A replug with no free
serial cannot plug before it unplugs, so it retires its pad in phase 3
and plugs the new identity on the serial phase 5 freed: the unplug-first
fallback the converge always had. An add whose serial only a removal in
the same PUT can free waits for that removal the same way. The second
round plugs under `topoMtx_` and commits and publishes again under
`mtx_`. Between the rounds the pad is gone from the cold state and the
hot table alike, and the epoch has already moved, so a heartbeat in that
window reports the gap rather than a pad that is not there.

What a reader sees between the phases: until phase 3, the old state,
whole. The serials phase 1 allocated already count as in use
(`availableSlots`), and a first PUT's session does not exist yet: no
row, no packed token. During phase 2 every existing pad keeps working,
on the old token for a PUT. Phase 3 switches the cold state under `mtx_`
and the slot through the seqlock, so a frame of that session is refused
only between the write's begin and end. After phase 3 the retired
serials are unreachable but stay allocated until phase 5, so none is
reused while its unplug is still in flight. Between phases 5 and 6 an
idle bus is still open.

One thing moves a session's epoch without being a topology change:
`notifyScreenPolicyChanged`, when the `allowScreen` switch or the encoder
behind it changes. It holds `mtx_` alone, decides the grant of every
session that asked for the screen again, bumps those epochs and publishes
each slot in one seqlock write. It plugs, unplugs and retires nothing, so
it needs no `topoMtx_`, and a topology change running beside it bumps the
same counter under the same lock.

### A session during its own change

A session's existing pads keep receiving frames through its own plug: the
plug runs before the publish, while the slot still holds the old state.
`applyController` and `removeController` keep the token, so the session's
frames stop only inside the publish window, between the seqlock write's
begin and end, which the grace wait bounds by one in-flight frame. A PUT
rotates the token: frames on the old token are accepted until the PUT
publishes, after its plugs and before its unplugs, and refused from then
on, and frames on the new token are accepted once the dish has the
response and switches. The receiver counts the refusals as unknown-token
drops. Every other session's frames keep flowing throughout.

### First datagram

The first datagram under a new key is the first moment its client can be
reached. The receive thread cannot send from the frame path, so it sets
`feedbackPending` (after the address, so the flag never runs ahead of
it); the maintenance tick, every 100 ms and already under `mtx_`, takes
the flag and resends the pads' light bar, trigger effects and player
LEDs. The resend reaches the client up to 100 ms after its first datagram
rather than with it.

### Session cap

The table is fixed at `MAX_SESSIONS` (32) sessions. A PUT for a device
with no session, while every slot is taken, is refused before anything
is created: `upsertSession` returns `tooManySessions`, and
`PUT /api/connections` answers 503 with `{"error":"tooManySessions"}`. A
re-PUT from a device that has a session keeps its slot.

### The rest of the cold path

Driver lifecycle work never runs under `mtx_`, no adapter holds a lock of
its own while it runs a callback, and no thread holds `mtx_` across a
join, a sleep or any wait but the grace wait, whose participants never
take `mtx_` inside their brackets. So a backend callback (rumble, light
bar, trigger effects, player LEDs, the mic lamp, and a haptic window
reduced to rumble) takes `mtx_` with an ordinary lock and waits out at
most a short cold section: an unplug that joins the callback's worker
runs under `topoMtx_` alone, so the worker gets the lock and returns, and
the join completes. No notification is dropped for contention and none
waits in a mailbox: the newest rumble level reaches the client, with both
motors and its duration, as it arrives. A notification for a serial no
pad holds, one that arrives after the unplug's publish, finds no pad and is
dropped. One that arrives between a plug and its commit is not lost: the
rumble callback first stores the game's latest HID motor level for the
serial in an atomic, whether or not a pad holds it, the commit seeds a newly
bound pad's HID rumble from that word, and the level goes out once the
publish has closed, still under `mtx_`. It cannot go out earlier: a PUT
swaps the connection's key before it commits, and a datagram sent then would
take a counter of the old key under the new one. A fresh session cannot be
reached yet, so there the send at the publish is dropped as unroutable and
the held-level refresh carries the level once the first datagram has
arrived. A serial's word is cleared when it is allocated, claimed, released
or quarantined, so a retired pad's level never reaches the pad that takes
its serial.

Mouse-button ownership is per backend serial, and it lives on the pointer
thread. The host receives the union of all controller-held buttons;
removing one owner cannot release another owner's button. Session
teardown or replacement (every re-PUT, which also re-keys), controller
removal or replacement, and leaving mouse mode renew the pad's pointer
stamp and post the pointer thread a release, which removes the
corresponding contribution. Every frame carries the stamp it was read
under: the thread drops one older than the latest release of its serial,
and starts a new gesture, with no delta from the previous sample, on a
stamp it has not seen before. A rejected injection leaves a retry
pending, and the maintenance tick posts the thread a retry while one is.
On Windows, only the prefix reported inserted by `SendInput` updates the
adapter's button cache, so a refused release can be retried after the
foreground changes.

### Configuration

The config sits behind no lock a reader waits on. `ConfigStore`
(`core/config_store.h`) publishes it as an immutable
`std::shared_ptr<const Config>` snapshot, and `g_configStore` holds the one
store. A reader calls `current()` once and reads what it needs from the
snapshot: the call copies a pointer under `config.snapshot` and does nothing
else, and a snapshot someone still holds never blocks anyone. A writer calls
`update(mutate)`: under `config.write` it copies the current config, runs
`mutate` on the copy, and publishes the copy only when `mutate` returns true.
`update` never does I/O, so the two settings with a side effect (autostart and
crash reporting) are applied after it returns, by `ConfigEffects`
(`core/config_effects.h`), and not from the snapshot the writer got back: two
POSTs racing each other could apply their snapshots in the wrong order and
leave the registry saying what the older one chose. The applier takes
`config.effects`, reads `current()` inside it and applies only the values that
differ from what it applied last, so a settings POST ends with the effects of
the latest snapshot and an update that changes nothing applies nothing. It
begins with what is in effect as Satellite starts, so a change of another setting
leaves the autostart entry to whoever wrote it. The trays use the same applier.
`config.effects` serializes the side effects and nothing else:
the receive thread never takes it, nothing else is held when it is taken, and
it is held across the registry write and the crash toggle by design, because
both can wait on the OS. A mutation that changes nothing, such as
`refreshPairedDeviceIdentity` on an ordinary reconnect, returns false and
publishes and saves nothing. The receive thread takes no config lock at all:
the three audio-policy flags, the mouse and screen switches and the UDP port are
also published as atomics (`audioPolicy()`, `allowMouseControl()`, `allowScreen()`,
`udpPort()`) on every publish.

Saving belongs to the saver thread (`ConfigSaver`). It wakes on a newer
generation, gives a burst of updates 200 ms to settle, then calls the persist
function (`ConfigFile::save`) once with the latest snapshot, outside every lock. A
failed save is retried with a doubling backoff from 250 ms to 30 s and logged
once per streak. `flush(deadline)` waits until the generation published
before the call is saved and cuts the 200 ms short; the tray's end-session
handler flushes with its 2 s deadline. `stop()` runs at shutdown, makes one
last attempt without backoff and joins.

The settings are loaded by the store as well, and nothing is saved before they
have been read. Where the file cannot be read, the constructor tries again for 200 ms
and the saver thread for as long as it takes, with the backoff above. Meanwhile
the store goes by the file's copy. Once the file can be read, or where somebody else
has written it since it was last read, it takes the file's settings over and puts
what was changed here on top: each setting, and each paired device. The services
hear of the difference (`tellOfNewSettings` in `net/routes_admin.h`), as they do of a
change on the page. Without a copy nobody knows the settings (`isKnown()`), and
until somebody does, only the tray and the dashboard run: to a client that is not on an
empty list of paired devices Satellite would answer `NOT_PAIRED`, and every
client takes that for final and drops its key (`RuntimeHost`, `PatientStart`).

Where the file lives: `%APPDATA%\satellite\config.json` on Windows,
`$XDG_CONFIG_HOME/satellite/config.json` (else `~/.config/satellite/`) on
Linux and `~/Library/Application Support/satellite/config.json` on macOS. It
holds the pairing keys, so it and its copy are the owner's alone (mode `0600`) on
Linux and macOS.

### Satellite's own files

What Satellite has to find again at the next start is read and replaced by
`OwnFiles` (`net/own_files.h`) alone. It tells four things apart that an empty
string does not: there is no file, it was read, it is damaged, and it cannot be
read, because a virus scanner or a backup holds it or the permissions are wrong. What
follows is one pure table (`core/own_file_policy.h`):

- One that cannot be read is never written over, moved or deleted. It is tried
  again for as long as it takes.
- One that is damaged is kept under its name and `.damaged-1`, `-2` and so on, and
  its copy takes its place, or a new one where there is no copy.
- Each has a copy beside it under its name and `.bak`, which is written after it and
  always has what the file has. So a start from the copy brings back neither a
  device that was removed nor a switch that was turned off, and the copy can stand
  in for a file that is only locked for the moment. It does not where the file was
  written after it, as an older version does, which makes no copy. Journals have
  none: an old one would put back what is long in order.
- Before a file is replaced it is compared with what was last read or written here.
  Where somebody else has written it, it is read first.

| File | What for | Cannot be read, nor its copy | Damaged, without a copy |
|---|---|---|---|
| `config.json` | The settings and the paired devices | No client is served until it can be | The defaults; the person is told |
| `machine-id` | How clients know this PC again | It is not announced, and clients go by the address | A new one |
| `server-cert.pem`, `server-key.pem` | The client API's certificate | The client API stays closed until it can be | A new pair; clients report a changed identity, and the person is told |
| `gamestream/gamestream-server-cert.pem`, `-key.pem`, `gamestream/gamestream_paired.json` | The same and who is paired, for GameStream | GameStream stays off until they can be | New ones; the person is told |
| `display_topology_journal.json`, `audio_state_journal.json` | What to put back after a crash | Monitors, default sink and mute are not touched | Nothing is put back; the log says so |
| `controllerdb-manifest.json` | The newest controller list | The bundled list, and no newer one is kept | It is fetched again |

The journals lie in `%LOCALAPPDATA%\TinkerNorth\Satellite` and in
`~/.local/state/satellite`, the rest beside the settings. What a person has to know
of them (`core/file_notice.h`) is in the log, on every view of the dashboard, and in
the tray: a notification, and a row for as long as a file cannot be read.
Logs, dumps and downloads are not among these files: Satellite does not read them
again, or checks a hash first. The architecture laws (A7) name every other place in
`src/` that reads or replaces a file by hand, with what it is.

CI starts the real program with the settings, and then the certificate's key, locked
away (`scripts/check-unreadable-files.sh`): nobody is served meanwhile, and everything
is there once they can be read.

### Starting at login

An account has one entry that starts Satellite, and it belongs to the Satellite that
it starts: `HKCU\...\Run` on Windows, `$XDG_CONFIG_HOME/autostart/satellite.desktop`
and the user unit `satellite.service` on Linux, the system's login item or
`~/Library/LaunchAgents/com.tinkernorth.satellite.plist` on macOS. So an installed
Satellite and a development build can share an account. The entry is written or
removed when the person turns the setting on or off, and a start writes only this
Satellite's own anew: where its program has moved, or an older version wrote it in
another way (`core/autostart_policy.h`). Whether the setting is on is what the entry
says, for a person can change it without Satellite.

### Backend locking

The service gives every adapter behind the port four guarantees, and the
adapters rely on them instead of locking against one another's calls:

1. Lifecycle calls are serialized. `ensureBusOpen`, `closeBus`,
   `pluginDevice`, `pluginDevicePreferring` and `unplugDevice` run only
   inside a topology change, under `topoMtx_`, so at most one is in
   flight at a time across every adapter behind the mux. (An adapter's
   destructor calls its own `closeBus` once every thread has stopped.)
2. A serial's submits never overlap its own plug or unplug. No submit for
   a serial is in flight while `pluginDevice` or `unplugDevice` runs for
   it, and none starts after its `unplugDevice` begins until it is
   plugged again: the plug runs before the publish that makes the serial
   reachable, the unplug after the publish and grace wait that made it
   unreachable, and every thread that submits to a serial (the receive
   thread and the mic worker) finds it through the published slot inside
   its grace bracket (see "Topology changes").
3. `closeBus` runs only when no pad is active anywhere, so no per-serial
   submit is in flight during it. The host-global pointer submit may be, and
   no adapter's `closeBus` touches the state it uses. `ensureBusOpen` may
   run while other serials are live and submitting.
4. Submits have fixed threads. `submitInput` (and the `submitReport` a
   backend with no extended buttons leaves it to), `submitMotion`,
   `submitTouchpad` and `submitBattery` come only from the receive
   thread, through the frame path or the cold dispatch.
   `submitMicAudioPcm` comes only from the mic worker, and
   `submitRelativeMouse`, which is host-global, only from the pointer
   thread, which also carries out the maintenance tick's retries and the
   releases a topology change posts. None of them holds a service lock.
   `refreshIdleInput` and `recheckDrivers` come from the maintenance thread
   with no service lock held; `lostSerials` comes from it holding
   `service.topology` alone, and `settledSerials` from any topology change
   that plugs, before it takes `service.state`.
   `anyLost`, `isDevicePlugged`, `hostDisabled`, `motionBackendOk`,
   `backendIdForSerial`, `isBusOpen` and `supportsMotionForType` may come
   from any thread.

On top of those, all four adapters — ViGEm, HIDMaestro, Linux uinput, and
macOS `MacHidGamepadAdapter` — keep four rules:

1. No adapter mutex is held across a blocking call: a driver IOCTL that
   waits (plug, unplug, wait-device-ready, the version check), helper
   provisioning or deprovisioning, a driver-store query, uinput device
   creation or destruction, a thread join, a sleep.
2. A submit for a plugged serial takes no adapter-wide mutex. The
   per-slot fields a submit reads are either immutable while the slot is
   plugged (written before `plugged` is stored with release, changed only
   after `unplugDevice` begins) or owned by the thread that makes the
   submit: the receive thread for the input submits, the mic worker for
   the mic. The bus handle is read through an atomic, and
   every field another thread reads (`plugged`, and what `motionBackendOk`
   reads: ViGEm's DS4 flag and EX latch, uinput's motion-node flag, macOS's
   `isDS4` flag in its fixed `SlotTable`) is an atomic. On Linux, motion,
   touchpad, and pointer submits batch all `input_event`s into a single
   `write()` syscall per packet, and `submitBattery()` records into a
   lock-free per-slot atomic mailbox flushed lazily on the maintenance thread
   only when values change (zero filesystem I/O on Receive). On Windows,
   `HidMaestroAdapter`'s output and audio loops cache callbacks behind atomic
   generation counters (taking `hidmaestro.bus` zero times in steady state),
   and the C# helper suppresses all-zero digital silence before writing to
   shared memory or ringing Win32 doorbells.
3. HIDMaestro's idle re-publish is the one other writer of a slot's input
   section. It and the submits exclude each other per slot with a
   `std::atomic_flag`: a submit takes it with `test_and_set(acquire)` in a
   spin that yields, since the only possible holder is the idle tick, for
   one pack and write; `refreshIdleInput` tries once and leaves a busy
   slot to the next tick. Nothing else takes the flag but a driver
   recheck that holds, opens or refuses the pad, and it is never held
   across a blocking call. The input section's seqlock has a single
   writer by design, and two writers would publish frames that mix two
   reports under an even sequence number.
4. The adapter-wide mutex still guards what it guarded before (the worker
   maps, the callbacks, lifecycle bookkeeping), in short sections only.

`ViGEmAdapter`. `busHandle_` is a `std::atomic<HANDLE>`: `ensureBusOpen`
opens and version-checks the bus without the lock and then stores the
handle, and `closeBus` keeps its order (stop the notification workers,
free the slot events, close the handle). `pluginDevice` reads the handle,
runs the plug and wait-device-ready IOCTLs, prepares the slot (its event,
the DS4 flag, the centred report) and runs the DS4 EX probe submit, all
without the lock, since nothing can reach the slot until `plugged` is
published; it then publishes `plugged` with release and starts the
notification worker under `busMtx_`. `unplugDevice` stops the worker,
whose join drops the lock, clears `plugged`, calls `unplugTarget` without
the lock and clears the slot. The submits and the DS4 report fold take no
lock. A slot's event is freed only in `closeBus` (guarantee 3), so no
in-flight IOCTL uses one after it is freed. `isDevicePlugged`,
`isBusOpen` and `motionBackendOk` read atomics.

`HidMaestroAdapter`. Every provisioner call (`installed`, `isReady`,
`ensureReady`, `provision`, `deprovision`, `shutdown`) runs without
`busMtx_`, and so do the composite plug hooks. The hooks still never
overlap, because plugs never do (guarantee 1), which is what keeps the
default-endpoint guard's window from opening between its check and its
snapshot. A plug adopts the provisioned handles and views in one short hold
of `busMtx_`, checks the version section without it (the slot is not
published yet; see "The version contract"), then writes the neutral first
frame unless the check held the pad, publishes `plugged` and starts the
slot's workers in a second short hold; a refused adoption or check
deprovisions after the lock is released. An unplug
clears `plugged`, stops the slot's workers (each join drops the lock) and
unmaps the slot under `busMtx_`, then deprovisions without it.
`refreshIdleInput` still holds `busMtx_` while it walks the slots, which
keeps it off a slot an unplug or `closeBus` is unmapping, since both
clear `plugged` under the same lock first; `recheckDrivers` walks them the
same way, and advances each pad's device watch there. `lostSerials` and
`hostDisabled` read atomics the recheck writes, without the lock. The
input-section writers (`submitInput`, which `submitReport` forwards to, `submitMotion`,
`submitTouchpad`, `submitBattery`, all through `packAndWrite`) take only
the slot's flag; `submitMicAudioPcm` has a single writer, the mic worker,
and takes neither. `busOpen_` is an atomic.

`HelperClient`. Its lock, `hidmaestro.helper`, is a transaction lock: held
across one request and its reply, it is held across pipe waits by design. Three
rules make that harmless. First, every wait is bounded, the bound belongs to the
request, and a request has one deadline for its write and its whole reply, so a
helper that trickles bytes gets no longer than a silent one. Hello and unplug get
10 s (`HELPER_PIPE_WAIT_MS`), and so does the connection to the broker service: a
peer that has not answered a one-line request in that long is stalled, and the
topology change waits as long as the request does. A shutdown waits for the
helper to remove every controller it still holds, since the helper answers only
once each removal is done, so it is never ended mid-removal. Its bound comes from
the SDK's own waits (DeviceManager.cs, v2.1.0). Against a program that holds a
pad open, a removal's query waits about 5.4 s, Windows' own wait. Once the
driver has failed the device on request, the SDK waits up to 5 s for Windows'
surprise removal (`SurpriseRemovalWaitMs`) and up to 2 s for a late
notification (`RemovedBoundMs`). The SDK scales those two by
`HIDMAESTRO_TIMEOUT_SCALE`, and so does satellite.exe, at the scale the helper's
plugs report and never below 1. The SDK takes removals one at a time under its
PnP lock, so 16 such removals and 5 s for the answer give 203.4 s at a scale of 1
(`helperShutdownWaitMs`); a clean removal takes 60 to 300 ms. A removal that runs
into the SDK's own removal budgets is not covered (one software device with
children can hold the PnP lock about 230 s, INTERNALS.md): satellite.exe then
ends the helper, and the next launch's sweep removes what it left. The wait is
capped at nine minutes (`HELPER_SHUTDOWN_WAIT_CAP_MS`), reached just above a
scale of 4, so a Satellite's exit always ends inside the ten minutes a relaunch
waits for it (below). A plug gets
120 s (`HELPER_PROVISION_WAIT_MS`), because the first composite plug installs
HIDMaestro's usbip transport inside the request, which takes tens of seconds on
a slow machine and reports no progress. A launched helper gets 120 s to connect
(`HELPER_LAUNCH_WAIT_MS`), because that wait covers a person at the UAC prompt
and the helper's cold start, and it ends at once if the helper exits (declined,
crashed). After it answers its shutdown a helper has 5 s to exit
(`HELPER_EXIT_WAIT_MS`), with nothing left to remove, and is then killed rather
than waited on, since it sweeps orphans on its next launch. A request that
misses its deadline fails the call and drops the channel, and the next plug
starts a fresh helper. A pipe wait that runs out cancels its I/O, and bytes the
I/O moved before the cancel took are kept, so an answer that lands in that gap
is read. The long waits belong to a plug and a launch, which only happen inside
a topology change, and to the shutdown. Second, every acquirer already holds `service.topology` or is the
shutdown path, so the lock never has a waiter that was not already waiting for
the topology change. Third, the connection to the broker service is made ahead
of the first plug without the lock: a Background thread opens a channel of its
own, says hello on it, and publishes it through an atomic, and the first plug
adopts it in `ensureReady` (a channel whose peer died while it waited is
dropped, and the plug connects as it did before). The thread starts at startup
when the helper and the driver are installed, and again when the dashboard
finishes installing the driver. It takes only the path that needs no prompt, the
broker; the launch of an elevated helper stays in the plug. A plug that lands
while the thread is connecting waits for it, since the broker serves one client
at a time and a second connection would be answered `busy` and fall through to
the prompt, and `shutdown` cancels a connect in flight. A reply is one line
ended by a line feed, with no length in front of it, so the reader takes what
the pipe holds with one read of up to 64 KiB and splits on the line feed. A
reply that arrives whole costs one read, where reading a byte at a time cost one
per byte; the helper writes the body and the line feed as two flushed writes, so
a reply usually costs two.

`GamepadAdapter` (uinput). The devices are a fixed array indexed by
serial, each with an atomic `plugged` and an atomic motion-node flag, in
place of a map that every call had to look up under `mtx_`. Device
creation and destruction and the force-feedback reader's join run
without `mtx_`. The host-global pointer node is not part of the bus: the
pointer thread creates it at its first sample and keeps it, `closeBus`
leaves it alone, and the destructor destroys it once that thread has
stopped, so the node and its button state have one owner at a time and
`submitRelativeMouse` takes no lock, like the per-serial submits. A gamepad
report, the Switch Pro layout included, goes to the kernel as one
`write()` of the whole event batch, the same events in the same order with
`SYN_REPORT` last, where it used to cost one syscall per event. The reader
thread owns its device's effect table while it runs and takes `mtx_` only
to copy the rumble callback.

`MacHidGamepadAdapter`. Device creation and activation, and the
entitlement probe `ensureBusOpen` may run, happen without `mtx_`, and
cancellation already waited outside it. The submits still run under
`mtx_` (see "Locking" in the macOS backend section).

`GamepadMux` adds no lock: per-serial owners are atomics written at plug
and unplug time. On the ViGEm, HIDMaestro and uinput adapters a submit
therefore takes no mutex between the receive thread and the driver, so a
plug or unplug on one serial no longer delays another serial's submit,
whether it comes from the frame path or the cold dispatch, and no adapter
query made under `mtx_` waits behind a plug.

### Lock laws

Every lock the process shares is a `TrackedMutex` (`core/tracked_mutex.h`)
under a stable name: `service.state`, `service.topology`, `config.snapshot`,
`config.write`, `config.effects`, `events.broadcast`, `vigem.bus`,
`hidmaestro.bus`, `hidmaestro.helper`, `audio.guard`, `update.state`,
`pairing.requests`, `pairing.pin`, `machine.id`, `screen.state`,
`receive.wake`, `cast.control`, `uinput.devices` and `machid.devices`. Logging takes none (see
"Logging Infrastructure"). A normal build compiles it to a `std::mutex` and a
name pointer, and the thread roles and blocking markers below to nothing. A
build with `SATELLITE_LOCK_STATS` (the lock tests and
`bench_frame_path_lockstats`) records, per lock name and per thread role,
acquisitions, contended acquisitions, failed `try_lock`s, the wait from the
`lock` call to the acquisition and the hold from the acquisition to the
`unlock`, with their maxima and log2 histograms. It also records an edge from
every lock a thread holds to each lock it then calls `lock` on (a `try_lock`
cannot wait, so it records none), and at every `blockingRegion(what)` marker
the locks the thread holds there.

Each long-lived thread names its role at entry with `ScopedThreadRole`:
Receive, Maintenance, BackendWorker (ViGEm notification, HIDMaestro output and
uinput reader threads), AudioWorker (HIDMaestro speaker and haptic drains),
Logger, Pointer (the service's pointer thread), Mic (its mic worker),
ScreenSend, ScreenReceive and ScreenWorker (the PC's screen), CastControl (the
search for Cast devices and the links to them), Update,
Background (discovery, mDNS, the address watchers, the audio guard's worker,
the helper client's connect to the broker, the dashboard broadcaster) and Gui,
the Windows message loop. The HTTP servers' pool threads take HttpAdmin or
HttpClient per request from each server's pre-routing handler. ConfigSaver is
the config store's saver thread; Topology is reserved for a thread that does
not exist yet. The markers are `config.save` (every save of the settings),
`autostart.write` (the autostart registration), `crash.toggle` (the crash
SDK's arm and disarm), `log.write` (the log writer's sink write and flush),
`helper.pipe` (every HIDMaestro helper pipe wait and launch), `tray.shell`
(`Shell_NotifyIconW`), `audio.com` (the audio guard's COM calls, and the plug
thread's wait for the snapshot), `backend.lifecycle` (every lifecycle call the
service makes), `thread.join` (the joins in the receiver, the update service,
the config store, the dashboard broadcaster and the adapters), `screen.port`
(every call on one of the screen's ports), `cast.wait` (the one place the Cast
thread waits in) and `vigem.pnp` (the ViGEm bus open, plug and unplug waits).

The tray has no lock, because the Gui thread owns it. `trayicon`
(`tray_icon.cpp`) keeps the icon's state, and only its message handler
touches that state or calls `Shell_NotifyIconW`. A `SetTimer` on the tray
window retitles the tooltip every two seconds, where a ticker thread used to;
a thread that wants it retitled sooner, the update service's status callback,
posts `WM_REFRESH`, and `showToast`, which may be called from any thread,
posts `WM_BALLOON` with the text. So every shell call, the balloons included,
runs on the Gui thread between messages, and a tooltip that has not changed
costs no shell call. Registering the icon asks for a stable identity
(`NIF_GUID`), deletes a stale registration and retries when Explorer refuses
the add, and falls back to a plain id; the callback version is set after the
add, since version 4 puts the event in `LOWORD(lp)`. Explorer's
`TaskbarCreated` registers the icon again.

One Satellite runs per Windows session (`single_instance.cpp`). The first
launch owns a named mutex (`Local\TinkerNorth.Satellite.Singleton.v1`) on its
Gui thread until the process exits. A later launch taps the tray window once
with `SendMessageTimeout`. A Satellite whose message loop runs answers at once,
opens the dashboard after, and the launch ends. So does one that UIPI keeps the
tap from (`ERROR_ACCESS_DENIED`), a Satellite running elevated without
UIAccess, as the installer's finish page starts it. One that does not answer
may be on its way out, its loop left behind while it waits for its helper's
shutdown, or still starting: its window exists before its loop runs, and at
login what comes between can take seconds. So the launch then probes that
window with `WM_NULL`, which does nothing, between waits on the mutex. A window
that answers a probe is a running Satellite and ends the launch; the tap it
took is delivered once its loop runs, so it opens one dashboard. Only a window
that never answers again is on its way out: the launch starts as soon as the
old process's exit leaves the mutex abandoned, tapping once any new window that
shows meanwhile. It waits up to ten minutes, as long as the SDK lets one program
wait for another's removals (`PnpLockWaitMs`), and a static_assert holds that
above the old Satellite's longest exit, its shutdown's cap and its helper's
exit; a Satellite that never exits is given up on, and the launch ends. One
launch at a time does any of this (`Local\TinkerNorth.Satellite.Relaunch.v1`):
a later click ends at once, so extra clicks never pile up hidden waiters. The
wait shows nothing; it is over in under a second unless the old Satellite's
helper is still removing pads a program holds open. Releasing the mutex before
the wait instead would run two Satellites side by side, with two helpers, the
new one's first plug sweeping what the old one is still removing.

An in-app update is the one exit that can still end the helper mid-removal.
`applyUpdate` starts Setup first, so a Setup that fails to start is reported
while Satellite still runs, and then closes Satellite; Setup's
`CloseApplications=force` ends whatever has not closed by the time it needs the
files, Satellite or its helper still removing among them. What that leaves in
Windows goes at the relaunched Satellite's first plug (`/OTA` relaunches it once
Setup is done), whose helper sweeps what exited programs left. Finishing the
removals before Setup would mean stopping the servers, closing the sessions and
waiting out the helper's shutdown first, and a Setup that then failed to start
would leave no Satellite running.

`tests/test_lock_laws.cpp` runs the real service wired as in production (the
HKDF deriver, the Opus codec, `audioPolicyFromConfig`, `ClientAdapter`,
`LogAdapter`, and the log writer, over a sink that discards what it is given)
with each thread in its production role. The receive thread drives every
message kind through the steps of `receiver.cpp` and `inner_dispatch.cpp`
while HttpClient, HttpAdmin, Maintenance and BackendWorker threads run upserts
that plug and unplug, single-controller applies and removes, closes, unpairs,
reaps, the vacate of a pad the backend lost, the dashboard JSON builders, the
pairing service's config writes and the settings route's (a config update, then
its effects). A dashboard broadcaster builds the same JSON for two streams on
HttpAdmin threads.
The service's pointer thread and mic worker take the mouse-mode touchpad
frames and the mic packets the receive thread hands them, and the mock
backend counts, by thread role, who injected each mouse report and who
submitted each mic window. On Windows a second run puts `ViGEmAdapter` over a
fake driver and `HidMaestroAdapter` over the real `HelperClient`, which
connects to an in-process helper on a real pipe from its background thread, as
it does at startup, and adopts that connection at its first plug, behind
`GamepadMux`; the helper speaks protocol 2, and one dish's watch block goes
quiet, so the adapter gives that pad up and the maintenance tick unplugs it
through the helper. The pointer's moves end at a stand-in for `SendInput`,
`WasapiSoundPort` captures from stand-in sound devices, whose virtual speakers
it makes the default meanwhile, and the display hub from a stand-in screen,
whose pictures are scaled for real and go to a stand-in for the encoder
(`tests/hermetic.h`, `tests/fake_sound_devices.h`, `tests/fake_win_capture.h`). The config lives in a
profile of the test's own.
On Windows a last run puts the real tray unit
on a thread with the Gui role, over a stand-in for the shell call that counts
its callers by role, while a Background thread asks for tooltip refreshes and an
Update thread raises balloons. A
run of the screen shows a synthetic picture and sound to two viewers through a relay
that loses datagrams, moves them between the two, and takes the grant and the switch
away. Another finds a stand-in Cast device on this PC, sends the picture there and is cut
off from it. The test then checks eleven laws:

1. Receive: the locks a thread with the Receive role takes, which is none.
2. Lifecycle: every backend lifecycle call (the mock's, the fake ViGEm
   driver's, the HIDMaestro provisioner's) runs inside a topology change and
   holds nothing but `service.topology`; while the helper's pipe is in use,
   `hidmaestro.helper` as well.
3. Blocking: the locks held at each blocking marker.
4. Order: the nesting edges form an acyclic graph, every edge is on the list
   of today's order, and `hidmaestro.helper` is only ever taken inside
   `service.topology`: over the service's run, the helper lock's acquisitions
   equal the nesting count of that pair. The shutdown path, which takes the
   lock with no topology change, falls outside the run.
5. Dashboard: the broadcaster built its ticks on a Background thread, which
   took `service.state` there, and the streams took `events.broadcast` on
   HttpAdmin threads. That lock is on none of the lists, so the order law
   fails if it ever nests with another.
6. Logger: the writer thread takes no lock at all, and it reaches
   `log.write`, so the blocking law sees what it holds there: nothing.
7. Pointer: the pointer thread takes no lock at all, and it injected the
   mouse, and no other thread did.
8. Mic: the mic worker takes no lock at all, and it submitted the decoded
   mic audio, and no other thread did.
9. Screen: the thread that sends the picture and the thread that hears the
   viewers take no lock at all; `screen.state` was taken by the routes and by
   the worker; every call on a port passed the `screen.port` marker, where the
   blocking law sees that nothing is held; and no thread used what one of the
   two lane threads owns.
10. Tray: the Gui role made every `Shell_NotifyIconW` call, and no other
   thread did.
11. Cast: the Cast thread waited at `cast.wait`, where the blocking law sees
   that nothing is held; the screen's worker and that thread leave word for
   each other under `cast.control`, and no route took it.

Each list is exactly what today's code does. The test fails when a lock, a
pair or an edge appears that is not on its list, and also when one on the list
no longer appears, so a list can only shrink and the change that fixes an
entry deletes it. Every entry says why it is there. Debt is what later changes
remove, and none is left. By design is what stays: anything held under
`service.topology`, which exists to serialize lifecycle work; the helper lock,
a transaction lock held across one request and its reply (see "Backend
locking"); the documented order `service.topology`, then `service.state`; the
config store's own order, `config.write`, then `config.snapshot`; and the
effects lock, `config.effects`, held across the autostart write and the crash
toggle, above `config.snapshot`, and never taken while `service.state` or
`service.topology` is held (the order law asserts it). The test does not reach
`audio.com`, whose calls act on the desktop, so that marker has no entries yet;
it reaches `tray.shell` through the stand-in, where the Gui thread holds
nothing. `log.write` has none because the writer holds nothing there. The
pointer and mic laws hold for the service and for the adapters the test runs.

Reading the stats: a wait is time a thread spent inside `lock` before it
owned the lock, so a wait on a lock the Receive role takes is time gamepad
frames queue behind; a hold is how long the owner kept it. The histograms
are log2 buckets of nanoseconds, and a percentile is the upper edge of the
bucket that holds it: a p99 of 2,097.2 us means the 99th percentile fell
between 1,048.6 and 2,097.2 us. `bench_frame_path_lockstats` prints the same
figures for every bench scenario, and its `--json` carries them from release
to release (see `tools/bench/README.md`).

### Follow-ups

Not done yet:

- Coalescing of queued frames: after a stall the receive thread replays
  the backlog frame by frame instead of skipping to each pad's newest
  report.
- A sliding replay window: the replay check is a single high-water mark,
  so a datagram reordered on the network is dropped as a replay.
- Per-session sockets: every session shares one socket and one receive
  thread.

## Windows second backend: HIDMaestro (user-mode UMDF2, plus one kernel transport for audio)

HIDMaestro materializes the identities ViGEmBus cannot — virtual
DualSense and DualSense Edge (motion + touchpad + lightbar at the real
DualSense report offsets, plus the Edge's back buttons), Switch Pro (motion via the driver's Nintendo protocol
responder), plus DualShock 4 and Xbox 360 as fallbacks — while ViGEm
stays preferred for the types both can serve (kernel submit path,
lowest latency tier).

The input path is user-mode end to end. Controller audio is the
exception and is documented as such below: an audio-carrying persona is
served over HIDMaestro's bundled usbip-win2 kernel USB transport.

### Pure/IO split

- `platform/windows/hidmaestro_wire.{h,cpp}` — the shared-memory
  contract with the driver: input-section seqlock writer (with the GIP
  slice for a profile with an XUSB companion and the mandatory
  ExtendedReportSize clear)
  and the 64-slot output-ring reader. No `<windows.h>`; pinned by
  `tests/test_hidmaestro_wire.cpp` on every CI platform.
- `platform/windows/hidmaestro_report.h` — per-profile packers
  (xbox-360-wired HID+GIP, DS4 via the shared `core/ds4_report.h`
  codec with the Sony calibration-stub IMU rescale, DualSense, Switch
  Pro 0x30 body) and ring-packet decoding back to rumble/lightbar.
  Pinned by `tests/test_hidmaestro_report.cpp`.
- `core/hidmaestro_version.h` — `Global\HIDMaestroVersion<N>`, the
  64-byte section the SDK, the driver and the XUSB companion each write
  a half of, and the policy that decides whether Satellite writes a
  controller at all (see "The version contract"). Platform-free, so
  `tests/test_hidmaestro_version.cpp` runs it on every lane.
- `core/hidmaestro_device_watch.h` — the helper's watch block, one per pad,
  and what Satellite does with what it says: the per-pad state machine,
  the grace policy, the log lines, how its hold combines with the version
  section's, and the hello's protocol (see "The device watch").
  Platform-free, run by `tests/test_hidmaestro_device_watch.cpp` on every
  lane.
- `platform/windows/hidmaestro_adapter.{h,cpp}` — the I/O shell:
  per-serial slots holding mapped views + duplicated handles, the
  zero-allocation submit path (pack → seqlock write → SetEvent), and
  one output-ring worker thread per plugged serial. Tested against a
  fake provisioner (`tests/test_hidmaestro_adapter.cpp`), the same
  fake-driver-link strategy as `test_vigem_adapter`.
- `platform/windows/hidmaestro_audio_wire.{h,cpp}` — the two
  controller-audio rings (see below). Same seqlock/doorbell shape as
  the driver's output ring, same no-`<windows.h>` rule, pinned by
  `tests/test_hidmaestro_audio_wire.cpp` on every CI platform.
- `platform/windows/audio_default_guard.{h,cpp}` — every rule the
  default-playback-device guard follows: the per-role restore decision,
  the parent-chain predicate that tells our endpoint from a real
  DualSense, and the vtable-validation verdict. No `<windows.h>`, pinned
  by `tests/test_audio_default_guard.cpp` on every CI platform.
- `platform/windows/audio_endpoint_com.{h,cpp}` — its I/O shell:
  MMDevice reads, the cfgmgr32 parent walk and the one undocumented
  `IPolicyConfig` write. Decides nothing; every failure is soft, because
  a guard that cannot run must never fail a controller plug.
- `platform/windows/audio_guard_worker.{h,cpp}` — the one thread that
  makes every one of those COM calls, and the request and reply the plug
  thread makes of it, over a `GuardBackend` interface that the COM shell
  implements and the test fakes. No `<windows.h>`, pinned by
  `tests/test_audio_guard_worker.cpp` on every CI platform.

### The version contract

Before its first frame to a controller the adapter reads that controller's
`Global\HIDMaestroVersion<N>` through a read-only handle the helper
duplicates beside the input section's. The helper opens the section
`FILE_MAP_READ` alone and finds its name in `HMController.SectionNames` by
name. `judgeVersionSection` then decides:

- The layout must be 1, the identity tag the one the SDK writes for the
  identity key the helper created the controller with (the helper derives
  it, `IdentityTags`), and the SDK half the pinned SDK's: protocols 4 to 4
  and `driver_pins.h`'s SDK version.
- The driver's error word must be 0, judged before its range, and 4 must lie
  within `DriverProtocolMin` to `DriverProtocol`.
- Where the profile reaches XInput through an XUSB companion, the
  companion's error word must be 0, and a range it has written must hold 4.
  The helper reads the companion off the SDK profile (`xinput.via` is
  `xusbCompanion`, on the UMDF2 path) and reports it at plug; such a pad's
  frames carry the companion's 14-byte slice and ring its doorbell. An
  unwritten companion pair neither holds nor refuses: the companion writes
  it only at its add, and the SDK's create restarts a companion that is
  already running without waiting for it.
- A composite persona (controller audio) runs on the SDK's USB/IP device,
  which writes no driver half, and the SDK writes no tag for it, so only the
  layout, the SDK half and a zero tag are judged. No HIDMaestro driver reads
  a composite's input section: the SDK's own `UsbipEmulatedDevice`, inside
  the helper, maps it (`UsbipEmulatedDevice.cs:323`) and reads it under the
  seqlock (`TryReadInputFrame`, 582-638). The SDK half, which the same SDK
  wrote, therefore speaks for the section's only reader. The missing tag
  means the check cannot tell this controller's section from another's at
  the same index; what covers that is that the section's one reader is the
  device the helper created for this controller, so a frame reaches nothing
  else.
- A driver on a release `SATELLITE_HIDMAESTRO_VERIFIED_DRIVER_RELEASES`
  lists (`driver_pins.h`, 2.1.0 today) is written without comment. A release
  it does not list that still serves 4 is written too, and the log names it
  an unverified release once per change, and says so once when the pad is
  back on a verified one. The SDK runs on such a driver itself, so refusing
  it would stop Satellite's pads whenever another program installs a
  different HIDMaestro driver. 2.1.0 changed driver behaviour without a
  protocol bump, so only the version tells releases apart.

A release joins the list once two things are done. First, its driver diff
from a listed release has been reviewed for anything that touches the input
or output sections, their seqlock, their events, `SeqNo` or the signal
gate. Second, `satellite-hm-helper.exe selftest` has passed on hardware
running it. The release of the driver the bundled SDK installs must be
listed: `test_hidmaestro_version` holds `driver_pins.h`'s INF pin to the
list, and check-sdk holds the INF the SDK embeds to it.

A zero `DriverProtocol` means the driver's half is not written yet, which
the SDK's create accepts when no HID child appeared within its own wait.
Such a pad is plugged but held: nothing is written to it, its output still
reaches the session, and the next recheck that finds the half written opens
it and writes the state it was held with. A pad still held after
`VERSION_HALF_DEADLINE_MS` is refused: 15 s, the SDK's own start budget (10 s
for the HID child and 5 s for its start), times `HIDMAESTRO_TIMEOUT_SCALE`
as the SDK resolves it in the helper's process. The helper may run as a
service with its own environment, so it reads the variable itself with the
SDK's rules (`SdkTimeoutScale`: an invariant-culture number within
[0.1, 100], else 1) and reports the factor at plug. check-sdk holds that
rule to the SDK's own `TimeoutScale.Factor`, which nothing else in the helper
reflects into. A live pad whose half goes missing is held the same way.

A refused plug is handed back before anything is written to the controller
and fails like any other HIDMaestro plug: the mux tries the next backend
that serves the type, and the apply result is `pluginFailed` when none does.
A composite refused this way still arms the default-endpoint guard, since
Windows may already have promoted its endpoint. One error line names the
reason and what the section holds; a helper whose reply names no version
section at all is named as too old for this satellite. Nothing signals a
driver change, so the maintenance thread's `recheckDrivers` reads every
plugged pad's section again on each 100 ms tick, under `busMtx_`. Every gate
change (open, held, refused) is made while both the pad's input flag and its
mic flag are held, each tried once: a pad whose submit holds one keeps its
gate until the next tick rather than having the recheck spin under
`busMtx_`. Every input write and every mic window checks the gate under its
own flag, so neither a frame nor a mic window follows a hold or a refusal.
The receive thread pays one relaxed load per frame for it. A refused pad is
inert both ways: its output and audio workers deliver nothing more, since
its rings may now be another controller's, and they consume nothing either,
since every reader keeps its own cursor and maps its ring read-only. A
refused pad reads as not plugged, which the dashboard shows as a failed
controller, and the mic worker drops its audio without reporting a missing
microphone endpoint. It keeps its controller until its unplug removes it.

The version section cannot see a pad whose device goes away: the driver
clears nothing at teardown, and a composite has no driver half. That is the
device watch's.

### The device watch

HIDMaestro v2.1.0 gives a program no signal when a controller's device goes
away without the SDK asking: a pad disabled, removed or crashed in Windows,
or a composite whose USB/IP connection drops. Submits never fail, no public
event fires, and the SDK's own device-removed action runs only in a process
that sweeps every controller. So the helper watches each pad's devnodes and
writes what it finds into a block per pad, and satellite.exe's maintenance
tick acts on it.

**Presentations.** The SDK's create plan (`PresentationPlan`) decides how a
controller presents itself to Windows, and the watch judges each
presentation on its own:

- the *HID game controller*, which every pad has: the parent and its HID
  child, or a composite's USB device, its HID function and the HID
  collection below that;
- the *XInput device*, for a profile with an XUSB companion (xbox-360-wired):
  the companion, a software device of its own that reads the input section
  itself (its driver, HMXInput, opens it at start), so either of the two can
  be disabled while the other takes input;
- a composite's *USB-audio function*, which carries its microphone and
  speaker and takes no input.

**The block.** A session whose hello offers protocol 2 (`HelperProtocol`)
gets, with every plug, a 64-byte block the helper duplicates `FILE_MAP_READ`
alone (`core/hidmaestro_device_watch.h`, `DeviceWatchBlock`): the layout, a
sequence, a heartbeat, which presentations the pad has, and for each the
condition, devnode and problem code of the first of its devnodes that is not
present. A session that offers 1 is answered byte for byte as before, and an
older helper names no protocol, so either skew keeps the old behaviour;
satellite.exe logs the older helper once per connection.

**The devnodes.** The SDK names every devnode a controller owns from its
identity's token, which `IdentityTags` already restates, and hands none of
the names out (`DevnodeIds`): the parent is `ROOT\HIDClass\<token>`, or
`ROOT\VID_xxxx&PID_yyyy&IG_00\<token>` for a profile with an XUSB companion,
which is `SWD\HIDMAESTRO\<token>`; a composite's USB device is
`USB\VID_xxxx&PID_yyyy\HM<the token's last 12 hex digits>`, the synthetic
serial the SDK serves a persona that has none. The HID collection is the
parent's first child; a composite's is the child of its HID function, the USB
device's child in the HIDClass setup class, and its audio function is the
child in the MEDIA class. check-sdk holds what reflection reaches to the
pinned SDK: the parent's enumerator in its create plan (`PresentationPlan.Of`),
whether the plan makes a companion, the companion's `SWD\HIDMAESTRO\` prefix
as the literal that the `DeviceOrchestrator` method creating the software
device (`SwdDeviceFactory.Create`) loads (`IlScan` walks its IL one
instruction at a time), and the synthetic serial
(`DeviceIdentity.SyntheticSerial`), for each profile Satellite plugs. How the
parent's id is put together (`ROOT\<enumerator>\<token>`, DeviceNodeCreator.cs)
and that a parent's first child is its HID collection are restated, not
checked; `selftest` finds both on hardware.

**The watcher.** A thread looks at every pad every 500 ms:
`CM_Locate_DevNode` and `CM_Get_DevNode_Status` find each devnode present
(started, no problem), disabled (`CM_PROB_DISABLED`, 22, which Device
Manager's disable and `CM_Disable_DevNode` both leave), missing, failed (any
other problem), leaving (`DN_WILL_BE_REMOVED`) or not started, from the top
of each presentation down, a disabled devnode's children leaving the tree
with it. Every look is one write and moves the sequence, whether or not
anything changed. It opens no device, since a handle would veto a removal
and keep a failed UMDF stack from restarting. It polls rather than registers
for notifications: Windows sends a disabled devnode no notification at all,
only the children that leave with it, so disabling a HID collection or a
companion, which have none, would raise nothing
(`tests/test_windows_devnode_probe.cpp`, which also finds that a registration
outlives its device leaving and returning and that callbacks run on Windows'
own threads). A second thread beats the heartbeat every 250 ms and makes no
Plug and Play call, so a watcher stuck in one cannot pass for a dead helper.

**What satellite.exe does.** `recheckDrivers` advances each pad's watch once
per maintenance tick beside its version section; the input's gate and the
microphone's are each the stricter of the two. It counts ticks, not clock
time, so a machine that slept is not taken for a pad that went quiet.

- *Unwatched* until a look first finds an input presentation taking input,
  or every one disabled. A pad never seen so is never given up for its
  devices, and the log names it once after 30 s.
- *Present* while an input presentation takes input and none of the pad's
  presentations is gone or failed. One disabled while the other still serves,
  an Xbox pad's XInput device or its HID game controller, is written on: the
  dashboard notes it ("XInput disabled in Windows") and the log says so, and
  the pad is never held or given up for it.
- *Disabled* when every input presentation is, and none is gone or failed:
  nothing is written to the pad;
  it keeps its slot, the dashboard shows it disabled, and once Windows enables
  one again the state it was held with goes out as its first frame. It is
  never re-created, since a new controller would undo the disable. A
  composite's microphone follows its audio function alone: held while that is
  disabled, whatever the input does, and written while it is enabled.
- *Absent* when any presentation it has is gone, failed, leaving or not
  started, whatever the others do. A part lost while another still serves is
  a loss all the same, which is Emir's decision: an Xbox pad whose XUSB
  companion failed while its HID game controller works, a parent that failed
  beside its companion, a composite whose audio function failed. Once the
  grace runs out the pad is plugged again whole, so a controller never stays
  half there; only a disabled part is left as it is. Frames keep going to the
  section, which a restarted UMDF driver reopens by name and a re-imported
  composite's pump reads, so a device that comes back carries on from the
  latest state. The log says when it went and when it is back.
- *Lost*: absent for its whole grace, its helper's heartbeat stopped for 5 s
  after it had moved at least once, or the helper connection it was plugged
  on gone, whatever its heartbeat did. On UMDF2 the grace is the SDK's own
  budget for a device start, which Windows runs again when it restarts a
  failed host: 15 s, lengthened by a `HIDMAESTRO_TIMEOUT_SCALE` above 1 and
  never shortened by one below. On USB/IP it is 45 s: usbip-win2 imports a
  dropped device again 30 s after the drop, under the same instance id, and
  HIDMaestro's own probe gives it 45 s to be back
  (`test/probes/coexist_check/SectionV.cs`). Within the grace Satellite does
  not race Windows to a second device.

A look older than 1.5 s, three of the watcher's periods, is stale: a watcher
stuck in a call, its heartbeat still beating. Nothing ages and nothing changes
on a stale look, so a stale absence is never aged into a loss and a stale
presence is not taken for health. The log says so, and again when the watcher
looks again, the 1st, 2nd, 4th and 8th time and so on since the plug, with the
count, so Plug and Play contention that keeps a watcher behind cannot flood it.
A pad the version section refused mid-life is still watched, so Windows losing
its device still vacates it, and the dashboard shows the refusal (failed)
rather than what Windows disabled.

**Removing a lost pad.** The maintenance tick reads `lostSerials` under the
topology lock it took with `try_lock`, so no PUT can free a lost serial and
plug a fresh pad on it in between, and it tries the lock only once `anyLost`,
a read of atomics, says a serial may be lost. The core vacates the slot (the epoch moves
and its bit leaves the heartbeat ack) and unplugs it; the client's reconcile
loop then re-PUTs and plugs a fresh controller, with no cap on how often. The
adapter tells the helper client why it removes a pad (`hm::Teardown`):

- one Windows lost while its helper lives waits 100 ms for the answer; one
  that comes later is read ahead of the next request's, and the channel, and
  every other pad on it, stays. The next request is written at once and its
  answer read after the owed ones, all within its own bound, since the helper
  answers in order: a late answer delays it no longer than it is late, and a
  client's unplug or a lost pad's re-PUT behind one is sent and answered like
  any other. A helper that answers nothing costs the request that one bound,
  after which the channel goes. Behind a stalled helper a plug so fails once,
  at its 120 s; the helper's other pads are then given up at once (their
  connection is gone) and plugged again on a fresh helper by their clients'
  re-PUTs, and the plug that failed answers `pluginFailed`, as any failed plug
  does;
- one whose helper stopped beating, or whose helper connection is gone, asks
  that helper nothing, and its channel is let go (a spawned helper is ended),
  so the next plug reaches a new one;
- one the client let go keeps the ten-second bound of any request.

Each pad remembers the helper connection it was plugged on
(`ProvisionResult::channel`, which counts up per connection). A pad whose
connection is gone is given up at once, so one plugged moments before its
helper died, before a beat could move, is not missed. And a pad of a replaced
helper asks the current one nothing and never lets its channel go: it went
with the old helper, which the new one swept at its first plug, so a dead
helper's pads cannot end its successors one after another.

The helper answers every unplug at once and removes the controller on a
thread of its own (`Disposals`; a plug of the same serial waits for it), since
the SDK's removal can take many seconds: against a program that holds the pad
open each removal query waits about 5.4 s before Windows refuses it, and a
driver that does not answer adds 2 s (DeviceManager.cs). An unplug that stays
unconfirmed quarantines its serial, as any does; the serial is freed again
when the helper answers late, or when a new helper's first plug has swept
what a dead one left, so repeated helper deaths do not shrink the pool while
a ViGEm pad keeps the bus open. Only the backend that quarantined a serial
frees it (`SettledSerial` names the backend that saw an unplug through), so a
late HIDMaestro answer never frees a serial ViGEm has since reused and
quarantined.

A helper gone takes disabled pads too: they are vacated and re-created, and
the new controller starts enabled. This is Emir's decision: with nothing
watching, Satellite could not learn that Windows enabled the old one again,
and it would stay held for good.

`satellite-hm-helper.exe selftest`, run elevated with the driver and every
program that holds a game controller open closed (Steam with a PlayStation
pad refuses removals), drives a real session as satellite.exe does: the hello
on protocol 2, an unplug answered while its removal still waits behind a hold
of the selftest's own, so by the order of the two rather than by timing (an
unplug that removed the controller before answering fails this), and the device
leaving after, the plug that hands over the block, each
presentation's devnodes disabled and enabled on its own, with the other
input presentation still reading present, and the device removed (a USB
device may stay in the tree held for eject, Code 47, which the block shows
as failed). For the Sony personas it also writes a frame into the
controller's input section, as satellite.exe does, before anything is
disabled and after each presentation is enabled again, and reads the
controller's HID collection until an input report carries that frame: this is
what shows that input resumes after a UMDF restart or a USB/IP re-import with
no action from Satellite, which the hold on a disabled pad relies on (the
driver reopens its input section by name, and the composite's pump keeps
reading it). `--composite` does the same for a USB/IP persona, its audio
function included, and installs its transport. CI does not run either;
`hardware-selftest.bat` (a forwarder to `scripts/hardware-selftest.ps1`), from
an elevated prompt, runs both and the devnode probe and keeps their logs.

Run on 2026-11-15 on a Windows 11 box with driver 2.1.0.1716, it found: the
devnodes are named as the watch restates them (`ROOT\HIDClass\<token>`,
`ROOT\VID_045E&PID_028E&IG_00\<token>` with `SWD\HIDMAESTRO\<token>`,
`USB\VID_054C&PID_0CE6\HM<12 hex>`), and the HID parent's first child is its
collection; a frame written to the input section came out of the HID
collection within the same tick after every re-enable, of the collection, the
HID parent, a composite's HID function, its audio function and its USB
device, so input does resume after a UMDF restart and a USB/IP re-import with
nothing done by Satellite; disabling a composite's USB device did not drop
its USB/IP connection, every presentation was back 0.4 to 0.6 s after the
enable; the XUSB companion stays present while its HID parent is disabled;
a removed device reads failed with problem 21 (`CM_PROB_WILL_BE_REMOVED`)
before it leaves the tree, which the watch counts as away like Code 47; and
Windows vetoed the XUSB companion's disable and its removal on its own
(`CR_REMOVE_VETOED`, `PNP_VetoOutstandingOpen` naming the companion itself),
with Steam running and with it closed: a background program keeps a handle
open on every XInput device there (Windows does not say which; the GameInput
service, Sunshine, the NVIDIA overlay and Game Bar were running), so the
disabled-XInput reading has not been exercised on hardware, and Device Manager
cannot disable that device on such a machine either. The SDK's own removal of
the companion is not affected: it closes the software device rather than
asking. The selftest reports a vetoed companion disable as a reading the
machine cannot exercise and names the veto's type and holder. Still to be seen
on hardware: how many times Windows restarts a failed UMDF host, and whether a
pad plugged again on a serial whose XUSB companion was disabled starts with it
disabled (the SDK's `SwDeviceCreate` takes over a software device's old
record).

### Controller audio, and the one kernel driver

A real DualSense is a composite USB device: a HID gamepad plus a USB
Audio Class function carrying the speaker/headset output and the headset
microphone. HIDMaestro can materialize that composite too
(`dualsense-composite`, `dualsense-edge-composite`,
`dualshock-4-v2-composite`), which is what makes
the emulated pad present real Windows audio endpoints. `profileForIdentity`
picks the composite id only when the identity has one AND the
`controllerAudio` setting is on; `HidMaestroAdapter` reads that setting per
plug through a callback, so the dashboard toggle applies to the next pad
without a restart, and a refused composite falls back to the plain persona
rather than failing the plug.

The other three settings never touch the persona. A composite always
carries both endpoints: HIDMaestro ships no mic-only audio function, and
all three of its audio profiles (`dualsense-composite`,
`dualshock-4-v2-composite`, `dualsense-edge-composite`) declare both an
`audioStreamingOut` and an `audioStreamingIn` interface. So
`controllerAudioMic` and `controllerAudioSpeaker` gate the WIRE instead,
sampled per frame by `SessionService` through `setAudioPolicy`. That is
why they reach a stream already playing where the master switch cannot:
nothing is replugged, only routed. The sample takes no lock, because the
policy reads atomics the config store refreshes on every publish; the
callback slot itself is read unlocked, wired once at startup
like `keyDeriver`/`audioCodecs`, since the threads that sample it, the
receive thread and the backend's audio workers, take no lock. Absent keys
read as on, so a config written before the split keeps the behaviour its
owner chose.

`controllerAudioKeepDefaultDevice` answers a different problem. Windows
promotes a newly arrived endpoint to the default playback device: an
endpoint with no persisted `Level` value wins the "newest device" bucket,
and USB bus type plus Speakers form factor both rank top there.
Materializing the pad therefore hands it the whole desktop's audio, which
is what made controller audio look like it forwarded everything. With the
setting on Satellite puts the previous default back afterwards; it never
stops the endpoint existing, because the pad speaker is the point of the
feature.

Every COM call the guard makes runs on one worker thread (Background role),
never on the plug thread. The snapshot has to be of the state before the
endpoint exists, so the plug thread posts the worker a snapshot request in
`beforeCompositePlug` and waits for the reply for at most 2 s, holding none of
the guard's locks; a worker that is slow or stuck in the audio service costs
the plug that long and no more, and its snapshot is used whenever it lands
(one that lands after the endpoint exists records the pad as the user's choice
and leaves it, which is what having no snapshot does anyway).
`afterCompositePlug` only signals. Promotion is not synchronous with the plug
returning (usbip attach, usbccgp, usbaudio.sys, the KS interface,
AudioEndpointBuilder, then the heuristic re-runs), so the worker polls for 20
passes 250 ms apart, five seconds that cover it with room to spare. It runs
the whole budget rather than stopping at the first restore, since a second
pad's endpoint arriving later in the same window is promoted too, and a plug
that arms it again mid-window restarts the budget from that plug so its own
promotion is still inside it. A plug that lands while a window is open takes no
new snapshot: the current default may already be the first pad, and a fresh
snapshot would record it as the user's choice and defend it. The guard's own
lock, `audio.guard`, guards only what other threads read (its enabled flag, its
counters and its note) and is never held across a COM call; the snapshot and the
cache of which endpoints are ours belong to the worker alone, and a latched
failure (a vtable that failed validation once will fail it every time) is never
retried.

**This is not user-mode.** A composite persona is served over
HIDMaestro's bundled WHLK-certified usbip-win2 kernel USB transport, which
self-installs on the first composite creation. The helper does that
install explicitly (`HMContext.InstallUsbipBackend`) so a blocked or
declined install is a clean, reportable failure instead of a surprise
inside device creation. Nothing else in Satellite's Windows path loads a
kernel driver, and `controllerAudio` off means it never happens.

PCM does not travel over the helper's JSON pipe (one 20 ms window is ~2 KB,
50 times a second, per direction). Instead a composite plug hands back more
shared sections plus their doorbells:

| Ring | Producer | Consumer | Carries |
|---|---|---|---|
| speaker | helper | satellite | the game's output, channels 1/2 of the pad's OUT stream |
| haptic | helper | satellite | channels 3/4 of that stream, the DualSense's two voice-coil actuators; absent on a persona whose endpoint has no such lanes (DualShock 4 v2) |
| mic | satellite | helper | the client's microphone, on its way to the pad's mic endpoint |

The contract each ring encodes: **the ring speaks the WIRE's channel
layout (stereo out, mono in) at the PERSONA's sample rate.** That split is
deliberate. Channel lane selection is trivially correct and belongs next to
the SDK, in the helper, which splits one OUT frame into the speaker pair and
the haptic pair under one lock so the two rings fill and flush in lockstep.
Rate conversion is not trivially correct,
so it lives in `core/audio/audio_resampler.h` on the satellite side, where
ctest covers it: the DualSense composite runs 48 kHz both ways and needs
none, but the DualShock 4 v2 composite runs 32 kHz out / 16 kHz in, exactly
like the hardware it impersonates. Handing 32 kHz samples to a 48 kHz
consumer would play the stream half again too fast; decimating 48 kHz to
16 kHz without a lowpass would fold everything above 8 kHz into the voice
band.

Both directions are Opus at 48 kHz, 20 ms, VBR, and both are configured in
`adapters/audio/opus_codec.cpp`; satellite itself only ever builds the mic
DECODER and the speaker ENCODER, since the other half of each pair lives
on the client. `OPUS_SET_INBAND_FEC(1)` and `OPUS_SET_PACKET_LOSS_PERC(10)`
are the load-bearing pair: together, not the application, they pick the
mode and force SILK in, so the speaker encodes as Hybrid (SILK under CELT)
instead of CELT alone and BOTH streams really do carry in-band FEC
(measured on libopus 1.6.1: 8.4 dB recovery through `decode_fec` against
-1.3 dB for blind PLC on the speaker stream).
Dropping either one to reach CELT would silently delete that FEC.

Silence is where the two directions diverge. DTX goes on the mic encoder
only: a live microphone never goes digitally silent, so a VAD is the only
thing that can collapse a quiet room (123 of 250 frames gated at -50 dBFS
after speech, 30.0 → 16.4 kbps). The speaker declines it, because that
gate cuts anything ~26-30 dB below the recent peak and would replace a
reverb tail or quiet ambience with comfort noise at -2.3 dB SNR. It uses
`isDigitalSilence` instead, an exact all-zero test that cannot touch
anything audible. Such a window is what Windows renders into the endpoint
whenever nothing is playing to it, and `sendAudioWindow` neither
encodes nor sends it, saving ~28 kbps of Opus and ~52 kbps on the wire for
a stream carrying nothing. It deliberately does not advance `seq` either:
a suppressed window is not a hole, and asking the client to conceal one
would have Opus invent noise where the game wrote none.

The DualSense mute button rides `wButtons` bit 0x0800 into input byte 9 bit
0x04, and the game's mute-lamp writes come back out of the existing output
ring (DS5 report 0x02, valid_flag1 bit 0 gating byte 8) as `setMicLedCallback`.

### Elevation story

Satellite stays asInvoker. Device lifecycle needs an elevated token
(SwDevice creation, `Global\` section creation, driver deploy), so it
lives in the bundled .NET helper (`helper/hidmaestro` →
`satellite-hm-helper.exe`). The helper drives the HIDMaestro SDK and
duplicates the per-controller section + event handles into the
satellite process over a named pipe (`hidmaestro_helper_client.cpp`).
Two transports reach it, and neither runs from a status probe. The service is
connected ahead of the first plug, on a background thread, because it needs no
prompt; the launch is tried only by a plug, after the service:

1. The **SatelliteHmBroker** service (`satellite-hm-helper.exe
   service`): LocalSystem, demand-start, registered by setup with the
   hidmaestro component. It listens on `\\.\pipe\satellite-hm-broker`
   with a DACL that admits interactive logons only, and admits a
   connection only when the client PID is the installed `satellite.exe`
   beside it in an interactive session. Satellite starts it if stopped
   (setup grants SERVICE_START to interactive users, and the SCM's
   named-pipe trigger covers the same case), then accepts the pipe only
   if `GetNamedPipeServerProcessId` equals the service's PID from
   `QueryServiceStatusEx`, so a squatted pipe name is refused. One
   client session at a time (the SDK's orphan sweep is machine-global);
   a second is answered `busy`. The service exits after five idle
   minutes without a client and the trigger brings it back; a connected
   Satellite keeps it up. No UAC prompt.
2. A helper spawned `runas` with a private, per-session pipe name (one
   UAC prompt; the connecting client's PID is verified against the
   spawned process). This is the fallback when the service is absent or
   busy, and only a plug launches it.

After that the per-frame hot path is native only. If the helper dies, submits keep working (the
mapped sections outlive it) until the device watch sees its heartbeat stop
and gives every pad up; each unplug then reports unconfirmed and quarantines
the serial, matching the ViGEm zombie-target contract, and the client's
re-PUT plugs through a new helper. The
installer's optional-but-default "hidmaestro" component deploys the
UMDF2 driver at setup time (`satellite-hm-helper.exe install-driver`,
elevated there anyway; no reboot). It does NOT deploy the usbip
transport: that one waits for the first composite plug, so a host that
never enables controller audio never acquires it.

### UIAccess for pointer forwarding

The touchpad-as-mouse path injects with `SendInput`, which UIPI confines
to windows of equal or lower integrity. When a game exits and focus
lands on a more privileged window, Windows silently discards the motion
while the session and its counters stay healthy. The signed release
build turns on the CMake option `SATELLITE_UIACCESS` (default OFF),
which sets `uiAccess="true"` in the manifest generated from
`satellite.manifest.in`. Windows grants UIAccess only when the manifest
requests it, the exe is Authenticode-signed and it is installed under
Program Files. A standard user's process then runs at medium+0x10
integrity and an administrator's at high integrity, without admin rights
and without a prompt; neither reaches system-integrity UI. `level` stays
`asInvoker`, so the `HKCU\Run` autostart entry, the ports and the
HIDMaestro broker are unchanged, and unsigned, development and portable
builds keep `uiAccess="false"` and behave exactly as before. At high
integrity the tray window lets Explorer's `TaskbarCreated`, the tray
callback and the second-instance message through the UIPI message
filter. The process logs its UIAccess state at startup, and `/api/debug`
reports it as `uiAccess`.

Routing pointer frames through the LocalSystem broker was evaluated and
not pursued: a session-0 service cannot address the interactive desktop,
so it would have to spawn a helper into the user's session and feed it
every pointer frame over IPC, adding a hop to the hot path and creating
an input path that is not bound to a signed image in a protected
location, which is exactly what UIAccess binds it to.

## macOS backend: virtual DualShock 4 via IOHIDUserDevice

The macOS backend publishes each plugged slot as a kernel HID device
carrying a DualShock 4 v2 identity (VID 0x054C / PID 0x09CC). macOS's
native DS4 support and GameController.framework adopt it like real
hardware, so games get sticks/buttons/triggers plus rumble, lightbar,
touchpad, and motion with no per-game integration.

### Pure/IO split

- `src/core/ds4_report.h` — OS-free: the HID report
  descriptor bytes, input-report packing (reusing the core
  `ds4PackTouchFinger` 12-bit touch codec and the Windows XUSB→DS4
  button/stick mapping byte-for-byte), output-report parsing (rumble
  motors + lightbar RGB, gated by the report's valid flags), and the
  calibration / firmware / pairing feature blobs. The calibration blob
  uses the USB report-0x02 layout (gyro extremes interleaved per axis,
  not the Bluetooth grouped order) and is chosen so consumers' scaling
  math is the identity: wire `MotionReport` values pass through
  unscaled (the wire full-scale convention equals the DS4's raw sensor
  scale). Tested by
  `tests/test_macos_ds4_report.cpp` with no kernel or entitlement.
- `src/platform/macos/mac_hid_gamepad_adapter.{h,cpp}` — the IOKit
  shell: device lifecycle (`IOHIDUserDeviceCreateWithProperties` →
  activate → cancel + confirmed teardown), one serial dispatch queue
  per device, set-report → rumble/lightbar callback fan-out, get-report
  → feature-blob table. A DriverKit dext transport could replace this
  file without touching the pure layer.

### Files

The macOS build keeps its configuration, the pairing keys in it, in
`~/Library/Application Support/satellite/config.json` (mode `0600`, no Keychain
yet), and "Start with login" is the LaunchAgent
`~/Library/LaunchAgents/com.tinkernorth.satellite.plist`
(`src/platform/macos/config.mm`).

### Entitlement story and fallback

Creating the kernel device requires the
`com.apple.developer.hid.virtual.device` entitlement (production
builds carry it). `probeBackend()` derives its answer from a one-shot
runtime probe — a minimal vendor-page device create, cached for the
process lifetime — through the pure `macHidBackendStatus` seam:

- entitled → backend id `machid`, `supported`/`available` true;
- unentitled, or an SDK without the IOHIDUserDevice header at compile
  time → **exactly** the historical stub values (`none`, unsupported,
  unavailable): the web UI hides the backend panel and controller
  descriptors apply as `backendUnavailable`, byte-identical to the
  pre-backend macOS build.

CI runners and dev machines are unentitled and take the fallback path;
`tests/test_mac_hid_smoke.cpp` asserts the fallback contract and the
callback fan-out first, then exits 77 (ctest reports "skipped") when it
cannot create real devices, mirroring the uinput smoke.

### Slot identity

Both `pluginDevice` (Xbox slot) and `pluginDeviceDS4` publish the same
DS4 hardware identity: macOS adopts no XUSB-shaped HID device, and the
DS4 is the one identity the whole mac game stack recognises. The slot
keeps its declared family to gate motion/touchpad/battery routing and
`motionBackendOk` exactly like the ViGEm and uinput adapters, and
`appliedType` semantics in `SessionService` are untouched.

### Locking

Unlike the ViGEm, HIDMaestro and uinput adapters, whose submits take no
adapter-wide lock (see "Backend locking"), this adapter still runs its
submits entirely under its mutex: a slot's `IOHIDUserDeviceRef` is only
ever used while the slot is still in the map, so teardown can never
release a ref under an in-flight submit. Lifecycle work follows the same
rule as the other adapters, though, and never holds the mutex across a
blocking call: a plug creates and activates the device without it and
takes it only to prime the pad with one neutral report and add the slot
to the map, and `ensureBusOpen` runs the entitlement probe, itself a
device create, before it takes the mutex. Teardown removes the slot from
the map under the lock, then cancels the device and waits for its cancel
handler outside it (the set-report block takes only the callback hub's
mutex, briefly, to snapshot callbacks); an unconfirmed cancel returns
false so `SessionService` quarantines the serial. Taking the submits off
the mutex is a follow-up (see "Follow-ups"). The full protocol is
documented in `mac_hid_gamepad_adapter.h`.

## Feedback return path

Games drive rumble (and, on the Sony types, the light bar) by writing to the
virtual device's output channel. Satellite takes those writes from the
platform backend and forwards them to the dish that owns the session.

### How each backend listens

| Platform | Source | Mechanism |
|---|---|---|
| Windows | ViGEmBus | `IOCTL_XUSB_REQUEST_NOTIFICATION` (Xbox 360) and `IOCTL_DS4_REQUEST_NOTIFICATION` (DualShock 4), long-running asynchronous I/O: one worker thread per plugged virtual device waits on the IOCTL until the driver completes it with new motor and light-bar values (`src/platform/windows/vigem.cpp`). |
| Windows | HIDMaestro | The output ring of the device's shared-memory section, which the helper reads and decodes (see "Windows second backend: HIDMaestro"). |
| Linux | uinput | `EV_FF` events on the device fd: the game uploads an `FF_RUMBLE` effect (`UI_FF_UPLOAD`), and the reader thread for that device sees `EV_FF` when it plays or stops (`src/platform/linux/gamepad_adapter.cpp`). |
| macOS | IOHIDUserDevice | The game writes DS4 output report `0x05`; the kernel delivers it to the device's set-report block on a per-device dispatch queue, and the adapter parses the motors and the light-bar colour (gated by its valid flag). Entitled builds only: an unentitled build has no virtual pads. |

### How the light bar is produced

On Windows the ViGEm DS4 driver delivers rumble and the light bar in the same
`IOCTL_DS4_REQUEST_NOTIFICATION` completion, and the notification worker fans
it out to the rumble callback (motors) and the light-bar callback (colour).
`SessionService::handleLightbarFromBackend` resolves the backend serial to the
connection and controller index, coalesces identical back-to-back colours and,
for a dish that advertised `CAP_LIGHTBAR`, calls `IClientPort::sendLightbar`.
The colour is cached on the `Controller` whatever the capability, so the
dashboard's per-controller swatch stays live for every type.

On macOS the DS4 output report `0x05` that carries the motors also carries the
colour, and the set-report path fans it out when the colour-valid flag is set
(entitled builds only). The Linux uinput backend has no host-driven light-bar
channel (`EV_LED` is single-bit), so it never emits LIGHTBAR, and the backend
registry advertises `lightbar: false` for its Sony types. The wire formats are
in [contract.md](contract.md) (RUMBLE 0x0009, LIGHTBAR 0x000D).

## Screen

The PC's screen and sound ([contract.md](contract.md), "Screen, sound and apps") run
The PC's screen and sound ([contract.md](contract.md), "Screen, sound and apps") run
end to end across Windows, Linux and macOS. On Windows, DXGI Desktop Duplication / WGC
capture, GPU HLSL BT.709/HDR→SDR conversion, NVENC/AMF/oneVPL/MFT encoding, WASAPI
loopback PC sound, Steam Big Picture and Playnite apps, `PowerCreateRequest` keep-awake,
and UDP USO/qWAVE live under `platform/windows/screen/` and `net/udp_media_socket.cpp`.
On Linux, runtime-loaded Wayland Portal/PipeWire and X11 capture, NVENC/VA-API/Vulkan
Video/OpenH264 encoding, PipeWire/PulseAudio sound, Steam Big Picture, D-Bus keep-awake,
and tray-less persistent sign live under `platform/linux/screen/`. On macOS, the picture,
sound, app and keep-awake ports live under `platform/macos/screen/` (ScreenCaptureKit,
VideoToolbox H.264/HEVC with automatic software fallback, CoreAudio Process Tap excluding
Satellite, `NSWorkspace` and `IOPMAssertion`); the Mac build remains a development platform
without virtual controllers. `SATELLITE_SCREEN_SOURCE=synthetic` puts the synthetic picture
and sound in their place; on macOS, `SATELLITE_SCREEN_SOURCE=pattern` feeds a moving barcode
test pattern through the real VideoToolbox encoder and `SATELLITE_SCREEN_DEV_APPS` lists
colon-separated `.app` bundles (`kind: "dev"`). Only a build whose version ends in `-dev`
reads those environment variables (`app/screen_host.cpp`) or builds the command-line
reference viewer (`tools/screen_viewer/`).

### The parts

```
 capture and encoder ── IPicturePort ──► PictureLink ring ─┐
 PC sound ── ISoundPort ─► PcSoundFeed (Opus) ─► SoundRing ┤
                                                           ▼
 HTTPS and admin routes ─► ScreenService ─► ScreenLanes: send thread ──► UDP 9880
 session ends, settings ─►  (ScreenDirector,             ▲ ring
                             worker thread)              receive thread ◄── UDP 9880
```

| Part | Where |
|---|---|
| The ports: picture (capture, scale and encode as one), sound, apps, keep awake, Cast, the media socket | `core/screen/*_port.h` |
| The encoded frames on their way from the pipeline to the send thread, and the requests on their way back | `core/screen/picture_link` |
| The apps the owner lists, and their numbers | `core/screen/app_table` |
| The stream table and the two threads | `net/screen_lanes`, `net/screen_sender`, `net/screen_receiver`, `net/screen_lane.h` |
| The socket, POSIX and Winsock | `net/udp_media_socket` |
| The owner of the state | `app/screen_service` |
| JSON in and out | `net/screen_json` |
| What the three trays show of it: which device has the screen or the sound, the item that stops both, the switch | `app/tray_screen`, `core/screen_sign` |
| What a platform without the feature answers, and the synthetic picture and sound | `adapters/screen` |
| macOS picture, sound, apps and keep-awake ports | `platform/macos/screen` |
| Windows screen capture (DXGI DD / WGC), GPU HLSL colour/HDR→SDR/cursor converter, all-GPU encoders (NVENC, AMF, oneVPL, Media Foundation HW & SW), WASAPI loopback sound, apps and keep-awake ports | `platform/windows/screen`, `core/screen/win_*` |
| Linux runtime-loaded screen capture, encoders, sound, apps, keep-awake, and tray-less sign | `platform/linux/screen`, `core/screen/linux_*` |
| The Cast port | `adapters/cast`, see "The Cast sender" |

### Who owns what

| Thread | Owns | Takes |
|---|---|---|
| Screen send (`ScreenSend`) | Every stream's sending half (`LaneSendState`): the `MediaSealer`, the `StreamLife`, the `SendController`, the address the stream goes to, the frame and sound numbers. It is the only thread that seals, PONG and PROBE included, so a packet number is never used twice under a key. It empties the frame rings and the sound ring | No lock |
| Screen receive (`ScreenReceive`) | Every stream's `MediaOpener` with its replay window. It hands what it opened to the send thread through one ring of 256 | No lock |
| Screen worker (`ScreenWorker`) | Every call on a port, what is attached to which stream, and the watch over progress | `screen.state`, never across a port's call |
| The pipeline's and the sound port's own threads (`ScreenPicture` on Windows) | The producer ends of the frame ring and the sound ring; on Windows, the active DXGI/WGC capture, D3D11 converter, and encoder (with OS-level `ID3D10Multithread` inside D3D11 only) | No lock of Satellite's |
| Routes, session events, settings | Nothing. They change the state and the table under `screen.state` and return | `screen.state` |

The two halves of a stream are `RoleOwned<T, ThreadRole>` (`core/role_owned.h`): in a
build with lock statistics every use from another role is counted, and the screen law
holds the count at zero (see "Lock laws").

Neither lane thread allocates, logs or takes a lock for a frame or a datagram. A
refused datagram is counted by reason. With no stream both block in the system, the
send thread without a time limit. While a stream is live the send thread sleeps until
the next thing that is due, for 500 ms at most so the watch can see it turn. Flights of
up to 32 datagrams — and any flight before a capacity sample exists — leave in one
burst, data first, in batches of 32 datagrams; longer flights once peak capacity is
known send the first 32 datagrams in one burst and pace datagrams 33 and up in
16-datagram bursts at 1.25× the largest recent capacity sample. Linux submits each
batch in one `sendmmsg` call. The socket never blocks; its send buffer asks for two
flights of the current size per stream (128 KB at least, resized when too small or four
times too large; `sendBufferBytes` in `GET /api/screen` reports what the system
granted). When the socket has no room it waits up to 10 ms (resetting the 10 ms on each
datagram taken); after a wait in vain, the rest of the flight is dropped without waiting
again and counted in `datagramsNotSent`. `test_screen_hot_threads` counts every
allocation, every release and every log line on the two threads while a picture, sound,
loss and repairs are in full flow, and holds the count at zero.

Sound and what the viewers said are served between two batches or paced bursts of a
flight, 16 messages at most each time, and 64 at most in a pass, so one viewer that
floods the lane does not hold up the others. A sound packet therefore waits for one
batch of at most 32 datagrams (or 16 during a paced tail), plus 10 ms at most when the
socket has no room.

### The stream table

`ScreenLanes` holds 4 streams in a fixed array of atomic pointers that both threads
read without a lock. Whoever holds `screen.state` changes it. A stream or a picture
that leaves the table is freed only after both threads have finished the pass they
were in (`PassCount`), checked on the worker's next look, so nothing ever waits for
them. The send thread finds a new picture by its serial, which no two pictures of a
run share.

A stream sends to its proven address and to no other. `ProvenAddress` holds the
contract's rule: an address is proven when a PROBE_ACK comes from it with the token of
a PROBE that was sent there in the last 2 s, and each token counts once. Until then the
only thing sent is the unpadded PROBE of 40 bytes: to the address the POST came from
every 50 ms for 5 s, and to any other address one for an authenticated datagram that is
the newest and at least as large, every 50 ms at most, so an address that proves nothing
is never sent more bytes than came from it. Once an address is proven, only datagrams
from it count against silence. A viewer whose address changes is followed as soon as the
new one answers; the path's estimates and queue-wait state are reset and the path's size
is probed again.

The tokens are a keyed hash of a counter under a key drawn for the stream, so the send
thread makes one without a call to the system's random source.

### The service

`ScreenService` keeps the only `ScreenDirector`. A change runs the director under
`screen.state`, turns its effects into changes of the table and work for the worker,
and moves the screen epoch. The notice to the clients goes out after the lock is
released, and so does the one to the tray (`setChangeCallback`). The tray then reads on
its own thread who has the screen and the sound, and posts a notification for each that
began since it last read. A write carries only what a person changed; the director keeps
the rest from its own state, so a client that read an older one undoes nothing.

It implements `IScreenSessionsPort`, through which `SessionService` tells it, outside
its own locks, that sessions ended or a grant was lost. Every way a session ends
arrives there: its own DELETE, a kick, an unpair from either side, a new pairing, a
replacement without the screen, the reaper and shutdown.
`SessionEnding` says which. It is the port's own word and not a close reason of the
wire, which has none for a device that went silent.

Each grant of the screen has a number, and the news of an ended session carries it. The
news travels outside the locks, so it can arrive after the same device has opened a new
session and a new stream; news of a grant older than the one the device holds changes
nothing.

Why the screen or the sound cannot be had is a code of the port's, `PictureReason` and
`SoundReason`, and `faultOf` says whether that is for good (`notSupported`) or for now
(`backendUnavailable`). There is one code for each reason the design has words for, in the
order an adapter looks for them. A port that would answer differently says so
(`setChangeCallback`), and the worker asks again. The operator reads one reason for the
screen and one for the sound, the first that holds (`core/screen/media_reasons.h`):
between what is for good and what an adapter says stand two of the service's own, that
another program holds the port and that a call on a port has not come back.
A picture that failed to start or stopped by itself is told to the operator as the
reason of the screen until one has run for a second; no device loses its grant for it,
or none could try again.

A sound that cannot be captured ends a stream that carries sound alone with
`captureFailed`. A stream with a picture keeps it, and the state says that no sound
plays. The next write that asks for sound tries again. Why it failed is in
`soundUnavailable` for the operator; the log gets the platform's code and none of its
words, which can name an app or a file.

| How the session ended | Its streams | A picture it sent to a Cast device |
|---|---|---|
| Closed or replaced, paired again, timed out, the grant lost | END `sessionClosed` | Plays on: the PC is its sender |
| Kicked by the operator, or unpaired from either side | END `sessionClosed` | Stops with `stopped` |
| All at once, at shutdown | END `shutdown` | Plays on, until the service itself stops |

The operator's stop, the `allowScreen` switch and the end of the service stop
everything wherever it is, with `stopped`, `disabledByHost` and `shutdown`. So does
another screen port, with `stopped`: a stream cannot follow to it.

The operator's check (`app/screen_check.h`) runs on the worker, so what a viewer asks for
meanwhile waits for its end: a second of the picture and at most 300 ms for the sound.
It reads again what the ports say, and what it finds becomes the reason the operator
reads, so the two never disagree. Its last step is the port: the lane has it while the
switch is on, and otherwise the socket is opened for a moment and closed.

Closing an app is a question put to it: the director marks the app as closing for
10 s, the worker asks, and nothing else moves until `IAppsPort` lists it as not
running.

| The worker's number | Value | Reason |
|---|---|---|
| A look at everything | every 250 ms while something plays | Finds a stop within the times below |
| The send thread has not turned | 2 s: every stream ends with `encoderFailed` | It turns at least every 500 ms |
| A keyframe or a first picture is owed | 1 s: `captureFailed` before the first frame, `encoderFailed` after | A pipeline answers from the picture it holds, also when the screen is still |
| A call on a port has not returned | 8 s: the screen is reported unavailable | Starting a capture may ask the system something; the routes keep answering meanwhile |
| The port could not be bound | again after 5 s | Another program may let it go |
| Last words | 300 ms | At shutdown and before another port, for the three ENDs |

When the send thread itself hangs nothing can send END; the viewer learns of it from
SCREEN_STATE and `GET /api/screen`.

### The apps

The director knows apps by number, and an app's id is whatever its adapter calls it.
`AppTable` maps ids to numbers, 16 at most with `desktop`; what does not fit is left
out and counted in the log, without a name. A number is given to another app only
when the app that had it is no longer listed and the director no longer names it as
the current app, in a view or in an ending, so a late answer never points at another
app.

### What decides

`core/screen` holds the rules, without a thread, a socket or a clock. Everything in it
takes the time as an argument, allocates nothing on a stream's path and is called by
one owner at a time.

| Unit | What it decides |
|---|---|
| `core/screen/media_wire` | The bytes of every message, and which bytes are refused |
| `net/media_crypto`, `core/screen/replay_window.h` | Both directions' keys, the seals under both ciphers, which packet numbers are fresh |
| `core/screen/shard_plan.h`, `core/screen/frame_parity`, `core/screen/gf256.h` | How a frame is cut, and the parity over it |
| `core/screen/path_estimator` | What the viewer's reports say about the path |
| `core/screen/path_wait` | Whether the path holds a queue of our making or another's, and when frames wait for it |
| `core/screen/rate_control` | The bitrate, and the parity in a flight |
| `core/screen/send_controller` | What the next frame is, and what answers a gap |
| `core/screen/frame_schedule` | When a frame may be ordered: `report_watch`, `path_wait`, `viewer_pace`, `decoder_start` and `still_picture` over the controller |
| `core/screen/proven_address` | Where a stream may be sent, and which address gets a PROBE |
| `core/screen/sound_route.h` | Where the sound goes when the picture moves, stops or is lost |
| `core/screen/stream_life` | One stream from its offer to its last END |
| `core/screen/stream_params` | Codec, size, rate, cipher and report interval for a viewer |
| `core/screen/stream_headers` | Whether a keyframe says that no picture is reordered; for the picture adapters and their tests, never on the lane |
| `core/screen/screen_director` | The current app, where the picture and the sound are, whose streams carry them |

`stream_life` and `screen_director` return their effects as data, in order, in a
list of fixed capacity. The director knows devices as numbers its owner hands out:
no name or id string enters it, and a view says only `self`, `other`, `cast` or
`none`, so it has nothing to leak about another client. An ending is recorded only
for a device that did not ask for it, and lapses after 10 minutes. A picture on a
Cast device belongs to the device that sent it there, which reads its ending; another
that names the Cast device it is on already changes nothing of that. The
sound of a device that is lost returns to the picture. The 10 minutes, the 10 s of an
app that is closing and the 120 s of one that starts are all the director's `tick`,
and `nextDueUs` says when the next is due.

The parity kernel has a portable form in the core and SSSE3, AVX2 and NEON forms in
`adapters/screen/gf_kernel.cpp`. `fastestGfKernel()` picks one at start, after
`sodium_init()`; libsodium reads the CPU's features. `test_frame_parity` holds every
form the machine runs to the field's own multiplication, for each coefficient and
each tail.

### Parity and repair

| Number | Value | Reason |
|---|---|---|
| Parity per block, at least | 2 shards | Most losses on a home network are one or two datagrams; the contract's floor |
| For the measured loss | twice the expected losses of a block, over the 2 | A block's losses scatter around the expected number; twice it leaves few blocks short |
| For runs | the longest run of the last second over the blocks | Consecutive shards sit in different blocks, so a run divides among them |
| Parity per block, at most | its data shards, or 2 where that is more | The contract's limit. A frame of one shard, the common case on a still desktop, keeps its floor of 2 |
| Loss window | 2 s | Long enough to count a 1% loss, short enough to forget a passing one |
| Repair margin | 2 ms | The contract's: the viewer needs 1 ms to call a frame late, and the shards have to be made and decoded |
| Frames that can be repaired | 4 | A repair that fits in a frame interval is for a frame at most this old. It is also how many frames' bytes the sender keeps |
| Keyframe spacing | 250 ms | The contract's |
| A keyframe that never arrived | the next one gets half the bytes, down to a 32nd | A buffer that carries every ordinary frame can be too short for a keyframe's burst, and the same burst again would be lost again |

A loss reported while the path shows a queue is that queue overflowing. It lowers
the bitrate and is not counted for parity. What a queue explained is forgotten 250 ms
after it was last seen, so loss that stays when the queue is gone is answered by parity
even when no frame completes to say so.

### When a frame is ordered

`FrameSchedule` asks six rules in this order, and the first that says no wins:

| Rule | Numbers | Reason |
|---|---|---|
| Reports come | none for 250 ms and a round trip: no frame is ordered. The first report after that calls `resume()`, bringing a frame that predicts from one the viewer has, or a keyframe | Without reports nobody knows what the path does. Until a report measured the round trip, the proof of the address did |
| The path keeps up | while `path_wait` sees a queue of our making (`full`), no frame is ordered until the queue empties (under half the hold threshold, or all sent packets arrived), a flight arrives in under half an interval (`widened`), or 2 s pass (`FULL_MAX_US`) | Stops a collapsing path or deep bottleneck buffer from piling up seconds of stale video without depending on OS socket queue queries |
| The controller has one | its spacing of keyframes (250 ms) and refused frames; after silence nothing predicts until `ackFrame` or a keyframe | Asked before `viewer_pace` so a keyframe the viewer asked for can pass BEHIND |
| The viewer keeps up | none while BEHIND is on, except a keyframe the viewer asked for (which passes BEHIND, decoder start and pace). After BEHIND the interval is the viewer's own `decode10us` plus a tenth, never under the stream's own, and after 1 s in time the stream's own is tried again. BEHIND within 5 s of that doubles the wait, to 32 s at most | A decoder slower than the stream collects frames, and each one it holds is delay. Reading the decode time directly from the viewer keeps network jitter from masquerading as a slow decoder |
| The decoder has started | from the picture's first frame, and from a keyframe the viewer asked for, until `ackFrame` reaches it: eight frames as usual, then one each 50 ms | A decoder can take 400 ms for its first picture, and says nothing meanwhile. Not eight and then none: one that holds more by its nature would never return any |
| The picture is still | the same picture again until `ackFrame` reaches the frame that showed the last change, 16 times at most (restarted on every change or keyframe), suppressed while the PC shows a blocked screen. The first comes after one and a half intervals, and not before an ordinary order has stood for half of one | A decoder may hold a picture until later ones arrive. Restarting on every keyframe keeps a paused picture from freezing black after a cut or reconnect; half an interval more keeps a slightly late or moving picture from triggering an `Again` |

An encoder that returns nothing, or a frame too large to send, is asked for a keyframe
again, a little later each time and, when it was too large, at half the size. After 8 in
a row the stream ends with `encoderFailed`, and so it does when half of the last 12
answers were nothing and all 12 came within 2 s: each costs a keyframe, and keyframes are
250 ms apart, so such a picture would stand at four frames a second. What a frame may
measure at most never moves: only the size asked for does.

An encoder that says it left one frame out, to keep to its rate, breaks nothing: its next
one predicts from the frame before. The same frame is ordered again, with the next picture
or, when none comes within one and a half intervals, from the last one. Only an encoder
that sends nothing for 2 s has failed.

### Bitrate

The rate counts whole flights, with headers and parity, because that is what the
path carries; `frameBudgetBytes` takes the parity and the headers out again for the
encoder. Round-trip time is measured from when a report arrived on the receive thread
(`in.arrivedAt`), not when the send thread heard it, so waiting behind a flight does
not inflate the estimate.

| Number | Value | Reason |
|---|---|---|
| Delay baseline | smallest of the last 10 s, reset when an idle gap between frames exceeds `2 * tailUs + 2 ms` | The clocks have an unknown offset, so only the excess over the smallest delay is a queue. Resetting after an idle gap stops an empty path after a burst from carrying a poisoned zero |
| Late | a queue over half a frame interval, or 5 ms if larger | Half an interval is the point where the next frame starts to suffer; under 5 ms it is Wi-Fi's ordinary jitter |
| Evidence for a cut | 2 late frames in a row, or loss with a rising queue over half of "late" | One late frame can be a radio gap |
| Draining | the queue fell by a quarter of the time between the two sends | Frames held by one gap arrive together, so each waited an interval less than the one before. A queue the rate feeds does not empty like that, so draining frames are no evidence |
| Path wait hold (`Full`) | delay grew past 2 intervals (25 ms min) and the flight takes > 90% of an interval | Distinguishes a bottleneck queue of our making from a standing foreign queue or a fast path that briefly jittered; holds frames until delay halves, all sent packets arrive, a flight takes < 50% of an interval (`Widened`), or 2 s pass (`FULL_MAX_US`). While held, the rate tracks the carried delivery rate |
| Crowded path (`Crowded` / `Ours` / `Foreign`) | delay grew past 6 intervals (100 ms min, doubled per patience step up to 3× for 10 s) and delivered flight takes > 110% of an interval: eases to 80% for 250 ms + delay | Tests whether the queue is ours or another sender's. If delay halves (`Ours`), sets a ceiling at 85% of delivered rate for 10 s (doubling on repeat up to 80 s); if not (`Foreign`), restores rate, re-zeros delay and widens patience so another sender's standing queue does not starve this stream |
| Loss with no frame timed | a cut, when the peak round-trip excess since the last completed frame exceeds a frame interval | A path that collapsed completes no frame, so there is no timing to read; remembering the peak excess across split viewer reports catches shallow tail-drop queues without counting them as parity loss |
| Slow path with no delay | the capacity and the last 2 samples are under the rate: a cut to 90% of the capacity | A buffer about a frame long empties between frames, so its delay never rises. Two samples, because one can be a radio gap inside a frame |
| Loss that stays | 10% over a second, and at least 5% in each eighth of it: a cut to 85%, again after each further second | Parity answers loss first; this is for a path parity cannot make whole. One outage is not in every eighth, so it cuts nothing |
| Loss of whole flights | 25% in 2 spans of 125 ms, sending near the full rate: a cut to 90% of the share that arrived | A buffer shorter than a flight completes no frame, so there is no sample to read; what arrived is the measure |
| A cut goes to | the lower of 85% of the rate and 90% of the capacity | A step that empties a small queue in a few frames, and straight under the capacity when that is known to be lower |
| Between cuts | a round trip and a frame | The effect of a cut is in no report before that |
| Capacity | the 25th percentile of the last 16 samples, from frames of 8 datagrams or more; peak capacity is the largest of the 16 | Wi-Fi delivers aggregated bursts, so one sample can be far too high for the rate controller (25th percentile follows a drop in 4 samples), while multi-burst pacing uses the peak so a bursty radio is never needlessly slowed |
| Multi-burst flight pacing | first 32 datagrams in one burst; datagrams 33+ in 16-datagram bursts at 1.25× peak capacity (skipped when no sample exists) | Prevents large keyframes from overflowing shallow switch buffers (e.g., 128 KB at 100 Mbit/s) while keeping small flights at zero pacing delay. Paced flights whose arrival matches their pace report "at least this much" (`capacityAtLeast`), may lift peak by 25%, and never count as slow |
| Climb | 4% a second normally; 50% a second starting 1 s after a cut up to 85% of the pre-cut rate (unless held by a `Crowded` ceiling) | Normal climb stays slow enough that queues show early; fast recovery reclaims bandwidth quickly after a temporary outage or crowd leaves |
| Climb limit | flight duration under 60% of the frame interval (`flightUs < 60%`) and 60% of capacity | Keeps room in each frame interval for a repair and for sound, and prevents climbing when flights are already filling the interval |

The rate does not climb before the first capacity sample, nor for time in which no
frame was sent. A frame whose arrival took longer than a report can say gives no
capacity: the largest value of the field means "at least". A frame that waited behind
the stream's own keyframe in the socket is not late.

### A stream's life

The contract gives the opening, silence and END times: silence is counted on
authenticated datagrams from the proven address once one exists, pausing media after
2 s (resuming with a keyframe at the next REPORT) and ending the stream after 10 s.
Two numbers are Satellite's: the path is probed with 1,472 bytes 4 times, 250 ms apart,
once the stream is live; if all four go unanswered, or after falling back to 1,200
bytes, the next series waits 5 s, doubling on each unanswered series up to 60 s at
most, so a path that carries large datagrams only some of the time is not probed
ceaselessly and one whose first probes were lost is retried. It falls back when 3
flights of larger datagrams were reported past and none was completed, at least half
the datagrams since were lost, and something still arrived.

### Linux screen, sound, apps, keep-awake, and tray-less sign

All Linux media, display, GPU, and D-Bus libraries (`libpipewire-0.3`, `libpulse`,
`libva`, `libva-drm`, `libnvidia-encode`, `libcuda`, `libvulkan`, `libX11`,
`libXext`, `libXdamage`, `libXfixes`, `libXrandr`, `libopenh264`, `libdbus-1`) are
loaded exclusively at runtime via `dlopen` (`src/platform/linux/screen/dl_loader.h`),
so one Linux binary runs on desktop, Wayland, X11, and headless servers without new
shared-library package dependencies.

- **Pure decision policy & bitstream utilities:** `src/core/screen/linux_picture_policy.{h,cpp}`
  decides capture backend (`WaylandPortalPipeWire` -> `X11Shm`), encoder cascade
  (`NVENC` -> `VA-API` -> `VulkanVideo` -> `OpenH264` with Fedora stock-Mesa codec
  detection), and sound backend (`PipeWire` -> `PulseAudio`). `src/core/screen/linux_apps_policy.{h,cpp}`
  handles Steam Big Picture discovery, AppImage `LD_LIBRARY_PATH`/`APPDIR` scrubbing,
  and `/proc` parsing. `src/platform/linux/screen/linux_bitstream.{h,cpp}` strips filler
  NALUs and patches H.264/HEVC SPS headers to guarantee `whatReordering() == Reordering::SaysNone`.
- **Wayland consent & restore token:** `PortalPipeWireCapture` uses
  `org.freedesktop.portal.ScreenCast` (`source_type=1`, `cursor_mode=2`, `persist_mode=2`)
  and persists the opaque `screenRestoreToken` in `config.json` (redacted from logs and
  in `DIAGNOSTICS_FORBIDDEN_KEYS`). Interactive portal consent runs only on explicit
  operator action (`POST /api/screen/choose-screen` or `POST /api/screen/selftest` when
  `NotPermitted`), never on unsolicited client connections.
- **Persistent tray-less sign:** `LinuxScreenSign` detects whether a StatusNotifierItem
  tray host is active (`org.kde.StatusNotifierWatcher`). When no tray host renders an
  indicator (for example vanilla GNOME or headless builds), it posts a persistent resident
  desktop notification naming the watching/listening device with a live `Stop` action and
  updates `org.freedesktop.portal.Background` `SetStatus` so GNOME Quick Settings retains
  the live sign.

### Virtual displays, host strategies, and per-stage telemetry (D-95)

Pure strategy and safety modules live in `src/core/screen/` (`display_strategy_policy`,
`vdisplay_mode_policy`, `vdisplay_wire`, `vdisplay_recovery`, `display_topology_journal`,
`linux_vdisplay_policy`, `linux_zerocopy_ladder`, `mac_vdisplay_policy`, and
`virtual_display_port`) with zero OS headers so all policy logic runs in portable CI.

- **Strategies & host capabilities:** `ScreenService` resolves display strategy
  (`auto`, `virtual_driver_encode`, `virtual_capture`, `physical_mirror`), virtual mode
  sizing and refresh multiplier (`1x`, `2x`, `4x`, `max`), HDR10 negotiation (`auto`,
  `sdr`, `hdr10`), and sound strategy (`auto`, `virtual_sink`, `loopback_shared`), exposing
  additive capability inventory on `GET /api/server/capabilities` and full owner-visible
  state on loopback `GET /api/screen`.
- **Zero-lockout physical monitor blanking:** physical displays are never blanked before a
  virtual display is attached and producing frames. Pre-change topology snapshots flush
  atomically to `display_topology_journal.json` for startup/reboot recovery, backed by
  driver/broker/process watchdogs, the global `Ctrl+Alt+Shift+R` hotkey, a 15-second
  confirmation rollback timer (`BlankingConfirmGuard`), and **Restore physical displays**
  in the Dashboard and all native trays (`TrayScreen::restorePhysicalDisplays`).
- **Per-stage telemetry without epoch churn:** `ScreenSender` writes host capture and encode
  timings (`capture10us`, `encode10us`) into the 32-byte Protocol 6 `VIDEO` header and
  records client `REPORT` decode/pipeline timings into lock-free `LaneStatus` atomics.
  Numeric telemetry updates never bump `screenEpoch` and never emit `SCREEN_STATE` (`0x0018`).

## The Cast sender

The PC sends its picture and sound directly to a Cast device: it finds the device, has it
prove what it is, starts the Dish receiver on it, speaks the receiver's protocol ("Custom
Cast protocol" in dish-chromecast's README, mode `webrtc-media`), answers the receiver's
WebRTC SDP offer, and streams H.264 video (capped at 1920×1080 @ 60 fps) and Opus audio
over the shared screen UDP port (`screenPort`, default 9880).

```
 ScreenService ── ICastPort ──► CastControl, one thread
   worker         start, stop     ├─ CastSearcher ─ CastDirectory ──► CastQuerier ──► UDP 5353
   (DTLS step)◄── endings,        └─ CastVisit, one for each TV in use
     │            changes              ├─ CastSession: what to say, and when
     │                                 ├─ CastLink ──► TLS, TCP 8009 of the device
     │                                 └─ judgeDevice: is it a genuine Cast device?
     └─ CastMediaBridge (ICastMedia) ──► CastLane on ScreenLanes (shared UDP 9880)
          ├─ ScreenReceive: RFC 7983 demux (0..3 STUN, 20..63 DTLS, 128..191 SRTCP, 192..255 native)
          └─ ScreenSend: STUN replies, DTLS out, SRTP H.264/Opus, SRTCP SR+SDES, NACK/PLI/TWCC
```

| Part | Where |
|---|---|
| Who announces itself, and when to ask again | `net/mdns_records`, `net/cast_directory`, without a socket |
| When to look at all, and the sockets it takes | `net/cast_search`, `net/cast_querier` |
| What the rest of the program knows a device by | `net/cast_roster` |
| The messages of a link, the platform's words and the receiver's | `core/cast/proto_wire`, `cast_message`, `platform_messages`, `receiver_messages` |
| What to say and when, from the first connection to the last word | `core/cast/cast_session`: events in, effects out, no clock and no socket |
| The device's proof | `core/cast/device_auth` (messages, dates), `net/cast_certificates`, `net/cast_device_auth`, `net/cast_roots`; [SECURITY.md](../SECURITY.md) has the rules |
| The TLS link | `net/cast_link` |
| All of that at one device | `net/cast_visit` |
| The control thread | `adapters/cast/cast_control` |
| Lean WebRTC media sender | `core/cast/webrtc_sdp`, `stun_wire`, `ice_lite`, `rtp_packetizer`, `rtcp_wire`, `cast_feedback`, `srtp_math`; `net/dtls_transport`, `net/srtp_session`, `net/cast_lane.h`, `app/cast_media_bridge` |

The verifier, DTLS and SRTP ciphers live outside `core/` because they call OpenSSL (already
linked for the HTTPS client API and Cast TLS); no WebRTC or SCTP third-party library is linked.

### Sharing UDP 9880 and the Cast media lane

Native Protocol 6 streams and Cast WebRTC share the single UDP socket (`screenPort`, default
9880) and the existing `ScreenSend` and `ScreenReceive` hot threads:

- **Native stream ids** are drawn with their top two bits set (`0xC0000000`..`0xFFFFFFFF`,
  first wire byte 192..255).
- **`ScreenReceive` demuxes by first byte per RFC 7983:** `0..3` STUN Binding requests
  (verified by ICE-lite HMAC-SHA1/FINGERPRINT, producing a reply queued to `ScreenSend` and
  nominating the peer on `USE-CANDIDATE`), `20..63` DTLS records (accepted only from the
  nominated address and handed through an SPSC ring to `ScreenWorker`), `128..191` SRTCP
  (accepted only from the nominated address, unprotected with `SrtpSession`, decoded into
  `RtcpInbound`, and handed through the existing `LaneInboundRing`), and `192..255` native
  Protocol 6 datagrams.
- **Passive OpenSSL DTLS** runs on `ScreenWorker` over memory BIOs with an ephemeral ECDSA
  P-256 certificate per stream, verifies the peer certificate's SHA-256 fingerprint in
  constant time against the SDP offer, drives OpenSSL's retransmit timer, and exports RFC 5764
  SRTP keying material (`AEAD_AES_128_GCM`, `AEAD_AES_256_GCM`, or `AES_128_CM_HMAC_SHA1_80`).
  The resulting sealer and opener `SrtpSession` objects are published to `ScreenSend` and
  `ScreenReceive` through atomics and retired via `PassCount`.
- **`ScreenSend`** packetizes H.264 Annex B (RFC 6184 mode 1, single-NAL and FU-A, prepending
  cached SPS/PPS before every IDR, with RFC 8285 one-byte TWCC, `mid`, and zero playout-delay
  extensions) and negotiated Opus (`ptime` 10/20/40/60 ms, optional in-band FEC), seals them
  with SRTP, emits compound RTCP SR+SDES every second, answers NACKs at most once from a
  512-slot ring of already-protected SRTP packets (RFC 7714 §9.1, no AES-GCM nonce reuse),
  and feeds TWCC, RR, PLI, FIR and receiver `STREAM_METRICS` into the same `FrameSchedule`,
  `SendController`, `PathEstimator`, `BitrateController`, and `ViewerPace` used by native
  streams (`SendLimits::parityEnabled = false`).
- **Keepalive and hang watchdogs:** `STREAM_START` carries `frameKeepalive: true`, and
  `CastFeedbackAdapter::nextDue` requests a repeat frame at ~1 Hz while the screen is still so
  the TV distinguishes a static desktop from a silent sender. If capture, encoding, or the send
  thread stalls, `ScreenService`'s watchdogs fail the Cast session and `CastControl` sends
  `STOP(reason:"failed")` so the TV shows an error instead of a frozen picture.
- **No locks, allocations, or logging on `ScreenSend` and `ScreenReceive`:** held by
  `test_lock_laws` and `test_screen_hot_threads` (including Linux glibc malloc interposition).

### Finding devices

Satellite asks (`_googlecast._tcp.local`) while somebody reads the list, for 6 s past the
last question, and while a picture is up. The rest of the time it has no socket open and
keeps nothing but the records whose time has not run out. It asks on the interface the
operator chose, or on each one that is up, and joins the group there; it asks as RFC 6762
wants it: after 20 to 120 ms, then 1 s, 2 s, 4 s and so on apart, with what it knows
already in the question, and at 80, 85, 90 and 95% of a record's time for the record alone.
A device counts when it says that it can show a picture and gives an identifier, a name
and an address of the local network. Its name keeps whole letters only and one line.

The target a client gets is `cast:` and 16 digits of a hash over this PC's machine id and
the device's identifier. It is the same on every run, differs from PC to PC, and does not
give the identifier away. A client is never shown the device it runs on: one at the
address its question came from is left out. A program on this PC runs on no such device
and is shown them all.

### Leading a picture

| Step | It is given | When it runs out |
|---|---|---|
| Connect, and prove | 10 s together, 3 s for each address | `viewerLost`, or `viewerFailed` when it connected and did not answer the challenge |
| Look whether the receiver runs, and start it if not | 30 s, or 60 s from when the device asks somebody at the TV | `viewerFailed`; one that comes up within 10 s after that is stopped |
| First word of the receiver | 10 s | `viewerFailed` |
| The receiver's offer and its picture | 15 s; the receiver itself gives up after 12 s and says so | `viewerFailed` |
| Another sender's start that is under way | 13 s | `viewerFailed` |
| A stop | 2 s | The link is closed all the same |

Until the proof is accepted nothing is said but the challenge and an answer to a ping. The
first word after it asks what runs, so a receiver that is up already is joined and not
started again. A link is asked for a sign of life after 5 s of silence and given up after
10 s, as Chrome does it.

An app that ends by itself before it offered anything is started once more: a receiver
closes 30 s after a failure, and may just have been on its way out. What fails after that
ends the picture, with one more try by itself only where the way to the device failed:

| What the receiver or the link says | The picture ends with | Again by itself |
|---|---|---|
| `start-timeout` | `viewerFailed` | Once |
| `connection-failed` | `viewerLost` | Once |
| `stall-timeout` | `viewerLost` | No |
| `unsupported`, `start-failed`, `decoder-failed`, `sender-failed` | `viewerFailed` | No |
| The link is gone | `viewerLost` | No |
| Another sender's picture is on it | `viewerFailed`, and its receiver is left alone | No |
| The receiver was left at the TV, another app was started there, or the start was refused there | `stopped` | No |

After a failure the receiver stays for 30 s, so that whoever is at the TV can read what it
says; then it is stopped. A stop that somebody asked for closes it at once. When Satellite
ends it stops the receiver first, and waits 2.5 s for that at most.

### The thread

`CastControl` has one thread, from the first question on. It owns everything above and
waits in one place, on its sockets and on one that wakes it, until the next thing is due
(`net/socket_wait`). Whoever calls the port leaves a message under `cast.control` and goes
on. What the thread has to say it leaves there too, and then calls the service with no lock
held. The media side is called from this thread and must not wait; its own answers come
from any thread. The picture never passes here.

The service gives each start a number, and an ending names it, so the news of a picture
that is over does not end the one that followed it on the same device.

### What the operator reads

`cast` in the operator's `GET /api/screen` is the device in use with its `state`
(`starting`, `showing`, `stalled`), the size of its display, what the receiver measured
(`STREAM_METRICS`), and the sender's own RTCP/controller figures (`bitsPerSecond`,
`roundTripUs`, `lossPerMillion`, `framesSent`, `bytesSent`, `sentFps`, `orderedFps`,
`behind`). `castEnded` is the last picture that ended by itself, for ten minutes or until the
next one: the device, the END reason, a `cause` and a `detail` in words.

| `cause` | What happened |
|---|---|
| `unreachable`, `linkLost` | No connection could be made, or it is gone |
| `notProven` | It did not prove that it is a Cast device; `detail` has the rule that failed |
| `launchRefused`, `launchFailed` | Somebody at the TV said no, or the receiver did not start |
| `receiverSilent`, `receiverTooOld`, `receiverClosed` | It does not answer, speaks no protocol this version knows, or closed before it had anything to show |
| `inUse`, `leftAtTv` | Another sender's picture is on it, or somebody left the receiver at the TV |
| `streamFailed` | The receiver could not play the stream, or lost it |

`castBlocked` says that this PC could not ask for them: the system refuses it, as macOS does
to a program that may not use the local network, or there is no network. Names of devices stay
on these surfaces: the log and `/api/debug` say "the Cast device".

### Against a stand-in

Two variables, read by a build whose version ends in `-dev` and by no other
(`net/cast_development.cpp`), let the sender be tried without a TV:

| Variable | Effect |
|---|---|
| `SATELLITE_CAST_DEV_ROOT` | The certificate in this file counts as one more authority for Cast devices |
| `SATELLITE_CAST_SEARCH=loopback` | The search stays on this PC |

The receiver's repository has a stand-in device that runs the real receiver
(`tools/cast-bridge`) and prints the certificate's path. Such a build also looks for
devices on the PC itself, which a release never does.

### With a real device

A stand-in cannot show whether a genuine device passes: its certificates are its own. The
rules are held to certificates of three real models and to Chromium's test chains, and no
genuine device has been asked yet. To try one, start a development build with
`SATELLITE_SCREEN_SOURCE=synthetic` and without the two variables above, and pick the
device in a Dish app:

1. A device that shows pictures is in the list by its own name. A speaker is not.
2. The Dish receiver opens on it. In Satellite's log there is no line "The Cast device did
   not prove that it is one"; if there is, it names the rule that failed.
3. The Dish receiver negotiates ICE-lite and DTLS-SRTP over UDP `screenPort` and displays
   the live stream with audio; stopping it closes the receiver at once.
4. Leaving the receiver with the TV's own remote ends the picture with `stopped`.
5. A device that asks somebody in the room first: a yes goes on, a no ends it with
   `stopped`.
6. A device that loses its power ends the picture with `viewerLost` within 10 s.

Each model with other certificates is a case of its own: an old Chromecast, a new one, a TV
with Cast built in.

## Updater

Satellite checks the GitHub Releases API on a schedule (Settings, Updates).
When a newer release is published the dashboard shows a banner with
**Download**, **Remind Me Later** and **Skip This Version**; the banner and the
Updates section of Settings then follow the update live: the download and its
progress, verification, a ready-to-install prompt, the restart, and a
confirmation once the new version runs (or a note that it did not finish).
**Remind Me Later** and **Install Later** hide the banner until the next
check; Settings keeps showing the update. The tray's *Check for Updates* item
reflects the same state and becomes *Install Update X.Y.Z* once the artifact
is fetched and verified.

The state machine (`idle`, `checking`, `up-to-date`, `update-available`,
`downloading`, `verifying`, `downloaded`, `installing`, `error`) is
`UpdateState` in `src/core/update_types.h`, driven by `UpdateService`
(`src/core/update_service.h`). Platform I/O (HTTPS, SHA-256, the install
hand-off) sits behind `IUpdaterPort`:

| Platform | HTTPS | Artifact | Install |
|---|---|---|---|
| Windows | WinHTTP | `SatelliteSetup-X.Y.Z.exe` | Inno Setup `/VERYSILENT /OTA`, then a relaunch |
| macOS | NSURLSession | `satellite-macos-stub-X.Y.Z.zip` | unpack, an atomic bundle swap through a helper, relaunch |
| Linux (AppImage) | libcurl | `satellite-X.Y.Z-x86_64.AppImage` | `chmod +x`, an atomic move over `$APPIMAGE`, a `setsid` relaunch |
| Linux (.deb) | libcurl | none (shows a command) | `sudo apt update && sudo apt install --only-upgrade satellite` |
| Linux (.rpm) | libcurl | none (shows a command) | `sudo dnf upgrade --refresh satellite` |
| Linux (pacman, `satellite-bin`) | libcurl | none (shows a command) | `sudo pacman -Syu satellite-bin` |
| Linux (a build installed by hand) | libcurl | none | download the AppImage, `chmod +x`, replace the binary |

The commands live in `src/core/linux_upgrade_commands.h`, which
`test_linux_upgrade_commands` holds to [PACKAGING.md](PACKAGING.md). The
download is checked against the `SHA256SUMS` asset of the release (Windows
also checks the installer's Authenticode signature when it has one).

Only Windows, macOS and the Linux AppImage install updates themselves. Every
other channel belongs to its package manager: Satellite shows the command and
never downloads or replaces anything, because self-replacing would desync the
package database; on those builds the *Download in background* and *Install &
restart automatically* settings are disabled.

Settings, under Updates: **Channel** (*Stable*, only `X.Y.Z` releases, or
*Pre-release*, which includes `X.Y.Z-rc.1` and similar), **Check
automatically**, **Download in background** (fetch an available update so it
is ready on the next visit), and **Install & restart automatically** (only with
the other two on; it turns the banner into a restart prompt). The routes are
in [contract.md](contract.md), "Admin API".

## Logging Infrastructure

`logMsg(level, source, message)` is the one entry point, and `LogAdapter`
forwards to it. It takes none of the process's locks, never waits for the
writer and never allocates: it builds a fixed 512-byte record on the stack and
pushes it into a bounded queue, and one writer thread does everything else.
The receive thread can therefore log on its rare paths, and the service can
log while it holds `service.state` or `service.topology`, without either
becoming a lock edge, and no logger ever waits for the file or for a dashboard
reader.

### Record

`core/log_record.h`. A record holds the system-clock timestamp in
nanoseconds, the level, a flags byte, the source (up to 31 bytes) and the
message (the remaining 468 bytes), each with its length. A longer message is
cut at a UTF-8 character boundary and ends in `...`, so a truncation is
visible in the file and on the dashboard. The record is trivially copyable,
so it crosses the queue and the ring as plain bytes.

### Queue

`core/log_queue.h`. A bounded multi-producer, single-consumer queue of 4,096
records, Vyukov's design: each cell carries a sequence number, a producer
claims a position with one compare-and-swap on the enqueue counter, copies
its record into the cell and publishes it by storing the cell's sequence
with release; the consumer takes the cell whose sequence says it is full
and hands it back for the next lap. A push never blocks and never
allocates. When the queue is full it returns false and increments an atomic
dropped counter.

The writer sleeps on a `std::counting_semaphore` for up to 100 ms with an
atomic `sleeping` flag set. A producer releases the semaphore only when the
writer is sleeping and the record is WARN or ERR, the queue has passed a
quarter of its capacity, or the push was refused; the first producer to
flip `sleeping` back releases it once. An INFO line therefore costs a
producer no system call and reaches the file within about 100 ms, and a
warning or an error wakes the writer at once. The flag is Dekker's pattern,
as in "Grace": the producer stores (its record and the urgent flag, or the
enqueue position) and then loads `sleeping`; the writer stores `sleeping`
and then checks the urgent flag, the depth and any flush or stop request
before it waits. All of these are sequentially consistent, so either the
writer sees the work and does not sleep, or the producer sees the sleeping
writer and wakes it.

### Writer

`core/log_writer.{h,cpp}`, the single consumer, on a thread with the Logger
role. Each pass drains what is there (at most a queue's worth), publishes
every record to the recent ring, formats the file lines into one buffer
(`2026-10-27T15:04:05.123 [WARN ] [service] message`, local time to the
millisecond, CRLF on Windows and LF elsewhere), asks the sink whether
rotation is due, writes the batch with one sink call and flushes the sink
when the batch held a WARN or ERR line, a flush was asked for, the writer is
stopping, or a second has passed since the last flush. Retention runs once
when the writer starts and after every rotation. `blockingRegion("log.write")`
marks the write and the flush; the writer holds no tracked lock there.

The sink is an interface (`ILogSink`: write a batch, flush, rotate when due,
purge old files), so the writer's logic is tested in core
(`tests/test_log_writer.cpp`) against a fake sink and the platforms provide
the file sinks: `platform/windows/file_log.cpp` and
`platform/posix/file_log.cpp`, for Linux and macOS. All three write
`satellite-YYYYMMDD.log`, roll to a new file at local midnight, move a file
that reached 5 MB aside to `satellite-YYYYMMDD.1.log`, and delete `.log`
files older than 7 days. The sink counts the bytes it wrote, so the rotation
check touches no file. The directory is
`%LOCALAPPDATA%\TinkerNorth\Satellite\logs` on Windows,
`$XDG_STATE_HOME/satellite/logs` (by default `~/.local/state/satellite/logs`)
on Linux and `~/Library/Logs/Satellite` on macOS. Each main starts the
writer after `crash::init` and stops it after `closeAllSessions`; `stop`
drains and flushes what is queued before it returns. macOS also flushes in
`applicationShouldTerminate:`, because AppKit exits from there.

The writer exists from the first `logMsg` and is never destroyed, so a
thread that logs during process exit never touches a queue that is gone.
Lines logged before a main starts the writer wait in the queue, up to its
4,096 records.

When the dropped counter has moved since the last pass, the writer writes
`N log lines dropped` (WARN, source `log`) after the records that were
queued when the pass began, which is where the refused lines would have
gone, and before anything logged after them. The line goes to the ring as
well.

### Recent ring

`core/log_ring.h`. The last 500 records, each slot a record and its
sequence number stored as 64-bit words behind a per-slot seqlock, with the
same write and read pattern as the hot table (see "Seqlock"). Only the
writer writes it. It numbers records contiguously from 0 and publishes the
count in an atomic after each one; that count is the dashboard's `logSeq`.
A reader loads the count, copies each slot it wants, validates the slot's
generation and stored sequence number, and skips a slot that tore, which
only happens when the writer was overwriting it with a newer record, so the
record it held has left the ring anyway. `buildLogsJson` copies the slots it
needs and formats the JSON afterwards, holding nothing.

### Flush

`flushFileLog(timeout)` returns true only when every line logged before the
call is on disk. It notes the queue's enqueue position, raises the flush
target to it, wakes the writer, and waits on a second semaphore for the
writer's acknowledgement, up to the deadline. The writer acknowledges once
it has consumed through the target, written it and flushed the sink. A line
the queue refused was never logged (its count line is). A failed write
makes every flush that covers it return false as soon as the writer records
the loss; a sink that blocks makes it return false at its deadline. With no
writer running, or on the writer's own thread, it returns false at once.
The caller waits; producers never do.

### Crash path

On Windows, `onTerminate` and `onAbortSignal` format their line into a
stack buffer and write it straight to the open log file with no queue and no
lock (the sink publishes its handle in an atomic for this), then flush it.
They also push the record, marked ring-only, so the dashboard ring shows it
without the writer writing it a second time; when no file is open, they push
it as an ordinary record for the writer to write. `onAbortSignal` then flushes
the queue, bounded by `kLogFlushTimeoutMs`, so the lines logged just before
the crash follow the crash line in the file. A crash inside a log call can
no longer hang the handler, as it could while `logMsg` took a mutex.

### Log Sources

| Source     | Events logged                                                  |
|------------|----------------------------------------------------------------|
| `receiver` | Socket bind/rebind, listen state                               |
| `service`  | Session create/rotate/close, controller plug/replug/remove, reaper timeouts, serial quarantine, bus open/close |
| `pairing`  | Pair success, pair failure (bad PIN), key rotation, unpair     |
| `client`   | HTTPS client-API auth failures (401s), malformed requests      |
| `web`      | Admin config changes, update preferences                       |

### API Integration

- `GET /api/logs?since=N` returns the entries numbered N and later that the
  ring still holds, oldest first, and the `seq` to send as N next time
- SSE stream (`GET /api/events`, admin) multiplexes six event types
  (`status`, `connections`, `devices`, `update`, `pin`, `pairRequests`)
  pushed every second, built once by the broadcaster whatever the number of
  streams (see "GET /api/events"); `status` includes `logSeq` so the frontend
  knows when new logs are available without polling the log endpoint

## Controller database

The fleet keeps what it knows about physical controllers in one data set,
published at `https://dish.tinkernorth.com/controllers/v1/` and specified in
`dish-website`'s `docs/controller-db.md`. Satellite ships a copy of one
published `dbVersion` under `web/controllers/v1/` (`manifest.json`,
`controllers.json`, `strings/<locale>.json`), installed wherever `web/` is:
the Windows installer's `{app}\web`, `share/satellite/web` on Linux, the
`.app`'s `Contents/Resources/web`. `.gitattributes` marks the directory
`-text`, because the manifest pins each file's SHA-256 and a checkout that
rewrote line endings would ship a copy that fails its own manifest. The
schema files are not data and are not shipped.

| Pure core (tested directly) | I/O shell |
|---|---|
| `core/controller_db.{h,cpp}`: records, index, strings with `en` fallback, manifest, snapshot, mirror lookup, `If-None-Match` | `adapters/controller_db_adapter.cpp`: bundled and cached files, libsodium SHA-256 |
| `core/controller_db_service.{h,cpp}`: the manifest decision, which copy is active, the cadence, the check | the platform GET: `controllerDbHttpGet` in each `platform/<os>/updater_adapter`, over the updater's libcurl, WinHTTP or NSURLSession |
| `core/catalog.cpp` `catalogEmulatedUsb` | `net/routes_client.cpp` catalog and mirror routes |

**Parse.** A record is kept when it carries every section schema 1 requires
(`schema` 1, `id`, `requires`, `identity` with both id lists, `input` with
`protocol.ref`, `output`, `expect`, `support` with a known verification state)
and is dropped alone otherwise; a document whose `schema` is not 1 is refused
whole. Fields schema 1 does not name are ignored. The index maps every usb and
bluetooth `vid:pid` to the records that carry it in file order; `find` returns
the first.

**Active copy.** At startup the bundled copy is built into an immutable
`ControllerDbSnapshot` (every file checked against the manifest, then parsed),
then the cache over it when it builds and its `dbVersion` is greater. A later
copy replaces the whole snapshot; records are never merged.

**Check.** `controllerDbUpdates` (default on, beside the update check in
Settings) gates it: off sends nothing and records `off`. The first check runs
ten seconds after start, the next ones every `updateCheckIntervalHours` (at
least one) after the last, and "Check now" (`POST /api/controller-db/check`)
wakes it at once. As the contract requires, "Check now" is disabled while the
switch is off, and a check the route wakes then records `off` and sends
nothing (`tests/test_routes_admin.cpp` counts the requests). The manifest is fetched with the last manifest's `ETag` in
`If-None-Match`; a 304 or a `dbVersion` at or below the active one is
`upToDate`; a failed GET is `offline`; a manifest or file that does not parse
or verify is `invalid`. A newer copy is downloaded file by file, built into a
snapshot (which verifies every size and SHA-256 and checks the records'
`dbVersion` against the manifest's), written to the cache and made active:
`updated`. The cache is flat files in the config directory:
`controllerdb-manifest.json` and, for each file it lists, `controllerdb-<sha256>-<path>`
(`controllerdb-<sha256>-strings-de.json`), each written beside its name and renamed over it.
A file's name is fixed by its hash, so a new copy's files never land on the ones the cached
manifest names, and the manifest, written last, is the one rename that swaps the set in: a
write that fails or a crash at any earlier step leaves the previous cache whole (contract
§6.3). After the swap the previous set's files the new manifest does not name are removed. A copy
that verifies but cannot be written is used for the run and logged. The
manifest's paths become file names, so only the paths the contract defines are
read from it; anything else in it is ignored.

**Uses.** The catalog's `emulates.usb` lists are read from the active records:
for each type, the ids it stands for that a record of its physical twin family
carries, so records can only drop an id (see `docs/contract.md`). An inert
record (below) decides nothing: an id only inert records carry stays listed, the
build's own row in force. The catalog's ETag carries the active `dbVersion`. The
mirror (`GET /api/controllers/v1/...`) serves the active copy's bytes under their
digests; its manifest is the published one byte for byte, or, when that lists a
file this build does not take (a locale it does not ship), the same document
without that entry, so the mirror never lists a file it cannot serve.

**Where Satellite departs from the fleet contract.** Satellite reads the
records for the catalog and the mirror only, so:

- Satellite applies no record's `input` or `output`. A record whose
  `requires` names a family outside the contract's vocabulary or any op
  (schema 1 defines none), or whose own family is outside it, is inert
  (`ControllerRecord::inert`): named, and ignored by the catalog's lists.
- The cadence is the update check's (section 7 of the contract), not six hours.
- Satellite shows no issues and keeps no outcomes, so the contract's issue rule
  (shown only while `status` is `open`, `os` keyed `android`, `ios`, `macos`,
  `windows`, `linux`) and its outcome results (`worked`, `didNotWork`) have no
  consumer here; the parser keeps each issue's `status` for a later one.
- The contract's compiled-table rule (a table generated at build time, a test
  holding it to the file) becomes a runtime read with a test holding the
  generated lists to the lists the catalog served before the database existed.
- The dashboard card does not name an attached pad's record: no client reports
  its physical pad's ids to Satellite in schema 1, so there is nothing to look
  up yet.

## Diagnostics file

`GET /api/diagnostics` returns the fleet's `dish-diagnostics.v1` file, built in
`core/diagnostics_bundle.{h,cpp}` from what the route gathers: the connection
snapshot, the paired devices, the `/api/debug` fields (the loop figure read, not
reset), `/api/backend/status`, the serialized config, the recent log ring and
the controller database status. The core removes every key in
`DIAGNOSTICS_FORBIDDEN_KEYS` at any depth from everything it embeds, turns the
paired list into a count and the interface into a flag, aliases the connected
clients "Host 1", "Host 2" in connection order and the paired-only ones after
them, and in each log line replaces every alias's id, name and address with the
alias and masks every other dotted-quad address. The Debug page's "Save
diagnostics" downloads it as `dish-diagnostics-satellite-<yyyyMMdd-HHmmss>.json`
and points a `mailto:support@tinkernorth.com` link at the contract's subject
and a localized summary; the person attaches the file. Satellite sends nothing.
Since the second cut the form is "Report a problem": the person's category and
words ride in the file as `report` and lead the mail body, and the host's own
names are replaced by "this PC" in log lines.

Departures from `docs/diagnostics-bundle.md`, all because Satellite's pads are
virtual: `controllers[]` carries the virtual pad (`type`, `backend`, `caps`,
`lastGameOutput`, `pluggedIn`, and `input` and `output` as in "Connection diagnostics"
below) with `record` null and no `hardware`,
`expectMismatch`, `probe`, `lastFeedback`, `lastWrite`, `outcomes` or
`capture`; `device.model` and `device.os` are the platform name, since
Satellite reads no hardware model; there is no `extra`. Log lines are scrubbed
of IPv4 and IPv6 addresses by pattern, of every pairing key, and of every device
id and name the pairing and session routes met this run (`g_seenDevices`), paired
now or not, as well as the connected and paired ones.

## Connection diagnostics

`GET /api/connections/{connectionId}/diagnostics` on the client port answers a paired Dish
with the `satellite-connection-diagnostics.v1` document about its own connection, which the
Dish puts in its own diagnostics file as the host's `snapshot`. The route authenticates like
the session routes and reads one connection snapshot; the document is built in
`core/connection_diagnostics.{h,cpp}`, a pure function of what the route gathers: that
connection's controllers, the other clients' and the paired devices' identities and keys (to
scrub, never to write), the host's names, the backends, the capabilities' `controllerAudio`
block, the process counters, the controller database status and the recent log ring. The core
keeps the ring's lines that name the connection's id or its paired device's id as a whole token,
or one of its pads' serials from that pad's plug on (a serial passes between clients), never by
the name the client chose or an address, which another client's lines can hold too (the
session's lines about a connection carry its id beside its name for this). It takes the last 200
and scrubs them with the Debug file's `scrubDiagnosticsText` over a different alias table: the
requester is "this connection", every other client "another client", the host "this PC", each
pairing key "[redacted]".

The per-controller `input` and `output` blocks are shared with the Debug page's file
(`controllerInputJson`, `controllerOutputJson` in `core/diagnostics_bundle`), so both ends
describe a pad the same way. `output` is `Controller::output`, a `GameOutputRecord` each
`handle*FromBackend` updates under `service.state` beside `lastGameOutput`, before coalescing.
`input` comes from `inputFrames_`, one count per serial that the receive thread bumps for every
frame it hands to the backend; the plug records the count as the pad's baseline, and the
maintenance thread's once-a-second `sampleInputActivity` turns the count into the rate and the
last arrival (`core/controller_activity.h`).

Departures from `docs/diagnostics-bundle.md`:

- `counters` are Satellite's process-wide `rx`, `tx`, `audio` and rejection counters with
  `"scope": "process"`; Satellite keeps no wire counter per session. The per-session counts are
  each controller's `input` and `output`.
- `input.lastAtMs` is the maintenance second that first saw the count move, so it is accurate to
  about a second, and `rateHz` is the rate over the last such second; the receive thread stores
  no time per frame. `input` carries no `last` frame: the receive thread keeps no copy of it.
- `output` counts what the game wrote to the virtual pad, not what reached the client (the
  coalesce and the cap gate come after), and has no `target`, `lastWrite`, `speaker` or
  `haptics` entries: Satellite's lanes end at the wire, and the audio lanes' totals are in
  `counters.audio`.
- `grants.controllerAudio` is the host's grant as `/api/server/capabilities` writes it; Satellite
  grants audio per host, not per connection, and a pad's lanes follow its `caps`.
- `composite` is true only on HIDMaestro, for a pad whose persona mapped an audio ring; every
  other backend says false.
- `backends[].lifecycle` is the registry's (`supported`, `maintenance`, `eol`), and `preferred`
  marks the backend `probeBackend` picks now.
- The Debug page's form is "Report a problem" with the contract's categories; it has no
  "Preview file" (the downloaded file is the preview) and the report's `controller` is always
  null, since Satellite's pads are virtual. The mail subject keeps "Dish support:" in English in
  every locale so support can filter on it; the category is in the person's language.

## Testing every level

| Level | Satellite's part |
|---|---|
| Host to client | The controller card's "Test" button: `POST /api/connections/{id}/controllers/{idx}/test` sends RUMBLE, LIGHTBAR, PLAYER_LEDS, TRIGGER_EFFECTS and MIC_LED once each over the real wire, each only when the descriptor claimed it (`core/feedback_test.h` plans the lanes and the bytes). The client's "Last feedback" row shows arrival. |
| Game to host | `Controller::lastGameOutput` records the kind and time of the last output report the game wrote, in each `handle*FromBackend` once the serial resolves and before any coalescing; `/api/connections` serves it and the card shows "Last from game". |
| Data | Settings shows the active `dbVersion` and source and the last check; "Check now". |

On Windows the HIDMaestro adapter logs, once per plug, when a composite persona
could not be created and the pad fell back to the input-only one
(`provisionSlot`). The decision is the adapter's own (it calls the provisioner
port twice), so it is tested in `tests/test_hidmaestro_adapter.cpp` against the
fake provisioner, which builds on the Windows lanes only.
