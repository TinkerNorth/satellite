# Security policy: TinkerNorth

This file covers the six TinkerNorth repositories that ship the
wireless-gamepad product end-to-end (the website is
https://dish.tinkernorth.com):

- [`satellite`](https://github.com/TinkerNorth/satellite): Satellite, the server (Windows / Linux / macOS)
- [`dish-android`](https://github.com/TinkerNorth/dish-android): Dish for Android
- [`dish-ios`](https://github.com/TinkerNorth/dish-ios): Dish for iOS (SwiftUI)
- [`dish-mac`](https://github.com/TinkerNorth/dish-mac): Dish for macOS (SwiftUI)
- [`dish-windows`](https://github.com/TinkerNorth/dish-windows): Dish for Windows (Qt6 / SDL2)
- [`dish-linux`](https://github.com/TinkerNorth/dish-linux): Dish for Linux (Qt6 / SDL2)

Each repo has its own `CONTRIBUTING.md#security` section with
ecosystem-specific local commands; this file is the single source of
truth for **(1) reporting a vulnerability**, **(2) what we do with the
report**, and **(3) how a downstream consumer verifies a release
artifact**.

---

## Reporting a vulnerability

**Do not file a public issue for a suspected vulnerability.**

Use one of:

1. **GitHub private vulnerability reporting**: open the repo, click
   *Security → Report a vulnerability*. This is preferred because it
   creates a tracked advisory and a private discussion thread.
2. **Email**: `security@tinkernorth.com` (PGP key on request).
   Include the repo, version (commit SHA or release tag), reproduction
   steps, and impact.

Please do not test exploits against infrastructure you don't own.
The on-LAN threat model already covers an attacker with packet-injection
ability on the local network; that's the documented design boundary,
not a bug.

### Response SLA

| Severity | Triage acknowledgement | Initial assessment | Fix target |
|---|---|---|---|
| Critical (CVSS >= 9.0) | 1 business day | 3 business days | 14 days, coordinated disclosure |
| High (CVSS 7.0-8.9)    | 2 business days | 5 business days | 30 days |
| Medium / Low           | 5 business days | 10 business days | next minor release |

If we miss the SLA, you may publish 90 days after the original report
date regardless. We'd rather know than not know.

### Scope

In scope:

- All six repos above.
- Release artifacts attached to GitHub Releases for any of the six repos.
- The wire protocol (protocol 6; the single source of truth is
  [`docs/contract.md`](docs/contract.md)): the HTTPS `:9443` control plane
  (TOFU-pinned self-signed TLS, HMAC proof-of-key headers, declarative
  session PUT) and the UDP `:9876` data plane (ChaCha20-Poly1305-IETF under
  per-session HKDF keys, per-direction counters, replay guard).
- The media lane on UDP `:9880`, bound only while the operator allows the
  screen and this PC can show it. The operator's check and a new port in the
  settings open it for a moment, send nothing and close it. No other program
  can hold the port next to Satellite: on Windows, where that has to be asked
  for, the socket asks for it.
  A port that is taken is not offered. Each stream has its own two keys, one per
  direction, from the device's pairing key and a random salt per stream; they
  are never the session's keys. One thread numbers and seals everything a
  stream sends, so a nonce is never used twice under a key. A datagram is read
  only after its stream id, its replay window and its tag were checked, and
  what fails is counted and dropped with no answer. Picture, sound and every
  answer go only to an address that proved it receives: it returned the
  unguessable token of a probe that was sent to it in the last two seconds,
  inside a sealed datagram. So neither a forged or replayed datagram, nor a genuine one sent on
  from another address, nor a paired device that forges its own source address
  can turn a stream on somebody else. Before the proof the only thing sent is a
  probe of 40 bytes: to the address the authenticated request came from, for 5
  seconds, and to any other address never more bytes than an authenticated
  datagram brought from it, so the lane is no use for amplification. Someone who
  can read and send on the path itself can still pass on the sealed datagrams, as
  any router does, and can stop them. A stream needs a paired
  device with a session that was granted the screen, and ends with it. A picture
  that such a device sends to a Cast device is sent by the PC and outlives the
  session; it stops when the operator stops it, kicks or unpairs the device
  that sent it, or turns the screen off. Before the PC starts anything on a Cast
  device it makes the device prove itself (see "Cast devices"), and then sends
  WebRTC media over the same UDP `:9880` socket (demuxed per RFC 7983 from native
  streams whose stream ids have their top two bits set).
- The pairing flow (PIN paths A/B on `:9443`) + the loopback-only admin
  HTTP/SSE web UI exposed by `satellite`.

- On Windows, the `SatelliteHmBroker` service boundary: the LocalSystem
  broker that creates HIDMaestro virtual devices for the unelevated
  `satellite.exe` over `\\.\pipe\satellite-hm-broker` (interactive-logon
  DACL, client image-path check; see `docs/ARCHITECTURE.md`, "Elevation
  story"). A way for a non-interactive or remote caller to reach it, or to
  obtain anything beyond virtual controller / audio device creation through
  it, is in scope.

Out of scope:

- Anything that requires the attacker to already have local privileges
  on the user's PC (root, Administrator, ability to drop binaries in
  `%APPDATA%`, etc.). A process already running as the signed-in user can
  reach the broker by design; that is the same trust it already holds over
  the user's own session.
- The vendored ViGEmBus driver itself; file with [nefarius/ViGEmBus](https://github.com/nefarius/ViGEmBus).
- The bundled HIDMaestro driver/SDK itself; file with [hifihedgehog/HIDMaestro](https://github.com/hifihedgehog/HIDMaestro).
- DoS via raw network flooding. UDP without rate-limit is a known
  trade-off for hot-path latency; mitigations belong in the network
  fabric, not the protocol.

---

## Supported versions

| Repo | Supported | Notes |
|---|---|---|
| `satellite` | latest minor on `main` (2.5.x); previous minor for 90 days | Windows is the canonical target; Linux is supported; macOS ships as a stub with no virtual gamepad (an unentitled build falls back to an inert backend) that runs only where Homebrew's libsodium, OpenSSL and opus are installed |
| `dish-android` | latest minor on `main` (2.10.x); previous minor for 90 days | minSdk 24 |
| `dish-ios` | latest minor on `main` (1.1.x); previous minor for 90 days | iOS 26.0+ |
| `dish-mac` | latest minor on `main` (1.5.x); previous minor for 90 days | macOS 14+ |
| `dish-windows` | latest minor on `main` (2.9.x); previous minor for 90 days | Windows 10 1809 (build 17763)+ |
| `dish-linux` | latest minor on `main` (2.9.x); previous minor for 90 days | tracks the oldest LTS the release CI builds against |

Patch releases (`X.Y.Z+1`) are issued on demand for the latest minor;
the previous minor only receives backports for high/critical fixes.

---

## Satellite local-surface hardening

The `satellite` server exposes two HTTP surfaces with deliberately
different trust models:

- **Admin API / web UI**: plain HTTP, bound to `127.0.0.1`. There is no
  authentication because loopback *is* the trust boundary. Two
  browser-borne attacks can still reach a loopback port, so an origin
  guard runs before every route:
  - **DNS rebinding**: a page on `evil.com` whose A record is flipped to
    `127.0.0.1` can script requests at us, but the browser still sends
    `Host: evil.com`. We reject any request whose `Host` is present and
    not loopback.
  - **CSRF**: a page can fire a no-cors cross-site `POST` straight at
    `http://127.0.0.1:<port>` (loopback `Host`, so the check above
    passes). The browser attaches `Origin: http://evil.com` to such a
    write, so we reject state-changing methods whose `Origin` is present
    and non-loopback. Same-origin dashboard requests carry a loopback (or
    absent) `Origin` and pass untouched.

- **Client API**: HTTPS (self-signed; clients TOFU-pin the certificate),
  bound to `0.0.0.0` and therefore LAN-reachable. Authenticated routes
  require a paired `deviceId` plus a per-request HMAC proof of the pairing
  key (`X-Device-Id` / `X-Hmac-Proof` headers); pairing itself is PIN-gated.

### PIN pairing

PINs gate the LAN-facing pairing flow and are hardened accordingly:

- PINs and identity tokens are drawn from libsodium's CSPRNG, never a
  deterministic PRNG such as `std::mt19937`.
- PIN comparison is constant-time (`sodium_memcmp`) so a wrong guess
  cannot leak, via timing, how many leading digits matched.
- PINs rotate every 5 minutes (the previous PIN stays valid for one
  extra period), are consumed on a successful pair, and both are burned
  after 5 failed guesses, so the 4-digit space is not online-brute-forceable.
- The rotating PINs are echoed only on the loopback-bound admin surface
  (dashboard SSE / status endpoint), never on the LAN-facing client API.

---

## Cast devices

A paired device can ask Satellite to show the PC's screen on a Cast device, and
any machine on the network can say that it is the living room TV. So on every
connection, before anything else, Satellite makes the device prove that it is a
genuine Cast device: Google's Cast device authentication, which Chrome asks for
too. A device that fails is sent the challenge, an answer if it asks for a sign of
life, and nothing else. Nothing is started on it, no offer is taken from it, the
picture ends with `viewerFailed`, and the operator reads which device it was. No
setting turns the check off, and nobody is asked whether to go on without it. The
check needs no server: Satellite carries Google's three certificates
(`src/net/cast_roots.cpp`).

**What it proves.** Whoever is at the other end of this very connection has a key
that Google's authorities certified for a Cast device that can show a picture, and
that key is on no list of revoked ones Satellite knows. The signature covers the
connection's own certificate, so a machine that hands on the answer a genuine device
gave on another connection does not pass.

**What it does not prove.** Which device it is. A genuine Cast device on this
network is still any genuine Cast device on this network. Its name and its model are
what it says of itself, and the person picks it by name: a Cast device somebody
brought along, given the name of yours, passes. The check says nothing either about
who can see the TV.

The rules, and where each was read. `cast/` is
[openscreen](https://github.com/chromium/openscreen) at `dd93959`, and `providers/cast/`
is `components/media_router/common/providers/cast/` in
[Chromium](https://github.com/chromium/chromium) at `4d1ae85`. The code is Satellite's
own (`src/core/cast/device_auth.cpp`, `src/net/cast_certificates.cpp`,
`src/net/cast_device_auth.cpp`).

| Rule | Read in |
|---|---|
| The challenge is 16 random bytes, new for each connection, and the first thing said on it | `cast/sender/channel/cast_auth_util.cc`, `message_util.cc`, `sender_socket_factory.cc` |
| The answer is one message that can be read whole, reports no error and has a signature and a certificate. A certificate in it that cannot be read refuses all of it | `cast_auth_util.cc`, `cast/common/channel/proto/cast_channel.proto`; `providers/cast/certificate/cast_cert_validator.cc` |
| The signature is RSASSA-PKCS1-v1_5, by the key in the device's certificate, over the challenge followed by the certificate of this connection. With SHA-256, or with SHA-1, which Chrome and openscreen take as well | `cast_auth_util.cc`, `cast/common/certificate/cast_cert_validator.cc` |
| The answer repeats the challenge. Chrome only counts an answer that does not; Satellite refuses it | `cast_auth_util.cc`; `providers/cast/channel/cast_auth_util.cc` |
| The connection's certificate is one the device made for itself. Nobody vouches for it but the signature, so its dates are the signature's: it is valid now, and for no more than four days from now | `cast_auth_util.cc` |
| The device's certificate leads to Cast Root CA or Eureka Root CA, through others the device sent, in any order; through three at most, which is Satellite's bound | `cast/common/certificate/boringssl_trust_store.cc`; `providers/cast/certificate/cast_trust_store.cc` |
| Each certificate on the way has an RSA key of 2,048 bits or more, is signed by the next, is valid now, may be used by a client, and has no critical extension Satellite does not know. The device's own may sign, and names the device | both validators |
| Each authority says that it is one and may sign certificates, and its limits on the length of the way and on names hold. The dates of the two roots themselves do not count | both validators and trust stores |
| A way that ran out is judged as of a week before the first certificate on it ended, when each was made for more than five years, for up to fifteen years after the device's own ended. Nothing can renew these devices: an authority above the second-generation Chromecast ended on 2025-03-09. A revocation counts as of now all the same | both validators |
| A device that is certified to play sound and nothing else is refused | `cast/common/certificate/cast_cert_validator.cc` |
| A revoked key or serial number anywhere on the way refuses the device. Two lists count: the one Google signed for Chrome, which Satellite carries and applies for good, and the one the device sends, when Google signed it and it is in force. A device that sends none, or one that is not good, is judged by the first alone; openscreen asks for none either | `cast/common/certificate/cast_crl.cc`; `providers/cast/certificate/cast_crl.cc`, `cast_fallback_crl.h` |
| The certificate that was judged stays the connection's: no renegotiation, and no session taken up again | Satellite's own rule |

A build whose version ends in `-dev` takes one authority more, the certificate in the
file that `SATELLITE_CAST_DEV_ROOT` names, so that a developer's stand-in device can be
used. A release does not read the variable; `test_cast_development` holds it to that.

### Cast WebRTC media transport

Once device authentication passes and the receiver sends an SDP offer, Satellite
establishes a lean WebRTC media session over the shared screen UDP port without linking
a third-party WebRTC or SCTP library:

- **Ephemeral DTLS identity:** each Cast stream generates a fresh ECDSA P-256 key pair
  and self-signed certificate in memory (`src/net/dtls_transport.cpp`); the private key
  is never written to disk or reused across streams.
- **Constant-time peer fingerprint verification:** Satellite runs DTLS passively
  (`a=setup:passive`) over OpenSSL memory BIOs on `ScreenWorker`, requires a peer
  certificate, and compares its SHA-256 digest against the offer's `a=fingerprint:sha-256`
  in constant time before marking the transport established or exporting keys.
- **RFC 5764 SRTP key export and hygiene:** keying material is exported via
  `EXTRACTOR-dtls_srtp` for `SRTP_AEAD_AES_128_GCM`, `SRTP_AEAD_AES_256_GCM`, or
  `SRTP_AES128_CM_SHA1_80`; intermediate key buffers and session salts are wiped with
  `OPENSSL_cleanse`.
- **ICE-lite nomination and RFC 7675 consent:** only STUN Binding requests carrying a
  valid `MESSAGE-INTEGRITY` (HMAC-SHA1 over the negotiated ICE password) and
  `FINGERPRINT` are answered, and non-STUN datagrams (DTLS and SRTCP) are refused unless
  their source address matches the ICE-nominated peer. If valid STUN checks stop for 30 s,
  the stream is dropped.
- **SRTP/SRTCP replay and nonce protection:** same-SSRC NACK retransmissions resend the
  exact already-protected SRTP bytes (RFC 7714 §9.1) so an AES-GCM `(SSRC, ROC, seq)`
  nonce is never reused with modified AAD; outbound SRTCP refuses 31-bit index wrap;
  inbound SRTP and SRTCP enforce a per-SSRC 16,384-packet replay window. All four Cast media wire parsers
  (`fuzz_webrtc_sdp`, `fuzz_stun_wire`, `fuzz_rtcp_wire`, `fuzz_srtp_unprotect`) run in
  the Linux libFuzzer CI job.

---

## How CI prevents vulnerable code from shipping

Each repo runs the same shape of gates:

**On every PR** (blocking):

- Action-pin lint (`scripts/check-action-pins.sh`): every `uses:` line
  names a 40-character commit SHA followed by its `# vX.Y.Z`.
- Allowlist (`scripts/security-allowlist.py`): `.security/allowlist.yaml`
  entries must be complete, unexpired and at most 90 days out; they are the
  only place a vulnerability is accepted, and OSV-Scanner reads them.
- Dependency review: GitHub advisory DB (PR-only), blocking on a high-severity
  finding.
- OSV-Scanner 2.7.1 (`scripts/osv-scan.sh`): the tree's manifests (for
  Satellite, the helper's NuGet test packages) and the vendored components
  by upstream commit; a scan that finds no package fails.
- Gitleaks 8.30.1: secret scanning over the full history.
- CodeQL: `cpp` for `satellite` (first-party code; the byte-identical vendored
  components are OSV-Scanner's and the freshness gate's) / `dish-linux`, `swift` for `dish-mac`,
  `java-kotlin` + `cpp` for `dish-android`.

**On every tagged release** (also blocking):

- The tag must name `/VERSION`, and `CHANGELOG.md` must have its heading
  (`scripts/check-version-consistency.sh --tag`).
- Re-run of every PR-time gate against the tagged commit.
- Required-secrets gate: reports which platform signing secrets are
  missing for a tag (Windows Authenticode, Apple Developer ID +
  notarization, Android keystore). It is **advisory by default**:
  `satellite` currently ships without those certificates, so releases
  degrade to `-unsigned` artifacts instead of failing, and authenticity
  rests on cosign + SLSA provenance rather than an OS-vendor
  certificate. Setting the repository variable
  `ENFORCE_RELEASE_SIGNING=true` restores the hard failure for stable
  tags once the certificates exist.
- Artifact-level vulnerability scan: Grype 0.122.1, fails on HIGH and
  CRITICAL.
- SBOM generation: Syft 1.57.2, both SPDX-JSON and CycloneDX-JSON.
- `SHA256SUMS` over every artifact and the SBOMs.
- Cosign 3.1.4 keyless signing: every artifact and `SHA256SUMS` get one
  Sigstore bundle (`<file>.sigstore.json`), anchored in the Sigstore
  transparency log. Every pull request runs the same job as a dry run over
  the packages and installer it built, signed with a throwaway key.
- SLSA L3 build provenance: `slsa-framework/slsa-github-generator`
  emits `<repo>.intoto.jsonl`.

The result: a known-vulnerable dep, a missing signature, or a tampered
binary all fail the release before any artifact lands on the GitHub
Release page.

---

## Verifying a release artifact (consumer recipe)

This recipe works the same way for every release, every repo, every
platform; only the artifact filenames change. Releases cut after the shared
release-hardening workflow landed carry one Sigstore bundle per file
(`<file>.sigstore.json`); earlier releases (Satellite up to 2.3.0) carry a
`.sig` and a `.crt` per file and are verified the second way below. The tag is
bare `X.Y.Z` in every command.

### 0) Pre-requisites

```bash
# cosign 3.x: brew install cosign, or a release binary from
# github.com/sigstore/cosign/releases (check it against cosign_checksums.txt)
```

### 1) Download every file from the Release

```bash
TAG=X.Y.Z
REPO=<repo>     # satellite, dish-android, dish-ios, dish-mac, dish-windows, dish-linux
gh release download "$TAG" -R "TinkerNorth/$REPO" -D "$REPO-$TAG"
cd "$REPO-$TAG"
```

You should see the platform artifacts, `SHA256SUMS` with its signature,
`<product>.sbom.spdx.json` and `<product>.sbom.cdx.json`, and
`<product>.intoto.jsonl` (the SLSA L3 provenance).

### 2) Releases after the shared workflow: one bundle per file

```bash
# SHA256SUMS was signed by this repository's release workflow, on this tag.
cosign verify-blob \
  --bundle SHA256SUMS.sigstore.json \
  --certificate-identity "https://github.com/TinkerNorth/$REPO/.github/workflows/_release_harden.yml@refs/tags/$TAG" \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com \
  SHA256SUMS

# Every file you downloaded matches it (macOS: shasum -a 256 -c).
sha256sum --ignore-missing -c SHA256SUMS
```

The identity is exact, not a regular expression, and names
`_release_harden.yml` because the certificate's identity is the workflow that
ran the signing step. To verify one file on its own, run the same
`cosign verify-blob` with `--bundle <file>.sigstore.json` and `<file>`.

### 3) Releases up to Satellite 2.3.0: `.sig` and `.crt`

Satellite signed these in the reusable `_release_harden.yml` too, so the
identity names that file. cosign 3 still verifies them with the deprecated
flags (it prints two deprecation lines):

```bash
cosign verify-blob \
  --certificate SHA256SUMS.crt --signature SHA256SUMS.sig \
  --certificate-identity "https://github.com/TinkerNorth/$REPO/.github/workflows/_release_harden.yml@refs/tags/$TAG" \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com \
  SHA256SUMS
shasum -a 256 --ignore-missing -c SHA256SUMS
```

(Run against Satellite 2.3.0 with cosign 3.1.4: `Verified OK` for
`SHA256SUMS` and for `satellite_2.3.0_amd64.deb`'s own `.sig` and `.crt`,
and the `.deb` `OK` against `SHA256SUMS`. Other repositories' earlier
releases name `release.yml` or `_release_harden.yml` in the identity; read
the workflow out of the certificate.)

### 4) The SLSA L3 provenance

`<product>.intoto.jsonl` is a Sigstore bundle whose statement names every
released file by SHA-256. It is signed by the SLSA generator at the exact
commit the workflow pins, which `slsa-verifier` refuses ("invalid ref") because
that is not a release tag, so verify it with cosign, naming the generator's
commit from the provenance's `builder.id`:

```bash
cosign verify-blob-attestation \
  --bundle "satellite.intoto.jsonl" --type slsaprovenance \
  --certificate-identity "https://github.com/slsa-framework/slsa-github-generator/.github/workflows/generator_generic_slsa3.yml@f7dd8c54c2067bafc12ca7a55595d5ee9b75204a" \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com \
  satellite_2.3.0_amd64.deb
```

(`Verified OK` against Satellite 2.3.0's `.deb`. The commit is the generator
v2.1.0 the workflow pins; use the one in the provenance you are checking.)

### 5) (Optional) Inspect the SBOM

```bash
jq -S . satellite.sbom.spdx.json | less
```

---

## Known gaps

- **slsa-verifier refuses the provenance.** The generator is called by
  commit SHA, which slsa-verifier rejects as "not a release tag"; cosign
  verifies the same provenance (step 4 above).
- **Branch protection on `main`.** Changes land through pull requests.
  On `satellite`, `main` requires the CI, security and CodeQL checks to pass
  and the branch to be up to date before a merge; the other repos carry
  their own rules, which this file does not restate.
- **Vendored-header scanners.** `satellite/lib/` and
  `satellite/vigem/include/` are not understood by ecosystem scanners.
  `scripts/vendored-osv-lockfile.sh` hands OSV-Scanner the upstream
  commit each [`lib/VENDORED.md`](lib/VENDORED.md) pin names, so an OSV
  advisory whose git range covers a pinned commit fails CI. OSV cannot
  place every advisory on a release commit (libsodium tags its releases
  on a branch its fixes do not descend from), so each refresh also
  reviews the upstream's advisories by hand, and the
  `vendored-freshness` CI job fails if any `Last-vendored:` date is
  more than 90 days old. This is best-effort, not exhaustive; file an
  advisory if you spot a vendored component that's missing from
  `VENDORED.md`.
- **Controller audio loads a kernel USB transport, and its personas are
  deliberately indistinguishable from real hardware.** An emulated
  DualSense or DualShock 4 v2 can present the pad's own microphone and
  speaker to Windows. Those "composite" personas are served over
  HIDMaestro's bundled WHLK-certified usbip-win2 kernel USB transport,
  which HIDMaestro installs the first time such a controller is created.
  Every other Satellite path on Windows is user-mode; this one is not.
  The `controllerAudio` setting (Settings > Controller audio, on by
  default, `GET /api/server/capabilities` reports it per backend as
  `audio` and host-wide as `controllerAudio.enabled`) turns it off, and
  with it off the transport is never installed. Only that master switch
  does: the `controllerAudioMic` and `controllerAudioSpeaker` settings
  beside it gate the wire rather than the persona, so turning both off
  stops the network traffic while the composite pad, and therefore the
  kernel transport, is still created. Two consequences worth stating
  plainly rather than discovering:
  - A composite persona is **not identifiable as virtual** from the HID
    node. It enumerates under `ROOT\HIDMAESTRO_UDE`, four parents above
    the HID device, so software that checks a pad's own device path,
    VID/PID or container id sees a real DualSense. That is the point (a
    pad that announces itself as emulated is a pad games refuse), but it
    means Satellite cannot be used to satisfy an anti-cheat or
    attestation requirement, and we will not treat "software could not
    tell it was virtual" as a vulnerability.
  - Microphone audio from a client crosses the encrypted session and is
    written to the emulated pad's mic endpoint, where any application on
    the host can record it exactly as it could from a physically plugged
    controller. Satellite never stores it and never sends it anywhere but
    that endpoint. The client owns muting: a muted client sends no audio
    at all rather than sending silence. `controllerAudioMic` off makes the
    host drop those frames before decode, but that is a host-side routing
    choice, not a privacy guarantee a client can rely on; the endpoint
    still exists either way.
- **macOS virtual pads are entitlement-gated.** The macOS backend
  synthesizes virtual DualShock 4 controllers via `IOHIDUserDevice`,
  which requires the `com.apple.developer.hid.virtual.device`
  entitlement. No entitled build has shipped: the released
  `satellite-macos-stub-*` artifacts, CI artifacts and local builds detect the missing entitlement at runtime
  and fall back to the historical inert backend: the protocol stack
  runs, but every controller descriptor applies as
  `backendUnavailable`. The CI artifact name
  (`satellite-macos-stub-...`) reflects that fallback. Don't open a
  vulnerability report for the absence of virtual-gamepad creation in
  an unentitled build; it's the documented, probe-enforced fallback.
  The stub links Homebrew's libsodium, OpenSSL and opus from
  `/opt/homebrew` rather than bundling them, so their security updates
  come from `brew upgrade`, not from a Satellite release.
