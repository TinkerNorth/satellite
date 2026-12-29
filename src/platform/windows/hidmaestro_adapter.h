// SPDX-License-Identifier: LGPL-3.0-or-later
// Hot path: per-serial state is a flat array (no hash lookups); each slot owns
// the duplicated section view + event handles and a persistent payload buffer,
// so a submit is pack + one seqlock write + SetEvent — no allocations, no
// syscall beyond the doorbell, no managed code. The elevated device lifecycle
// (driver install, SwDevice creation, section creation, handle duplication)
// lives behind IHidMaestroProvisioner and only runs at plug/unplug time.
//
// Controller audio adds per-serial workers (the speaker ring drain, and on a
// DualSense the haptic ring drain) alongside the output-ring worker, with the
// same doorbell/cancel/join lifecycle. Rate conversion between the persona's
// endpoints and the pinned wire rate happens here rather than in the helper,
// because here it is unit-tested; see hidmaestro_audio_wire.h for what
// crosses the rings.
#pragma once

#include "core/audio/audio_resampler.h"
#include "core/gamepad_backend.h"
#include "core/hidmaestro_device_watch.h"
#include "core/hidmaestro_version.h"
#include "core/ports.h"
#include "core/tracked_mutex.h"
#include "hidmaestro_audio_wire.h"
#include "hidmaestro_provisioner.h"
#include "pointer_inject.h"
#include "touch_pen_inject.h"
#include "hidmaestro_report.h"
#include "hidmaestro_wire.h"

#include <winsock2.h>
#include <windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

// How long a Sony pad may sit without a frame before the maintenance tick
// re-publishes its last state. A real DualSense reports every 4 ms whether or
// not anything moved; Sony's own pad library (libScePad, which games like 007
// First Light drive the DualSense through) opens a pad by waiting for its
// next input report and reads one whose reports stop as gone, while every
// Dish client sends INPUT on change only. 100 ms keeps a pad alive at a rate
// nothing notices, and bounds the open wait to a tick or two. Only the Sony
// identities need it: XInput and the Switch stack keep state, not streams.
inline constexpr int SONY_IDLE_REPORT_MS = 100;

class HidMaestroAdapter : public IGamepadPort {
  public:
    // Read at every plug rather than cached, so flipping the `controllerAudio`
    // setting takes effect on the next pad without a restart and without this
    // adapter having to be told. Absent = audio off, which is the right
    // default for a decision that can install a kernel driver.
    using AudioEnabledFn = std::function<bool()>;

    // Fired either side of a plug that actually asked for an audio-carrying
    // persona, so the default-endpoint guard can snapshot before the endpoint
    // exists and start watching once it does.
    using CompositePlugHook = std::function<void()>;
    void setCompositePlugHooks(CompositePlugHook before, CompositePlugHook after);

    HidMaestroAdapter(satellite::hidmaestro::IHidMaestroProvisioner& provisioner, ILogPort& log,
                      AudioEnabledFn audioEnabled = {});
    ~HidMaestroAdapter() override;

    bool ensureBusOpen() override;
    void closeBus() override;
    bool isBusOpen() const override;
    bool pluginDevice(uint32_t serial, GamepadIdentity identity) override;
    bool supportsIdentity(GamepadIdentity identity) const override;
    const char* backendId() const override { return BACKEND_ID_HIDMAESTRO; }
    bool unplugDevice(uint32_t serial) override;
    bool isDevicePlugged(uint32_t serial) const override;
    bool submitReport(uint32_t serial, const GamepadReport& report) override;
    bool submitInput(uint32_t serial, const InputReport& input) override;
    // Re-publishes every plugged Sony pad that has gone SONY_IDLE_REPORT_MS
    // without a frame, clocks advanced, state unchanged (see the constant).
    void refreshIdleInput() override;
    // The version section and the device watch, read again on the maintenance
    // tick: a pad either one holds is written nothing until both let it go.
    void recheckDrivers() override;
    std::vector<uint32_t> lostSerials() const override;
    bool anyLost() const override;
    std::vector<SettledSerial> settledSerials() override;
    HostDisabled hostDisabled(uint32_t serial) const override;
    void setRumbleCallback(RumbleCallback cb) override;
    void setLightbarCallback(const LightbarCallback& cb) override;
    void setTriggerEffectsCallback(const TriggerEffectsCallback& cb) override;
    void setPlayerLedsCallback(const PlayerLedsCallback& cb) override;
    void setSpeakerAudioCallback(const SpeakerAudioCallback& cb) override;
    void setHapticAudioCallback(const HapticAudioCallback& cb) override;
    void setMicLedCallback(const MicLedCallback& cb) override;
    bool submitMicAudioPcm(uint32_t serial, const int16_t* mono48k, size_t samples) override;
    // Published at plug, read without busMtx_: the core asks under service.state.
    bool hasAudioPersona(uint32_t serial) const override;

    // True once this serial's persona actually presented the endpoint, i.e.
    // the composite materialized and the helper handed over the ring. Exposed
    // for tests and diagnostics; the wire caps come from the catalog.
    bool hasSpeakerEndpoint(uint32_t serial) const;
    bool hasMicEndpoint(uint32_t serial) const;
    bool hasHapticEndpoint(uint32_t serial) const;

    bool submitMotion(uint32_t serial, const MotionReport& report) override;
    bool submitBattery(uint32_t serial, const BatteryReport& report) override;
    bool submitTouchpad(uint32_t serial, const TouchpadReport& report) override;
    bool submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) override;
    bool submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                               int wheelH) override;
    bool supportsRelativeMouse() const override { return true; }
    bool submitAbsolutePointer(uint16_t normX, uint16_t normY, const MouseButtons& buttons,
                               uint8_t flags, int wheelV = 0, int wheelH = 0) override;
    bool submitAbsolutePointerOnDisplay(uint32_t displayKey, uint16_t normX, uint16_t normY,
                                        const MouseButtons& buttons, uint8_t flags, int wheelV = 0,
                                        int wheelH = 0) override;
    bool supportsAbsolutePointer() const override { return true; }
    bool submitKeyboard(uint16_t hidUsage, uint16_t modifiers, uint8_t flags) override;
    void releaseAllKeys() override;
    bool submitText(std::string_view utf8) override;
    bool submitTouch(const TouchReport& report) override;
    bool submitPen(const PenReport& report) override;
    bool supportsKeyboard() const override { return true; }
    bool supportsTouchPen() const override { return true; }
    bool supportsMotionForType(uint8_t controllerType) const override;

#ifdef SATELLITE_BUILD_TESTS
    void setIdleReportIntervalForTest(std::chrono::milliseconds interval) {
        idleReportInterval_ = interval;
    }
    void setVersionDeadlineForTest(std::chrono::milliseconds deadline) {
        versionDeadline_ = deadline;
    }
    void setVersionPinsForTest(satellite::hidmaestro::VersionPins pins) {
        versionPins_ = std::move(pins);
    }
    void setWatchPolicyForTest(satellite::hidmaestro::WatchPolicy policy) {
        watchPolicyOverride_ = policy;
    }
    satellite::hidmaestro::WriteGate gateForTest(uint32_t serial) const {
        return io_[serial].gate.load(std::memory_order_acquire);
    }
    std::atomic<uint32_t>& inputInFlightForTest(uint32_t serial) {
        return io_[serial].inputInFlight;
    }
    std::atomic<uint32_t>& micInFlightForTest(uint32_t serial) { return io_[serial].micInFlight; }
#endif

  private:
    struct OutputWorker {
        std::thread th;
        HANDLE cancel = nullptr;
    };

    // Slot 0 unused so indexing matches wire-level serial numbers. Views and
    // handles are the duplicated objects the provisioner handed over; payload
    // persists across frames so a submit never allocates.
    struct IoSlot {
        GamepadIdentity identity = GamepadIdentity::Xbox;
        uint8_t* inputView = nullptr;
        const uint8_t* outputView = nullptr;
        HANDLE inputSection = nullptr;
        HANDLE inputEvent = nullptr;
        HANDLE companionEvent = nullptr;
        HANDLE outputSection = nullptr;
        HANDLE outputEvent = nullptr;

        // Controller-audio rings, all null on a persona with no audio function.
        // speakerView and hapticView are read-only (the helper produces),
        // micView is written. The haptic ring is null on every persona but the
        // DualSense composite; it shares the speaker's endpoint rate.
        const uint8_t* speakerView = nullptr;
        const uint8_t* hapticView = nullptr;
        uint8_t* micView = nullptr;
        HANDLE speakerSection = nullptr;
        HANDLE speakerEvent = nullptr;
        HANDLE hapticSection = nullptr;
        HANDLE hapticEvent = nullptr;
        HANDLE micSection = nullptr;
        HANDLE micEvent = nullptr;
        int speakerRateHz = 0;
        int micRateHz = 0;
        // 48 kHz mono from the wire down to whatever the persona's microphone
        // endpoint runs at. Lives on the slot (not the mic caller) because the
        // filter has history: chunking must not change the samples.
        satellite::audio::RationalResampler micResampler;
        std::vector<int16_t> micScratch;
        uint16_t micSeq = 0;

        // Merged latest-sample state per identity family, so motion/touchpad/
        // battery samples ride every subsequent frame (same model as the
        // ViGEm DS4 EX merge).
        Ds4InputState ds4{};
        satellite::hidmaestro::Ds5InputState ds5{};
        InputReport switchInput{};
        MotionReport switchMotion{};
        bool fingerDown0 = false;
        bool fingerDown1 = false;
        std::chrono::steady_clock::time_point lastSonySubmit{};

        uint8_t payload[satellite::hidmaestro::INPUT_DATA_CAPACITY]{};
        uint8_t gip[satellite::hidmaestro::INPUT_GIP_LENGTH]{};
        // The SDK profile reaches XInput through an XUSB companion, as the
        // helper read it off the profile: every frame then carries the
        // companion's slice and rings its doorbell.
        bool companion = false;

        // Global\HIDMaestroSignal<N>, read-write, optional. Null when the
        // provisioner handed over no handle or LayoutVersion != SIGNAL_LAYOUT:
        // the input hot path then falls back to unconditional SetEvent.
        uint8_t* signalView = nullptr;
        HANDLE signalSection = nullptr;

        // Global\HIDMaestroVersion<N>, read-only, and what it must hold for
        // this pad to be written. The plug's check fills the rest before the
        // pad is published, the maintenance recheck after.
        const uint8_t* versionView = nullptr;
        HANDLE versionSection = nullptr;
        satellite::hidmaestro::VersionExpectation versionExpectation{};
        satellite::hidmaestro::SectionVersion loggedDriver{};
        satellite::hidmaestro::SectionVersion observedDriver{};
        std::chrono::steady_clock::time_point pendingSince{};
        std::chrono::milliseconds halfDeadline{0};
        bool versionReported = false;
        // What the version section alone allows, as last applied and logged.
        satellite::hidmaestro::WriteGate versionGate = satellite::hidmaestro::WriteGate::Open;

        // The helper's device watch block, read-only, and the pad's watch of
        // it, which the maintenance recheck alone advances.
        const uint8_t* watchView = nullptr;
        HANDLE watchSection = nullptr;
        satellite::hidmaestro::WatchPolicy watchPolicy{};
        satellite::hidmaestro::WatchTracker watch{};
        // Published for the core and the dashboard, which read them without
        // busMtx_: the watch has given the pad up, and what of it Windows has
        // disabled (WATCH_PRESENTS_* bits, and HOST_INPUT_HELD when every
        // input presentation is).
        std::atomic<bool> watchLost{false};
        std::atomic<uint32_t> hostDisabled{0};
        // The helper connection the pad was plugged on (ProvisionResult::channel).
        uint64_t channel = 0;
        // The microphone's own gate: the version section's, and the watch's
        // for the audio function alone. The input's is `gate`.
        std::atomic<satellite::hidmaestro::WriteGate> micGate{
            satellite::hidmaestro::WriteGate::Open};

        // Lock-free seqlock snapshot of the latest Receive-packed frame so
        // Maintenance's 100 ms Sony idle refresh never reads or mutates
        // Receive-owned ds4/ds5/switchInput state and Receive never spin-waits.
        struct PublishedFrame {
            std::atomic<uint64_t> seq{0};
            uint8_t payload[satellite::hidmaestro::INPUT_DATA_CAPACITY]{};
            uint8_t gip[satellite::hidmaestro::INPUT_GIP_LENGTH]{};
            uint16_t len = 0;
            int64_t submitTicks = 0;
        };
        PublishedFrame latestFrame{};
        // Maintenance-only idle bump tracking (never touched by Receive).
        uint64_t idleBaseSeq = 0;
        uint32_t idleBumpCount = 0;
        int64_t idleLastTicks = 0;

        // Atomic so isDevicePlugged can read without data races; written under
        // busMtx_ (plugin/unplug).
        std::atomic<bool> plugged{false};
        // Any audio view mapped at publish: the composite persona.
        std::atomic<bool> audioPersona{false};
        // Wait-free in-flight counters on Receive and Mic.
        std::atomic<uint32_t> inputInFlight{0};
        std::atomic<uint32_t> micInFlight{0};
        // Wait-free try-only owner flag for slot.inputView writes (0=Free,
        // 1=Receive, 2=Maintenance) paired with pendingReceiveWrites and
        // idleRefreshRequested so Receive never spins on Maintenance and every
        // submitReport / due idle tick lands cleanly with zero torn frames.
        std::atomic<uint32_t> viewOwner{0};
        std::atomic<uint32_t> pendingReceiveWrites{0};
        std::atomic<bool> idleRefreshRequested{false};
        std::atomic<int64_t> lastSonySubmitTicks{0};
        // What the version section allows: input is written while Open, held
        // while the driver's half is still to come, and a Refused pad is inert.
        std::atomic<satellite::hidmaestro::WriteGate> gate{satellite::hidmaestro::WriteGate::Open};
    };

    satellite::hidmaestro::IHidMaestroProvisioner& provisioner_;
    ILogPort& log_;
    AudioEnabledFn audioEnabled_;
    CompositePlugHook compositePlugBefore_;
    CompositePlugHook compositePlugAfter_;
    mutable TrackedMutex busMtx_{"hidmaestro.bus"};
    std::atomic<bool> busOpen_{false};
    std::chrono::milliseconds idleReportInterval_{SONY_IDLE_REPORT_MS};
    std::chrono::milliseconds versionDeadline_{satellite::hidmaestro::VERSION_HALF_DEADLINE_MS};
    satellite::hidmaestro::VersionPins versionPins_;
    std::optional<satellite::hidmaestro::WatchPolicy> watchPolicyOverride_;

    std::array<IoSlot, MAX_BACKEND_CONTROLLERS + 1> io_;

    // Which helper-produced audio ring a drain worker reads.
    enum class AudioLane : uint8_t { Speaker, Haptic };

    // Plug/unplug-time only (not hot path), so a map is fine.
    std::unordered_map<uint32_t, OutputWorker> outputWorkers_;
    std::unordered_map<uint32_t, OutputWorker> speakerWorkers_;
    std::unordered_map<uint32_t, OutputWorker> hapticWorkers_;

    RumbleCallback rumbleCb_;
    LightbarCallback lightbarCb_;
    TriggerEffectsCallback triggerEffectsCb_;
    PlayerLedsCallback playerLedsCb_;
    MicLedCallback micLedCb_;
    // Lock-free immutable callback nodes for AudioWorker (0 locks on audioLoop);
    // owned nodes remain alive until ~HidMaestroAdapter() after workers join.
    struct AudioCbNode {
        SpeakerAudioCallback cb;
    };
    std::vector<std::unique_ptr<AudioCbNode>> ownedAudioCbs_;
    std::atomic<const AudioCbNode*> speakerCbPtr_{nullptr};
    std::atomic<const AudioCbNode*> hapticCbPtr_{nullptr};
    // Bumped under busMtx_ whenever an output callback changes so outputLoop
    // reuses cached thread-local copies with zero mutex locks in steady state.
    std::atomic<uint64_t> outputCbGen_{1};

    RelMouseButtonState relMouseBtns_;
    InjectedKeyboardState injectedKbd_;
    satellite::win::TouchPenInjector touchPen_;

    void startOutputWorker(uint32_t serial); // caller holds busMtx_
    void stopOutputWorker(uint32_t serial);  // caller holds busMtx_
    void outputLoop(uint32_t serial, HANDLE cancel, uint32_t lastSeq);
    // outputLoop's delivery: the callbacks as registered at that moment, copied
    // out under busMtx_ so they run without it.
    struct OutputCallbacks {
        RumbleCallback rumble;
        LightbarCallback lightbar;
        TriggerEffectsCallback triggerEffects;
        PlayerLedsCallback playerLeds;
        MicLedCallback micLed;
    };
    OutputCallbacks snapshotOutputCallbacks() const;
    static void deliverDecodedOutput(uint32_t serial,
                                     const satellite::hidmaestro::DecodedOutput& decoded,
                                     const OutputCallbacks& cb,
                                     TriggerEffectsReport& triggerEffects);
    void startAudioWorker(uint32_t serial, AudioLane lane); // caller holds busMtx_
    void stopAudioWorker(uint32_t serial, AudioLane lane);  // caller holds busMtx_
    void audioLoop(uint32_t serial, AudioLane lane, const uint8_t* view, HANDLE doorbell,
                   int rateHz, HANDLE cancel, uint32_t lastSeq);
    std::unordered_map<uint32_t, OutputWorker>& audioWorkers(AudioLane lane) {
        return lane == AudioLane::Speaker ? speakerWorkers_ : hapticWorkers_;
    }
    void releaseSlotLocked(IoSlot& slot);
    static satellite::hidmaestro::Teardown teardownFor(const IoSlot& slot);
    // Map the audio rings this plug came back with. Caller holds busMtx_;
    // failure is not fatal, it just leaves the pad without audio.
    void attachAudioLocked(IoSlot& slot, const satellite::hidmaestro::ProvisionResult& r);

    // Advance the Sony free-running clocks from wall time, pack the slot's
    // merged state for its identity, publish to latestFrame, and wait-free drain.
    bool packAndWrite(IoSlot& slot);
    // Wait-free try-only drain of pending writes into slot.inputView (zero spin).
    bool drainPendingWritesWaitFree(IoSlot& slot, uint32_t ownerTag);
    static void waitSlotQuiescent(const IoSlot& slot) noexcept;
    static bool readLatestFrameSnapshot(const IoSlot& slot, uint8_t* outPayload, uint8_t* outGip,
                                        uint16_t& outLen, int64_t& outSubmitTicks,
                                        uint64_t& outSeq) noexcept;
    // The slot's merged state packed as its identity's report into slot.payload,
    // and into slot.gip for a pad with an XUSB companion: the report's length.
    uint16_t packFrame(IoSlot& slot);
    bool provisionSlot(uint32_t serial, GamepadIdentity identity, bool wantAudio,
                       satellite::hidmaestro::ProvisionResult& r);
    bool adoptProvisionedLocked(IoSlot& slot, const satellite::hidmaestro::ProvisionResult& r);
    void attachVersionLocked(IoSlot& slot, const satellite::hidmaestro::ProvisionResult& r);
    void attachWatchLocked(IoSlot& slot, const satellite::hidmaestro::ProvisionResult& r);
    void startSlotWorkersLocked(uint32_t serial, const IoSlot& slot);

    // The plug's steps around the version check: adopt the helper's handles,
    // check the version section before the first write, then publish the pad
    // (open, or held) or hand the controller back.
    bool adoptSlot(uint32_t serial, GamepadIdentity identity,
                   const satellite::hidmaestro::ProvisionResult& r);
    bool admitSlot(uint32_t serial);
    bool publishSlot(uint32_t serial);
    void discardSlot(uint32_t serial);
    bool deliversFrom(uint32_t serial) const;

    struct ObservedDriverUpdate {
        uint32_t serial = 0;
        satellite::hidmaestro::SectionVersion version{};
    };

    void recheckSlotLocked(uint32_t serial, IoSlot& slot, std::chrono::steady_clock::time_point now,
                           std::array<ObservedDriverUpdate, MAX_BACKEND_CONTROLLERS>& driverUpdates,
                           size_t& driverUpdateCount);
    satellite::hidmaestro::VersionCheck
    settleVersionLocked(IoSlot& slot, std::chrono::steady_clock::time_point now);
    // What the watch holds of a pad this tick: its input, its microphone.
    struct WatchHolds {
        bool input = false;
        bool mic = false;
    };
    WatchHolds watchSlotLocked(uint32_t serial, IoSlot& slot);
    bool changeGateLocked(IoSlot& slot, satellite::hidmaestro::WriteGate input,
                          satellite::hidmaestro::WriteGate mic);
    void
    noteVersionGateLocked(uint32_t serial, IoSlot& slot,
                          const satellite::hidmaestro::VersionCheck& settled, bool watchHolds,
                          std::array<ObservedDriverUpdate, MAX_BACKEND_CONTROLLERS>& driverUpdates,
                          size_t& driverUpdateCount);
    bool noteDriver(uint32_t serial, IoSlot& slot, const satellite::hidmaestro::VersionCheck& check,
                    ObservedDriverUpdate& outUpdate);
    void logRefusal(uint32_t serial, const IoSlot& slot,
                    const satellite::hidmaestro::VersionCheck& check,
                    const char* consequence) const;
};
