// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hidmaestro_adapter.h"

#include "driver_pins.h"
#include "pointer_inject.h"
#include "core/bits.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace bits = satellite::bits;

namespace {

namespace hm = satellite::hidmaestro;

// IoSlot::hostDisabled's bit for a pad whose every input presentation is
// disabled, above the WATCH_PRESENTS_* bits.
constexpr uint32_t HOST_INPUT_HELD = 1U << 8U;

inline bool isValidSerial(uint32_t serial) {
    return serial >= 1 && serial <= MAX_BACKEND_CONTROLLERS;
}

inline HANDLE toHandle(uint64_t v) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(v)); }

// Wait-free in-flight bracket for Receive and Mic hot paths: paired with
// Maintenance's gate transitions so Receive/Mic never spin-wait on Maintenance.
class InFlightGuard {
  public:
    explicit InFlightGuard(std::atomic<uint32_t>& counter) noexcept : counter_(counter) {
        counter_.fetch_add(1U, std::memory_order_seq_cst);
    }
    ~InFlightGuard() { counter_.fetch_sub(1U, std::memory_order_release); }
    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;

  private:
    std::atomic<uint32_t>& counter_;
};

constexpr uint32_t VIEW_OWNER_FREE = 0U;
constexpr uint32_t VIEW_OWNER_RECEIVE = 1U;
constexpr uint32_t VIEW_OWNER_MAINTENANCE = 2U;

bool writeInputSectionOnly(uint8_t* inputView, const uint8_t* payload, uint16_t len, bool companion,
                           const uint8_t* gip, uint32_t& outSeqNo) noexcept {
    if (inputView == nullptr || len == 0U) return false;
    return hm::writeInputFrame(inputView, payload, len, companion ? gip : nullptr, &outSeqNo);
}

void ringInputDoorbell(const hm::SignalDecision& decision, HANDLE inputEvent,
                       HANDLE companionEvent) noexcept {
    if (decision.ringInput && (inputEvent != nullptr)) SetEvent(inputEvent);
    if (decision.ringCompanion && (companionEvent != nullptr)) SetEvent(companionEvent);
}

// The SDK Satellite ships and the driver releases it has verified, as the
// version section carries them.
hm::VersionPins shippedPins() {
    return {hm::parseReleaseVersion(SATELLITE_HIDMAESTRO_SDK_VERSION),
            hm::parseReleaseList(SATELLITE_HIDMAESTRO_VERIFIED_DRIVER_RELEASES)};
}

hm::ProfileBackend backendOf(const hm::ProvisionResult& r) {
    return r.usbip ? hm::ProfileBackend::Usbip : hm::ProfileBackend::Umdf2;
}

hm::VersionExpectation expectationFor(const hm::ProvisionResult& r, const hm::VersionPins& pins) {
    return {pins, backendOf(r), r.companion, r.identityTag};
}

std::string serialLabel(uint32_t serial) { return "Serial " + std::to_string(serial); }

} // namespace

HidMaestroAdapter::HidMaestroAdapter(hm::IHidMaestroProvisioner& provisioner, ILogPort& log,
                                     AudioEnabledFn audioEnabled)
    : provisioner_(provisioner), log_(log), audioEnabled_(std::move(audioEnabled)),
      versionPins_(shippedPins()) {}

HidMaestroAdapter::~HidMaestroAdapter() {
    closeBus();
    provisioner_.shutdown();
}

// "Bus open" = believed usable. Deliberately prompt-free: the elevated helper
// (and its UAC prompt) is deferred to the first actual plug so a ViGEm-only
// session never sees it.
bool HidMaestroAdapter::ensureBusOpen() {
    if (busOpen_.load(std::memory_order_acquire)) return true;
    const bool open = provisioner_.isReady() || provisioner_.installed();
    busOpen_.store(open, std::memory_order_release);
    return open;
}

void HidMaestroAdapter::closeBus() {
    // Closing the bus (which the destructor does) allocates nothing. Stopping a
    // worker drops busMtx_ to join it, so each pass stops the first serial
    // still running a worker until none is.
    for (;;) {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        uint32_t serial = 0;
        if (!outputWorkers_.empty()) {
            serial = outputWorkers_.begin()->first;
        } else if (!speakerWorkers_.empty()) {
            serial = speakerWorkers_.begin()->first;
        } else if (!hapticWorkers_.empty()) {
            serial = hapticWorkers_.begin()->first;
        } else {
            break;
        }
        stopOutputWorker(serial);
        stopAudioWorker(serial, AudioLane::Speaker);
        stopAudioWorker(serial, AudioLane::Haptic);
    }

    // At most one teardown per slot, so a fixed table holds them.
    std::array<std::pair<uint32_t, hm::Teardown>, MAX_BACKEND_CONTROLLERS> provisioned{};
    size_t provisionedCount = 0;
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        for (uint32_t s = 1; s <= MAX_BACKEND_CONTROLLERS; s++) {
            IoSlot& slot = io_[s];
            if (slot.plugged.load(std::memory_order_acquire)) {
                provisioned[provisionedCount++] = {s, teardownFor(slot)};
            }
            slot.plugged.store(false, std::memory_order_seq_cst);
            waitSlotQuiescent(slot);
            releaseSlotLocked(slot);
        }
    }
    for (size_t i = 0; i < provisionedCount; ++i) {
        provisioner_.onSlotReleased(provisioned[i].first);
        provisioner_.deprovision(provisioned[i].first, provisioned[i].second);
    }
    // The helper stays resident: closeBus fires every time the session goes
    // idle, and respawning the elevated helper would mean a fresh UAC prompt
    // on every reconnect. It exits with satellite (parent watch) or in the
    // destructor.
    busOpen_.store(false, std::memory_order_release);
}

bool HidMaestroAdapter::isBusOpen() const { return busOpen_.load(std::memory_order_acquire); }

bool HidMaestroAdapter::supportsIdentity(GamepadIdentity identity) const {
    return hm::profileForIdentity(identity) != nullptr;
}

// Caller holds busMtx_. Unmaps + closes everything; plugged must already be false.
void HidMaestroAdapter::releaseSlotLocked(IoSlot& slot) {
    slot.plugged.store(false, std::memory_order_release);
    slot.audioPersona.store(false, std::memory_order_release);
    if (slot.inputView != nullptr) UnmapViewOfFile(slot.inputView);
    if (slot.outputView != nullptr) UnmapViewOfFile(const_cast<uint8_t*>(slot.outputView));
    if (slot.speakerView != nullptr) UnmapViewOfFile(const_cast<uint8_t*>(slot.speakerView));
    if (slot.hapticView != nullptr) UnmapViewOfFile(const_cast<uint8_t*>(slot.hapticView));
    if (slot.micView != nullptr) UnmapViewOfFile(slot.micView);
    if (slot.signalView != nullptr) UnmapViewOfFile(slot.signalView);
    if (slot.versionView != nullptr) UnmapViewOfFile(const_cast<uint8_t*>(slot.versionView));
    if (slot.watchView != nullptr) UnmapViewOfFile(const_cast<uint8_t*>(slot.watchView));
    for (HANDLE h : {slot.inputSection, slot.inputEvent, slot.companionEvent, slot.outputSection,
                     slot.outputEvent, slot.speakerSection, slot.speakerEvent, slot.hapticSection,
                     slot.hapticEvent, slot.micSection, slot.micEvent, slot.signalSection,
                     slot.versionSection, slot.watchSection}) {
        if (h != nullptr) CloseHandle(h);
    }
    slot.inputView = nullptr;
    slot.outputView = nullptr;
    slot.speakerView = nullptr;
    slot.hapticView = nullptr;
    slot.micView = nullptr;
    slot.signalView = nullptr;
    slot.inputSection = slot.inputEvent = slot.companionEvent = nullptr;
    slot.outputSection = slot.outputEvent = nullptr;
    slot.speakerSection = slot.speakerEvent = slot.micSection = slot.micEvent = nullptr;
    slot.hapticSection = slot.hapticEvent = nullptr;
    slot.signalSection = nullptr;
    slot.speakerRateHz = slot.micRateHz = 0;
    slot.micResampler = {};
    slot.micScratch.clear();
    slot.micSeq = 0;
    slot.ds4 = {};
    slot.ds5 = {};
    slot.switchInput = {};
    slot.switchMotion = {};
    slot.fingerDown0 = slot.fingerDown1 = false;
    slot.lastSonySubmit = {};
    slot.lastSonySubmitTicks.store(0, std::memory_order_relaxed);
    slot.latestFrame.seq.store(0, std::memory_order_relaxed);
    slot.latestFrame.len = 0;
    slot.latestFrame.submitTicks = 0;
    slot.idleBaseSeq = 0;
    slot.idleBumpCount = 0;
    slot.idleLastTicks = 0;
    slot.viewOwner.store(VIEW_OWNER_FREE, std::memory_order_relaxed);
    slot.pendingReceiveWrites.store(0U, std::memory_order_relaxed);
    slot.idleRefreshRequested.store(false, std::memory_order_relaxed);
    slot.versionView = nullptr;
    slot.versionSection = nullptr;
    slot.versionExpectation = {};
    slot.loggedDriver = {};
    slot.observedDriver = {};
    slot.pendingSince = {};
    slot.halfDeadline = {};
    slot.versionReported = false;
    slot.versionGate = hm::WriteGate::Open;
    slot.watchView = nullptr;
    slot.watchSection = nullptr;
    slot.watchPolicy = {};
    slot.watch = {};
    slot.channel = 0;
    slot.watchLost.store(false, std::memory_order_release);
    slot.hostDisabled.store(0, std::memory_order_release);
    slot.companion = false;
    slot.gate.store(hm::WriteGate::Open, std::memory_order_relaxed);
    slot.micGate.store(hm::WriteGate::Open, std::memory_order_relaxed);
}

// The audio-carrying persona when asked for, else, or
// when that fails, the plain one: a pad without audio beats no pad at all.
bool HidMaestroAdapter::provisionSlot(uint32_t serial, GamepadIdentity identity, bool wantAudio,
                                      hm::ProvisionResult& r) {
    if (provisioner_.provision(serial, identity, wantAudio, r)) return true;
    if (!wantAudio) return false;
    const bool plain = provisioner_.provision(serial, identity, false, r);
    if (plain) {
        log_.logMsg(LogLevel::WARN, "hidmaestro",
                    serialLabel(serial) +
                        " fell back to the input-only persona: the composite with controller "
                        "audio could not be created, so this pad has no microphone, speaker "
                        "or haptics");
    }
    return plain;
}

// Caller holds busMtx_. The helper's handles and views become the slot's; the
// input view is the one the plug cannot do without.
bool HidMaestroAdapter::adoptProvisionedLocked(IoSlot& slot, const hm::ProvisionResult& r) {
    slot.inputSection = toHandle(r.inputSection);
    slot.inputEvent = toHandle(r.inputEvent);
    slot.companionEvent = toHandle(r.companionEvent);
    slot.companion = r.companion;
    slot.outputSection = toHandle(r.outputSection);
    slot.outputEvent = toHandle(r.outputEvent);
    slot.signalSection = toHandle(r.signalSection);
    slot.inputView = static_cast<uint8_t*>(MapViewOfFile(
        slot.inputSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, hm::INPUT_SECTION_SIZE));
    if (slot.outputSection != nullptr) {
        slot.outputView = static_cast<const uint8_t*>(
            MapViewOfFile(slot.outputSection, FILE_MAP_READ, 0, 0, hm::OUTPUT_SECTION_SIZE));
    }
    if (slot.signalSection != nullptr) {
        slot.signalView = static_cast<uint8_t*>(MapViewOfFile(
            slot.signalSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, hm::SIGNAL_SECTION_SIZE));
        if (slot.signalView != nullptr && !hm::isValidSignalSection(slot.signalView)) {
            UnmapViewOfFile(slot.signalView);
            slot.signalView = nullptr;
            CloseHandle(slot.signalSection);
            slot.signalSection = nullptr;
        }
    }
    attachAudioLocked(slot, r);
    attachVersionLocked(slot, r);
    attachWatchLocked(slot, r);
    if (slot.inputView != nullptr) return true;
    releaseSlotLocked(slot);
    return false;
}

// Caller holds busMtx_. Read-only: the helper duplicated a FILE_MAP_READ
// handle, so this process cannot write the section. Windows maps a shorter
// section's whole page, zeros past its end, so the view's size checks nothing;
// the policy refuses the zero tag a short section reads.
void HidMaestroAdapter::attachVersionLocked(IoSlot& slot, const hm::ProvisionResult& r) {
    slot.versionSection = toHandle(r.versionSection);
    if (slot.versionSection != nullptr) {
        slot.versionView = static_cast<const uint8_t*>(
            MapViewOfFile(slot.versionSection, FILE_MAP_READ, 0, 0, hm::VERSION_SECTION_SIZE));
    }
    slot.versionExpectation = expectationFor(r, versionPins_);
    slot.loggedDriver = {};
    slot.observedDriver = {};
    slot.halfDeadline = hm::scaleHalfDeadline(versionDeadline_, r.timeoutScale);
    slot.versionReported = r.versionReported;
}

// Caller holds busMtx_. Read-only, like the version section: the helper is the
// block's one writer. The watch starts from what the block holds at plug, so
// only a heartbeat that moves after it can ever stop.
void HidMaestroAdapter::attachWatchLocked(IoSlot& slot, const hm::ProvisionResult& r) {
    slot.channel = r.channel;
    slot.watchSection = toHandle(r.watchSection);
    if (slot.watchSection != nullptr) {
        slot.watchView = static_cast<const uint8_t*>(
            MapViewOfFile(slot.watchSection, FILE_MAP_READ, 0, 0, hm::WATCH_BLOCK_SIZE));
    }
    const hm::WatchPolicy shipped = hm::watchPolicyFor(backendOf(r), r.timeoutScale);
    slot.watchPolicy = watchPolicyOverride_.value_or(shipped);
    slot.watch = hm::startWatch(hm::readWatchBlock(slot.watchView));
}

// Caller holds busMtx_. One worker per lane the persona materialized.
void HidMaestroAdapter::startSlotWorkersLocked(uint32_t serial, const IoSlot& slot) {
    if (slot.outputView != nullptr) startOutputWorker(serial);
    if (slot.speakerView != nullptr) startAudioWorker(serial, AudioLane::Speaker);
    if (slot.hapticView != nullptr) startAudioWorker(serial, AudioLane::Haptic);
}

bool HidMaestroAdapter::pluginDevice(uint32_t serial, GamepadIdentity identity) {
    if (!isValidSerial(serial) || !supportsIdentity(identity)) return false;
    if (!busOpen_.load(std::memory_order_acquire)) return false;
    if (!provisioner_.isReady() && !provisioner_.ensureReady()) return false;

    // The composite rides a kernel USB transport that self-installs on first
    // use, and that install can be declined or blocked, which is why asking for
    // it can fail on its own and falls back to the plain persona.
    const bool wantAudio =
        hm::identityHasAudioPersona(identity) && audioEnabled_ && audioEnabled_();
    CompositePlugHook before;
    CompositePlugHook after;
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        before = compositePlugBefore_;
        after = compositePlugAfter_;
    }
    // Before provisioning, because the snapshot has to predate the endpoint
    // Windows is about to create and promote.
    if (wantAudio && before) before();
    hm::ProvisionResult r;
    if (!provisionSlot(serial, identity, wantAudio, r)) return false;
    if (!adoptSlot(serial, identity, r) || !admitSlot(serial)) {
        discardSlot(serial);
        // A composite that materialized and was refused may already have been
        // promoted to the default endpoint, so the guard still watches.
        if (r.speakerSection != 0 && after) after();
        return false;
    }
    const bool composite = publishSlot(serial);
    // Only when the composite really materialized: a persona that fell back to
    // input-only created no endpoint, so there is nothing to watch for.
    if (composite && after) after();
    return true;
}

bool HidMaestroAdapter::adoptSlot(uint32_t serial, GamepadIdentity identity,
                                  const hm::ProvisionResult& r) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    IoSlot& slot = io_[serial];
    slot.identity = identity;
    if (!adoptProvisionedLocked(slot, r)) return false;
    const bool unwatched = r.watchReported && slot.watchView == nullptr;
    if (unwatched) {
        log_.logMsg(LogLevel::WARN, "hidmaestro",
                    serialLabel(serial) +
                        " came with no device watch block; Satellite cannot tell if Windows "
                        "loses its devices");
    }
    return true;
}

// The slot is not published yet, so no other thread reads it. A pad whose
// driver has not written its half is plugged held rather than refused: the
// SDK's create returns that way when its own wait for the HID child ran out.
bool HidMaestroAdapter::admitSlot(uint32_t serial) {
    IoSlot& slot = io_[serial];
    const hm::VersionCheck check =
        hm::checkVersionSection(slot.versionView, slot.versionExpectation);
    const hm::WriteGate gate = hm::writeGateFor(check.verdict);
    slot.gate.store(gate, std::memory_order_relaxed);
    slot.micGate.store(gate, std::memory_order_relaxed);
    slot.versionGate = gate;
    switch (gate) {
    case hm::WriteGate::Refused:
        logRefusal(serial, slot, check, "the plug is refused and nothing was written to it");
        return false;
    case hm::WriteGate::Held:
        slot.pendingSince = std::chrono::steady_clock::now();
        log_.logMsg(LogLevel::INFO, "hidmaestro",
                    serialLabel(serial) + " " + hm::versionVerdictReason(check.verdict) +
                        "; Satellite holds its input until the half is written");
        return true;
    case hm::WriteGate::Open: {
        ObservedDriverUpdate update{};
        if (noteDriver(serial, slot, check, update)) {
            provisioner_.onDriverVersionObserved(update.serial,
                                                 hm::describeSectionVersion(update.version));
        }
        return true;
    }
    }
    return false;
}

bool HidMaestroAdapter::publishSlot(uint32_t serial) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    IoSlot& slot = io_[serial];
    // Neutral first frame so the pad isn't a stuck corner pre-first-report
    // (GamepadReport{} is centred on the signed XUSB scale; the Sony packers
    // centre their byte sticks from it).
    packAndWrite(slot);
    const bool audio =
        slot.speakerView != nullptr || slot.micView != nullptr || slot.hapticView != nullptr;
    slot.audioPersona.store(audio, std::memory_order_release);
    slot.plugged.store(true, std::memory_order_release);
    startSlotWorkersLocked(serial, slot);
    return slot.speakerView != nullptr;
}

void HidMaestroAdapter::discardSlot(uint32_t serial) {
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        releaseSlotLocked(io_[serial]);
    }
    provisioner_.onSlotReleased(serial);
    provisioner_.deprovision(serial, hm::Teardown::Requested);
}

void HidMaestroAdapter::logRefusal(uint32_t serial, const IoSlot& slot,
                                   const hm::VersionCheck& check, const char* consequence) const {
    const bool noSection = check.verdict == hm::VersionVerdict::NoSection;
    const bool helperTooOld = noSection && !slot.versionReported;
    const std::string facts =
        noSection ? std::string() : " (" + hm::describeVersionSection(check.section) + ")";
    const char* reason = helperTooOld ? "has a helper too old to report its version section"
                                      : hm::versionVerdictReason(check.verdict);
    log_.logMsg(LogLevel::ERR, "hidmaestro",
                serialLabel(serial) + " " + reason + "; " + consequence + facts);
}

// One line per change of the unverified release a pad runs on, and one when
// it is back on a verified one. loggedDriver holds the unverified release
// last named, or nothing while the pad runs on verified ones: a change between
// two verified releases says nothing. observedDriver tracks any valid running
// driver release so the provisioner can be notified outside busMtx_ once per
// change.
bool HidMaestroAdapter::noteDriver(uint32_t serial, IoSlot& slot, const hm::VersionCheck& check,
                                   ObservedDriverUpdate& outUpdate) {
    const hm::SectionVersion running = check.section.driverVersion;
    bool observedChanged = false;
    if (running.major > 0 && running != slot.observedDriver) {
        slot.observedDriver = running;
        outUpdate = {serial, running};
        observedChanged = true;
    }

    const bool unverified = check.verdict == hm::VersionVerdict::WriteUnverifiedDriver;
    const hm::SectionVersion noted = unverified ? running : hm::SectionVersion{};
    if (noted != slot.loggedDriver) {
        slot.loggedDriver = noted;
        const std::string release = serialLabel(serial) + " runs on HIDMaestro driver " +
                                    hm::describeSectionVersion(running);
        log_.logMsg(unverified ? LogLevel::WARN : LogLevel::INFO, "hidmaestro",
                    unverified ? release + ", a release Satellite has not verified; it serves "
                                           "protocol 4, so Satellite keeps writing it"
                               : release + ", a release Satellite has verified");
    }
    return observedChanged;
}

// Caller holds busMtx_. Every failure here degrades to "no audio on this pad"
// rather than failing the plug: the input path is the thing the session
// actually needs. Mapping asks for exactly AUDIO_SECTION_SIZE, so a helper
// built against a different ring layout fails the map instead of misreading
// PCM (the section SIZE is the layout check, same rule as the driver's).
void HidMaestroAdapter::attachAudioLocked(IoSlot& slot, const hm::ProvisionResult& r) {
    slot.speakerSection = toHandle(r.speakerSection);
    slot.speakerEvent = toHandle(r.speakerEvent);
    slot.micSection = toHandle(r.micSection);
    slot.micEvent = toHandle(r.micEvent);
    slot.hapticSection = toHandle(r.hapticSection);
    slot.hapticEvent = toHandle(r.hapticEvent);
    slot.speakerRateHz = r.speakerRateHz;
    slot.micRateHz = r.micRateHz;

    if (slot.speakerSection != nullptr) {
        slot.speakerView = static_cast<const uint8_t*>(
            MapViewOfFile(slot.speakerSection, FILE_MAP_READ, 0, 0, hm::AUDIO_SECTION_SIZE));
    }
    if (slot.hapticSection != nullptr) {
        slot.hapticView = static_cast<const uint8_t*>(
            MapViewOfFile(slot.hapticSection, FILE_MAP_READ, 0, 0, hm::AUDIO_SECTION_SIZE));
    }
    if (slot.micSection != nullptr) {
        slot.micView = static_cast<uint8_t*>(MapViewOfFile(
            slot.micSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, hm::AUDIO_SECTION_SIZE));
    }
    if (slot.micView != nullptr) {
        // A persona that reported no rate is taken at the wire rate, which
        // configures the identity: the alternative (guessing) would silently
        // pitch-shift the stream.
        slot.micResampler.configure(AUDIO_SAMPLE_RATE_HZ,
                                    slot.micRateHz > 0 ? slot.micRateHz : AUDIO_SAMPLE_RATE_HZ,
                                    AUDIO_MIC_CHANNELS);
        // Pre-reserve micScratch so steady-state 20 ms mic frames never allocate.
        slot.micScratch.reserve(static_cast<size_t>(AUDIO_FRAME_SAMPLES) * 2U);
    }
}

bool HidMaestroAdapter::unplugDevice(uint32_t serial) {
    if (!isValidSerial(serial)) return true; // nothing to remove

    bool wasPlugged = false;
    hm::Teardown why = hm::Teardown::Requested;
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        IoSlot& slot = io_[serial];
        wasPlugged = slot.plugged.load(std::memory_order_acquire);
        why = teardownFor(slot);
        slot.plugged.store(false, std::memory_order_seq_cst);
        stopOutputWorker(serial);
        stopAudioWorker(serial, AudioLane::Speaker);
        stopAudioWorker(serial, AudioLane::Haptic);
        waitSlotQuiescent(slot);
        releaseSlotLocked(slot);
    }
    if (!wasPlugged) return true;
    provisioner_.onSlotReleased(serial);
    // False (helper gone / SDK teardown failed) means target state unknown:
    // the caller quarantines the serial, exactly like an unconfirmed ViGEm
    // unplug.
    return provisioner_.deprovision(serial, why);
}

// Caller holds busMtx_. A pad the watch gave up says why, which decides what
// its removal may wait for (hm::Teardown).
hm::Teardown HidMaestroAdapter::teardownFor(const IoSlot& slot) {
    if (!hm::watchLost(slot.watch)) return hm::Teardown::Requested;
    switch (slot.watch.loss) {
    case hm::PadLoss::Helper:
    case hm::PadLoss::Channel:
        return hm::Teardown::HelperGone;
    case hm::PadLoss::Device:
    case hm::PadLoss::None:
        return hm::Teardown::DeviceLost;
    }
    return hm::Teardown::DeviceLost;
}

// Inside a topology change, as every provisioner call is.
std::vector<SettledSerial> HidMaestroAdapter::settledSerials() {
    std::vector<SettledSerial> settled;
    for (const uint32_t serial : provisioner_.takeSettledSerials()) {
        settled.push_back({serial, backendId()});
    }
    return settled;
}

bool HidMaestroAdapter::anyLost() const { return !lostSerials().empty(); }

// Read without busMtx_: the core calls it on the maintenance tick, after the
// recheck that set the flags.
std::vector<uint32_t> HidMaestroAdapter::lostSerials() const {
    std::vector<uint32_t> lost;
    for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; serial++) {
        const IoSlot& slot = io_[serial];
        const bool plugged = slot.plugged.load(std::memory_order_acquire);
        if (plugged && slot.watchLost.load(std::memory_order_acquire)) lost.push_back(serial);
    }
    return lost;
}

HostDisabled HidMaestroAdapter::hostDisabled(uint32_t serial) const {
    if (!isValidSerial(serial)) return {};
    const IoSlot& slot = io_[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return {};
    const uint32_t bits = slot.hostDisabled.load(std::memory_order_acquire);
    HostDisabled d;
    d.input = (bits & HOST_INPUT_HELD) != 0;
    d.hid = (bits & hm::WATCH_PRESENTS_HID) != 0;
    d.xinput = (bits & hm::WATCH_PRESENTS_XINPUT) != 0;
    d.audio = (bits & hm::WATCH_PRESENTS_AUDIO) != 0;
    return d;
}

// A refused pad still holds its controller until it is unplugged, but reads as
// gone: that is the failure the dashboard shows.
bool HidMaestroAdapter::isDevicePlugged(uint32_t serial) const {
    if (!isValidSerial(serial)) return false;
    const IoSlot& slot = io_[serial];
    const bool plugged = slot.plugged.load(std::memory_order_acquire);
    return plugged && slot.gate.load(std::memory_order_relaxed) != hm::WriteGate::Refused;
}

// The output and audio rings of a refused pad may now be another controller's.
bool HidMaestroAdapter::deliversFrom(uint32_t serial) const {
    return io_[serial].gate.load(std::memory_order_relaxed) != hm::WriteGate::Refused;
}

// Microseconds since `last`, which becomes now; 0 on the first call so the
// report clocks advance by real time between frames, not from the epoch.
static int64_t microsSinceLastFrame(std::chrono::steady_clock::time_point& last) {
    const auto now = std::chrono::steady_clock::now();
    const bool first = last.time_since_epoch().count() == 0;
    const int64_t us =
        first ? 0 : std::chrono::duration_cast<std::chrono::microseconds>(now - last).count();
    last = now;
    return us;
}

// The DualSense sensor clock runs at 3 MHz; the sequence byte counts reports.
static void advanceDs5Clocks(hm::Ds5InputState& ds5, std::chrono::steady_clock::time_point& last) {
    const int64_t us = microsSinceLastFrame(last);
    ds5.sensorTimestamp += static_cast<uint32_t>(us * 3);
    ds5.seq++;
}

// The XUSB-shaped pad state each identity merges its input into.
static const GamepadReport& mergedPad(const GamepadIdentity identity, const Ds4InputState& ds4,
                                      const hm::Ds5InputState& ds5,
                                      const InputReport& switchInput) {
    switch (identity) {
    case GamepadIdentity::Xbox:
    case GamepadIdentity::DS4:
        return ds4.pad;
    case GamepadIdentity::DualSense:
    case GamepadIdentity::DualSenseEdge:
        return ds5.pad;
    case GamepadIdentity::SwitchPro:
        return switchInput.pad;
    }
    return ds4.pad;
}

uint16_t HidMaestroAdapter::packFrame(IoSlot& slot) {
    if (slot.companion) {
        hm::packGip(mergedPad(slot.identity, slot.ds4, slot.ds5, slot.switchInput), slot.gip);
    }
    switch (slot.identity) {
    case GamepadIdentity::Xbox:
        hm::packX360Report(slot.ds4.pad, slot.payload);
        return hm::X360_REPORT_BYTES;
    case GamepadIdentity::DS4: {
        // The DS4 timestamp ticks at 16/3 us; the frame counter is six bits.
        const int64_t us = microsSinceLastFrame(slot.lastSonySubmit);
        slot.lastSonySubmitTicks.store(slot.lastSonySubmit.time_since_epoch().count(),
                                       std::memory_order_release);
        slot.ds4.timestamp = static_cast<uint16_t>(slot.ds4.timestamp + (us * 3) / 16);
        slot.ds4.frameCounter = bits::lowByte((bits::u32(slot.ds4.frameCounter) + 1U) & 0x3FU);
        hm::packDs4Payload(slot.ds4, slot.payload);
        return hm::DS4_PAYLOAD_BYTES;
    }
    case GamepadIdentity::DualSense:
        advanceDs5Clocks(slot.ds5, slot.lastSonySubmit);
        slot.lastSonySubmitTicks.store(slot.lastSonySubmit.time_since_epoch().count(),
                                       std::memory_order_release);
        hm::packDs5Payload(slot.ds5, slot.payload);
        return hm::DS5_PAYLOAD_BYTES;
    case GamepadIdentity::DualSenseEdge:
        advanceDs5Clocks(slot.ds5, slot.lastSonySubmit);
        slot.lastSonySubmitTicks.store(slot.lastSonySubmit.time_since_epoch().count(),
                                       std::memory_order_release);
        hm::packDs5EdgePayload(slot.ds5, slot.payload);
        return hm::DS5_PAYLOAD_BYTES;
    case GamepadIdentity::SwitchPro:
        hm::packSwitchBody(slot.switchInput, slot.switchMotion, slot.payload);
        return hm::SWITCH_BODY_BYTES;
    }
    return 0;
}

void HidMaestroAdapter::waitSlotQuiescent(const IoSlot& slot) noexcept {
    while (slot.inputInFlight.load(std::memory_order_seq_cst) != 0U ||
           slot.micInFlight.load(std::memory_order_seq_cst) != 0U ||
           slot.viewOwner.load(std::memory_order_seq_cst) != VIEW_OWNER_FREE) {
        std::this_thread::yield();
    }
}

bool HidMaestroAdapter::readLatestFrameSnapshot(const IoSlot& slot, uint8_t* outPayload,
                                                uint8_t* outGip, uint16_t& outLen,
                                                int64_t& outSubmitTicks,
                                                uint64_t& outSeq) noexcept {
    const uint64_t s1 = slot.latestFrame.seq.load(std::memory_order_acquire);
    if (s1 == 0ULL || (s1 & 1ULL) != 0ULL) return false;
    const uint16_t len = slot.latestFrame.len;
    if (len == 0U || len > hm::INPUT_DATA_CAPACITY) return false;
    std::memcpy(outPayload, slot.latestFrame.payload, len);
    if (slot.companion) std::memcpy(outGip, slot.latestFrame.gip, hm::INPUT_GIP_LENGTH);
    const int64_t ticks = slot.latestFrame.submitTicks;
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t s2 = slot.latestFrame.seq.load(std::memory_order_relaxed);
    if (s1 != s2) return false;
    outLen = len;
    outSubmitTicks = ticks;
    outSeq = s1;
    return true;
}

bool HidMaestroAdapter::drainPendingWritesWaitFree(IoSlot& slot, uint32_t ownerTag) {
    uint32_t expected = VIEW_OWNER_FREE;
    if (!slot.viewOwner.compare_exchange_strong(expected, ownerTag, std::memory_order_seq_cst,
                                                std::memory_order_acquire)) {
        // Another writer currently holds inputView (~20 ns memcpy) and will drain
        // pendingReceiveWrites before releasing.
        return slot.gate.load(std::memory_order_seq_cst) == hm::WriteGate::Open;
    }

    bool wroteEver = false;
    bool openAtEnd = true;
    hm::SignalDecision totalDecision{};
    while (true) {
        bool wroteThisPass = false;
        uint32_t lastSeqNo = 0U;
        const uint32_t pending = slot.pendingReceiveWrites.exchange(0U, std::memory_order_acq_rel);
        if (pending > 0U) {
            if (slot.gate.load(std::memory_order_seq_cst) != hm::WriteGate::Open ||
                slot.inputView == nullptr) {
                openAtEnd = false;
            } else if (ownerTag == VIEW_OWNER_RECEIVE) {
                const uint16_t len = slot.latestFrame.len;
                for (uint32_t i = 0U; i < pending; ++i) {
                    if (writeInputSectionOnly(slot.inputView, slot.payload, len, slot.companion,
                                              slot.gip, lastSeqNo)) {
                        wroteThisPass = true;
                    }
                }
            } else {
                uint8_t buf[hm::INPUT_DATA_CAPACITY]{};
                uint8_t gip[hm::INPUT_GIP_LENGTH]{};
                uint16_t len = 0U;
                int64_t submitTicks = 0;
                uint64_t seq = 0ULL;
                for (uint32_t i = 0U; i < pending; ++i) {
                    if (slot.gate.load(std::memory_order_seq_cst) != hm::WriteGate::Open ||
                        slot.inputView == nullptr) {
                        openAtEnd = false;
                        break;
                    }
                    if (!readLatestFrameSnapshot(slot, buf, gip, len, submitTicks, seq)) {
                        // Receive is actively mid-write on latestFrame: hand the remaining
                        // writes back so Receive drains them right after closing latestFrame.
                        slot.pendingReceiveWrites.fetch_add(pending - i, std::memory_order_seq_cst);
                        break;
                    }
                    if (writeInputSectionOnly(slot.inputView, buf, len, slot.companion, gip,
                                              lastSeqNo)) {
                        wroteThisPass = true;
                    }
                }
            }
        }

        if (ownerTag == VIEW_OWNER_RECEIVE &&
            slot.idleRefreshRequested.exchange(false, std::memory_order_acq_rel)) {
            if (hm::identityIsSonyPersona(slot.identity) &&
                slot.gate.load(std::memory_order_seq_cst) == hm::WriteGate::Open &&
                slot.inputView != nullptr) {
                const uint16_t idleLen = packFrame(slot);
                if (idleLen > 0U) {
                    const int64_t nowTicks =
                        std::chrono::steady_clock::now().time_since_epoch().count();
                    const uint64_t seq = slot.latestFrame.seq.load(std::memory_order_relaxed);
                    slot.latestFrame.seq.store(seq + 1ULL, std::memory_order_relaxed);
                    std::atomic_thread_fence(std::memory_order_release);
                    std::memcpy(slot.latestFrame.payload, slot.payload, idleLen);
                    if (slot.companion) {
                        std::memcpy(slot.latestFrame.gip, slot.gip, hm::INPUT_GIP_LENGTH);
                    }
                    slot.latestFrame.len = idleLen;
                    slot.latestFrame.submitTicks = nowTicks;
                    slot.latestFrame.seq.store(seq + 2ULL, std::memory_order_release);
                    if (writeInputSectionOnly(slot.inputView, slot.payload, idleLen, slot.companion,
                                              slot.gip, lastSeqNo)) {
                        wroteThisPass = true;
                    }
                }
            }
        }

        // Evaluate the lock-free signal gate while still holding viewOwner so
        // InputHandoff stays strictly single-writer, then issue any SetEvent
        // syscall after releasing viewOwner.
        if (wroteThisPass) {
            wroteEver = true;
            const hm::SignalDecision passDecision =
                hm::evaluateSignalGate(slot.signalView, lastSeqNo, slot.inputEvent != nullptr,
                                       slot.companion && (slot.companionEvent != nullptr));
            totalDecision.ringInput = totalDecision.ringInput || passDecision.ringInput;
            totalDecision.ringCompanion = totalDecision.ringCompanion || passDecision.ringCompanion;
        }

        slot.viewOwner.store(VIEW_OWNER_FREE, std::memory_order_seq_cst);
        const bool morePending = slot.pendingReceiveWrites.load(std::memory_order_seq_cst) != 0U;
        const bool moreIdle = (ownerTag == VIEW_OWNER_RECEIVE) &&
                              slot.idleRefreshRequested.load(std::memory_order_seq_cst);
        if (!morePending && !moreIdle) break;
        if (ownerTag == VIEW_OWNER_MAINTENANCE &&
            (slot.latestFrame.seq.load(std::memory_order_acquire) & 1ULL) != 0ULL) {
            break;
        }
        expected = VIEW_OWNER_FREE;
        if (!slot.viewOwner.compare_exchange_strong(expected, ownerTag, std::memory_order_seq_cst,
                                                    std::memory_order_acquire)) {
            break;
        }
    }

    ringInputDoorbell(totalDecision, slot.inputEvent, slot.companionEvent);
    return wroteEver && openAtEnd;
}

bool HidMaestroAdapter::packAndWrite(IoSlot& slot) {
    const uint16_t len = packFrame(slot);
    if (len == 0U) return false;
    const int64_t nowTicks = std::chrono::steady_clock::now().time_since_epoch().count();
    const uint64_t seq = slot.latestFrame.seq.load(std::memory_order_relaxed);
    slot.latestFrame.seq.store(seq + 1ULL, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(slot.latestFrame.payload, slot.payload, len);
    if (slot.companion) std::memcpy(slot.latestFrame.gip, slot.gip, hm::INPUT_GIP_LENGTH);
    slot.latestFrame.len = len;
    slot.latestFrame.submitTicks = nowTicks;
    slot.latestFrame.seq.store(seq + 2ULL, std::memory_order_release);

    if (slot.inputView == nullptr ||
        slot.gate.load(std::memory_order_seq_cst) != hm::WriteGate::Open) {
        return false;
    }
    slot.pendingReceiveWrites.fetch_add(1U, std::memory_order_seq_cst);
    return drainPendingWritesWaitFree(slot, VIEW_OWNER_RECEIVE);
}

bool HidMaestroAdapter::submitReport(uint32_t serial, const GamepadReport& report) {
    InputReport input;
    input.pad = report;
    return submitInput(serial, input);
}

bool HidMaestroAdapter::submitInput(uint32_t serial, const InputReport& input) {
    if (!isValidSerial(serial)) return false;
    IoSlot& slot = io_[serial];
    const InFlightGuard guard(slot.inputInFlight);
    if (!slot.plugged.load(std::memory_order_seq_cst)) return false;

    switch (slot.identity) {
    case GamepadIdentity::Xbox:
    case GamepadIdentity::DS4:
        slot.ds4.pad = input.pad;
        break;
    case GamepadIdentity::DualSense:
    case GamepadIdentity::DualSenseEdge:
        slot.ds5.pad = input.pad;
        slot.ds5.extButtons = input.extButtons;
        break;
    case GamepadIdentity::SwitchPro:
        slot.switchInput = input;
        break;
    }
    return packAndWrite(slot);
}

void HidMaestroAdapter::refreshIdleInput() {
    flushPointerInjectDiagnostic();
    std::lock_guard<TrackedMutex> lk(busMtx_);
    const auto now = std::chrono::steady_clock::now();
    const int64_t nowTicks = now.time_since_epoch().count();
    for (IoSlot& slot : io_) {
        if (!slot.plugged.load(std::memory_order_relaxed)) continue;
        if (!hm::identityIsSonyPersona(slot.identity)) continue;
        if (slot.inputView == nullptr ||
            slot.gate.load(std::memory_order_acquire) != hm::WriteGate::Open) {
            continue;
        }
        const int64_t lastTicks = slot.lastSonySubmitTicks.load(std::memory_order_acquire);
        const auto lastAt =
            std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(lastTicks));
        if (now - lastAt < idleReportInterval_) continue;

        // Non-blocking claim of slot.inputView: if Receive currently holds it,
        // flag idleRefreshRequested so Receive emits the extra Sony tick before
        // releasing (zero spinning on Receive, guaranteed idle delivery).
        uint32_t expected = VIEW_OWNER_FREE;
        if (!slot.viewOwner.compare_exchange_strong(expected, VIEW_OWNER_MAINTENANCE,
                                                    std::memory_order_seq_cst,
                                                    std::memory_order_acquire)) {
            slot.idleRefreshRequested.store(true, std::memory_order_seq_cst);
            expected = VIEW_OWNER_FREE;
            if (!slot.viewOwner.compare_exchange_strong(expected, VIEW_OWNER_MAINTENANCE,
                                                        std::memory_order_seq_cst,
                                                        std::memory_order_acquire)) {
                continue;
            }
        }

        bool wroteAny = false;
        uint32_t lastSeqNo = 0U;
        uint8_t buf[hm::INPUT_DATA_CAPACITY]{};
        uint8_t gip[hm::INPUT_GIP_LENGTH]{};
        uint16_t len = 0U;
        int64_t snapTicks = 0;
        uint64_t snapSeq = 0ULL;
        const bool gateOpen = slot.gate.load(std::memory_order_seq_cst) == hm::WriteGate::Open &&
                              slot.inputView != nullptr;
        if (gateOpen) {
            const bool haveSnap = readLatestFrameSnapshot(slot, buf, gip, len, snapTicks, snapSeq);
            if (!haveSnap) {
                // Receive is mid-write on latestFrame: let Receive emit the idle refresh.
                slot.idleRefreshRequested.store(true, std::memory_order_seq_cst);
            } else {
                slot.idleRefreshRequested.store(false, std::memory_order_relaxed);
                if (snapSeq != slot.idleBaseSeq) {
                    slot.idleBaseSeq = snapSeq;
                    slot.idleBumpCount = 0U;
                    slot.idleLastTicks = snapTicks;
                }
                const auto prevAt = std::chrono::steady_clock::time_point(
                    std::chrono::steady_clock::duration(slot.idleLastTicks));
                if (now - prevAt >= idleReportInterval_) {
                    ++slot.idleBumpCount;
                    const int64_t elapsedUs = std::max<int64_t>(
                        0, std::chrono::duration_cast<std::chrono::microseconds>(
                               now - std::chrono::steady_clock::time_point(
                                         std::chrono::steady_clock::duration(snapTicks)))
                               .count());
                    if (slot.identity == GamepadIdentity::DS4 && len >= hm::DS4_PAYLOAD_BYTES) {
                        const uint32_t baseCtr = (bits::u32(buf[6]) >> 2U) & 0x3FU;
                        const uint32_t nextCtr = (baseCtr + slot.idleBumpCount) & 0x3FU;
                        buf[6] = bits::lowByte((bits::u32(buf[6]) & 0x03U) | (nextCtr << 2U));
                        const uint16_t baseTs = bits::loadLe16(buf + 9);
                        const auto nextTs = static_cast<uint16_t>(
                            baseTs + static_cast<uint16_t>((elapsedUs * 3) / 16));
                        satellite::writeLE16(buf + 9, nextTs);
                    } else if (len >= hm::DS5_PAYLOAD_BYTES) {
                        buf[6] = static_cast<uint8_t>(buf[6] + slot.idleBumpCount);
                        const uint32_t baseTs = bits::loadLe32(buf + 27);
                        satellite::writeLE32(buf + 27,
                                             baseTs + static_cast<uint32_t>(elapsedUs * 3));
                    }
                    if (writeInputSectionOnly(slot.inputView, buf, len, slot.companion, gip,
                                              lastSeqNo)) {
                        wroteAny = true;
                        slot.idleLastTicks = nowTicks;
                        slot.lastSonySubmitTicks.store(nowTicks, std::memory_order_release);
                    }
                }
            }
        }

        // Drain any Receive frames published while Maintenance held inputView.
        const uint32_t pending = slot.pendingReceiveWrites.exchange(0U, std::memory_order_acq_rel);
        for (uint32_t i = 0U; i < pending; ++i) {
            if (slot.gate.load(std::memory_order_seq_cst) != hm::WriteGate::Open ||
                slot.inputView == nullptr) {
                break;
            }
            if (!readLatestFrameSnapshot(slot, buf, gip, len, snapTicks, snapSeq)) {
                slot.pendingReceiveWrites.fetch_add(pending - i, std::memory_order_seq_cst);
                break;
            }
            if (writeInputSectionOnly(slot.inputView, buf, len, slot.companion, gip, lastSeqNo)) {
                wroteAny = true;
            }
        }

        hm::SignalDecision decision{};
        if (wroteAny) {
            decision =
                hm::evaluateSignalGate(slot.signalView, lastSeqNo, slot.inputEvent != nullptr,
                                       slot.companion && (slot.companionEvent != nullptr));
        }

        slot.viewOwner.store(VIEW_OWNER_FREE, std::memory_order_seq_cst);
        ringInputDoorbell(decision, slot.inputEvent, slot.companionEvent);
        if (slot.pendingReceiveWrites.load(std::memory_order_seq_cst) != 0U) {
            static_cast<void>(drainPendingWritesWaitFree(slot, VIEW_OWNER_MAINTENANCE));
        }
    }
}

void HidMaestroAdapter::recheckDrivers() {
    std::array<ObservedDriverUpdate, MAX_BACKEND_CONTROLLERS> driverUpdates{};
    size_t driverUpdateCount = 0;
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        const auto now = std::chrono::steady_clock::now();
        for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; serial++) {
            IoSlot& slot = io_[serial];
            if (slot.plugged.load(std::memory_order_relaxed)) {
                recheckSlotLocked(serial, slot, now, driverUpdates, driverUpdateCount);
            }
        }
    }
    for (size_t i = 0; i < driverUpdateCount; ++i) {
        provisioner_.onDriverVersionObserved(driverUpdates[i].serial,
                                             hm::describeSectionVersion(driverUpdates[i].version));
    }
}

// Caller holds busMtx_. The version section and the device watch each may
// hold the pad, the input and the microphone each by the stricter of the two.
// A gate that cannot change this tick (a submit holds a flag) leaves everything
// to the next, and the version section names its own change once the gate
// agrees with it. A refusal is final, but the watch goes on: the pad's device
// can still be lost, and what Windows disables of it still changes.
void HidMaestroAdapter::recheckSlotLocked(
    uint32_t serial, IoSlot& slot, std::chrono::steady_clock::time_point now,
    std::array<ObservedDriverUpdate, MAX_BACKEND_CONTROLLERS>& driverUpdates,
    size_t& driverUpdateCount) {
    const WatchHolds holds = watchSlotLocked(serial, slot);
    if (slot.gate.load(std::memory_order_relaxed) == hm::WriteGate::Refused) return;
    const hm::VersionCheck settled = settleVersionLocked(slot, now);
    const hm::WriteGate version = hm::writeGateFor(settled.verdict);
    const hm::WriteGate input = hm::combineGates(version, holds.input);
    const hm::WriteGate mic = hm::combineGates(version, holds.mic);
    const bool moves = input != slot.gate.load(std::memory_order_relaxed) ||
                       mic != slot.micGate.load(std::memory_order_relaxed);
    if (moves && !changeGateLocked(slot, input, mic)) return;
    noteVersionGateLocked(serial, slot, settled, holds.input, driverUpdates, driverUpdateCount);
}

// Caller holds busMtx_. A missing half is timed from the first check that
// missed it, the plug's included.
hm::VersionCheck HidMaestroAdapter::settleVersionLocked(IoSlot& slot,
                                                        std::chrono::steady_clock::time_point now) {
    const hm::VersionCheck check =
        hm::checkVersionSection(slot.versionView, slot.versionExpectation);
    const bool pending = check.verdict == hm::VersionVerdict::Pending;
    if (!pending) {
        slot.pendingSince = {};
    } else if (slot.pendingSince == std::chrono::steady_clock::time_point{}) {
        slot.pendingSince = now;
    }
    const bool waitedOut = pending && now - slot.pendingSince >= slot.halfDeadline;
    return {hm::settleVersionVerdict(check.verdict, waitedOut), check.section};
}

// Caller holds busMtx_. One tick of the pad's device watch: what changed goes
// to the log, and what the core and the dashboard read goes to the flags.
HidMaestroAdapter::WatchHolds HidMaestroAdapter::watchSlotLocked(uint32_t serial, IoSlot& slot) {
    const hm::WatchTracker was = slot.watch;
    hm::WatchReading now = hm::readWatchBlock(slot.watchView);
    now.channelGone = slot.channel != 0 && provisioner_.liveChannel() != slot.channel;
    slot.watch = slot.watchView != nullptr ? hm::advanceWatch(was, now, slot.watchPolicy)
                                           : hm::advanceUnwatched(was, now.channelGone);
    for (const hm::WatchNote& note : hm::noteWatchStep(serial, was, slot.watch, slot.watchPolicy)) {
        log_.logMsg(note.level, "hidmaestro", note.text);
    }
    const WatchHolds holds{hm::watchHoldsInput(slot.watch), hm::watchHoldsMic(slot.watch)};
    const uint32_t bits = hm::disabledParts(slot.watch.look) | (holds.input ? HOST_INPUT_HELD : 0);
    slot.hostDisabled.store(bits, std::memory_order_release);
    slot.watchLost.store(hm::watchLost(slot.watch), std::memory_order_release);
    return holds;
}

// Caller holds busMtx_. Checks in-flight flags BEFORE touching gates so an
// already-busy pad is deferred to the next tick without transient speculative
// gate closures that would drop Receive packets. Once idle, commits the new
// gate and waits out any racing writer's microsecond-scale in-flight bracket.
bool HidMaestroAdapter::changeGateLocked(IoSlot& slot, hm::WriteGate input, hm::WriteGate mic) {
    if (slot.inputInFlight.load(std::memory_order_seq_cst) != 0U ||
        slot.micInFlight.load(std::memory_order_seq_cst) != 0U) {
        return false;
    }
    const hm::WriteGate prevInput = slot.gate.load(std::memory_order_relaxed);
    const bool opens = input == hm::WriteGate::Open && prevInput != hm::WriteGate::Open;

    slot.gate.store(input, std::memory_order_seq_cst);
    slot.micGate.store(mic, std::memory_order_seq_cst);

    if (opens) {
        slot.pendingReceiveWrites.fetch_add(1U, std::memory_order_seq_cst);
        static_cast<void>(drainPendingWritesWaitFree(slot, VIEW_OWNER_MAINTENANCE));
        return true;
    }

    // Quiescent wait for any writer that entered in the nanosecond window
    // between the pre-check and the gate store (no rollback, zero dropped opens).
    waitSlotQuiescent(slot);
    slot.pendingReceiveWrites.store(0U, std::memory_order_release);
    slot.idleRefreshRequested.store(false, std::memory_order_release);
    return true;
}

// Caller holds busMtx_, and the gate already agrees with the verdict. A
// refusal is named once, since a refused pad is not rechecked again; the state
// a pad was held with went out as its first frame when the gate opened.
void HidMaestroAdapter::noteVersionGateLocked(
    uint32_t serial, IoSlot& slot, const hm::VersionCheck& settled, bool watchHolds,
    std::array<ObservedDriverUpdate, MAX_BACKEND_CONTROLLERS>& driverUpdates,
    size_t& driverUpdateCount) {
    const hm::WriteGate was = slot.versionGate;
    const hm::WriteGate now = hm::writeGateFor(settled.verdict);
    slot.versionGate = now;
    const std::string label = serialLabel(serial);
    switch (now) {
    case hm::WriteGate::Refused:
        logRefusal(serial, slot, settled,
                   "Satellite writes nothing more to it and relays nothing from it");
        return;
    case hm::WriteGate::Held:
        if (was != hm::WriteGate::Open) return;
        log_.logMsg(LogLevel::WARN, "hidmaestro",
                    label + "'s driver half of the version section is gone; Satellite holds its "
                            "input until the driver writes it again");
        return;
    case hm::WriteGate::Open: {
        if (was == hm::WriteGate::Held) {
            log_.logMsg(LogLevel::INFO, "hidmaestro",
                        label + "'s driver has written its half of the version section; " +
                            (watchHolds ? "Satellite writes it once Windows enables its device "
                                          "again"
                                        : "Satellite writes it now"));
        }
        ObservedDriverUpdate update{};
        if (noteDriver(serial, slot, settled, update) && driverUpdateCount < driverUpdates.size()) {
            driverUpdates[driverUpdateCount++] = update;
        }
        return;
    }
    }
}

bool HidMaestroAdapter::submitMotion(uint32_t serial, const MotionReport& report) {
    if (!isValidSerial(serial)) return false;
    IoSlot& slot = io_[serial];
    const InFlightGuard guard(slot.inputInFlight);
    if (!slot.plugged.load(std::memory_order_seq_cst)) return false;

    switch (slot.identity) {
    case GamepadIdentity::DS4:
        slot.ds4.motion = report;
        break;
    case GamepadIdentity::DualSense:
    case GamepadIdentity::DualSenseEdge:
        slot.ds5.motion = report;
        break;
    case GamepadIdentity::SwitchPro:
        slot.switchMotion = report;
        break;
    default:
        return false;
    }
    return packAndWrite(slot);
}

bool HidMaestroAdapter::submitBattery(uint32_t serial, const BatteryReport& report) {
    if (!isValidSerial(serial)) return false;
    IoSlot& slot = io_[serial];
    const InFlightGuard guard(slot.inputInFlight);
    if (!slot.plugged.load(std::memory_order_seq_cst)) return false;

    switch (slot.identity) {
    case GamepadIdentity::DS4:
        slot.ds4.batteryByte = ds4BatteryByte(report);
        break;
    case GamepadIdentity::DualSense:
    case GamepadIdentity::DualSenseEdge:
        slot.ds5.batteryByte = hm::ds5BatteryByte(report);
        break;
    default:
        // Xbox has no battery surface on the wired profile; Switch battery
        // bytes are stamped by the driver's streamer.
        return false;
    }
    return packAndWrite(slot);
}

bool HidMaestroAdapter::submitTouchpad(uint32_t serial, const TouchpadReport& report) {
    if (!isValidSerial(serial)) return false;
    IoSlot& slot = io_[serial];
    const InFlightGuard guard(slot.inputInFlight);
    if (!slot.plugged.load(std::memory_order_seq_cst)) return false;
    if (!hm::identityIsSonyPersona(slot.identity)) return false;

    // Bump tracking id on up->down so a consumer reads a new contact, not a
    // teleporting drag.
    if (report.finger0.active && !slot.fingerDown0) {
        slot.ds4.touchTrackingId0 =
            bits::lowByte((bits::u32(slot.ds4.touchTrackingId0) + 1U) & 0x7FU);
        slot.ds5.touchTrackingId0 =
            bits::lowByte((bits::u32(slot.ds5.touchTrackingId0) + 1U) & 0x7FU);
    }
    if (report.finger1.active && !slot.fingerDown1) {
        slot.ds4.touchTrackingId1 =
            bits::lowByte((bits::u32(slot.ds4.touchTrackingId1) + 1U) & 0x7FU);
        slot.ds5.touchTrackingId1 =
            bits::lowByte((bits::u32(slot.ds5.touchTrackingId1) + 1U) & 0x7FU);
    }
    slot.fingerDown0 = report.finger0.active;
    slot.fingerDown1 = report.finger1.active;

    if (slot.identity == GamepadIdentity::DS4) {
        slot.ds4.finger0 = report.finger0;
        slot.ds4.finger1 = report.finger1;
        slot.ds4.touchpadButtonPressed = report.buttonPressed;
        slot.ds4.touchPacketCounter++;
    } else {
        slot.ds5.finger0 = report.finger0;
        slot.ds5.finger1 = report.finger1;
        slot.ds5.touchpadButtonPressed = report.buttonPressed;
    }
    return packAndWrite(slot);
}

bool HidMaestroAdapter::submitRelativeMouse(int dx, int dy, const MouseButtons& buttons,
                                            int wheelV) {
    return injectRelativeMouse(relMouseBtns_, dx, dy, buttons, wheelV);
}

bool HidMaestroAdapter::submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons,
                                              int wheelV, int wheelH) {
    return injectRelativeMouseEx(relMouseBtns_, dx, dy, buttons, wheelV, wheelH);
}

bool HidMaestroAdapter::submitAbsolutePointer(uint16_t normX, uint16_t normY,
                                              const MouseButtons& buttons, uint8_t flags,
                                              int wheelV, int wheelH) {
    return injectAbsolutePointer(relMouseBtns_, normX, normY, buttons, flags, wheelV, wheelH);
}

bool HidMaestroAdapter::submitAbsolutePointerOnDisplay(uint32_t displayKey, uint16_t normX,
                                                       uint16_t normY, const MouseButtons& buttons,
                                                       uint8_t flags, int wheelV, int wheelH) {
    return injectAbsolutePointerOnDisplay(relMouseBtns_, displayKey, normX, normY, buttons, flags,
                                          wheelV, wheelH);
}

bool HidMaestroAdapter::submitKeyboard(uint16_t hidUsage, uint16_t /*modifiers*/, uint8_t flags) {
    return injectKeyboard(injectedKbd_, hidUsage, flags);
}

void HidMaestroAdapter::releaseAllKeys() { releaseAllInjectedKeys(injectedKbd_); }

bool HidMaestroAdapter::submitText(std::string_view utf8) { return injectUnicodeText(utf8); }

bool HidMaestroAdapter::submitTouch(const TouchReport& report) {
    return touchPen_.submitTouch(report);
}

bool HidMaestroAdapter::submitPen(const PenReport& report) { return touchPen_.submitPen(report); }

bool HidMaestroAdapter::supportsMotionForType(uint8_t controllerType) const {
    return controllerTypeHasMotion(controllerType);
}

void HidMaestroAdapter::setRumbleCallback(RumbleCallback cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    rumbleCb_ = std::move(cb);
    outputCbGen_.fetch_add(1, std::memory_order_release);
}

void HidMaestroAdapter::setLightbarCallback(const LightbarCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    lightbarCb_ = cb;
    outputCbGen_.fetch_add(1, std::memory_order_release);
}

void HidMaestroAdapter::setTriggerEffectsCallback(const TriggerEffectsCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    triggerEffectsCb_ = cb;
    outputCbGen_.fetch_add(1, std::memory_order_release);
}

void HidMaestroAdapter::setPlayerLedsCallback(const PlayerLedsCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    playerLedsCb_ = cb;
    outputCbGen_.fetch_add(1, std::memory_order_release);
}

void HidMaestroAdapter::setCompositePlugHooks(CompositePlugHook before, CompositePlugHook after) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    compositePlugBefore_ = std::move(before);
    compositePlugAfter_ = std::move(after);
}

void HidMaestroAdapter::setSpeakerAudioCallback(const SpeakerAudioCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    auto node = std::make_unique<AudioCbNode>(AudioCbNode{cb});
    const AudioCbNode* raw = node.get();
    ownedAudioCbs_.push_back(std::move(node));
    speakerCbPtr_.store(raw, std::memory_order_release);
}

void HidMaestroAdapter::setHapticAudioCallback(const HapticAudioCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    auto node = std::make_unique<AudioCbNode>(AudioCbNode{cb});
    const AudioCbNode* raw = node.get();
    ownedAudioCbs_.push_back(std::move(node));
    hapticCbPtr_.store(raw, std::memory_order_release);
}

void HidMaestroAdapter::setMicLedCallback(const MicLedCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    micLedCb_ = cb;
    outputCbGen_.fetch_add(1, std::memory_order_release);
}

bool HidMaestroAdapter::hasAudioPersona(uint32_t serial) const {
    return isValidSerial(serial) && io_[serial].audioPersona.load(std::memory_order_acquire);
}

bool HidMaestroAdapter::hasSpeakerEndpoint(uint32_t serial) const {
    if (!isValidSerial(serial)) return false;
    std::lock_guard<TrackedMutex> lk(busMtx_);
    return io_[serial].speakerView != nullptr;
}

bool HidMaestroAdapter::hasHapticEndpoint(uint32_t serial) const {
    if (!isValidSerial(serial)) return false;
    std::lock_guard<TrackedMutex> lk(busMtx_);
    return io_[serial].hapticView != nullptr;
}

bool HidMaestroAdapter::hasMicEndpoint(uint32_t serial) const {
    if (!isValidSerial(serial)) return false;
    std::lock_guard<TrackedMutex> lk(busMtx_);
    return io_[serial].micView != nullptr;
}

// One 20 ms window of the client's microphone, on its way to the pad's mic
// endpoint. Rate-converted here (the endpoint is 16 kHz on the DualShock 4 v2
// persona) and handed to the helper as endpoint-rate mono; the helper only has
// to spread it across the endpoint's channels. False = this pad has no mic
// endpoint, which is a normal state and not an error the sender should act on,
// or its version section stopped its writes, and a refused pad then reads as
// unplugged. The gate is read under the mic flag, which every gate change
// holds, so no window follows a hold or a refusal.
bool HidMaestroAdapter::submitMicAudioPcm(uint32_t serial, const int16_t* mono48k, size_t samples) {
    if (!isValidSerial(serial) || mono48k == nullptr || samples == 0) return false;
    IoSlot& slot = io_[serial];
    const InFlightGuard guard(slot.micInFlight);
    if (!slot.plugged.load(std::memory_order_seq_cst) || slot.micView == nullptr) return false;
    if (slot.micGate.load(std::memory_order_seq_cst) != hm::WriteGate::Open) return false;

    slot.micScratch.clear();
    slot.micResampler.process(mono48k, samples, slot.micScratch);
    // A downsampler can legitimately produce nothing from a short first chunk
    // while its filter fills; that is delivered, not dropped.
    if (slot.micScratch.empty()) return true;

    // One window never fills a slot, but chunking rather than truncating means
    // an over-long batch degrades to extra slots instead of clipped audio.
    size_t offset = 0;
    while (offset < slot.micScratch.size()) {
        const size_t chunk =
            std::min(slot.micScratch.size() - offset, hm::AUDIO_SLOT_SAMPLE_CAPACITY);
        if (!hm::writeAudioSlot(slot.micView, serial, slot.micSeq, slot.micScratch.data() + offset,
                                static_cast<uint16_t>(chunk))) {
            return false;
        }
        slot.micSeq++;
        offset += chunk;
    }
    if (slot.micEvent != nullptr) SetEvent(slot.micEvent);
    return true;
}

// Caller holds busMtx_. The ring baseline is snapshotted HERE, under the plug
// lock, so a packet published the instant the plug returns is never skipped —
// the worker starting from "whatever the head is once my thread runs" would
// race exactly that window (while still skipping any pre-plug stale packets).
void HidMaestroAdapter::startOutputWorker(uint32_t serial) {
    uint32_t baseline = 0;
    std::memcpy(&baseline, io_[serial].outputView, sizeof(baseline));
    auto& w = outputWorkers_[serial];
    w.cancel = CreateEventW(nullptr, TRUE /* manual reset */, FALSE, nullptr);
    HANDLE cancelHandle = w.cancel;
    w.th = std::thread(
        [this, serial, cancelHandle, baseline] { outputLoop(serial, cancelHandle, baseline); });
}

// Caller holds busMtx_.
void HidMaestroAdapter::stopOutputWorker(uint32_t serial) {
    auto it = outputWorkers_.find(serial);
    if (it == outputWorkers_.end()) return;
    OutputWorker w = std::move(it->second);
    outputWorkers_.erase(it);
    if (w.cancel != nullptr) SetEvent(w.cancel);
    // Drop + reacquire busMtx_ around the join so the worker's own lock
    // acquisition (for the callback copy) doesn't deadlock.
    busMtx_.unlock();
    blockingRegion("thread.join");
    if (w.th.joinable()) w.th.join();
    if (w.cancel != nullptr) CloseHandle(w.cancel);
    busMtx_.lock();
}

static bool carriesAnything(const hm::DecodedOutput& d) {
    return d.hasRumble || d.hasLightbar || d.hasLeftTriggerEffect || d.hasRightTriggerEffect ||
           d.hasPlayerLeds || d.hasMicLed;
}

HidMaestroAdapter::OutputCallbacks HidMaestroAdapter::snapshotOutputCallbacks() const {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    return OutputCallbacks{rumbleCb_, lightbarCb_, triggerEffectsCb_, playerLedsCb_, micLedCb_};
}

// One decoded host packet handed to whoever is listening, outside busMtx_. The
// trigger cache merges per-trigger valid flags because the report always
// carries BOTH blocks downstream; it lives on the worker's stack, so a replug
// starts from neutral effects, matching the fresh-actuator reset in
// SessionService.
void HidMaestroAdapter::deliverDecodedOutput(uint32_t serial, const hm::DecodedOutput& decoded,
                                             const OutputCallbacks& cb,
                                             TriggerEffectsReport& triggerEffects) {
    if (decoded.hasRumble && cb.rumble) cb.rumble(serial, decoded.rumble);
    if (decoded.hasLightbar && cb.lightbar) cb.lightbar(serial, decoded.r, decoded.g, decoded.b);
    if (decoded.hasLeftTriggerEffect || decoded.hasRightTriggerEffect) {
        if (decoded.hasLeftTriggerEffect) {
            std::memcpy(triggerEffects.left, decoded.leftTriggerEffect, TRIGGER_EFFECT_BLOCK_BYTES);
        }
        if (decoded.hasRightTriggerEffect) {
            std::memcpy(triggerEffects.right, decoded.rightTriggerEffect,
                        TRIGGER_EFFECT_BLOCK_BYTES);
        }
        if (cb.triggerEffects) cb.triggerEffects(serial, triggerEffects);
    }
    if (decoded.hasPlayerLeds && cb.playerLeds) cb.playerLeds(serial, decoded.playerLeds);
    if (decoded.hasMicLed && cb.micLed) cb.micLed(serial, decoded.micLed);
}

void HidMaestroAdapter::outputLoop(uint32_t serial, HANDLE cancel, uint32_t lastSeq) {
    ScopedThreadRole role(ThreadRole::BackendWorker);
    const uint8_t* view = nullptr;
    HANDLE doorbell = nullptr;
    GamepadIdentity identity = GamepadIdentity::Xbox;
    OutputCallbacks cachedCb;
    uint64_t cachedGen = 0;
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        IoSlot& slot = io_[serial];
        view = slot.outputView;
        doorbell = slot.outputEvent;
        identity = slot.identity;
        cachedCb =
            OutputCallbacks{rumbleCb_, lightbarCb_, triggerEffectsCb_, playerLedsCb_, micLedCb_};
        cachedGen = outputCbGen_.load(std::memory_order_acquire);
    }
    if (view == nullptr) return;

    // The driver signals the doorbell once per published packet; the timeout
    // is a safety net (and the whole cadence for pre-doorbell drivers).
    HANDLE waits[2] = {cancel, doorbell};
    const DWORD waitCount = (doorbell != nullptr) ? 2 : 1;
    const DWORD timeoutMs = (doorbell != nullptr) ? 500 : 8;

    TriggerEffectsReport triggerEffects{};
    while (true) {
        const DWORD rc = WaitForMultipleObjects(waitCount, waits, FALSE, timeoutMs);
        if (rc == WAIT_OBJECT_0) return; // cancelled
        if (rc == WAIT_FAILED) return;

        hm::OutputPacket pkt;
        while (hm::readNextOutputPacket(view, lastSeq, pkt)) {
            const hm::DecodedOutput decoded = hm::decodeOutputPacket(identity, pkt);
            const bool deliver = carriesAnything(decoded) && deliversFrom(serial);
            if (!deliver) continue;
            const uint64_t gen = outputCbGen_.load(std::memory_order_acquire);
            if (gen != cachedGen) {
                cachedCb = snapshotOutputCallbacks();
                cachedGen = gen;
            }
            deliverDecodedOutput(serial, decoded, cachedCb, triggerEffects);
        }
    }
}

// Caller holds busMtx_. Snapshots view, doorbell, rateHz, and ring baseline
// BEFORE spawning the worker so audioLoop (ThreadRole::AudioWorker) acquires
// zero mutexes across its entire lifetime.
void HidMaestroAdapter::startAudioWorker(uint32_t serial, AudioLane lane) {
    const IoSlot& slot = io_[serial];
    const bool speaker = lane == AudioLane::Speaker;
    const uint8_t* view = speaker ? slot.speakerView : slot.hapticView;
    HANDLE doorbell = speaker ? slot.speakerEvent : slot.hapticEvent;
    const int rateHz = slot.speakerRateHz;
    const uint32_t baseline = hm::audioRingHead(view);
    auto& w = audioWorkers(lane)[serial];
    w.cancel = CreateEventW(nullptr, TRUE /* manual reset */, FALSE, nullptr);
    HANDLE cancelHandle = w.cancel;
    w.th = std::thread([this, serial, lane, view, doorbell, rateHz, cancelHandle, baseline] {
        audioLoop(serial, lane, view, doorbell, rateHz, cancelHandle, baseline);
    });
}

// Caller holds busMtx_.
void HidMaestroAdapter::stopAudioWorker(uint32_t serial, AudioLane lane) {
    auto& workers = audioWorkers(lane);
    auto it = workers.find(serial);
    if (it == workers.end()) return;
    OutputWorker w = std::move(it->second);
    workers.erase(it);
    if (w.cancel != nullptr) SetEvent(w.cancel);
    busMtx_.unlock();
    blockingRegion("thread.join");
    if (w.th.joinable()) w.th.join();
    if (w.cancel != nullptr) CloseHandle(w.cancel);
    busMtx_.lock();
}

// Audio ring drain, one per lane: endpoint-rate stereo in, wire-rate stereo
// out to the SAT-2 backend callback, which re-windows whatever batch size
// arrives into 20 ms Opus frames. Zero mutexes acquired on AudioWorker.
void HidMaestroAdapter::audioLoop(uint32_t serial, AudioLane lane, const uint8_t* view,
                                  HANDLE doorbell, int rateHz, HANDLE cancel, uint32_t lastSeq) {
    ScopedThreadRole role(ThreadRole::AudioWorker);
    if (view == nullptr) return;
    const bool speaker = lane == AudioLane::Speaker;
    const auto& cbPtr = speaker ? speakerCbPtr_ : hapticCbPtr_;
    static_assert(AUDIO_HAPTIC_CHANNELS == AUDIO_SPEAKER_CHANNELS,
                  "both lanes share one drain shape");

    satellite::audio::RationalResampler resampler;
    resampler.configure(rateHz > 0 ? rateHz : AUDIO_SAMPLE_RATE_HZ, AUDIO_SAMPLE_RATE_HZ,
                        AUDIO_SPEAKER_CHANNELS);

    HANDLE waits[2] = {cancel, doorbell};
    const DWORD waitCount = (doorbell != nullptr) ? 2 : 1;
    const DWORD timeoutMs = 500;

    hm::AudioPacket pkt;
    std::vector<int16_t> pcm;
    pcm.reserve(hm::AUDIO_SLOT_SAMPLE_CAPACITY * 2U);

    while (true) {
        const DWORD rc = WaitForMultipleObjects(waitCount, waits, FALSE, timeoutMs);
        if (rc == WAIT_OBJECT_0) return; // cancelled
        if (rc == WAIT_FAILED) return;

        while (hm::readNextAudioSlot(view, lastSeq, pkt)) {
            if (pkt.serial != serial || !deliversFrom(serial)) continue;
            const size_t frames = pkt.sampleCount / AUDIO_SPEAKER_CHANNELS;
            if (frames == 0) continue;
            pcm.clear();
            resampler.process(pkt.data, frames, pcm);
            if (pcm.empty()) continue;

            const AudioCbNode* node = cbPtr.load(std::memory_order_acquire);
            if (node != nullptr && node->cb) {
                node->cb(serial, pcm.data(), pcm.size() / AUDIO_SPEAKER_CHANNELS);
            }
        }
    }
}
