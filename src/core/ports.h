// SPDX-License-Identifier: LGPL-3.0-or-later

// Outbound port interfaces (hexagonal). SessionService depends only on these;
// concrete adapters implement them, injected via constructor.
#pragma once

#include "controller_db.h"
#include "types.h"
#include "update_types.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <string_view>
#include <vector>

// Virtual gamepad synthesis. Windows: ViGEmAdapter (ViGEmBus). Linux:
// GamepadAdapter (/dev/uinput). macOS: MacHidGamepadAdapter (IOHIDUserDevice;
// inert without the HID virtual-device entitlement, isBusOpen() then false).
//
// Rumble flow: the game on the receiver host writes the virtual device's rumble
// channel; the adapter delivers those to the single sink registered via
// setRumbleCallback (installed by SessionService at construction) to be
// encrypted and forwarded back to the dish.
class IGamepadPort {
  public:
    virtual ~IGamepadPort() = default;

    virtual bool ensureBusOpen() = 0; // lazy open; true if usable
    virtual void closeBus() = 0;
    virtual bool isBusOpen() const = 0;

    // Plug a virtual device of the given materialization identity. The adapter
    // records the identity per serial so submitReport packs the right report.
    virtual bool pluginDevice(uint32_t serial, GamepadIdentity identity) = 0;

    virtual bool pluginDevicePreferring(uint32_t serial, GamepadIdentity identity,
                                        const std::string& /*preferredBackend*/) {
        return pluginDevice(serial, identity);
    }

    virtual const char* backendId() const { return ""; }

    virtual const char* backendIdForSerial(uint32_t serial) const {
        return isDevicePlugged(serial) ? backendId() : "";
    }

    // Can this backend materialize `identity`? Gates per-backend catalog offers
    // and the invalidType apply result. Default = the two universally-emulable
    // identities; adapters widen or narrow.
    virtual bool supportsIdentity(GamepadIdentity identity) const {
        return identity == GamepadIdentity::Xbox || identity == GamepadIdentity::DS4;
    }

    // True iff the device is gone (or was never plugged). False means removal
    // was unconfirmed: the caller MUST quarantine the serial so a zombie target
    // can't poison the next plug on it.
    virtual bool unplugDevice(uint32_t serial) = 0;

    // Adapter truth for "a virtual device exists on this serial right now".
    // Default mirrors the legacy inference for backends without slot state.
    virtual bool isDevicePlugged(uint32_t serial) const { return serial != 0; }

    // Submit input for a plugged serial; the adapter packs per the identity it
    // recorded at plug.
    virtual bool submitReport(uint32_t serial, const GamepadReport& report) = 0;

    // The whole INPUT frame, the one the core submits. A backend with nowhere
    // to put an extended button keeps this default, which drops the word.
    virtual bool submitInput(uint32_t serial, const InputReport& input) {
        return submitReport(serial, input.pad);
    }

    // The maintenance tick, off the hot path (the reaper thread, every
    // RUMBLE_REFRESH_MS / 2). Every Dish client sends INPUT on change only,
    // while a real pad reports continuously, and some consumers depend on
    // that: Sony's own pad library opens a pad by waiting for its next input
    // report and reads one whose reports stop as gone. A backend whose pads
    // are read that way re-publishes an idle pad's last state here, with its
    // free-running clocks advanced, exactly as the pad itself would. Default
    // no-op: XInput and evdev consumers keep state, not streams.
    virtual void refreshIdleInput() {}

    // The maintenance tick again, off the hot path. A backend whose driver can
    // change under a plugged pad, with nothing to say so, reads again what it
    // checked at plug, and holds or stops a pad that no longer passes. Default
    // no-op.
    virtual void recheckDrivers() {}

    // After recheckDrivers, on the same tick: the serials whose virtual device
    // the backend has lost for good, because the host removed it, it failed
    // and stayed failed, or the process serving it died. The core unplugs each
    // one and vacates its slot, so its client plugs the pad again. A serial
    // stays listed until it is unplugged. Default: none.
    virtual std::vector<uint32_t> lostSerials() const { return {}; }

    // A cheap hint, read without any lock on every maintenance tick: might a
    // serial be lost? Only then does the tick take the topology lock and read
    // lostSerials, which decides. Default: the list itself.
    virtual bool anyLost() const { return !lostSerials().empty(); }

    // Called inside a topology change, with service.topology alone held: the
    // serials whose unconfirmed unplug (each one the core quarantined) the
    // backend has since seen through, so the core may hand them out again,
    // each named by the backend that saw it through, since only that
    // backend's quarantine of it ends there. Each is reported once. Default:
    // none.
    virtual std::vector<SettledSerial> settledSerials() { return {}; }

    // What the host's user has disabled of the serial's virtual device (in
    // Windows' Device Manager). With every input presentation disabled the
    // backend writes nothing to it until one is enabled again, and the core
    // keeps its slot; with its audio function disabled the backend holds its
    // microphone. Any thread. Default: nothing.
    virtual HostDisabled hostDisabled(uint32_t /*serial*/) const { return {}; }

    // The serial's persona carries the pad's audio function (HIDMaestro's
    // composite), as plugged: false after a fallback to the input-only one.
    // Any thread, without a lock. Default: no backend but HIDMaestro has one.
    virtual bool hasAudioPersona(uint32_t /*serial*/) const { return false; }

    // Rumble sink, invoked from a platform worker thread. Must stay callable
    // until the adapter is destroyed (SessionService outlives it).
    using RumbleCallback = std::function<void(uint32_t serial, const RumbleReport& report)>;
    virtual void setRumbleCallback(RumbleCallback cb) = 0;

    // Submit an IMU sample. Default no-op; only DS4-capable backends override.
    virtual bool submitMotion(uint32_t /*serial*/, const MotionReport& /*report*/) { return false; }

    // Does this backend have an IMU surface for `controllerType`? CAP_MOTION is
    // what the sender streams; this is what the receiver can land. Default false;
    // ViGEm/uinput override true for the motion-capable types
    // (controllerTypeHasMotion). Surfaced as CtrlInfo::motionSinkSupportedForType.
    virtual bool supportsMotionForType(uint8_t /*controllerType*/) const { return false; }

    // True iff the per-serial IMU sink was created at plug-in. False means the
    // kernel rejected the accelerometer device. Lets the UI tell "no game
    // subscribed" from "couldn't create the IMU node". Default true.
    virtual bool motionBackendOk(uint32_t /*serial*/) const { return true; }

    // Battery update. Default no-op. Windows DS4 wires this to the DS4_REPORT_EX
    // battery byte; other backends drop (SessionService still caches).
    virtual bool submitBattery(uint32_t /*serial*/, const BatteryReport& /*report*/) {
        return false;
    }

    // Touchpad sample (TOUCHPAD_MODE_DS4). Xbox pads have no surface and the
    // default no-op drops it (SessionService still caches for the web UI).
    virtual bool submitTouchpad(uint32_t /*serial*/, const TouchpadReport& /*report*/) {
        return false;
    }

    // Inject a relative mouse frame (TOUCHPAD_MODE_MOUSE). `dx`/`dy` are pixels;
    // `buttons` are levels (not edges), so the adapter emits press/release only on
    // change. `wheelV` is a signed wheel event, 120 per notch, already de-duplicated
    // by the caller. Host-global, not keyed on a serial.
    virtual bool submitRelativeMouse(int /*dx*/, int /*dy*/, const MouseButtons& /*buttons*/,
                                     int /*wheelV*/) {
        return false;
    }

    // Protocol 7 extended relative mouse (5 buttons + 2D wheel). Defaults to submitRelativeMouse.
    virtual bool submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                                       int /*wheelH*/) {
        return submitRelativeMouse(dx, dy, buttons, wheelV);
    }

    // Protocol 7 absolute pointer (xNorm/yNorm in 0..65535 over active display).
    virtual bool submitAbsolutePointer(uint16_t /*xNorm*/, uint16_t /*yNorm*/,
                                       const MouseButtons& /*buttons*/, uint8_t /*flags*/,
                                       int /*wheelV*/ = 0, int /*wheelH*/ = 0) {
        return false;
    }

    // Protocol 8 display-scoped absolute pointer (projects xNorm/yNorm onto the
    // display identified by `displayKey` inside LockFreeDisplayRectTable).
    virtual bool submitAbsolutePointerOnDisplay(uint32_t /*displayKey*/, uint16_t xNorm,
                                                uint16_t yNorm, const MouseButtons& buttons,
                                                uint8_t flags, int wheelV = 0, int wheelH = 0) {
        return submitAbsolutePointer(xNorm, yNorm, buttons, flags, wheelV, wheelH);
    }

    // Protocol 7 keyboard injection (USB HID Usage Page 0x07).
    virtual bool submitKeyboard(uint16_t /*hidUsage*/, uint16_t /*modifiers*/, uint8_t /*flags*/) {
        return false;
    }
    virtual void releaseAllKeys() {}

    // Protocol 7 UTF-8 text injection (IME / dead-key friendly).
    virtual bool submitText(std::string_view /*utf8*/) { return false; }

    // Protocol 7 multi-touch & stylus injection.
    virtual bool submitTouch(const TouchReport& /*report*/) { return false; }
    virtual bool submitPen(const PenReport& /*report*/) { return false; }

    // Whether submitRelativeMouse can reach the host. Drives the mouseControl
    // host-feature grant. Default false so inert backends deny rather than
    // silently swallow the stream.
    virtual bool supportsRelativeMouse() const { return false; }
    virtual bool supportsKeyboard() const { return false; }
    virtual bool supportsAbsolutePointer() const { return false; }
    virtual bool supportsTouchPen() const { return false; }

    // Lightbar sink, independent of rumble, so a game that only sets colour
    // still drives the LED. Backends without one install a no-op stub.
    using LightbarCallback = std::function<void(uint32_t serial, uint8_t r, uint8_t g, uint8_t b)>;
    virtual void setLightbarCallback(const LightbarCallback& /*cb*/) {}

    // DualSense adaptive-trigger sink: fires with the raw left/right effect
    // blocks whenever a game rewrites them on the virtual pad. Only backends
    // that surface raw DS5 output reports (HIDMaestro) ever call it.
    using TriggerEffectsCallback =
        std::function<void(uint32_t serial, const TriggerEffectsReport& report)>;
    virtual void setTriggerEffectsCallback(const TriggerEffectsCallback& /*cb*/) {}

    // Player-indicator LED sink (DualSense 5-LED bar, Switch Pro 4 LEDs).
    using PlayerLedsCallback = std::function<void(uint32_t serial, uint8_t ledMask)>;
    virtual void setPlayerLedsCallback(const PlayerLedsCallback& /*cb*/) {}

    // Controller audio: the emulated pad's OWN endpoints, never host game
    // audio. Only a backend that can materialize an audio-carrying persona
    // (HIDMaestro's composite profiles) wires any of the three; the defaults
    // keep every other backend inert rather than silently swallowing PCM.

    // Push one AUDIO_FRAME_MS window into the pad's microphone endpoint:
    // `samples` mono frames at AUDIO_SAMPLE_RATE_HZ. False = no mic endpoint on
    // this serial, which is not an error (senders keep streaming).
    virtual bool submitMicAudioPcm(uint32_t /*serial*/, const int16_t* /*mono48k*/,
                                   size_t /*samples*/) {
        return false;
    }

    // Speaker sink: fires with the PCM a game wrote to the pad's speaker /
    // headset endpoint. `frames` counts per-channel frames; the buffer is
    // interleaved stereo at AUDIO_SAMPLE_RATE_HZ and is valid ONLY for the
    // duration of the call (it aliases the backend's ring).
    using SpeakerAudioCallback =
        std::function<void(uint32_t serial, const int16_t* stereo48k, size_t frames)>;
    virtual void setSpeakerAudioCallback(const SpeakerAudioCallback& /*cb*/) {}

    // Haptic sink: the PCM a game wrote to channels 3/4 of the same endpoint,
    // the two voice-coil actuators, left first. Same framing and lifetime
    // rules as the speaker sink. Only a persona whose OUT endpoint carries
    // the haptics lanes (the DualSense composite) ever fires it.
    using HapticAudioCallback =
        std::function<void(uint32_t serial, const int16_t* stereo48k, size_t frames)>;
    virtual void setHapticAudioCallback(const HapticAudioCallback& /*cb*/) {}

    // Mic-mute LED sink: the MIC_LED_STATE_* the game asked the pad's mute lamp
    // for. Separate from the player LEDs; different lamp, different report bit.
    using MicLedCallback = std::function<void(uint32_t serial, uint8_t state)>;
    virtual void setMicLedCallback(const MicLedCallback& /*cb*/) {}
};

// Send encrypted UDP packets to clients.
class IClientPort {
  public:
    virtual ~IClientPort() = default;

    // Cold-path / test variant with a string IP already on hand.
    virtual void updateClientAddr(uint32_t token, const std::string& ip, uint16_t port) = 0;

    // Hot-path variant: IPv4 in network byte order. Default no-op so the entry
    // point doesn't drag winsock into every consumer; ClientAdapter overrides it.
    virtual void updateClientAddrV4(uint32_t /*token*/, uint32_t /*ipv4NetworkOrder*/,
                                    uint16_t /*port*/) {}

    virtual void removeClientAddr(uint32_t token) = 0;

    // Enriched heartbeat ack (0x0003). Payload: backendAvailable(1) +
    // totalActiveControllers(1) + epoch(u16 BE) + bitmap(u16 BE).
    // `backendAvailable` carries the lazy bus-open state (`isBusOpen()`): false
    // with totalActiveControllers == 0 means the bus is idle/closed, not that
    // the virtual gamepad driver is missing (driver availability comes from
    // GET /api/server/capabilities).
    virtual void sendHeartbeatAck(const SessionEndpoint& to, bool backendAvailable,
                                  uint8_t totalActiveControllers, uint16_t epoch,
                                  uint16_t activeBitmap) = 0;

    // Best-effort close notify (0x000F), payload reason(1) = CLOSE_REASON_*.
    // Must be sent BEFORE teardown while the session key and address exist.
    virtual void sendSessionClose(const Connection& conn, uint8_t reason) = 0;

    // Rumble (0x0009), 7-byte payload: ctrlIdx u8, strongMag u16 BE, weakMag
    // u16 BE, durMs u16 BE. Motor only; lightbar has its own message.
    virtual void sendRumble(const Connection& conn, uint8_t ctrlIdx,
                            const RumbleReport& report) = 0;

    // Lock-free hot-path rumble send using a SessionEndpoint (used by
    // AudioWorker when reducing haptic audio without locking service.state).
    // Default constructs a stack Connection and forwards to sendRumble so mock
    // ports in tests keep working without overriding.
    virtual void sendRumbleEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                    const RumbleReport& report) {
        Connection tmp;
        tmp.token = to.token;
        std::memcpy(tmp.sessionKey, to.key, CRYPTO_KEY_SIZE);
        tmp.hot = to.slot;
        sendRumble(tmp, ctrlIdx, report);
    }

    // Lightbar (0x000D), payload: ctrlIdx u8, r/g/b u8x3.
    virtual void sendLightbar(const Connection& conn, uint8_t ctrlIdx, uint8_t r, uint8_t g,
                              uint8_t b) = 0;

    virtual void sendLightbarEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx, uint8_t r,
                                      uint8_t g, uint8_t b) {
        Connection tmp;
        tmp.token = to.token;
        std::memcpy(tmp.sessionKey, to.key, CRYPTO_KEY_SIZE);
        tmp.hot = to.slot;
        sendLightbar(tmp, ctrlIdx, r, g, b);
    }

    // Trigger effects (0x0010), 23-byte payload: ctrlIdx u8, left block (11),
    // right block (11), raw DS5 bytes.
    virtual void sendTriggerEffects(const Connection& conn, uint8_t ctrlIdx,
                                    const TriggerEffectsReport& report) = 0;

    virtual void sendTriggerEffectsEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                            const TriggerEffectsReport& report) {
        Connection tmp;
        tmp.token = to.token;
        std::memcpy(tmp.sessionKey, to.key, CRYPTO_KEY_SIZE);
        tmp.hot = to.slot;
        sendTriggerEffects(tmp, ctrlIdx, report);
    }

    // Player LEDs (0x0011), payload: ctrlIdx u8, ledMask u8.
    virtual void sendPlayerLeds(const Connection& conn, uint8_t ctrlIdx, uint8_t ledMask) = 0;

    virtual void sendPlayerLedsEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                        uint8_t ledMask) {
        Connection tmp;
        tmp.token = to.token;
        std::memcpy(tmp.sessionKey, to.key, CRYPTO_KEY_SIZE);
        tmp.hot = to.slot;
        sendPlayerLeds(tmp, ctrlIdx, ledMask);
    }

    // Speaker audio (0x0013): ctrlIdx u8, seq u16 BE, then one 20 ms Opus
    // packet. Lossy by contract: no ack, no retransmit, no reordering on this
    // side; the receiver conceals gaps with Opus FEC/PLC.
    virtual void sendSpeakerAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                                  const uint8_t* opus, size_t opusLen) = 0;

    // HD haptics (0x0015): same shape as speaker audio, one 20 ms stereo Opus
    // packet of the pad's two actuator lanes. Same lossy doctrine.
    virtual void sendHapticAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                                 const uint8_t* opus, size_t opusLen) = 0;

    // Mic-mute LED (0x0014), payload: ctrlIdx u8, state u8 (MIC_LED_STATE_*).
    virtual void sendMicLed(const Connection& conn, uint8_t ctrlIdx, uint8_t state) = 0;

    virtual void sendMicLedEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx, uint8_t state) {
        Connection tmp;
        tmp.token = to.token;
        std::memcpy(tmp.sessionKey, to.key, CRYPTO_KEY_SIZE);
        tmp.hot = to.slot;
        sendMicLed(tmp, ctrlIdx, state);
    }

    // Pointer refusal status (0x0017, protocol 5), payload: state u8
    // (POINTER_REFUSED_ACTIVE = 1, POINTER_REFUSED_CLEARED = 0). Lock-free
    // hot send from PointerWorker under RX_POINTER_PARTICIPANT.
    virtual void sendPointerRefused(const SessionEndpoint& to, uint8_t state) = 0;

    // Protocol 7 session mode notice (0x0020, 8 bytes). Default no-op for mock ports.
    virtual void sendSessionMode(const SessionEndpoint& /*to*/, const SessionModeMessage& /*msg*/) {
    }
};

// Socket lifecycle seam implemented by ClientAdapter so net/receiver.cpp binds
// and flushes the shared UDP socket without depending on src/adapters/.
class IClientTransport : public IClientPort {
  public:
    virtual void setSocketHandle(intptr_t handle) = 0;
    virtual void flush() noexcept = 0;
};

// The screen state notice (0x0018, protocol 6), payload: screenEpoch u32 BE.
// Its own port, so a client port without a screen lane stays as it is. Called on
// the receive thread at a heartbeat and on whichever thread moved the epoch, so
// an implementation never waits: a notice behind a send in progress goes out
// right after it, and a newer epoch replaces one still waiting.
class IScreenNoticePort {
  public:
    virtual ~IScreenNoticePort() = default;

    virtual void sendScreenState(const SessionEndpoint& to, uint32_t screenEpoch) = 0;
};

// How a session ended, as the screen's owner needs to know it. Not on the wire: a
// device is told a CLOSE_REASON_*, and one that went silent is told nothing.
enum class SessionEnding : uint8_t {
    Shutdown,
    Closed,   // the device closed it, or paired again
    TimedOut, // the device went silent
    Kicked,   // the operator did
    Unpaired, // the operator or the device itself removed the pairing
};

// The grants of the screen are numbered as they are made. `grant` is the newest one
// when the session ended: a stream made under a later one is not this session's, however
// late the news of its end comes.
struct EndedSession {
    std::string deviceId;
    uint64_t grant = 0;
    bool operator==(const EndedSession&) const = default;
};

// The other way round: what the sessions tell the owner of the screen's streams.
// Every way a session ends comes through here, so no stream outlives the session
// that was allowed it. Called outside every lock of the session service.
class IScreenSessionsPort {
  public:
    virtual ~IScreenSessionsPort() = default;

    // A device whose last session with the screen grant ended. An unpaired one is told
    // of even when it had none.
    virtual void onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) = 0;
    // The session lives on without the screen grant.
    virtual void onScreenGrantLost(const EndedSession& session) = 0;
    // The switch, or what this PC can show, changed.
    virtual void onScreenPolicyChanged() = 0;
};

class ILogPort {
  public:
    virtual ~ILogPort() = default;

    virtual void logMsg(LogLevel level, const std::string& source, const std::string& message) = 0;
};

// OTA update IO. All long-running methods are synchronous; UpdateService runs
// them on a dedicated worker thread so the tray + http threads stay responsive.
//   Windows: WinHTTP, SatelliteSetup-X.Y.Z.exe, Inno /VERYSILENT, relaunch.
//   macOS:   NSURLSession, .zip, atomic satellite.app swap, relaunch.
//   Linux:   libcurl, .AppImage replace-in-place, or `apt upgrade` (Manual).
class IUpdaterPort {
  public:
    virtual ~IUpdaterPort() = default;

    // Resolve the latest release for channel ("stable"/"prerelease"). Sets
    // out.available=true iff strictly newer than currentVersion. outError
    // carries a user-displayable message on failure.
    virtual bool fetchLatestRelease(const std::string& channel, const std::string& currentVersion,
                                    UpdateInfo& out, std::string& outError) = 0;

    // Download `info`'s artifact to a temp location, reporting progress. `cancel`
    // (when non-null) is polled; if it flips true the download aborts and
    // returns false with outError="cancelled".
    virtual bool downloadArtifact(
        const UpdateInfo& info,
        const std::function<void(uint64_t bytesSoFar, uint64_t totalBytes)>& onProgress,
        const std::atomic<bool>* cancel, std::string& outLocalPath, std::string& outError) = 0;

    // Verify SHA-256 against info.assetSha256. If the release shipped no digest,
    // the adapter may return true, but must never return true on a mismatch.
    virtual bool verifyArtifact(const std::string& localPath, const UpdateInfo& info,
                                std::string& outError) = 0;

    // Apply the artifact and typically exit so the installer can replace the
    // binary. Caller owns the graceful-shutdown sequence after this returns true.
    // No-op true when Manual.
    virtual bool applyUpdate(const std::string& localPath, const UpdateInfo& info,
                             std::string& outError) = 0;

    // Stable install-lineage id: "windows", "macos", "linux-appimage",
    // "linux-deb" (manual apt), or "linux-portable" (manual upgrade).
    virtual std::string platformId() const = 0;
};

// One GET's outcome as the controller database check reads it.
enum class DbFetch : uint8_t { Ok, NotModified, Failed };

struct DbFetchResponse {
    DbFetch outcome = DbFetch::Failed;
    std::string body;
    std::string etag;
};

// Controller database IO: the fetch, the digest, the bundled copy and the
// cache. ControllerDbService runs every call on its own worker thread.
class IControllerDbPort {
  public:
    virtual ~IControllerDbPort() = default;

    // GET `url`, sending If-None-Match when `ifNoneMatch` is not empty. The
    // request carries no query, no identifier and the platform's default user
    // agent; anything but a 200 or a 304 is Failed.
    virtual DbFetchResponse fetch(const std::string& url, const std::string& ifNoneMatch) = 0;

    virtual std::string sha256Hex(const std::string& bytes) = 0;

    virtual bool readBundled(satellite::ControllerDbFiles& out) = 0;
    virtual bool readCache(satellite::ControllerDbFiles& out) = 0;

    // Each file written beside its name and renamed over it, the manifest
    // last: a reader checks every file against the manifest, so a set torn
    // between two versions fails that check and is never loaded.
    virtual bool writeCache(const satellite::ControllerDbFiles& files) = 0;

    // Unix seconds.
    virtual int64_t nowEpoch() = 0;
};
