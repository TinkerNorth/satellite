// SPDX-License-Identifier: LGPL-3.0-or-later

// Drives the real hidmaestro_adapter.cpp against a fake provisioner whose
// "sections" are in-process anonymous file mappings, so the seqlock submit
// path, per-profile packing, merged motion/touch/battery state, plug/unplug
// bookkeeping, the output-ring rumble/lightbar/mic-LED worker and the
// controller-audio pump in both directions run without the driver, the helper
// process, or elevation.
//
// The fake NEVER creates a real composite persona: doing so would install
// HIDMaestro's bundled kernel USB transport. What it fakes is the shape of the
// helper's answer (audio sections + endpoint formats), which is all the adapter
// consumes.
#include "test_util.h"

#include "../src/platform/windows/driver_pins.h"
#include "../src/platform/windows/hidmaestro_adapter.h"
#include "hidmaestro_version_fixture.h"
#include "../src/core/bits.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <utility>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bits = satellite::bits;

using namespace satellite::hidmaestro;

namespace {

uint32_t u32at(const uint8_t* p, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

void storeU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
void storeU16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }

namespace fx = satellite::hidmaestro::fixture;

constexpr std::array<uint8_t, INPUT_SECTION_SIZE> NO_SECTION{};

constexpr uint64_t FOREIGN_TAG = 0x3B86F3634086D831ULL;

struct LogSink : ILogPort {
    struct Line {
        LogLevel level;
        std::string message;
    };

    void logMsg(LogLevel level, const std::string&, const std::string& message) override {
        std::lock_guard<std::mutex> lk(m);
        lines.push_back({level, message});
    }

    int count(LogLevel level, const std::string& needle) {
        std::lock_guard<std::mutex> lk(m);
        int n = 0;
        for (const Line& line : lines) {
            if (line.level == level && line.message.find(needle) != std::string::npos) n++;
        }
        return n;
    }

    std::mutex m;
    std::vector<Line> lines;
};

struct FakeProvisioner : IHidMaestroProvisioner {
    struct Fake {
        HANDLE inputSection = nullptr;
        HANDLE outputSection = nullptr;
        uint8_t* inputView = nullptr;
        uint8_t* outputView = nullptr;
        HANDLE inputEvent = nullptr;
        HANDLE companionEvent = nullptr;
        HANDLE outputEvent = nullptr;
        HANDLE speakerSection = nullptr;
        HANDLE micSection = nullptr;
        HANDLE hapticSection = nullptr;
        uint8_t* speakerView = nullptr;
        uint8_t* micView = nullptr;
        uint8_t* hapticView = nullptr;
        HANDLE speakerEvent = nullptr;
        HANDLE micEvent = nullptr;
        HANDLE hapticEvent = nullptr;
        uint32_t micLastSeq = 0; // this side's drain cursor over the mic ring
        uint16_t speakerSeq = 0;
        uint16_t hapticSeq = 0;
        HANDLE versionSection = nullptr;
        uint8_t* versionView = nullptr;
        HANDLE signalSection = nullptr;
        uint8_t* signalView = nullptr;
        HANDLE watchSection = nullptr;
        uint8_t* watchView = nullptr;
        uint32_t watchSeq = 0;
        // What the helper's watcher finds of each presentation the pad has.
        uint32_t presents = WATCH_PRESENTS_HID;
        std::array<uint32_t, 3> hid{};
        std::array<uint32_t, 3> xinput{};
        std::array<uint32_t, 3> audio{};
    };

    bool installedVal = true;
    bool ready = false;
    bool ensureReadyResult = true;
    bool provisionResult = true;
    bool deprovisionResult = true;
    // Why each serial was last removed, as the adapter said.
    std::map<uint32_t, Teardown> teardowns;
    std::vector<uint32_t> settled;
    bool withOutputSection = true;
    // What a composite persona reports back. 48/48 is the DualSense; the
    // DualShock 4 v2 is 32 kHz out / 16 kHz in, which is what forces the
    // adapter's resamplers to exist.
    bool audioAvailable = true;
    bool failAudioProvision = false;
    // Whether the composite's endpoint carries the haptics lanes: the
    // DualSense does, the DualShock 4 v2 does not.
    bool hapticAvailable = true;
    int speakerRateHz = 48000;
    int micRateHz = 48000;
    int micChannels = 1;
    // The version section the helper hands over, named and opened FILE_MAP_READ
    // then duplicated with the same access, as Session.DuplicateReadOnlyMapping
    // does; the fake keeps its own read-write view to play the driver.
    bool withVersionSection = true;
    bool helperReportsVersion = true;
    DWORD versionSectionBytes = VERSION_SECTION_SIZE;
    std::function<void(fx::VersionImage&)> editVersion;
    bool withSignalSection = false;
    int32_t signalLayout = SIGNAL_LAYOUT;
    std::map<uint32_t, std::wstring> signalNames;
    int signalSections = 0;
    std::vector<std::pair<uint32_t, std::string>> observedDrivers;
    std::vector<uint32_t> releasedSlots;
    // What the helper reads off the SDK profile: xbox-360-wired is the one
    // persona with an XUSB companion.
    std::function<bool(GamepadIdentity)> reportsCompanion = [](GamepadIdentity identity) {
        return identity == GamepadIdentity::Xbox;
    };
    double timeoutScale = 1.0;
    std::map<uint32_t, std::wstring> versionNames;
    int versionSections = 0;
    // The device watch block the helper hands over on protocol 2, which the
    // fake writes as the helper's watcher and heartbeat do.
    bool withWatch = true;
    bool helperReportsWatch = true;
    std::map<uint32_t, std::wstring> watchNames;
    int watchSections = 0;
    std::atomic<int> provisionsDone{0};
    std::map<uint32_t, uint32_t> inputSeqAtRemoval;
    LogSink log;
    int provisionCalls = 0;
    int audioProvisionCalls = 0;
    int deprovisionCalls = 0;
    int shutdownCalls = 0;
    GamepadIdentity lastIdentity = GamepadIdentity::Xbox;
    bool lastAudioRequested = false;
    std::map<uint32_t, Fake> live;

    std::mutex gateMtx;
    std::condition_variable gateCv;
    bool gateArmed = false;
    bool gateEntered = false;

    void armGate() {
        std::lock_guard<std::mutex> lk(gateMtx);
        gateArmed = true;
        gateEntered = false;
    }

    void openGate() {
        {
            std::lock_guard<std::mutex> lk(gateMtx);
            gateArmed = false;
        }
        gateCv.notify_all();
    }

    bool waitUntilEntered(std::chrono::milliseconds budget) {
        std::unique_lock<std::mutex> lk(gateMtx);
        return gateCv.wait_for(lk, budget, [this] { return gateEntered; });
    }

    void passGate() {
        std::unique_lock<std::mutex> lk(gateMtx);
        if (!gateArmed) return;
        gateEntered = true;
        gateCv.notify_all();
        gateCv.wait(lk, [this] { return !gateArmed; });
    }

    ~FakeProvisioner() override {
        for (auto& [serial, f] : live) destroy(f);
        live.clear();
    }

    static HANDLE dup(HANDLE h) {
        HANDLE out = nullptr;
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        return out;
    }

    static void destroy(Fake& f) {
        if (f.inputView != nullptr) UnmapViewOfFile(f.inputView);
        if (f.outputView != nullptr) UnmapViewOfFile(f.outputView);
        if (f.speakerView != nullptr) UnmapViewOfFile(f.speakerView);
        if (f.micView != nullptr) UnmapViewOfFile(f.micView);
        if (f.hapticView != nullptr) UnmapViewOfFile(f.hapticView);
        if (f.versionView != nullptr) UnmapViewOfFile(f.versionView);
        if (f.signalView != nullptr) UnmapViewOfFile(f.signalView);
        if (f.watchView != nullptr) UnmapViewOfFile(f.watchView);
        for (HANDLE h :
             {f.inputSection, f.outputSection, f.inputEvent, f.companionEvent, f.outputEvent,
              f.speakerSection, f.micSection, f.speakerEvent, f.micEvent, f.hapticSection,
              f.hapticEvent, f.versionSection, f.signalSection, f.watchSection}) {
            if (h != nullptr) CloseHandle(h);
        }
        f = Fake{};
    }

    static uint64_t tagFor(uint32_t serial) { return 0xC0FFEE0000000000ULL | serial; }

    // The section the helper would hand over for this plug, written as the SDK
    // and its driver would have left it when the create returned.
    fx::VersionImage versionImageFor(uint32_t serial, GamepadIdentity identity, bool composite) {
        fx::VersionImage image =
            composite ? fx::pinnedUsbipImage()
                      : fx::pinnedDriverImage(tagFor(serial), reportsCompanion(identity));
        if (editVersion) editVersion(image);
        return image;
    }

    // Read-only handle to a fresh named section holding `image`, or null.
    HANDLE openVersionSection(uint32_t serial, Fake& f, const fx::VersionImage& image) {
        if (!withVersionSection) return nullptr;
        const std::wstring name = L"Local\\satellite-hm-adapter-test-version-" +
                                  std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(reinterpret_cast<uintptr_t>(this)) + L"-" +
                                  std::to_wstring(versionSections++);
        versionNames[serial] = name;
        f.versionSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                              versionSectionBytes, name.c_str());
        f.versionView = static_cast<uint8_t*>(
            MapViewOfFile(f.versionSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
        std::memcpy(f.versionView, image.data(),
                    std::min<size_t>(image.size(), versionSectionBytes));
        return OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
    }

    HANDLE openSignalSection(uint32_t serial, Fake& f, bool composite) {
        if (!withSignalSection || composite) return nullptr;
        const std::wstring name = L"Local\\satellite-hm-adapter-test-signal-" +
                                  std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(reinterpret_cast<uintptr_t>(this)) + L"-" +
                                  std::to_wstring(signalSections++);
        signalNames[serial] = name;
        f.signalSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                             SIGNAL_SECTION_SIZE, name.c_str());
        f.signalView = static_cast<uint8_t*>(
            MapViewOfFile(f.signalSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
        storeU32(f.signalView + SIGNAL_OFFSET_LAYOUT, static_cast<uint32_t>(signalLayout));
        return OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
    }

    bool signalSectionAlive(uint32_t serial) const {
        const auto it = signalNames.find(serial);
        if (it == signalNames.end()) return false;
        HANDLE opened = OpenFileMappingW(FILE_MAP_READ, FALSE, it->second.c_str());
        if (opened == nullptr) return false;
        CloseHandle(opened);
        return true;
    }

    uint8_t* signalView(uint32_t serial) { return live.at(serial).signalView; }

    // Read-only handle to a fresh named watch block, as the helper creates it:
    // layout 1, nothing looked at yet.
    HANDLE openWatchSection(uint32_t serial, Fake& f) {
        if (!withWatch) return nullptr;
        const std::wstring name = L"Local\\satellite-hm-adapter-test-watch-" +
                                  std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(reinterpret_cast<uintptr_t>(this)) + L"-" +
                                  std::to_wstring(watchSections++);
        watchNames[serial] = name;
        f.watchSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            WATCH_BLOCK_SIZE, name.c_str());
        f.watchView = static_cast<uint8_t*>(
            MapViewOfFile(f.watchSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
        storeU32(f.watchView + WATCH_LAYOUT_OFFSET, static_cast<uint32_t>(WATCH_LAYOUT));
        return OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
    }

    // What the helper's watcher finds of every presentation the pad has, written
    // with its next look.
    void watchSays(uint32_t serial, uint32_t condition, uint32_t devnode = WATCH_DEVNODE_DEVICE,
                   uint32_t problem = 0) {
        Fake& f = live.at(serial);
        f.hid = f.xinput = f.audio = {condition, devnode, problem};
        lookAt(f);
    }

    // What it finds of one presentation, WATCH_PRESENTS_HID, _XINPUT or _AUDIO.
    void partSays(uint32_t serial, uint32_t part, uint32_t condition, uint32_t devnode,
                  uint32_t problem = 0) {
        Fake& f = live.at(serial);
        std::array<uint32_t, 3>& which = part == WATCH_PRESENTS_XINPUT  ? f.xinput
                                         : part == WATCH_PRESENTS_AUDIO ? f.audio
                                                                        : f.hid;
        which = {condition, devnode, problem};
        lookAt(f);
    }

    // The helper's watcher, one look at every live pad: a seqlock write of what
    // it finds, which moves the sequence whether or not anything changed.
    void look() {
        for (auto& [serial, f] : live) lookAt(f);
    }

    // The helper's heartbeat thread, one beat on every live pad.
    void beat() {
        for (auto& [serial, f] : live) {
            if (f.watchView == nullptr) continue;
            storeU32(f.watchView + WATCH_HEARTBEAT_OFFSET,
                     u32at(f.watchView, WATCH_HEARTBEAT_OFFSET) + 1);
        }
    }

    void lookAt(Fake& f) {
        if (f.watchView == nullptr) return;
        storeU32(f.watchView + WATCH_SEQ_OFFSET, ++f.watchSeq);
        std::atomic_thread_fence(std::memory_order_release);
        storeU32(f.watchView + WATCH_PRESENTS_OFFSET, f.presents);
        writePart(f.watchView + WATCH_HID_OFFSET, f.hid);
        writePart(f.watchView + WATCH_XINPUT_OFFSET, f.xinput);
        writePart(f.watchView + WATCH_AUDIO_OFFSET, f.audio);
        std::atomic_thread_fence(std::memory_order_release);
        storeU32(f.watchView + WATCH_SEQ_OFFSET, ++f.watchSeq);
    }

    static void writePart(uint8_t* at, const std::array<uint32_t, 3>& part) {
        storeU32(at + WATCH_FIELD_CONDITION_OFFSET, part[0]);
        storeU32(at + WATCH_FIELD_DEVNODE_OFFSET, part[1]);
        storeU32(at + WATCH_FIELD_PROBLEM_OFFSET, part[2]);
    }

    bool watchSectionAlive(uint32_t serial) const {
        const auto it = watchNames.find(serial);
        if (it == watchNames.end()) return false;
        HANDLE opened = OpenFileMappingW(FILE_MAP_READ, FALSE, it->second.c_str());
        if (opened == nullptr) return false;
        CloseHandle(opened);
        return true;
    }

    void writeVersion(uint32_t serial, const fx::VersionImage& image) {
        const auto it = live.find(serial);
        if (it != live.end()) std::memcpy(it->second.versionView, image.data(), image.size());
    }

    // True while any process still holds the serial's version section: the
    // fake's own handle is gone once it deprovisions, so this is the adapter's.
    bool versionSectionAlive(uint32_t serial) const {
        const auto it = versionNames.find(serial);
        if (it == versionNames.end()) return false;
        HANDLE opened = OpenFileMappingW(FILE_MAP_READ, FALSE, it->second.c_str());
        if (opened == nullptr) return false;
        CloseHandle(opened);
        return true;
    }

    bool waitProvisioned(int count, std::chrono::milliseconds budget) const {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (provisionsDone.load() < count) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    bool installed() const override { return installedVal; }
    std::vector<uint32_t> takeSettledSerials() override { return std::exchange(settled, {}); }
    uint64_t liveChannel() const override { return channelNow; }
    void onDriverVersionObserved(uint32_t serial, const std::string& release) override {
        observedDrivers.emplace_back(serial, release);
    }
    void onSlotReleased(uint32_t serial) override { releasedSlots.push_back(serial); }
    // The helper connection plugs are served on; a test replaces it or lets it
    // go (0) as a helper that died would.
    uint64_t channelNow = 1;
    bool isReady() const override { return ready; }
    bool ensureReady() override {
        if (!ensureReadyResult) return false;
        ready = true;
        return true;
    }
    void shutdown() override {
        shutdownCalls++;
        ready = false;
    }

    bool provision(uint32_t serial, GamepadIdentity identity, bool audio,
                   ProvisionResult& out) override {
        passGate();
        provisionCalls++;
        lastIdentity = identity;
        lastAudioRequested = audio;
        if (audio) audioProvisionCalls++;
        if (!provisionResult) return false;
        // A composite persona can fail on its own (the kernel transport it
        // rides self-installs and that install can be declined); the adapter
        // must then retry without audio.
        if (audio && failAudioProvision) return false;

        Fake f;
        f.inputSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            INPUT_SECTION_SIZE, nullptr);
        f.inputView = static_cast<uint8_t*>(
            MapViewOfFile(f.inputSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
        f.inputEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        f.companionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (withOutputSection) {
            f.outputSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                                 OUTPUT_SECTION_SIZE, nullptr);
            f.outputView = static_cast<uint8_t*>(
                MapViewOfFile(f.outputSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
            f.outputEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }

        if (audio && audioAvailable) {
            f.speakerSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                                  AUDIO_SECTION_SIZE, nullptr);
            f.speakerView = static_cast<uint8_t*>(
                MapViewOfFile(f.speakerSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
            f.micSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                              AUDIO_SECTION_SIZE, nullptr);
            f.micView = static_cast<uint8_t*>(
                MapViewOfFile(f.micSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
            f.speakerEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            f.micEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (hapticAvailable && identity == GamepadIdentity::DualSense) {
                f.hapticSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                                     0, AUDIO_SECTION_SIZE, nullptr);
                f.hapticView = static_cast<uint8_t*>(
                    MapViewOfFile(f.hapticSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
                f.hapticEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
        }

        out.controllerIndex = serial;
        out.inputSection = reinterpret_cast<uint64_t>(dup(f.inputSection));
        out.inputEvent = reinterpret_cast<uint64_t>(dup(f.inputEvent));
        out.companionEvent = !(audio && audioAvailable) && reportsCompanion(identity)
                                 ? reinterpret_cast<uint64_t>(dup(f.companionEvent))
                                 : 0;
        out.outputSection =
            (f.outputSection != nullptr) ? reinterpret_cast<uint64_t>(dup(f.outputSection)) : 0;
        out.outputEvent =
            (f.outputEvent != nullptr) ? reinterpret_cast<uint64_t>(dup(f.outputEvent)) : 0;
        if (f.speakerSection != nullptr) {
            out.speakerSection = reinterpret_cast<uint64_t>(dup(f.speakerSection));
            out.speakerEvent = reinterpret_cast<uint64_t>(dup(f.speakerEvent));
            out.micSection = reinterpret_cast<uint64_t>(dup(f.micSection));
            out.micEvent = reinterpret_cast<uint64_t>(dup(f.micEvent));
            out.speakerChannels = AUDIO_SPEAKER_CHANNELS;
            out.speakerRateHz = speakerRateHz;
            out.micChannels = micChannels;
            out.micRateHz = micRateHz;
        }
        if (f.hapticSection != nullptr) {
            out.hapticSection = reinterpret_cast<uint64_t>(dup(f.hapticSection));
            out.hapticEvent = reinterpret_cast<uint64_t>(dup(f.hapticEvent));
        }

        const bool composite = audio && audioAvailable;
        HANDLE readOnlyVersion =
            openVersionSection(serial, f, versionImageFor(serial, identity, composite));
        out.versionSection =
            (readOnlyVersion != nullptr) ? reinterpret_cast<uint64_t>(dup(readOnlyVersion)) : 0;
        if (readOnlyVersion != nullptr) CloseHandle(readOnlyVersion);
        out.versionReported = helperReportsVersion;
        HANDLE signalHandle = openSignalSection(serial, f, composite);
        out.signalSection =
            (signalHandle != nullptr) ? reinterpret_cast<uint64_t>(dup(signalHandle)) : 0;
        if (signalHandle != nullptr) CloseHandle(signalHandle);
        HANDLE readOnlyWatch = openWatchSection(serial, f);
        f.presents = WATCH_PRESENTS_HID |
                     (!composite && reportsCompanion(identity) ? WATCH_PRESENTS_XINPUT : 0) |
                     (composite ? WATCH_PRESENTS_AUDIO : 0);
        out.watchSection =
            (readOnlyWatch != nullptr) ? reinterpret_cast<uint64_t>(dup(readOnlyWatch)) : 0;
        out.channel = channelNow;
        if (readOnlyWatch != nullptr) CloseHandle(readOnlyWatch);
        out.watchReported = helperReportsWatch;
        out.identityTag = tagFor(serial);
        out.usbip = composite;
        out.companion = !composite && reportsCompanion(identity);
        out.timeoutScale = timeoutScale;

        auto existing = live.find(serial);
        if (existing != live.end()) destroy(existing->second);
        live[serial] = f;
        provisionsDone++;
        return true;
    }

    bool deprovision(uint32_t serial, Teardown why) override {
        passGate();
        deprovisionCalls++;
        teardowns[serial] = why;
        auto it = live.find(serial);
        if (it != live.end()) {
            inputSeqAtRemoval[serial] = u32at(it->second.inputView, 0);
            destroy(it->second);
            live.erase(it);
        }
        return deprovisionResult;
    }

    // Publish an output packet the way the driver does, then ring the doorbell.
    void publishOutput(uint32_t serial, uint8_t source, uint8_t reportId,
                       const std::vector<uint8_t>& data) {
        Fake& f = live.at(serial);
        const uint32_t newSeq = u32at(f.outputView, 0) + 1;
        storeU32(f.outputView, newSeq);
        uint8_t* slot = f.outputView + OUTPUT_HEADER_SIZE +
                        ((newSeq - 1) % OUTPUT_RING_SLOTS) * OUTPUT_SLOT_SIZE;
        slot[OUTPUT_SLOT_SOURCE_OFFSET] = source;
        slot[OUTPUT_SLOT_REPORT_ID_OFFSET] = reportId;
        storeU16(slot + OUTPUT_SLOT_SIZE_OFFSET, static_cast<uint16_t>(data.size()));
        if (!data.empty()) std::memcpy(slot + OUTPUT_SLOT_DATA_OFFSET, data.data(), data.size());
        storeU32(slot + OUTPUT_SLOT_SEQNO_OFFSET, newSeq);
        SetEvent(f.outputEvent);
    }

    // Publish speaker PCM the way the helper does: interleaved stereo at the
    // persona's own rate, then the doorbell.
    void publishSpeaker(uint32_t serial, const std::vector<int16_t>& interleaved) {
        Fake& f = live.at(serial);
        writeAudioSlot(f.speakerView, serial, f.speakerSeq++, interleaved.data(),
                       static_cast<uint16_t>(interleaved.size()));
        SetEvent(f.speakerEvent);
    }

    // Publish haptic PCM the same way, onto the lane's own ring.
    void publishHaptic(uint32_t serial, const std::vector<int16_t>& interleaved) {
        Fake& f = live.at(serial);
        writeAudioSlot(f.hapticView, serial, f.hapticSeq++, interleaved.data(),
                       static_cast<uint16_t>(interleaved.size()));
        SetEvent(f.hapticEvent);
    }

    // Drain everything satellite has written to the mic ring, the way the
    // helper's drain thread does.
    std::vector<int16_t> drainMic(uint32_t serial) {
        Fake& f = live.at(serial);
        std::vector<int16_t> out;
        AudioPacket pkt;
        while (readNextAudioSlot(f.micView, f.micLastSeq, pkt)) {
            if (pkt.serial != serial) continue;
            out.insert(out.end(), pkt.data, pkt.data + pkt.sampleCount);
        }
        return out;
    }

    bool hasAudioSections(uint32_t serial) const { return live.at(serial).speakerView != nullptr; }

    uint32_t micHead(uint32_t serial) const { return audioRingHead(live.at(serial).micView); }

    // A removed controller reads as a section nothing ever wrote.
    const uint8_t* inputSection(uint32_t serial) const {
        const auto it = live.find(serial);
        return it == live.end() ? NO_SECTION.data() : it->second.inputView;
    }
    uint32_t inputSeq(uint32_t serial) const { return u32at(inputSection(serial), 0); }
    // Whether the adapter rang the input doorbell since the last look.
    bool inputRang(uint32_t serial) const {
        return WaitForSingleObject(live.at(serial).inputEvent, 0) == WAIT_OBJECT_0;
    }
    // Whether the adapter rang the companion's doorbell since the last look.
    bool companionRang(uint32_t serial) const {
        return WaitForSingleObject(live.at(serial).companionEvent, 0) == WAIT_OBJECT_0;
    }
    const uint8_t* inputData(uint32_t serial) const {
        return inputSection(serial) + INPUT_DATA_OFFSET;
    }
};

// Latching sink for rumble/lightbar callbacks with a condition variable so
// the tests wait deterministically instead of sleeping.
struct CallbackSink {
    std::mutex m;
    std::condition_variable cv;
    int rumbleCount = 0;
    int lightbarCount = 0;
    uint32_t lastSerial = 0;
    RumbleReport lastRumble{};
    uint8_t r = 0, g = 0, b = 0;

    void install(HidMaestroAdapter& adapter) {
        adapter.setRumbleCallback([this](uint32_t serial, const RumbleReport& rr) {
            std::lock_guard<std::mutex> lk(m);
            rumbleCount++;
            lastSerial = serial;
            lastRumble = rr;
            cv.notify_all();
        });
        adapter.setLightbarCallback([this](uint32_t serial, uint8_t rr, uint8_t gg, uint8_t bb) {
            std::lock_guard<std::mutex> lk(m);
            lightbarCount++;
            lastSerial = serial;
            r = rr;
            g = gg;
            b = bb;
            cv.notify_all();
        });
    }

    bool waitRumble(int atLeast, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return rumbleCount >= atLeast; });
    }

    bool waitLightbar(int atLeast, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return lightbarCount >= atLeast; });
    }
};

// Speaker PCM and mute-lamp states arriving from the adapter's workers. Kept
// apart from CallbackSink so the audio tests can install only what they need.
struct AudioSink {
    std::mutex m;
    std::condition_variable cv;
    int speakerCalls = 0;
    int hapticCalls = 0;
    int micLedCalls = 0;
    uint32_t lastSerial = 0;
    uint8_t lastMicLed = 0xFF;
    size_t totalFrames = 0;
    size_t hapticFrames = 0;
    std::vector<int16_t> pcm;       // accumulated interleaved stereo (speaker)
    std::vector<int16_t> hapticPcm; // accumulated interleaved stereo (haptics)

    void install(HidMaestroAdapter& adapter) {
        adapter.setSpeakerAudioCallback(
            [this](uint32_t serial, const int16_t* stereo48k, size_t frames) {
                std::lock_guard<std::mutex> lk(m);
                speakerCalls++;
                lastSerial = serial;
                totalFrames += frames;
                pcm.insert(pcm.end(), stereo48k, stereo48k + frames * AUDIO_SPEAKER_CHANNELS);
                cv.notify_all();
            });
        adapter.setHapticAudioCallback(
            [this](uint32_t serial, const int16_t* stereo48k, size_t frames) {
                std::lock_guard<std::mutex> lk(m);
                hapticCalls++;
                lastSerial = serial;
                hapticFrames += frames;
                hapticPcm.insert(hapticPcm.end(), stereo48k,
                                 stereo48k + frames * AUDIO_HAPTIC_CHANNELS);
                cv.notify_all();
            });
        adapter.setMicLedCallback([this](uint32_t serial, uint8_t state) {
            std::lock_guard<std::mutex> lk(m);
            micLedCalls++;
            lastSerial = serial;
            lastMicLed = state;
            cv.notify_all();
        });
    }

    bool waitHapticFrames(size_t atLeast, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return hapticFrames >= atLeast; });
    }

    bool waitFrames(size_t atLeast, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return totalFrames >= atLeast; });
    }

    bool waitMicLed(int atLeast, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return micLedCalls >= atLeast; });
    }
};

// Interleaved stereo tone, the shape the helper writes into the speaker ring.
std::vector<int16_t> stereoTone(int rateHz, double freqHz, size_t frames) {
    std::vector<int16_t> out(frames * 2);
    for (size_t f = 0; f < frames; ++f) {
        const double s =
            std::sin(2.0 * 3.14159265358979323846 * freqHz * (static_cast<double>(f) / rateHz));
        out[f * 2] = static_cast<int16_t>(s * 20000.0);
        out[f * 2 + 1] = static_cast<int16_t>(s * 10000.0);
    }
    return out;
}

double rmsOf(const std::vector<int16_t>& pcm, size_t channels, size_t channel, size_t skipFrames) {
    const size_t frames = pcm.size() / channels;
    if (frames <= skipFrames) return 0.0;
    double acc = 0.0;
    for (size_t f = skipFrames; f < frames; ++f) {
        const double v = pcm[f * channels + channel];
        acc += v * v;
    }
    return std::sqrt(acc / static_cast<double>(frames - skipFrames));
}

// Audio always on, for the tests that want a composite persona.
HidMaestroAdapter::AudioEnabledFn audioOn() {
    return [] { return true; };
}

} // namespace

static void test_bus_open_probe_only() {
    TEST("ensureBusOpen — passive: installed-ness only, never spawns the helper");
    FakeProvisioner prov;
    prov.installedVal = false;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(!adapter.ensureBusOpen());
    EXPECT(!adapter.isBusOpen());

    prov.installedVal = true;
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.isBusOpen());
    EXPECT(!prov.ready); // ensureReady untouched
}

static void test_identity_support() {
    TEST("supportsIdentity — all five identities materialize");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.supportsIdentity(GamepadIdentity::Xbox));
    EXPECT(adapter.supportsIdentity(GamepadIdentity::DS4));
    EXPECT(adapter.supportsIdentity(GamepadIdentity::DualSense));
    EXPECT(adapter.supportsIdentity(GamepadIdentity::SwitchPro));
    EXPECT(adapter.supportsIdentity(GamepadIdentity::DualSenseEdge));
}

static void test_plugin_lifecycle() {
    TEST("pluginDevice — helper spun up lazily, neutral frame written");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT(prov.ready);
    EXPECT_EQ(prov.provisionCalls, 1);
    EXPECT(adapter.isDevicePlugged(1));
    EXPECT(!adapter.isDevicePlugged(2));
    // Neutral frame published at plug: seq even and nonzero, 18-byte report.
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)2);
    EXPECT_EQ(u32at(prov.inputSection(1), INPUT_DATASIZE_OFFSET), (uint32_t)X360_REPORT_BYTES);

    EXPECT(adapter.unplugDevice(1));
    EXPECT_EQ(prov.deprovisionCalls, 1);
    EXPECT(!adapter.isDevicePlugged(1));
}

static void test_plugin_denied_elevation() {
    TEST("pluginDevice — a declined helper start fails the plug cleanly");
    FakeProvisioner prov;
    prov.ensureReadyResult = false;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(!adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT_EQ(prov.provisionCalls, 0);
    EXPECT(!adapter.isDevicePlugged(1));
}

static void test_plugin_provision_failure() {
    TEST("pluginDevice — provision failure leaves no slot state behind");
    FakeProvisioner prov;
    prov.provisionResult = false;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(!adapter.pluginDevice(1, GamepadIdentity::DS4));
    EXPECT(!adapter.isDevicePlugged(1));
    GamepadReport rpt{};
    EXPECT(!adapter.submitReport(1, rpt));
}

static void test_unplug_unconfirmed() {
    TEST("unplugDevice — an unconfirmed teardown reports false (quarantine)");
    FakeProvisioner prov;
    prov.deprovisionResult = false;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(3, GamepadIdentity::Xbox));
    EXPECT(!adapter.unplugDevice(3));
    // Unplugging a never-plugged serial is trivially gone.
    EXPECT(adapter.unplugDevice(9));
}

static void test_xbox_submit_bytes() {
    TEST("submitReport(Xbox) — section carries the packed report + GIP slice");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));

    GamepadReport rpt{};
    rpt.sThumbLX = 1000;
    rpt.bLeftTrigger = 255;
    rpt.wButtons = 0x1000U | 0x0400U; // A + Guide
    EXPECT(adapter.submitReport(1, rpt));

    const uint8_t* sec = prov.inputSection(1);
    EXPECT_EQ(u32at(sec, INPUT_SEQNO_OFFSET), (uint32_t)4); // neutral + this frame
    EXPECT_EQ(u32at(sec, INPUT_DATASIZE_OFFSET), (uint32_t)X360_REPORT_BYTES);
    uint8_t expected[X360_REPORT_BYTES];
    packX360Report(rpt, expected);
    EXPECT_EQ(std::memcmp(sec + INPUT_DATA_OFFSET, expected, X360_REPORT_BYTES), 0);
    uint8_t expectedGip[INPUT_GIP_LENGTH];
    packGip(rpt, expectedGip);
    EXPECT_EQ(std::memcmp(sec + INPUT_GIP_OFFSET, expectedGip, INPUT_GIP_LENGTH), 0);
    EXPECT_EQ(u32at(sec, INPUT_EXT_SIZE_OFFSET), (uint32_t)0);
}

constexpr uint32_t EVERY_EXT_BIT = 0xFFFFFFFFu;

static void test_extended_buttons_dropped_by_xbox_and_ds4() {
    TEST("Xbox persona — no extended button, reserved bits included, changes the report or the "
         "GIP slice");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    const uint8_t* xbox = prov.inputSection(1);
    InputReport input{};
    input.pad.wButtons = 0x1000;
    input.pad.sThumbLX = 1000;
    EXPECT(adapter.submitInput(1, input));
    uint8_t reportWithout[X360_REPORT_BYTES];
    std::memcpy(reportWithout, xbox + INPUT_DATA_OFFSET, X360_REPORT_BYTES);
    uint8_t gipWithout[INPUT_GIP_LENGTH];
    std::memcpy(gipWithout, xbox + INPUT_GIP_OFFSET, INPUT_GIP_LENGTH);
    input.extButtons = EVERY_EXT_BIT;
    EXPECT(adapter.submitInput(1, input));
    EXPECT_EQ(std::memcmp(reportWithout, xbox + INPUT_DATA_OFFSET, X360_REPORT_BYTES), 0);
    EXPECT_EQ(std::memcmp(gipWithout, xbox + INPUT_GIP_OFFSET, INPUT_GIP_LENGTH), 0);

    TEST("DualShock 4 persona — no extended button, reserved bits included, changes a stick, "
         "trigger or button byte");
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DS4));
    const uint8_t* ds4 = prov.inputData(2);
    InputReport pad{};
    pad.pad.wButtons = 0x1000;
    EXPECT(adapter.submitInput(2, pad));
    uint8_t ds4Without[9];
    std::memcpy(ds4Without, ds4, sizeof(ds4Without));
    pad.extButtons = EVERY_EXT_BIT;
    EXPECT(adapter.submitInput(2, pad));
    for (size_t i = 0; i < sizeof(ds4Without); ++i) {
        // Byte 6 carries the six-bit frame counter above PS and the pad click.
        const uint8_t mask = i == 6 ? 0x03 : 0xFF;
        EXPECT_EQ(ds4[i] & mask, ds4Without[i] & mask);
    }
}

static void test_ds4_submit_merges_motion_touch_battery() {
    TEST("DS4 — motion/touch/battery merge into every subsequent frame");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DS4));

    MotionReport motion{};
    motion.gyroX = 100;
    EXPECT(adapter.submitMotion(2, motion));
    const uint8_t* data = prov.inputData(2);
    EXPECT_EQ(u32at(prov.inputSection(2), INPUT_DATASIZE_OFFSET), (uint32_t)DS4_PAYLOAD_BYTES);
    const int16_t gyro = bits::asInt16(bits::loadLe16(data + 12));
    EXPECT_EQ(gyro, sonyGyroFromWire(100));

    TouchpadReport touch{};
    touch.finger0.active = true;
    touch.buttonPressed = true;
    EXPECT(adapter.submitTouchpad(2, touch));
    EXPECT_EQ(bits::u32(data[34]) & 0x80U, 0x00U); // finger 0 down
    EXPECT_EQ(bits::u32(data[34]) & 0x7FU, 1U);    // first contact bumped the tracking id

    BatteryReport batt;
    batt.level = 30;
    batt.status = BATTERY_STATUS_DISCHARGING;
    EXPECT(adapter.submitBattery(2, batt));
    EXPECT_EQ(data[11], (uint8_t)3);

    // The gamepad frame keeps all of the merged state riding along.
    GamepadReport rpt{};
    rpt.wButtons = 0x1000;
    EXPECT(adapter.submitReport(2, rpt));
    EXPECT_EQ(bits::asInt16(bits::loadLe16(data + 12)), sonyGyroFromWire(100));
    EXPECT_EQ(data[11], (uint8_t)3);
    EXPECT_EQ(bits::u32(data[4]) & 0x20U, 0x20U); // Cross
}

static void test_ds5_submit() {
    TEST("DualSense — seq counter advances, motion + touch at DS5 offsets");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSense));

    const uint8_t* data = prov.inputData(4);
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(4, rpt));
    const uint8_t seqA = data[6];
    EXPECT(adapter.submitReport(4, rpt));
    EXPECT_EQ(static_cast<uint8_t>(data[6] - seqA), (uint8_t)1);
    EXPECT_EQ(u32at(prov.inputSection(4), INPUT_DATASIZE_OFFSET), (uint32_t)DS5_PAYLOAD_BYTES);

    MotionReport motion{};
    motion.accelZ = 500;
    EXPECT(adapter.submitMotion(4, motion));
    EXPECT_EQ(bits::asInt16(bits::loadLe16(data + 25)), sonyAccelFromWire(500));

    TouchpadReport touch{};
    touch.finger0.active = true;
    EXPECT(adapter.submitTouchpad(4, touch));
    EXPECT_EQ(bits::u32(data[32]) & 0x80U, 0x00U);

    BatteryReport batt;
    batt.level = 70;
    batt.status = BATTERY_STATUS_CHARGING;
    EXPECT(adapter.submitBattery(4, batt));
    EXPECT_EQ(data[52], (uint8_t)(0x10U | 7U));
}

static void test_idle_sony_pads_keep_reporting() {
    TEST("refreshIdleInput — an idle Sony pad is re-published, clocks advanced; others are not");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSense));
    EXPECT(adapter.pluginDevice(5, GamepadIdentity::DS4));
    EXPECT(adapter.pluginDevice(6, GamepadIdentity::Xbox));
    EXPECT(adapter.pluginDevice(7, GamepadIdentity::SwitchPro));
    // The plug's neutral frame is a frame: nothing is due yet.
    adapter.refreshIdleInput();
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)2);
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)2);

    const uint8_t* ds5 = prov.inputData(4);
    const uint8_t ds5SeqBefore = ds5[6];
    std::this_thread::sleep_for(std::chrono::milliseconds(SONY_IDLE_REPORT_MS + 20));
    adapter.refreshIdleInput();
    // The Sony pads got a fresh frame each, the same state with the counter
    // advanced, as an untouched pad would report.
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)4);
    EXPECT_EQ(static_cast<uint8_t>(ds5[6] - ds5SeqBefore), (uint8_t)1);
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)4);
    EXPECT_EQ(u32at(prov.inputSection(4), INPUT_DATASIZE_OFFSET), (uint32_t)DS5_PAYLOAD_BYTES);
    // The Xbox and Switch pads are read as state and were left alone.
    EXPECT_EQ(prov.inputSeq(6), (uint32_t)2);
    EXPECT_EQ(prov.inputSeq(7), (uint32_t)2);

    // A client frame resets the clock: right after one, the tick is quiet.
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(4, rpt));
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)6);
    adapter.refreshIdleInput();
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)6);

    // An unplugged pad is not touched.
    EXPECT(adapter.unplugDevice(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(SONY_IDLE_REPORT_MS + 20));
    adapter.refreshIdleInput();
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)8);
}

static void test_switch_submit() {
    TEST("SwitchPro — pad and motion merge into the 48-byte body");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(5, GamepadIdentity::SwitchPro));

    const uint8_t* data = prov.inputData(5);
    GamepadReport rpt{};
    rpt.wButtons = 0x1000; // A (south) -> wire B
    EXPECT(adapter.submitReport(5, rpt));
    EXPECT_EQ(u32at(prov.inputSection(5), INPUT_DATASIZE_OFFSET), (uint32_t)SWITCH_BODY_BYTES);
    EXPECT_EQ(data[2], (uint8_t)0x04);

    MotionReport motion{};
    motion.accelY = 32767;
    EXPECT(adapter.submitMotion(5, motion));
    EXPECT_EQ(data[2], (uint8_t)0x04); // pad state still merged in
    const int16_t az = bits::asInt16(bits::loadLe16(data + 12 + 4));
    EXPECT_EQ(az, (int16_t)16384);

    // No touchpad/battery surface on this profile.
    TouchpadReport touch{};
    EXPECT(!adapter.submitTouchpad(5, touch));
    BatteryReport batt;
    EXPECT(!adapter.submitBattery(5, batt));
}

static void test_ds5_edge_submit() {
    TEST("DualSense Edge — the back buttons land in byte 9 and survive motion and touch");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSenseEdge));
    EXPECT(prov.lastIdentity == GamepadIdentity::DualSenseEdge);

    const uint8_t* data = prov.inputData(4);
    EXPECT_EQ(u32at(prov.inputSection(4), INPUT_DATASIZE_OFFSET), (uint32_t)DS5_PAYLOAD_BYTES);
    EXPECT_EQ(data[48], (uint8_t)0x80); // the profiles' inputDefaults byte 49, first frame on
    InputReport input{};
    input.extButtons = EXT_BUTTON_RIGHT_PADDLE1 | EXT_BUTTON_LEFT_PADDLE2;
    EXPECT(adapter.submitInput(4, input));
    EXPECT_EQ(data[9], (uint8_t)(0x80U | 0x10U));

    MotionReport motion{};
    motion.gyroX = 100;
    EXPECT(adapter.submitMotion(4, motion));
    EXPECT_EQ(data[9], (uint8_t)(0x80U | 0x10U));
    TouchpadReport touch{};
    touch.finger0.active = true;
    EXPECT(adapter.submitTouchpad(4, touch));
    EXPECT_EQ(data[9], (uint8_t)(0x80U | 0x10U));
    BatteryReport batt;
    batt.level = 50;
    batt.status = BATTERY_STATUS_DISCHARGING;
    EXPECT(adapter.submitBattery(4, batt));

    TEST("DualSense Edge — an idle Edge is re-published like any Sony pad, buttons held");
    adapter.setIdleReportIntervalForTest(std::chrono::milliseconds(0));
    const uint32_t before = prov.inputSeq(4);
    adapter.refreshIdleInput();
    EXPECT(prov.inputSeq(4) > before);
    EXPECT_EQ(data[9], (uint8_t)(0x80U | 0x10U));
    EXPECT_EQ(data[48], (uint8_t)0x80);

    EXPECT(adapter.submitReport(4, GamepadReport{}));
    EXPECT_EQ(data[9], (uint8_t)0);
}

static void test_switch_capture_from_misc1() {
    TEST("SwitchPro — misc1 holds Capture through motion, and a frame without it lets go");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(5, GamepadIdentity::SwitchPro));

    const uint8_t* data = prov.inputData(5);
    InputReport input{};
    input.extButtons = EXT_BUTTON_MISC1;
    EXPECT(adapter.submitInput(5, input));
    EXPECT_EQ(data[3], (uint8_t)0x20);

    MotionReport motion{};
    EXPECT(adapter.submitMotion(5, motion));
    EXPECT_EQ(data[3], (uint8_t)0x20);

    EXPECT(adapter.submitReport(5, GamepadReport{}));
    EXPECT_EQ(data[3], (uint8_t)0);
}

static void test_motion_support_matrix() {
    TEST("supportsMotionForType — everything but Xbox");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(!adapter.supportsMotionForType(CONTROLLER_TYPE_XBOX));
    EXPECT(adapter.supportsMotionForType(CONTROLLER_TYPE_PLAYSTATION));
    EXPECT(adapter.supportsMotionForType(CONTROLLER_TYPE_DUALSENSE));
    EXPECT(adapter.supportsMotionForType(CONTROLLER_TYPE_SWITCHPRO));
    MotionReport motion{};
    FakeProvisioner prov2;
    HidMaestroAdapter adapter2(prov2, prov2.log);
    EXPECT(adapter2.ensureBusOpen());
    EXPECT(adapter2.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT(!adapter2.submitMotion(1, motion));
}

static void test_rumble_worker_xbox() {
    TEST("output worker — XUSB SET_STATE packets surface as rumble callbacks");
    FakeProvisioner prov;
    CallbackSink sink;
    HidMaestroAdapter adapter(prov, prov.log);
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));

    prov.publishOutput(1, OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x40, 0x80, 0x00});
    EXPECT(sink.waitRumble(1));
    EXPECT_EQ(sink.lastSerial, (uint32_t)1);
    EXPECT_EQ(sink.lastRumble.strongMagnitude, (uint16_t)(0x40 * 257));
    EXPECT_EQ(sink.lastRumble.weakMagnitude, (uint16_t)(0x80 * 257));

    // A burst is drained in order, not coalesced.
    prov.publishOutput(1, OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x01, 0x01, 0x00});
    prov.publishOutput(1, OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x02, 0x02, 0x00});
    EXPECT(sink.waitRumble(3));
    EXPECT_EQ(sink.lastRumble.strongMagnitude, (uint16_t)(0x02 * 257));
}

static void test_rumble_and_lightbar_worker_ds4() {
    TEST("output worker — DS4 0x05 packets surface rumble + lightbar");
    FakeProvisioner prov;
    CallbackSink sink;
    HidMaestroAdapter adapter(prov, prov.log);
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DS4));

    std::vector<uint8_t> report(31, 0);
    report[0] = 0x03;
    report[3] = 10;
    report[4] = 20;
    report[5] = 7;
    report[6] = 8;
    report[7] = 9;
    prov.publishOutput(2, OUTPUT_SOURCE_HID_OUTPUT, 0x05, report);
    EXPECT(sink.waitRumble(1));
    EXPECT(sink.waitLightbar(1));
    EXPECT_EQ(sink.lastSerial, (uint32_t)2);
    EXPECT_EQ(sink.lastRumble.strongMagnitude, (uint16_t)(20 * 257));
    EXPECT_EQ(sink.r, (uint8_t)7);
    EXPECT_EQ(sink.g, (uint8_t)8);
    EXPECT_EQ(sink.b, (uint8_t)9);

    // Feature-read echoes (source 3) are informational, never rumble.
    prov.publishOutput(2, OUTPUT_SOURCE_HID_FEATURE_READ, 0x05, {});
    prov.publishOutput(2, OUTPUT_SOURCE_HID_OUTPUT, 0x05, report);
    EXPECT(sink.waitRumble(2));
    EXPECT_EQ(sink.rumbleCount, 2);
}

// The setting reaches the plug as a provisioner argument, never as an
// assumption. Getting it wrong upward installs a kernel USB transport nobody
// asked for, so the whole matrix is pinned.
static void test_audio_request_matrix() {
    TEST("audio setting on: the Sony identities ask for a composite persona");
    {
        FakeProvisioner prov;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT(prov.lastAudioRequested);
        EXPECT(adapter.hasSpeakerEndpoint(1));
        EXPECT(adapter.hasMicEndpoint(1));
        EXPECT(adapter.hasAudioPersona(1));
        EXPECT(adapter.unplugDevice(1));
        EXPECT(!adapter.hasAudioPersona(1));

        EXPECT(adapter.pluginDevice(2, GamepadIdentity::DS4));
        EXPECT(prov.lastAudioRequested);
        EXPECT(adapter.hasSpeakerEndpoint(2));

        EXPECT(adapter.pluginDevice(3, GamepadIdentity::DualSenseEdge));
        EXPECT(prov.lastAudioRequested);
        EXPECT(adapter.hasSpeakerEndpoint(3));
        EXPECT(adapter.hasMicEndpoint(3));
    }

    TEST("audio setting on: identities with no audio function never ask");
    {
        FakeProvisioner prov;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
        EXPECT(!prov.lastAudioRequested);
        EXPECT(adapter.pluginDevice(2, GamepadIdentity::SwitchPro));
        EXPECT(!prov.lastAudioRequested);
        EXPECT_EQ(prov.audioProvisionCalls, 0);
        EXPECT(!adapter.hasSpeakerEndpoint(1));
        EXPECT(!adapter.hasMicEndpoint(2));
        EXPECT(!adapter.hasAudioPersona(1));
        EXPECT(!adapter.hasAudioPersona(2));
    }

    TEST("audio setting off: not even a DualSense asks");
    {
        FakeProvisioner prov;
        HidMaestroAdapter adapter(prov, prov.log, [] { return false; });
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT(!prov.lastAudioRequested);
        EXPECT_EQ(prov.audioProvisionCalls, 0);
        EXPECT(!adapter.hasSpeakerEndpoint(1));
    }

    TEST("no setting provider at all: audio stays off (the safe default)");
    {
        FakeProvisioner prov;
        HidMaestroAdapter adapter(prov, prov.log);
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT(!prov.lastAudioRequested);
        EXPECT(!adapter.hasSpeakerEndpoint(1));
    }
}

// The guard has to snapshot the default playback device BEFORE the endpoint
// Windows is about to promote exists, and start watching only once one really
// did. Both halves are wrong if the hooks fire on the wrong plugs.
static void test_composite_plug_hooks() {
    TEST("composite plug hooks fire once, in order, for an audio persona");
    {
        FakeProvisioner prov;
        std::vector<std::string> events;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        adapter.setCompositePlugHooks([&] { events.push_back("before"); },
                                      [&] { events.push_back("after"); });
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT_EQ(events.size(), (size_t)2);
        if (events.size() == 2) {
            EXPECT_EQ(events[0], std::string("before"));
            EXPECT_EQ(events[1], std::string("after"));
        }
    }

    TEST("no hooks for an identity that has no audio persona");
    {
        FakeProvisioner prov;
        int calls = 0;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        adapter.setCompositePlugHooks([&] { calls++; }, [&] { calls++; });
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
        EXPECT(adapter.pluginDevice(2, GamepadIdentity::SwitchPro));
        EXPECT_EQ(calls, 0);
    }

    TEST("no hooks when the audio setting is off");
    {
        FakeProvisioner prov;
        int calls = 0;
        HidMaestroAdapter adapter(prov, prov.log, [] { return false; });
        adapter.setCompositePlugHooks([&] { calls++; }, [&] { calls++; });
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT_EQ(calls, 0);
    }

    TEST("a composite that fell back to input-only snapshots but never watches");
    {
        // The snapshot is spent either way -- it is taken before anyone knows
        // the composite will be refused -- but nothing was promoted, so arming
        // the watch would have it restore against a device that never moved.
        FakeProvisioner prov;
        prov.failAudioProvision = true;
        int before = 0;
        int after = 0;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        adapter.setCompositePlugHooks([&] { before++; }, [&] { after++; });
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT(!adapter.hasSpeakerEndpoint(1));
        EXPECT_EQ(before, 1);
        EXPECT_EQ(after, 0);
    }

    TEST("an adapter with no hooks wired plugs exactly as before");
    {
        FakeProvisioner prov;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
        EXPECT(adapter.hasSpeakerEndpoint(1));
        EXPECT_EQ(prov.log.count(LogLevel::WARN, "fell back to the input-only persona"), 0);
    }
}

static void test_audio_provision_failure_falls_back() {
    TEST("a refused composite falls back to the plain persona, pad still works");
    FakeProvisioner prov;
    prov.failAudioProvision = true;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSense));
    EXPECT_EQ(prov.provisionCalls, 2); // one with audio, one without
    EXPECT(!prov.lastAudioRequested);
    EXPECT(adapter.isDevicePlugged(4));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "fell back to the input-only persona"), 1);
    EXPECT(!adapter.hasSpeakerEndpoint(4));
    EXPECT(!adapter.hasMicEndpoint(4));
    EXPECT(!adapter.hasAudioPersona(4));

    // Input still works on the fallback pad.
    GamepadReport rpt{};
    rpt.wButtons = 0x1000;
    EXPECT(adapter.submitReport(4, rpt));

    TEST("a plug that fails outright is not retried into an audio loop");
    FakeProvisioner dead;
    dead.provisionResult = false;
    HidMaestroAdapter adapter2(dead, dead.log, audioOn());
    EXPECT(adapter2.ensureBusOpen());
    EXPECT(!adapter2.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT_EQ(dead.provisionCalls, 2); // audio attempt, then the plain retry
    EXPECT(!adapter2.isDevicePlugged(1));
    EXPECT_EQ(dead.log.count(LogLevel::WARN, "fell back to the input-only persona"), 0);
}

static void test_speaker_ring_to_callback() {
    TEST("speaker ring -> backend callback: PCM arrives with the frames intact");
    FakeProvisioner prov;
    AudioSink sink;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT(prov.hasAudioSections(1));

    // 48 kHz persona: the resampler is the identity, so the samples the helper
    // published must arrive byte-for-byte.
    const std::vector<int16_t> batch = stereoTone(48000, 1000.0, 240);
    prov.publishSpeaker(1, batch);
    EXPECT(sink.waitFrames(240));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT_EQ(sink.lastSerial, (uint32_t)1);
        EXPECT_EQ(sink.totalFrames, (size_t)240);
        EXPECT_EQ(sink.pcm.size(), batch.size());
        EXPECT(sink.pcm == batch);
    }

    TEST("a burst of batches drains in order without coalescing");
    prov.publishSpeaker(1, stereoTone(48000, 500.0, 240));
    prov.publishSpeaker(1, stereoTone(48000, 500.0, 240));
    EXPECT(sink.waitFrames(720));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT_EQ(sink.totalFrames, (size_t)720);
        EXPECT_EQ(sink.speakerCalls, 3);
    }
}

static void test_haptic_ring_to_callback() {
    TEST("haptic ring -> its own callback: the lanes arrive intact and apart from the speaker");
    FakeProvisioner prov;
    AudioSink sink;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT(adapter.hasSpeakerEndpoint(1));
    EXPECT(adapter.hasHapticEndpoint(1));

    const std::vector<int16_t> lanes = stereoTone(48000, 150.0, 240);
    prov.publishHaptic(1, lanes);
    EXPECT(sink.waitHapticFrames(240));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT_EQ(sink.lastSerial, (uint32_t)1);
        EXPECT_EQ(sink.hapticFrames, (size_t)240);
        EXPECT(sink.hapticPcm == lanes);
        // The speaker callback never saw haptic PCM.
        EXPECT_EQ(sink.speakerCalls, 0);
        EXPECT_EQ(sink.totalFrames, (size_t)0);
    }

    TEST("both lanes drain concurrently without crossing");
    const std::vector<int16_t> spk = stereoTone(48000, 1000.0, 240);
    prov.publishSpeaker(1, spk);
    prov.publishHaptic(1, lanes);
    EXPECT(sink.waitFrames(240));
    EXPECT(sink.waitHapticFrames(480));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT(sink.pcm == spk);
        EXPECT_EQ(sink.hapticCalls, 2);
    }

    TEST("a persona whose endpoint has no haptics lanes gets no haptic ring");
    prov.hapticAvailable = false;
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DualSense));
    EXPECT(adapter.hasSpeakerEndpoint(2));
    EXPECT(!adapter.hasHapticEndpoint(2));
    EXPECT(adapter.pluginDevice(3, GamepadIdentity::DS4));
    EXPECT(!adapter.hasHapticEndpoint(3));

    TEST("unplug forgets the haptic endpoint with the rest");
    EXPECT(adapter.unplugDevice(1));
    EXPECT(!adapter.hasHapticEndpoint(1));
}

// The DualShock 4 v2 persona's speaker endpoint is 32 kHz, so the adapter must
// rate-convert before the SAT-2 callback, which is pinned at the wire rate.
// Half again as many frames come out, and the tone keeps its level.
static void test_speaker_rate_conversion() {
    TEST("a 32 kHz persona is resampled to the wire rate before the callback");
    FakeProvisioner prov;
    prov.speakerRateHz = 32000;
    AudioSink sink;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));

    // 3200 frames at 32 kHz = 100 ms, in ring-sized batches.
    const std::vector<int16_t> batch = stereoTone(32000, 1000.0, 320);
    for (int i = 0; i < 10; ++i) prov.publishSpeaker(1, batch);
    EXPECT(sink.waitFrames(4700));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT(sink.totalFrames >= 4780 && sink.totalFrames <= 4810);
        // Left channel was written at twice the right channel's amplitude;
        // both must survive the conversion at their own level.
        const double left = rmsOf(sink.pcm, 2, 0, 100);
        const double right = rmsOf(sink.pcm, 2, 1, 100);
        EXPECT(left > 12000.0 && left < 16000.0);
        EXPECT(right > 6000.0 && right < 8000.0);
    }
}

static void test_mic_submit_to_ring() {
    TEST("submitMicAudioPcm -> mic ring: a 48 kHz window crosses unchanged");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));

    std::vector<int16_t> window(AUDIO_FRAME_SAMPLES);
    for (size_t i = 0; i < window.size(); ++i) window[i] = static_cast<int16_t>(i % 1000);
    EXPECT(adapter.submitMicAudioPcm(1, window.data(), window.size()));

    const std::vector<int16_t> got = prov.drainMic(1);
    EXPECT_EQ(got.size(), window.size());
    EXPECT(got == window);

    TEST("a second window follows the first, in order");
    EXPECT(adapter.submitMicAudioPcm(1, window.data(), window.size()));
    EXPECT_EQ(prov.drainMic(1).size(), window.size());

    TEST("submitting to an unplugged serial is refused, not silently dropped");
    EXPECT(!adapter.submitMicAudioPcm(2, window.data(), window.size()));
    EXPECT(!adapter.submitMicAudioPcm(0, window.data(), window.size()));
    EXPECT(!adapter.submitMicAudioPcm(1, nullptr, 10));
    EXPECT(!adapter.submitMicAudioPcm(1, window.data(), 0));
}

static void test_mic_submit_without_endpoint() {
    TEST("a pad with no mic endpoint refuses mic PCM (not an error, just absent)");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, [] { return false; });
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT(!adapter.hasMicEndpoint(1));

    std::vector<int16_t> window(AUDIO_FRAME_SAMPLES, 1234);
    EXPECT(!adapter.submitMicAudioPcm(1, window.data(), window.size()));

    TEST("an Xbox pad likewise has nowhere to put mic PCM");
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::Xbox));
    EXPECT(!adapter.submitMicAudioPcm(2, window.data(), window.size()));
}

// The DualShock 4 v2 persona records at 16 kHz, so a 960-sample 48 kHz window
// must reach the ring as ~320 samples, lowpassed rather than strided.
static void test_mic_rate_conversion() {
    TEST("a 16 kHz mic endpoint gets a downsampled window, one third the length");
    FakeProvisioner prov;
    prov.micRateHz = 16000;
    prov.speakerRateHz = 32000;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));

    // Ten 20 ms windows of a 1 kHz tone: in band at 16 kHz, so it must survive.
    std::vector<int16_t> total;
    for (int w = 0; w < 10; ++w) {
        std::vector<int16_t> window(AUDIO_FRAME_SAMPLES);
        for (size_t i = 0; i < window.size(); ++i) {
            const size_t sample = static_cast<size_t>(w) * AUDIO_FRAME_SAMPLES + i;
            const double t = static_cast<double>(sample) / 48000.0;
            window[i] =
                static_cast<int16_t>(std::sin(2.0 * 3.14159265358979323846 * 1000.0 * t) * 20000.0);
        }
        EXPECT(adapter.submitMicAudioPcm(1, window.data(), window.size()));
        const std::vector<int16_t> got = prov.drainMic(1);
        total.insert(total.end(), got.begin(), got.end());
    }
    EXPECT(total.size() >= 3180 && total.size() <= 3210);

    TEST("the downsampled tone keeps its level (a filter, not an attenuator)");
    const double level = rmsOf(total, 1, 0, 100);
    EXPECT(level > 12000.0 && level < 16000.0);
}

static void test_mic_led_from_output_ring() {
    TEST("output worker — a DS5 mute-lamp write surfaces as a mic-LED callback");
    FakeProvisioner prov;
    AudioSink sink;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(3, GamepadIdentity::DualSense));

    std::vector<uint8_t> report(47, 0);
    report[1] = 0x01; // MIC_MUTE_LED_CONTROL_ENABLE
    report[8] = MIC_LED_STATE_ON;
    prov.publishOutput(3, OUTPUT_SOURCE_HID_OUTPUT, 0x02, report);
    EXPECT(sink.waitMicLed(1));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT_EQ(sink.lastSerial, (uint32_t)3);
        EXPECT_EQ(sink.lastMicLed, MIC_LED_STATE_ON);
    }

    TEST("pulse follows, and an out-of-range state produces no callback at all");
    report[8] = MIC_LED_STATE_PULSE;
    prov.publishOutput(3, OUTPUT_SOURCE_HID_OUTPUT, 0x02, report);
    EXPECT(sink.waitMicLed(2));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT_EQ(sink.lastMicLed, MIC_LED_STATE_PULSE);
    }
    report[8] = 0x7F;
    prov.publishOutput(3, OUTPUT_SOURCE_HID_OUTPUT, 0x02, report);
    // Follow it with a real one so the wait has something to land on.
    report[8] = MIC_LED_STATE_OFF;
    prov.publishOutput(3, OUTPUT_SOURCE_HID_OUTPUT, 0x02, report);
    EXPECT(sink.waitMicLed(3));
    {
        std::lock_guard<std::mutex> lk(sink.m);
        EXPECT_EQ(sink.micLedCalls, 3); // the 0x7F write produced nothing
        EXPECT_EQ(sink.lastMicLed, MIC_LED_STATE_OFF);
    }
}

// The real producer and consumer run in different processes on different
// threads. This is the multi-threaded half of the seqlock contract the pure
// suite cannot force: hammer the ring from another thread and assert every
// batch that arrives is internally consistent, never half of two batches.
static void test_speaker_ring_concurrent_producer() {
    TEST("a concurrent producer never yields a torn batch to the drain worker");
    FakeProvisioner prov;
    std::atomic<int> torn{0};
    std::atomic<int> seen{0};
    HidMaestroAdapter adapter(prov, prov.log, audioOn());

    adapter.setSpeakerAudioCallback([&](uint32_t, const int16_t* pcm, size_t frames) {
        // Every batch is written as a constant value repeated, so a torn read
        // shows up as two different values inside one callback.
        for (size_t i = 1; i < frames * AUDIO_SPEAKER_CHANNELS; ++i) {
            if (pcm[i] != pcm[0]) {
                torn.fetch_add(1);
                break;
            }
        }
        seen.fetch_add(1);
    });

    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));

    std::thread producer([&] {
        for (int i = 1; i <= 400; ++i) {
            const std::vector<int16_t> batch(480, static_cast<int16_t>((i % 300) + 1));
            prov.publishSpeaker(1, batch);
            std::this_thread::yield();
        }
    });
    producer.join();

    // Give the worker a moment to finish draining the tail.
    for (int i = 0; i < 100 && seen.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    EXPECT_EQ(torn.load(), 0);
    EXPECT(seen.load() > 0); // the drain actually ran
    EXPECT(adapter.unplugDevice(1));
}

static void test_audio_workers_stop_with_the_pad() {
    TEST("unplug tears down the audio worker and forgets the endpoints");
    FakeProvisioner prov;
    AudioSink sink;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT(adapter.hasSpeakerEndpoint(1));

    prov.publishSpeaker(1, stereoTone(48000, 440.0, 240));
    EXPECT(sink.waitFrames(240));

    EXPECT(adapter.unplugDevice(1));
    EXPECT(!adapter.hasSpeakerEndpoint(1));
    EXPECT(!adapter.hasMicEndpoint(1));
    std::vector<int16_t> window(AUDIO_FRAME_SAMPLES, 7);
    EXPECT(!adapter.submitMicAudioPcm(1, window.data(), window.size()));

    TEST("a replug gets fresh rings and a fresh resampler");
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT(adapter.hasSpeakerEndpoint(1));
    EXPECT(adapter.submitMicAudioPcm(1, window.data(), window.size()));
    EXPECT_EQ(prov.drainMic(1).size(), window.size());
}

static void test_close_bus() {
    TEST("closeBus — tears down slots but keeps the helper resident");
    FakeProvisioner prov;
    {
        HidMaestroAdapter adapter(prov, prov.log);
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
        EXPECT(adapter.pluginDevice(2, GamepadIdentity::DualSense));
        adapter.closeBus();
        EXPECT(!adapter.isBusOpen());
        EXPECT_EQ(prov.deprovisionCalls, 2);
        // Idle-close must NOT stop the helper: respawning it would mean a
        // fresh UAC prompt on every reconnect.
        EXPECT_EQ(prov.shutdownCalls, 0);
        EXPECT(!adapter.isDevicePlugged(1));
        EXPECT(!adapter.isDevicePlugged(2));
    }
    EXPECT(prov.shutdownCalls >= 1); // destructor ends the helper session
}

struct Probe {
    std::string name;
    std::function<bool()> call;
};

constexpr auto PROBE_BUDGET = std::chrono::milliseconds(200);
constexpr auto GATE_BUDGET = std::chrono::milliseconds(5000);

static void runProbesWhileGated(FakeProvisioner& prov, const std::string& during,
                                const std::vector<Probe>& receiveThread,
                                const std::vector<Probe>& anyThread) {
    std::vector<const Probe*> probes;
    probes.reserve(receiveThread.size());
    for (const Probe& p : receiveThread) probes.push_back(&p);
    for (const Probe& p : anyThread) probes.push_back(&p);
    std::vector<std::promise<bool>> answered(probes.size());
    std::vector<std::future<bool>> answers;
    answers.reserve(answered.size());
    for (std::promise<bool>& p : answered) answers.push_back(p.get_future());

    const auto deadline = std::chrono::steady_clock::now() + PROBE_BUDGET;
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
        for (size_t i = 0; i < receiveThread.size(); i++) answered[i].set_value(probes[i]->call());
    });
    for (size_t i = receiveThread.size(); i < probes.size(); i++) {
        threads.emplace_back([&, i] { answered[i].set_value(probes[i]->call()); });
    }
    for (size_t i = 0; i < probes.size(); i++) {
        TEST(during + ": " + probes[i]->name + " returns within 200 ms");
        EXPECT(answers[i].wait_until(deadline) == std::future_status::ready);
    }
    prov.openGate();
    for (std::thread& t : threads) t.join();
    for (size_t i = 0; i < probes.size(); i++) {
        TEST(during + ": " + probes[i]->name + " answers as it does outside the plug");
        EXPECT(answers[i].get());
    }
}

static std::vector<Probe> receiveProbes(HidMaestroAdapter& a, bool sony) {
    return {
        {"submitReport(1)", [&a] { return a.submitReport(1, GamepadReport{}); }},
        {"submitMotion(1)", [&a, sony] { return a.submitMotion(1, MotionReport{}) == sony; }},
        {"submitTouchpad(1)", [&a, sony] { return a.submitTouchpad(1, TouchpadReport{}) == sony; }},
        {"submitBattery(1)", [&a, sony] { return a.submitBattery(1, BatteryReport{}) == sony; }},
        {"submitMicAudioPcm(1)",
         [&a, sony] {
             const std::vector<int16_t> window(AUDIO_FRAME_SAMPLES, 100);
             return a.submitMicAudioPcm(1, window.data(), window.size()) == sony;
         }},
    };
}

static std::vector<Probe> queryProbes(HidMaestroAdapter& a) {
    return {
        {"isDevicePlugged(1)", [&a] { return a.isDevicePlugged(1); }},
        {"motionBackendOk(1)", [&a] { return a.motionBackendOk(1); }},
        {"isBusOpen()", [&a] { return a.isBusOpen(); }},
        {"refreshIdleInput()",
         [&a] {
             a.refreshIdleInput();
             return true;
         }},
    };
}

static std::string identityName(GamepadIdentity identity) {
    return identity == GamepadIdentity::Xbox ? "Xbox" : "DualSense";
}

static void test_plugged_pad_answers_while_another_provisions(GamepadIdentity first,
                                                              GamepadIdentity second) {
    const std::string during = identityName(first) + " on serial 1, " + identityName(second) +
                               " plug of serial 2 waiting on the helper";
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    TEST(during + ": setup");
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, first));
    prov.armGate();
    std::thread plug([&adapter, second] { adapter.pluginDevice(2, second); });
    TEST(during + ": the plug reaches the helper");
    EXPECT(prov.waitUntilEntered(GATE_BUDGET));
    runProbesWhileGated(prov, during, receiveProbes(adapter, first != GamepadIdentity::Xbox),
                        queryProbes(adapter));
    plug.join();
    TEST(during + ": serial 2 is plugged once the helper answers");
    EXPECT(adapter.isDevicePlugged(2));
}

static void test_plugged_pad_answers_while_another_deprovisions(GamepadIdentity first,
                                                                GamepadIdentity second) {
    const std::string during = identityName(first) + " on serial 1, " + identityName(second) +
                               " unplug of serial 2 waiting on the helper";
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    TEST(during + ": setup");
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, first));
    EXPECT(adapter.pluginDevice(2, second));
    prov.armGate();
    std::thread unplug([&adapter] { adapter.unplugDevice(2); });
    TEST(during + ": the unplug reaches the helper");
    EXPECT(prov.waitUntilEntered(GATE_BUDGET));
    runProbesWhileGated(prov, during, receiveProbes(adapter, first != GamepadIdentity::Xbox),
                        queryProbes(adapter));
    unplug.join();
    TEST(during + ": serial 2 is gone once the helper answers");
    EXPECT(!adapter.isDevicePlugged(2));
}

constexpr std::array<size_t, 9> DS5_PAD_FIELD_OFFSETS = {0, 1, 2, 3, 4, 5, 7, 8, 9};
using PadFields = std::array<uint8_t, DS5_PAD_FIELD_OFFSETS.size()>;

static PadFields padFieldsOf(const uint8_t* payload) {
    PadFields fields{};
    for (size_t i = 0; i < fields.size(); i++) fields[i] = payload[DS5_PAD_FIELD_OFFSETS[i]];
    return fields;
}

static PadFields packedPadFields(const GamepadReport& pad) {
    Ds5InputState state;
    state.pad = pad;
    uint8_t payload[DS5_PAYLOAD_BYTES];
    packDs5Payload(state, payload);
    return padFieldsOf(payload);
}

static bool readStableFrame(const uint8_t* section, uint8_t (&payload)[DS5_PAYLOAD_BYTES]) {
    const uint32_t before = readSeqNo(section);
    if ((before & 1u) != 0) return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    std::memcpy(payload, section + INPUT_DATA_OFFSET, DS5_PAYLOAD_BYTES);
    std::atomic_thread_fence(std::memory_order_acquire);
    return readSeqNo(section) == before;
}

static void test_idle_republish_never_tears_a_frame() {
    TEST("idle re-publish racing submitReport on a DualSense: setup");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setIdleReportIntervalForTest(std::chrono::milliseconds(0));
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));

    GamepadReport low{};
    low.sThumbLX = low.sThumbLY = low.sThumbRX = low.sThumbRY = -32768;
    GamepadReport high{};
    high.wButtons = 0xFFFF;
    high.bLeftTrigger = high.bRightTrigger = 255;
    high.sThumbLX = high.sThumbLY = high.sThumbRX = high.sThumbRY = 32767;
    const PadFields lowFields = packedPadFields(low);
    const PadFields highFields = packedPadFields(high);
    TEST("idle re-publish racing submitReport: the two reports differ in every pad field");
    bool differEverywhere = true;
    for (size_t i = 0; i < lowFields.size(); i++) {
        differEverywhere = differEverywhere && lowFields[i] != highFields[i];
    }
    EXPECT(differEverywhere);
    EXPECT(adapter.submitReport(1, low));

    const uint8_t* section = prov.inputSection(1);
    std::atomic<bool> stop{false};
    int64_t submitted = 0;
    int64_t lows = 0;
    int64_t highs = 0;
    int64_t torn = 0;
    std::thread submitter([&] {
        int64_t n = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            adapter.submitReport(1, n % 2 != 0 ? high : low);
            n++;
        }
        submitted = n;
    });
    std::thread idler([&] {
        while (!stop.load(std::memory_order_relaxed)) adapter.refreshIdleInput();
    });
    std::thread reader([&] {
        uint8_t payload[DS5_PAYLOAD_BYTES];
        while (!stop.load(std::memory_order_relaxed)) {
            if (!readStableFrame(section, payload)) continue;
            const PadFields seen = padFieldsOf(payload);
            if (seen == lowFields) {
                lows++;
            } else if (seen == highFields) {
                highs++;
            } else {
                torn++;
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop.store(true, std::memory_order_relaxed);
    submitter.join();
    idler.join();
    reader.join();

    const auto writes = static_cast<int64_t>(prov.inputSeq(1) / 2);
    const int64_t idleWrites = writes - 2 - submitted;
    TEST("idle re-publish racing submitReport: every stable frame carries exactly one report");
    EXPECT_EQ(torn, int64_t{0});
    EXPECT(lows > 0);
    EXPECT(highs > 0);
    TEST("idle re-publish racing submitReport: the idle tick really wrote the slot");
    EXPECT(idleWrites > 0);
}

static void test_probe_a_read_only_duplicate_refuses_a_write_view() {
    TEST("probe: a section opened FILE_MAP_READ and duplicated with the same access maps for "
         "reading and refuses a write view, so satellite.exe cannot write the version section");
    const std::wstring name =
        L"Local\\satellite-hm-adapter-test-readonly-" + std::to_wstring(GetCurrentProcessId());
    HANDLE owner = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      VERSION_SECTION_SIZE, name.c_str());
    HANDLE readOnly = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
    HANDLE duplicated = FakeProvisioner::dup(readOnly);
    void* readView = MapViewOfFile(duplicated, FILE_MAP_READ, 0, 0, VERSION_SECTION_SIZE);
    void* writeView =
        MapViewOfFile(duplicated, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, VERSION_SECTION_SIZE);
    const DWORD writeError = GetLastError();
    EXPECT(owner != nullptr);
    EXPECT(readOnly != nullptr);
    EXPECT(readView != nullptr);
    EXPECT(writeView == nullptr);
    const auto accessDenied = static_cast<DWORD>(ERROR_ACCESS_DENIED);
    EXPECT_EQ(writeError, accessDenied);
    if (readView != nullptr) UnmapViewOfFile(readView);
    if (writeView != nullptr) UnmapViewOfFile(writeView);
    for (HANDLE h : {duplicated, readOnly, owner}) {
        if (h != nullptr) CloseHandle(h);
    }
}

static bool zeroFrom(const uint8_t* view, size_t from) {
    for (size_t i = from; i < VERSION_SECTION_SIZE; i++) {
        if (view[i] != 0) return false;
    }
    return true;
}

static void test_probe_a_short_section_maps_its_page_and_reads_zeros_past_its_end() {
    TEST("probe: a 64-byte view of a 20-byte section maps, zeros past the section's end, so a "
         "view's size is no layout check (seen on windows-latest and under Wine)");
    HANDLE shortSection =
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 20, nullptr);
    auto* writer = static_cast<uint8_t*>(
        MapViewOfFile(shortSection, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 20));
    if (writer != nullptr) std::memset(writer, 0xA5, 20);
    const auto* view = static_cast<const uint8_t*>(
        MapViewOfFile(shortSection, FILE_MAP_READ, 0, 0, VERSION_SECTION_SIZE));
    EXPECT(shortSection != nullptr);
    EXPECT(writer != nullptr);
    EXPECT(view != nullptr);
    if (view != nullptr) {
        EXPECT_EQ(view[19], (uint8_t)0xA5);
        EXPECT(zeroFrom(view, 20));
        UnmapViewOfFile(const_cast<uint8_t*>(view));
    }
    if (writer != nullptr) UnmapViewOfFile(writer);
    if (shortSection != nullptr) CloseHandle(shortSection);
}

// A plug the version section refuses: false, the controller removed, nothing
// ever written to its input section, and one line that says why.
static void expectRefusedAtPlug(FakeProvisioner& prov, HidMaestroAdapter& adapter, uint32_t serial,
                                GamepadIdentity identity, const std::string& reason) {
    EXPECT(adapter.ensureBusOpen());
    EXPECT(!adapter.pluginDevice(serial, identity));
    EXPECT(!adapter.isDevicePlugged(serial));
    EXPECT_EQ(prov.deprovisionCalls, 1);
    EXPECT_EQ(prov.inputSeqAtRemoval[serial], (uint32_t)0);
    EXPECT_EQ(prov.log.count(LogLevel::ERR, reason), 1);
    GamepadReport rpt{};
    EXPECT(!adapter.submitReport(serial, rpt));
}

static void test_a_plug_without_a_version_section_is_refused_before_any_write() {
    TEST("version: a plug with no version section is refused before any frame, and removed");
    FakeProvisioner prov;
    prov.withVersionSection = false;
    HidMaestroAdapter adapter(prov, prov.log);
    expectRefusedAtPlug(prov, adapter, 1, GamepadIdentity::DualSense, "no HIDMaestro version");

    TEST("version: a section shorter than 64 bytes maps, reads a zero tag past its end and is "
         "refused before any frame");
    FakeProvisioner shortProv;
    shortProv.versionSectionBytes = 20;
    HidMaestroAdapter shortAdapter(shortProv, shortProv.log);
    expectRefusedAtPlug(shortProv, shortAdapter, 1, GamepadIdentity::DualSense,
                        "another controller's");
}

static void test_a_plug_whose_section_names_another_controller_is_refused() {
    TEST("version: a plug whose section carries another identity's tag is refused before any "
         "frame");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) {
        fx::putU64(image, VERSION_IDENTITY_TAG_OFFSET, FOREIGN_TAG);
    };
    HidMaestroAdapter adapter(prov, prov.log);
    expectRefusedAtPlug(prov, adapter, 2, GamepadIdentity::Xbox, "another controller's");
}

static void test_a_plug_whose_driver_failed_its_start_is_refused() {
    TEST("version: a plug whose driver named a value it could not read is refused before any "
         "frame");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) {
        fx::putI32(image, VERSION_DRIVER_CONFIG_ERROR_OFFSET, 2);
    };
    HidMaestroAdapter adapter(prov, prov.log);
    expectRefusedAtPlug(prov, adapter, 3, GamepadIdentity::DS4, "failed its start");

    TEST("version: a plug whose XUSB companion does not serve protocol 4 is refused");
    FakeProvisioner companion;
    companion.editVersion = [](fx::VersionImage& image) {
        fx::putI32(image, VERSION_COMPANION_PROTOCOL_MIN_OFFSET, 5);
        fx::putI32(image, VERSION_COMPANION_PROTOCOL_OFFSET, 5);
    };
    HidMaestroAdapter companionAdapter(companion, companion.log);
    expectRefusedAtPlug(companion, companionAdapter, 3, GamepadIdentity::Xbox,
                        "XUSB companion that does not serve protocol 4");
}

static void test_a_plug_whose_driver_half_is_still_to_come_is_held_until_it_comes() {
    TEST("version: a plug whose driver half is not written yet plugs at once, and nothing is "
         "written to the pad while it is held");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) { fx::eraseDriverHalf(image); };
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setIdleReportIntervalForTest(std::chrono::milliseconds(1));
    EXPECT(adapter.ensureBusOpen());
    const auto started = std::chrono::steady_clock::now();
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSense));
    EXPECT(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2000));
    EXPECT(adapter.isDevicePlugged(4));
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)0);
    MotionReport motion{};
    motion.accelZ = 500;
    EXPECT(!adapter.submitMotion(4, motion));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    adapter.refreshIdleInput();
    adapter.recheckDrivers();
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)0);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "holds its input"), 1);
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "Serial 4"), 0);

    TEST("version: once the driver writes its half the recheck opens the pad, and the state it "
         "was held with goes out at once");
    prov.writeVersion(4, fx::pinnedDriverImage(FakeProvisioner::tagFor(4), false));
    adapter.recheckDrivers();
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)2);
    const uint8_t* data = prov.inputData(4);
    EXPECT_EQ(bits::asInt16(bits::loadLe16(data + 25)), sonyAccelFromWire(500));
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(4, rpt));
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)4);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "writes it now"), 1);
}

static void test_a_held_pad_whose_driver_half_never_comes_is_refused_at_the_deadline() {
    TEST("version: a held pad whose driver half never comes is refused once the deadline passes, "
         "never written, and still removed at unplug");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) { fx::eraseDriverHalf(image); };
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setVersionDeadlineForTest(std::chrono::milliseconds(1000));
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSense));
    adapter.recheckDrivers();
    EXPECT(adapter.isDevicePlugged(4));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    adapter.recheckDrivers();
    EXPECT(!adapter.isDevicePlugged(4));
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "within the wait"), 1);
    EXPECT_EQ(prov.inputSeq(4), (uint32_t)0);
    EXPECT(adapter.unplugDevice(4));
    EXPECT_EQ(prov.deprovisionCalls, 1);
}

static void test_a_composite_persona_plugs_without_a_driver_half() {
    TEST("version: a composite persona, which the SDK's USB/IP device serves, plugs open with no "
         "driver half and no tag");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DualSense));
    EXPECT(adapter.hasSpeakerEndpoint(2));
    EXPECT_EQ(prov.inputSeq(2), (uint32_t)2);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "holds its input"), 0);
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "Serial 2"), 0);
}

static void test_an_unverified_driver_that_serves_4_is_written_with_one_line_per_change() {
    TEST("version: a pad on a driver release Satellite has not verified that serves 4 is "
         "written, and the log says so once per change, not per tick");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) {
        fx::putVersion(image, VERSION_DRIVER_VERSION_OFFSET, 2, 2, 0);
        fx::putI32(image, VERSION_DRIVER_PROTOCOL_OFFSET, 6);
    };
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)2);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "driver 2.2.0, a release Satellite has not verified"),
              1);
    adapter.recheckDrivers();
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "driver 2.2.0"), 1);

    TEST("version: another unverified release is a change of its own, logged once");
    fx::VersionImage later = fx::pinnedDriverImage(FakeProvisioner::tagFor(1), true);
    fx::putVersion(later, VERSION_DRIVER_VERSION_OFFSET, 2, 3, 0);
    prov.writeVersion(1, later);
    adapter.recheckDrivers();
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "driver 2.3.0, a release Satellite has not verified"),
              1);

    TEST("version: back on a verified release, the log says so once, without a warning");
    prov.writeVersion(1, fx::pinnedDriverImage(FakeProvisioner::tagFor(1), true));
    adapter.recheckDrivers();
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "driver 2.4.3, a release Satellite has verified"), 1);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "driver 2.4.3"), 0);
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(1, rpt));
    EXPECT(adapter.isDevicePlugged(1));
}

static void test_every_verified_release_is_written_without_a_word() {
    TEST("version: with 2.1.0 and 2.4.3 verified, a pad plugs on either and changes between "
         "them without a line about its driver");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setVersionPinsForTest(
        {parseReleaseVersion(SATELLITE_HIDMAESTRO_SDK_VERSION), {{2, 1, 0, 0}, {2, 4, 3, 0}}});
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));
    fx::VersionImage second = fx::pinnedDriverImage(FakeProvisioner::tagFor(1), false);
    fx::putVersion(second, VERSION_DRIVER_VERSION_OFFSET, 2, 1, 0);
    prov.writeVersion(1, second);
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "driver 2."), 0);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "driver 2."), 0);
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(1, rpt));

    TEST("version: a release outside the list still warns once, and the next listed one says "
         "it is verified");
    fx::VersionImage third = second;
    fx::putVersion(third, VERSION_DRIVER_VERSION_OFFSET, 2, 3, 0);
    prov.writeVersion(1, third);
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "driver 2.3.0, a release Satellite has not verified"),
              1);
    prov.writeVersion(1, second);
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "driver 2.1.0, a release Satellite has verified"), 1);
}

static void test_the_recheck_stops_every_write_to_a_pad_whose_section_changed() {
    TEST("version: the recheck refuses a pad whose section now names another controller, and "
         "nothing Satellite sends reaches it after");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    adapter.setIdleReportIntervalForTest(std::chrono::milliseconds(1));
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(1, rpt));
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)4);

    fx::VersionImage foreign = fx::pinnedDriverImage(FOREIGN_TAG, false);
    prov.writeVersion(1, foreign);
    adapter.recheckDrivers();
    EXPECT(!adapter.isDevicePlugged(1));
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "another controller's"), 1);

    const std::vector<int16_t> window(AUDIO_SAMPLE_RATE_HZ / 50, 1000);
    EXPECT(!adapter.submitReport(1, rpt));
    EXPECT(!adapter.submitMotion(1, MotionReport{}));
    EXPECT(!adapter.submitTouchpad(1, TouchpadReport{}));
    EXPECT(!adapter.submitBattery(1, BatteryReport{}));
    EXPECT(!adapter.submitMicAudioPcm(1, window.data(), window.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    adapter.refreshIdleInput();
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)4);
    EXPECT(prov.drainMic(1).empty());

    TEST("version: a refused pad is judged once, and is still removed at unplug");
    adapter.recheckDrivers();
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "another controller's"), 1);
    EXPECT(adapter.unplugDevice(1));
    EXPECT_EQ(prov.deprovisionCalls, 1);
}

static void test_a_live_pad_whose_driver_half_goes_missing_is_held_then_refused() {
    TEST("version: a live pad whose driver half goes missing is held, and opens again with its "
         "latest state when the half comes back");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setVersionDeadlineForTest(std::chrono::milliseconds(1000));
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(5, GamepadIdentity::DS4));
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)2);
    fx::VersionImage forgotten = fx::pinnedDriverImage(FakeProvisioner::tagFor(5), false);
    fx::putI32(forgotten, VERSION_DRIVER_PROTOCOL_OFFSET, 0);
    prov.writeVersion(5, forgotten);
    adapter.recheckDrivers();
    EXPECT(adapter.isDevicePlugged(5));
    GamepadReport rpt{};
    EXPECT(!adapter.submitReport(5, rpt));
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)2);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "holds its input"), 1);
    prov.writeVersion(5, fx::pinnedDriverImage(FakeProvisioner::tagFor(5), false));
    adapter.recheckDrivers();
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)4);
    EXPECT(adapter.submitReport(5, rpt));
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)6);

    TEST("version: a driver half missing past the deadline refuses the pad");
    prov.writeVersion(5, forgotten);
    adapter.recheckDrivers();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    adapter.recheckDrivers();
    EXPECT(adapter.isDevicePlugged(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    adapter.recheckDrivers();
    EXPECT(!adapter.isDevicePlugged(5));
    EXPECT(!adapter.submitReport(5, rpt));
    EXPECT_EQ(prov.inputSeq(5), (uint32_t)6);
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "within the wait"), 1);
}

static void test_a_refused_pad_relays_nothing_from_its_rings() {
    TEST("version: a refused pad's output ring reaches the client no more: rumble published "
         "after the refusal is not delivered");
    FakeProvisioner prov;
    CallbackSink sink;
    HidMaestroAdapter adapter(prov, prov.log);
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    prov.publishOutput(1, OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x40, 0x80, 0x00});
    EXPECT(sink.waitRumble(1));
    prov.writeVersion(1, fx::pinnedDriverImage(FOREIGN_TAG, true));
    adapter.recheckDrivers();
    prov.publishOutput(1, OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x01, 0x01, 0x00});
    EXPECT(!sink.waitRumble(2, 400));

    TEST("version: a refused composite pad's speaker ring reaches the client no more");
    FakeProvisioner audioProv;
    AudioSink audio;
    HidMaestroAdapter audioAdapter(audioProv, audioProv.log, audioOn());
    audio.install(audioAdapter);
    EXPECT(audioAdapter.ensureBusOpen());
    EXPECT(audioAdapter.pluginDevice(1, GamepadIdentity::DualSense));
    audioProv.publishSpeaker(1, stereoTone(48000, 1000.0, 240));
    EXPECT(audio.waitFrames(240));
    audioProv.writeVersion(1, fx::pinnedDriverImage(FOREIGN_TAG, false));
    audioAdapter.recheckDrivers();
    audioProv.publishSpeaker(1, stereoTone(48000, 1000.0, 240));
    EXPECT(!audio.waitFrames(480, 400));
}

static void test_the_companion_slice_follows_the_helpers_report() {
    TEST("companion: a pad the helper reports an XUSB companion for carries the companion's slice "
         "and rings its doorbell, whatever its identity");
    FakeProvisioner prov;
    prov.reportsCompanion = [](GamepadIdentity) { return true; };
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    GamepadReport rpt{};
    rpt.sThumbLX = 1000;
    rpt.bLeftTrigger = 200;
    rpt.wButtons = 0x1000;
    uint8_t expectedGip[INPUT_GIP_LENGTH];
    packGip(rpt, expectedGip);
    uint32_t serial = 1;
    for (GamepadIdentity identity : {GamepadIdentity::Xbox, GamepadIdentity::DS4,
                                     GamepadIdentity::DualSense, GamepadIdentity::SwitchPro}) {
        EXPECT(adapter.pluginDevice(serial, identity));
        prov.companionRang(serial);
        EXPECT(adapter.submitReport(serial, rpt));
        EXPECT_EQ(std::memcmp(prov.inputSection(serial) + INPUT_GIP_OFFSET, expectedGip,
                              INPUT_GIP_LENGTH),
                  0);
        EXPECT(prov.companionRang(serial));
        serial++;
    }

    TEST("companion: an Xbox pad the helper reports none for carries no slice and rings no "
         "doorbell");
    FakeProvisioner bare;
    bare.reportsCompanion = [](GamepadIdentity) { return false; };
    HidMaestroAdapter bareAdapter(bare, bare.log);
    EXPECT(bareAdapter.ensureBusOpen());
    EXPECT(bareAdapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT(bareAdapter.submitReport(1, rpt));
    const uint8_t untouched[INPUT_GIP_LENGTH]{};
    EXPECT_EQ(std::memcmp(bare.inputSection(1) + INPUT_GIP_OFFSET, untouched, INPUT_GIP_LENGTH), 0);
    EXPECT(!bare.companionRang(1));
}

static void test_the_helper_says_which_profile_has_a_companion() {
    TEST("version: the companion's pair is judged where the helper reports a companion, and "
         "ignored where it reports none, whatever the identity");
    FakeProvisioner prov;
    prov.reportsCompanion = [](GamepadIdentity) { return false; };
    prov.editVersion = [](fx::VersionImage& image) {
        fx::putI32(image, VERSION_COMPANION_CONFIG_ERROR_OFFSET, 1);
    };
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)2);

    FakeProvisioner withCompanion;
    withCompanion.reportsCompanion = [](GamepadIdentity) { return true; };
    withCompanion.editVersion = [](fx::VersionImage& image) {
        fx::putI32(image, VERSION_COMPANION_CONFIG_ERROR_OFFSET, 1);
    };
    HidMaestroAdapter companionAdapter(withCompanion, withCompanion.log);
    expectRefusedAtPlug(withCompanion, companionAdapter, 2, GamepadIdentity::DS4,
                        "XUSB companion that failed its start");
}

static void test_an_unwritten_companion_pair_does_not_hold_the_pad() {
    TEST("version: an xbox-360-wired pad whose companion pair is unwritten (a running companion "
         "the create restarted without waiting) plugs open and is written");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) { fx::eraseCompanionHalf(image); };
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(3, GamepadIdentity::Xbox));
    EXPECT_EQ(prov.inputSeq(3), (uint32_t)2);
    adapter.recheckDrivers();
    GamepadReport rpt{};
    EXPECT(adapter.submitReport(3, rpt));
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "holds its input"), 0);
}

static void test_the_hold_scales_with_the_sdks_timeout_scale() {
    TEST("version: a held pad waits the deadline times the timeout scale the helper's SDK uses");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) { fx::eraseDriverHalf(image); };
    prov.timeoutScale = 3.0;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setVersionDeadlineForTest(std::chrono::milliseconds(400));
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(4, GamepadIdentity::DualSense));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    adapter.recheckDrivers();
    EXPECT(adapter.isDevicePlugged(4));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    adapter.recheckDrivers();
    EXPECT(!adapter.isDevicePlugged(4));
}

static void test_a_helper_too_old_to_report_the_section_is_named() {
    TEST("version: a plug from a helper that predates the version section is refused, and the "
         "log says the helper is too old rather than that the section is missing");
    FakeProvisioner prov;
    prov.withVersionSection = false;
    prov.helperReportsVersion = false;
    HidMaestroAdapter adapter(prov, prov.log);
    expectRefusedAtPlug(prov, adapter, 1, GamepadIdentity::DualSense, "too old");
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "no HIDMaestro version section"), 0);
}

static void test_a_composite_refused_at_plug_still_restores_the_default_endpoint() {
    TEST("version: a composite refused at plug still runs the hook after the one before it, so "
         "the guard puts back a default endpoint Windows promoted");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) {
        fx::putU64(image, VERSION_IDENTITY_TAG_OFFSET, FOREIGN_TAG);
    };
    int before = 0;
    int after = 0;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    adapter.setCompositePlugHooks([&] { before++; }, [&] { after++; });
    EXPECT(adapter.ensureBusOpen());
    EXPECT(!adapter.pluginDevice(1, GamepadIdentity::DualSense));
    EXPECT_EQ(before, 1);
    EXPECT_EQ(after, 1);
}

static void test_a_held_pad_still_delivers_its_output() {
    TEST("version: a held pad's section is still its own, so its rumble is delivered");
    FakeProvisioner prov;
    prov.editVersion = [](fx::VersionImage& image) { fx::eraseDriverHalf(image); };
    CallbackSink sink;
    HidMaestroAdapter adapter(prov, prov.log);
    sink.install(adapter);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT(adapter.gateForTest(1) == WriteGate::Held);
    prov.publishOutput(1, OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x40, 0x80, 0x00});
    EXPECT(sink.waitRumble(1));
}

static void test_the_version_handle_goes_with_the_pad() {
    TEST("version: unplugging a pad closes its version handle");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));
    EXPECT(prov.versionSectionAlive(1));
    EXPECT(adapter.unplugDevice(1));
    EXPECT(!prov.versionSectionAlive(1));

    TEST("version: closing the bus closes every pad's version handle");
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DualSense));
    EXPECT(adapter.pluginDevice(3, GamepadIdentity::Xbox));
    adapter.closeBus();
    EXPECT(!prov.versionSectionAlive(2));
    EXPECT(!prov.versionSectionAlive(3));
}

static void test_the_recheck_passes_over_a_busy_pad() {
    TEST("version: a recheck that finds a pad's input flag taken leaves it for the next tick "
         "rather than spinning under hidmaestro.bus");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));
    prov.writeVersion(1, fx::pinnedDriverImage(FOREIGN_TAG, false));
    std::atomic<uint32_t>& busy = adapter.inputInFlightForTest(1);
    busy.fetch_add(1U, std::memory_order_seq_cst);
    std::future<void> recheck =
        std::async(std::launch::async, [&adapter] { adapter.recheckDrivers(); });
    const bool returned =
        recheck.wait_for(std::chrono::milliseconds(1000)) == std::future_status::ready;
    EXPECT(returned);
    EXPECT(adapter.gateForTest(1) == WriteGate::Open);
    busy.fetch_sub(1U, std::memory_order_release);
    recheck.wait();
    adapter.recheckDrivers();
    EXPECT(adapter.gateForTest(1) == WriteGate::Refused);

    TEST("version: the same goes for a pad whose mic flag is taken");
    FakeProvisioner audioProv;
    HidMaestroAdapter audioAdapter(audioProv, audioProv.log, audioOn());
    EXPECT(audioAdapter.ensureBusOpen());
    EXPECT(audioAdapter.pluginDevice(1, GamepadIdentity::DualSense));
    audioProv.writeVersion(1, fx::pinnedDriverImage(FOREIGN_TAG, false));
    std::atomic<uint32_t>& micBusy = audioAdapter.micInFlightForTest(1);
    micBusy.fetch_add(1U, std::memory_order_seq_cst);
    audioAdapter.recheckDrivers();
    EXPECT(audioAdapter.gateForTest(1) == WriteGate::Open);
    micBusy.fetch_sub(1U, std::memory_order_release);
    audioAdapter.recheckDrivers();
    EXPECT(audioAdapter.gateForTest(1) == WriteGate::Refused);
}

// The gate's claim: once a recheck that holds or refuses a pad returns, no
// frame reaches the pad, however hard a writer is pushing at that moment.
constexpr int GATE_RACE_ROUNDS = 3000;
constexpr uint64_t GATE_RACE_ATTEMPTS_AFTER = 8;

struct HotWriter {
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> attempts{0};

    void waitForAttempts(uint64_t more) const {
        const uint64_t until = attempts.load() + more;
        while (attempts.load() < until) std::this_thread::yield();
    }
};

static void runInputWriter(HidMaestroAdapter& adapter, uint32_t serial, HotWriter& writer) {
    const GamepadReport rpt{};
    while (!writer.stop.load()) {
        adapter.submitReport(serial, rpt);
        writer.attempts++;
    }
}

static void recheckUntil(HidMaestroAdapter& adapter, uint32_t serial, WriteGate gate) {
    while (adapter.gateForTest(serial) != gate) adapter.recheckDrivers();
}

static void test_no_frame_follows_a_hold_under_a_racing_writer() {
    TEST("version race: across hundreds of holds with a writer pushing frames throughout, no "
         "frame lands once the recheck that held the pad has returned");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setVersionDeadlineForTest(std::chrono::milliseconds(600000));
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(5, GamepadIdentity::DS4));
    const fx::VersionImage passing = fx::pinnedDriverImage(FakeProvisioner::tagFor(5), false);
    fx::VersionImage missing = passing;
    fx::putI32(missing, VERSION_DRIVER_PROTOCOL_OFFSET, 0);
    HotWriter writer;
    std::thread thread([&] { runInputWriter(adapter, 5, writer); });
    int leaks = 0;
    for (int round = 0; round < GATE_RACE_ROUNDS; ++round) {
        prov.writeVersion(5, missing);
        recheckUntil(adapter, 5, WriteGate::Held);
        const uint32_t heldAt = prov.inputSeq(5);
        writer.waitForAttempts(GATE_RACE_ATTEMPTS_AFTER);
        if (prov.inputSeq(5) != heldAt) leaks++;
        prov.writeVersion(5, passing);
        recheckUntil(adapter, 5, WriteGate::Open);
        writer.waitForAttempts(GATE_RACE_ATTEMPTS_AFTER);
    }
    writer.stop = true;
    thread.join();
    EXPECT_EQ(leaks, 0);
    EXPECT(prov.inputSeq(5) > (uint32_t)(2 * GATE_RACE_ROUNDS));
}

// A second of audio per call, resampled to a 16 kHz endpoint: the work between
// a mic window's gate check and its ring write is then long enough that a gate
// change racing it would land inside it, which a 20 ms window rarely does.
constexpr size_t RACE_MIC_SAMPLES = AUDIO_SAMPLE_RATE_HZ;

static void runMicWriter(HidMaestroAdapter& adapter, uint32_t serial, HotWriter& writer) {
    const std::vector<int16_t> batch(RACE_MIC_SAMPLES, 1000);
    while (!writer.stop.load()) {
        adapter.submitMicAudioPcm(serial, batch.data(), batch.size());
        writer.attempts++;
    }
}

static void test_no_mic_window_follows_a_refusal_under_a_racing_writer() {
    TEST("version race: across many refusals with the mic worker writing throughout, no mic "
         "window lands once the recheck that refused the pad has returned");
    int leaks = 0;
    for (int round = 0; round < 40; ++round) {
        FakeProvisioner prov;
        prov.micRateHz = 16000;
        HidMaestroAdapter adapter(prov, prov.log, audioOn());
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));
        HotWriter writer;
        std::thread thread([&] { runMicWriter(adapter, 1, writer); });
        writer.waitForAttempts(2);
        prov.writeVersion(1, fx::pinnedDriverImage(FOREIGN_TAG, false));
        recheckUntil(adapter, 1, WriteGate::Refused);
        const uint32_t refusedAt = prov.micHead(1);
        writer.waitForAttempts(2);
        if (prov.micHead(1) != refusedAt) leaks++;
        writer.stop = true;
        thread.join();
    }
    EXPECT_EQ(leaks, 0);
}

// The device watch, run over ticks a test counts: a short policy walks a grace
// in a few steps, and each tick the helper beats and looks before the recheck
// reads.
constexpr WatchPolicy SHORT_WATCH{5, 3, 7, 4};

static void tick(FakeProvisioner& prov, HidMaestroAdapter& adapter, int times = 1) {
    for (int i = 0; i < times; ++i) {
        prov.beat();
        prov.look();
        adapter.recheckDrivers();
    }
}

static void silentTicks(HidMaestroAdapter& adapter, int times) {
    for (int i = 0; i < times; ++i) adapter.recheckDrivers();
}

// Ticks on which the helper beats but its watcher, stuck in a call, never
// finishes a look.
static void stuckTicks(FakeProvisioner& prov, HidMaestroAdapter& adapter, int times) {
    for (int i = 0; i < times; ++i) {
        prov.beat();
        adapter.recheckDrivers();
    }
}

// A plugged pad whose devices the helper has found whole once.
static void plugWatched(FakeProvisioner& prov, HidMaestroAdapter& adapter, uint32_t serial,
                        GamepadIdentity identity) {
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(serial, identity));
    prov.watchSays(serial, WATCH_CONDITION_PRESENT);
    tick(prov, adapter);
}

static int ticksOf(uint32_t ticks) { return static_cast<int>(ticks); }

static void test_probe_a_reduced_access_duplicate_refuses_a_write_view() {
    TEST("probe: a section duplicated with FILE_MAP_READ access alone, as the helper hands over a "
         "watch block, maps for reading and refuses a write view");
    HANDLE owner = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      WATCH_BLOCK_SIZE, nullptr);
    HANDLE readOnly = nullptr;
    const BOOL duplicated = DuplicateHandle(GetCurrentProcess(), owner, GetCurrentProcess(),
                                            &readOnly, FILE_MAP_READ, FALSE, 0);
    void* readView = MapViewOfFile(readOnly, FILE_MAP_READ, 0, 0, WATCH_BLOCK_SIZE);
    void* writeView =
        MapViewOfFile(readOnly, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, WATCH_BLOCK_SIZE);
    const DWORD writeError = GetLastError();
    EXPECT(owner != nullptr);
    EXPECT(duplicated != 0);
    EXPECT(readView != nullptr);
    EXPECT(writeView == nullptr);
    const auto accessDenied = static_cast<DWORD>(ERROR_ACCESS_DENIED);
    EXPECT_EQ(writeError, accessDenied);
    if (readView != nullptr) UnmapViewOfFile(readView);
    if (writeView != nullptr) UnmapViewOfFile(writeView);
    for (HANDLE h : {readOnly, owner}) {
        if (h != nullptr) CloseHandle(h);
    }
}

static void test_a_disabled_pad_is_held_and_written_again_when_enabled() {
    TEST("watch: a pad whose HID collection is disabled in Windows, its only input presentation, "
         "is written nothing, keeps its slot and reads as disabled however long it stays so");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 1, GamepadIdentity::DualSense);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "Satellite watches Serial 1's devices"), 1);
    const uint32_t before = prov.inputSeq(1);
    prov.watchSays(1, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_HID_COLLECTION, 22);
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(1) == WriteGate::Held);
    EXPECT(adapter.isDevicePlugged(1));
    EXPECT(adapter.hostDisabled(1).input);
    EXPECT(adapter.hostDisabled(1).hid);
    GamepadReport held{};
    held.sThumbLX = 12345;
    held.wButtons = 0x1000;
    EXPECT(!adapter.submitReport(1, held));
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) * 3);
    EXPECT(adapter.lostSerials().empty());
    EXPECT_EQ(prov.inputSeq(1), before);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "HID collection is disabled in Windows (Code 22)"), 1);

    TEST("watch: enabled again, the pad is written at once with the state it was held with, and "
         "after");
    prov.watchSays(1, WATCH_CONDITION_PRESENT);
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(1) == WriteGate::Open);
    EXPECT(!adapter.hostDisabled(1).input);
    EXPECT_EQ(prov.inputSeq(1), before + 2);
    EXPECT(padFieldsOf(prov.inputData(1)) == packedPadFields(held));
    EXPECT(adapter.submitReport(1, held));
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "is enabled in Windows again"), 1);
}

static void test_a_composites_microphone_follows_its_audio_function() {
    TEST("watch: a composite whose HID function is disabled is held, and its microphone, whose "
         "audio function Windows still has, carries on");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 1, GamepadIdentity::DualSense);
    const std::vector<int16_t> window(AUDIO_SAMPLE_RATE_HZ / 50, 1000);
    prov.partSays(1, WATCH_PRESENTS_HID, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_HID_FUNCTION, 22);
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(1) == WriteGate::Held);
    EXPECT(!adapter.submitReport(1, GamepadReport{}));
    EXPECT(adapter.submitMicAudioPcm(1, window.data(), window.size()));
    EXPECT(!prov.drainMic(1).empty());
    EXPECT(!adapter.hostDisabled(1).audio);

    TEST("watch: its audio function disabled instead holds its microphone alone, and its input "
         "is written");
    prov.watchSays(1, WATCH_CONDITION_PRESENT);
    tick(prov, adapter);
    const uint32_t written = prov.inputSeq(1);
    prov.partSays(1, WATCH_PRESENTS_AUDIO, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_AUDIO_FUNCTION,
                  22);
    tick(prov, adapter);
    EXPECT_EQ(prov.inputSeq(1), written);
    EXPECT(adapter.gateForTest(1) == WriteGate::Open);
    EXPECT(adapter.submitReport(1, GamepadReport{}));
    EXPECT(!adapter.submitMicAudioPcm(1, window.data(), window.size()));
    EXPECT(prov.drainMic(1).empty());
    EXPECT(adapter.hostDisabled(1).audio);
    EXPECT(!adapter.hostDisabled(1).input);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "Satellite holds its microphone"), 1);

    TEST("watch: enabled again, its microphone carries on");
    prov.watchSays(1, WATCH_CONDITION_PRESENT);
    tick(prov, adapter);
    EXPECT(adapter.submitMicAudioPcm(1, window.data(), window.size()));
    EXPECT(!adapter.hostDisabled(1).audio);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "its microphone carries on"), 1);
}

static void test_an_xbox_pad_with_its_companion_disabled_is_written_on() {
    TEST("watch: an Xbox pad whose XUSB companion is disabled is written on through its HID game "
         "controller, never held or given up for it, and reads with its XInput device disabled");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 3, GamepadIdentity::Xbox);
    prov.partSays(3, WATCH_PRESENTS_XINPUT, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_COMPANION, 22);
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) * 3);
    EXPECT(adapter.gateForTest(3) == WriteGate::Open);
    const uint32_t before = prov.inputSeq(3);
    EXPECT(adapter.submitReport(3, GamepadReport{}));
    EXPECT_EQ(prov.inputSeq(3), before + 2);
    EXPECT(adapter.lostSerials().empty());
    EXPECT(adapter.hostDisabled(3).xinput);
    EXPECT(!adapter.hostDisabled(3).input);
    EXPECT_EQ(prov.log.count(LogLevel::WARN,
                             "XUSB companion is disabled in Windows (Code 22); its HID game "
                             "controller still takes input"),
              1);

    TEST("watch: its HID game controller then failing, the companion still disabled, is a loss "
         "after the grace");
    prov.partSays(3, WATCH_PRESENTS_HID, WATCH_CONDITION_FAILED, WATCH_DEVNODE_DEVICE, 43);
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) - 1);
    EXPECT(adapter.lostSerials().empty());
    tick(prov, adapter);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({3}));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "device is still failed with problem code 43"), 1);
}

static void test_an_xbox_pad_whose_companion_failed_is_plugged_again() {
    TEST("watch: an Xbox pad whose XUSB companion failed, its HID game controller still taking "
         "input, is given up after its grace so its client plugs the whole pad again (Emir's "
         "decision)");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 3, GamepadIdentity::Xbox);
    prov.partSays(3, WATCH_PRESENTS_XINPUT, WATCH_CONDITION_FAILED, WATCH_DEVNODE_COMPANION, 10);
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) - 1);
    EXPECT(adapter.lostSerials().empty());
    EXPECT(adapter.submitReport(3, GamepadReport{}));
    tick(prov, adapter);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({3}));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "XUSB companion is still failed with problem code 10"),
              1);
}

static void test_a_pad_whose_helper_connection_is_gone_is_given_up_at_once() {
    TEST("watch: a pad whose helper connection is gone is given up on the next tick, though its "
         "heartbeat never moved after the plug, and removed as one whose helper is gone");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));
    silentTicks(adapter, 1);
    EXPECT(adapter.lostSerials().empty());
    prov.channelNow = 2;
    silentTicks(adapter, 1);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({1}));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "helper connection is gone"), 1);
    adapter.unplugDevice(1);
    EXPECT(prov.teardowns.at(1) == Teardown::HelperGone);
}

static void test_a_pad_away_within_its_grace_is_still_written() {
    TEST("watch: a pad whose device is gone from Windows within its grace is still written, is "
         "not given up, and carries on when it is back");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 2, GamepadIdentity::DS4);
    prov.watchSays(2, WATCH_CONDITION_MISSING);
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) - 1);
    EXPECT(adapter.gateForTest(2) == WriteGate::Open);
    const uint32_t before = prov.inputSeq(2);
    EXPECT(adapter.submitReport(2, GamepadReport{}));
    EXPECT_EQ(prov.inputSeq(2), before + 2);
    EXPECT(adapter.lostSerials().empty());
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "Satellite waits up to"), 1);
    prov.watchSays(2, WATCH_CONDITION_PRESENT);
    tick(prov, adapter);
    EXPECT(adapter.lostSerials().empty());
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "is back in Windows"), 1);
}

static void test_a_pad_away_past_its_grace_is_given_up() {
    TEST("watch: a pad whose devices stay failed for its whole grace is listed lost, still "
         "written, and the list lets it go once it is unplugged");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 3, GamepadIdentity::Xbox);
    prov.watchSays(3, WATCH_CONDITION_FAILED, WATCH_DEVNODE_DEVICE, 43);
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) - 1);
    EXPECT(adapter.lostSerials().empty());
    tick(prov, adapter);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({3}));
    EXPECT(adapter.gateForTest(3) == WriteGate::Open);
    EXPECT(adapter.submitReport(3, GamepadReport{}));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "device is still failed with problem code 43"), 1);
    tick(prov, adapter, 3);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "gives the controller up"), 1);
    EXPECT(adapter.unplugDevice(3));
    EXPECT(adapter.lostSerials().empty());
    TEST("watch: a pad given up for its device is removed as one whose helper lives, so the "
         "removal never waits out the helper's whole bound");
    EXPECT(prov.teardowns.at(3) == Teardown::DeviceLost);
}

static void test_a_stale_look_freezes_the_grace() {
    TEST("watch: a pad away whose watcher stops finishing looks, its helper still beating, is not "
         "aged into a loss however long that lasts, and the log says why");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 2, GamepadIdentity::DS4);
    prov.watchSays(2, WATCH_CONDITION_MISSING);
    tick(prov, adapter);
    stuckTicks(prov, adapter, ticksOf(SHORT_WATCH.graceTicks) * 10);
    EXPECT(adapter.lostSerials().empty());
    EXPECT(adapter.gateForTest(2) == WriteGate::Open);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "has not finished a look at Serial 2's devices"), 1);

    TEST("watch: once it looks again the grace runs on, and a device still gone is given up");
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks));
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({2}));
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "looks at Serial 2's devices again"), 1);
}

static void test_a_refused_pad_is_still_watched() {
    TEST("watch: a pad the version section refused mid-life is still watched: Windows losing its "
         "device lists it lost, so the core unplugs it and its client plugs it again");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 4, GamepadIdentity::DS4);
    prov.writeVersion(4, fx::pinnedDriverImage(FOREIGN_TAG, false));
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(4) == WriteGate::Refused);
    prov.watchSays(4, WATCH_CONDITION_MISSING);
    tick(prov, adapter, ticksOf(SHORT_WATCH.graceTicks));
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({4}));
    EXPECT(adapter.gateForTest(4) == WriteGate::Refused);

    TEST("watch: a refused pad that Windows disables and enables again reads disabled and then "
         "not, and stays refused");
    FakeProvisioner other;
    HidMaestroAdapter second(other, other.log);
    second.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(other, second, 5, GamepadIdentity::DS4);
    other.writeVersion(5, fx::pinnedDriverImage(FOREIGN_TAG, false));
    tick(other, second);
    other.watchSays(5, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_DEVICE, 22);
    tick(other, second);
    EXPECT(second.hostDisabled(5).input);
    EXPECT(!second.isDevicePlugged(5));
    other.watchSays(5, WATCH_CONDITION_PRESENT);
    tick(other, second);
    EXPECT(!second.hostDisabled(5).input);
    EXPECT(second.gateForTest(5) == WriteGate::Refused);
}

static void test_a_silent_helper_gives_up_every_pad() {
    TEST("watch: a helper whose heartbeat has moved and then stops gives up every pad it serves, "
         "after the silence and not before");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 1, GamepadIdentity::DS4);
    plugWatched(prov, adapter, 2, GamepadIdentity::DualSense);
    tick(prov, adapter);
    silentTicks(adapter, ticksOf(SHORT_WATCH.helperSilenceTicks) - 1);
    EXPECT(adapter.lostSerials().empty());
    silentTicks(adapter, 1);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({1, 2}));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "HIDMaestro helper has not beaten"), 2);
    TEST("watch: a pad given up for its helper is removed without asking that helper anything");
    adapter.unplugDevice(1);
    EXPECT(prov.teardowns.at(1) == Teardown::HelperGone);
}

static void test_a_pad_let_go_by_its_client_is_removed_as_asked() {
    TEST("teardown: a pad its client lets go is removed as a request, which waits for the helper's "
         "answer");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 4, GamepadIdentity::DualSense);
    EXPECT(adapter.unplugDevice(4));
    EXPECT(prov.teardowns.at(4) == Teardown::Requested);

    TEST("teardown: the serials the helper has since settled reach the core once each");
    prov.settled = {4, 9};
    const std::vector<SettledSerial> settled = adapter.settledSerials();
    EXPECT(settled.size() == 2 && settled[0].serial == 4 && settled[1].serial == 9);
    EXPECT(settled.size() == 2 && settled[0].backend == adapter.backendId());
    EXPECT(adapter.settledSerials().empty());
}

static void test_a_helper_without_the_watch_leaves_pads_as_they_were() {
    TEST("watch: a helper that hands over no watch block, as one on the base protocol, never "
         "holds or gives up a pad for its devices");
    FakeProvisioner prov;
    prov.withWatch = false;
    prov.helperReportsWatch = false;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    silentTicks(adapter, ticksOf(SHORT_WATCH.helperSilenceTicks + SHORT_WATCH.graceTicks) * 2);
    EXPECT(adapter.lostSerials().empty());
    EXPECT(!adapter.hostDisabled(1).input);
    EXPECT(adapter.submitReport(1, GamepadReport{}));
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "watch"), 0);

    TEST("watch: a helper on the watch's protocol whose plug names no block is logged once");
    FakeProvisioner bare;
    bare.withWatch = false;
    HidMaestroAdapter bareAdapter(bare, bare.log);
    EXPECT(bareAdapter.ensureBusOpen());
    EXPECT(bareAdapter.pluginDevice(1, GamepadIdentity::DS4));
    EXPECT_EQ(bare.log.count(LogLevel::WARN, "came with no device watch block"), 1);
}

static void test_a_pad_without_a_watch_block_still_goes_with_its_connection() {
    TEST("watch: a pad that came with no watch block is still given up when its helper connection "
         "is replaced, says nothing before that, and is removed as one whose helper is gone");
    FakeProvisioner prov;
    prov.withWatch = false;
    prov.helperReportsWatch = false;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DualSense));
    silentTicks(adapter, ticksOf(SHORT_WATCH.unarmedNoticeTicks) + 1);
    EXPECT(adapter.lostSerials().empty());
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "watch"), 0);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "Serial 1"), 0);
    prov.channelNow = 2;
    silentTicks(adapter, 1);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({1}));
    EXPECT(!adapter.hostDisabled(1).input);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "Serial 1's HIDMaestro helper connection is gone"), 1);
    adapter.unplugDevice(1);
    EXPECT(prov.teardowns.at(1) == Teardown::HelperGone);
}

static void test_a_composite_waits_longer_than_a_umdf2_pad() {
    TEST("watch: with the shipped policy a UMDF2 pad is given up after 15 s of ticks and a "
         "composite after 45 s, usbip-win2's first reattach and the import after it");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    plugWatched(prov, adapter, 1, GamepadIdentity::DualSense);
    EXPECT(adapter.hasSpeakerEndpoint(1));
    plugWatched(prov, adapter, 2, GamepadIdentity::SwitchPro);
    const WatchPolicy umdf2 = watchPolicyFor(ProfileBackend::Umdf2, 1.0);
    const WatchPolicy usbip = watchPolicyFor(ProfileBackend::Usbip, 1.0);
    prov.watchSays(1, WATCH_CONDITION_MISSING);
    prov.watchSays(2, WATCH_CONDITION_MISSING);
    tick(prov, adapter, ticksOf(umdf2.graceTicks));
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({2}));
    tick(prov, adapter, ticksOf(usbip.graceTicks - umdf2.graceTicks) - 1);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({2}));
    tick(prov, adapter);
    EXPECT(adapter.lostSerials() == std::vector<uint32_t>({1, 2}));
}

static void test_the_watch_and_the_version_section_hold_a_pad_together() {
    TEST("watch: a pad both the version section and the watch hold stays held until both let it "
         "go, and the version section's line says what it waits for");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    adapter.setVersionDeadlineForTest(std::chrono::milliseconds(600000));
    plugWatched(prov, adapter, 4, GamepadIdentity::DS4);
    fx::VersionImage forgotten = fx::pinnedDriverImage(FakeProvisioner::tagFor(4), false);
    fx::putI32(forgotten, VERSION_DRIVER_PROTOCOL_OFFSET, 0);
    prov.writeVersion(4, forgotten);
    prov.watchSays(4, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_DEVICE, 22);
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(4) == WriteGate::Held);
    EXPECT_EQ(prov.log.count(LogLevel::WARN, "holds its input"), 1);
    prov.writeVersion(4, fx::pinnedDriverImage(FakeProvisioner::tagFor(4), false));
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(4) == WriteGate::Held);
    EXPECT_EQ(prov.log.count(LogLevel::INFO, "once Windows enables its device again"), 1);
    prov.watchSays(4, WATCH_CONDITION_PRESENT);
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(4) == WriteGate::Open);

    TEST("watch: a version section that refuses a disabled pad refuses it");
    prov.writeVersion(4, fx::pinnedDriverImage(FOREIGN_TAG, false));
    prov.watchSays(4, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_DEVICE, 22);
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(4) == WriteGate::Refused);
    EXPECT_EQ(prov.log.count(LogLevel::ERR, "another controller's"), 1);
}

static void test_a_disable_waits_for_a_busy_pad() {
    TEST("watch: a disable that finds the pad's input flag taken leaves the gate for the next "
         "tick rather than spinning under hidmaestro.bus, and still says the pad is disabled");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 1, GamepadIdentity::DS4);
    prov.watchSays(1, WATCH_CONDITION_DISABLED, WATCH_DEVNODE_HID_COLLECTION, 22);
    std::atomic<uint32_t>& busy = adapter.inputInFlightForTest(1);
    busy.fetch_add(1U, std::memory_order_seq_cst);
    std::future<void> recheck = std::async(std::launch::async, [&] { tick(prov, adapter); });
    const bool returned =
        recheck.wait_for(std::chrono::milliseconds(1000)) == std::future_status::ready;
    EXPECT(returned);
    EXPECT(adapter.gateForTest(1) == WriteGate::Open);
    EXPECT(adapter.hostDisabled(1).input);
    busy.fetch_sub(1U, std::memory_order_release);
    recheck.wait();
    tick(prov, adapter);
    EXPECT(adapter.gateForTest(1) == WriteGate::Held);
}

// A gate that is never reached is a failure, not a hang. The writer holds the
// flag for nearly all of its loop, so a tick can miss it many times in a row
// (under Wine, thousands): the bound only guards against a gate that cannot move.
constexpr int GATE_TICK_LIMIT = 1000000;

static bool watchUntil(FakeProvisioner& prov, HidMaestroAdapter& adapter, uint32_t serial,
                       uint32_t condition, WriteGate gate) {
    prov.watchSays(serial, condition, WATCH_DEVNODE_HID_COLLECTION, 22);
    for (int i = 0; i < GATE_TICK_LIMIT && adapter.gateForTest(serial) != gate; ++i) {
        tick(prov, adapter);
    }
    return adapter.gateForTest(serial) == gate;
}

static void test_no_frame_follows_a_disable_under_a_racing_writer() {
    TEST("watch race: across hundreds of disables with a writer pushing frames throughout, no "
         "frame lands once the recheck that held the pad has returned");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    adapter.setWatchPolicyForTest(SHORT_WATCH);
    plugWatched(prov, adapter, 5, GamepadIdentity::DS4);
    HotWriter writer;
    std::thread thread([&] { runInputWriter(adapter, 5, writer); });
    int leaks = 0;
    bool reached = true;
    for (int round = 0; round < GATE_RACE_ROUNDS; ++round) {
        if (!watchUntil(prov, adapter, 5, WATCH_CONDITION_DISABLED, WriteGate::Held)) {
            reached = false;
            break;
        }
        const uint32_t heldAt = prov.inputSeq(5);
        writer.waitForAttempts(GATE_RACE_ATTEMPTS_AFTER);
        if (prov.inputSeq(5) != heldAt) leaks++;
        if (!watchUntil(prov, adapter, 5, WATCH_CONDITION_PRESENT, WriteGate::Open)) {
            reached = false;
            break;
        }
        writer.waitForAttempts(GATE_RACE_ATTEMPTS_AFTER);
    }
    writer.stop = true;
    thread.join();
    EXPECT(reached);
    EXPECT_EQ(leaks, 0);
    if (reached) { EXPECT(prov.inputSeq(5) > (uint32_t)(2 * GATE_RACE_ROUNDS)); }
}

static void test_the_watch_handle_goes_with_the_pad() {
    TEST("watch: unplugging a pad closes its watch handle, and closing the bus closes them all");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::DS4));
    EXPECT(prov.watchSectionAlive(1));
    EXPECT(adapter.unplugDevice(1));
    EXPECT(!prov.watchSectionAlive(1));
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DualSense));
    EXPECT(adapter.pluginDevice(3, GamepadIdentity::Xbox));
    adapter.closeBus();
    EXPECT(!prov.watchSectionAlive(2));
    EXPECT(!prov.watchSectionAlive(3));
}

static void test_signal_gate_skips_and_rings_doorbells() {
    TEST("signal gate: skips SetEvent when driver/companion are idle, coalesces handoffs, and "
         "rings when waiters or parked companion requests exist");
    FakeProvisioner prov;
    prov.withSignalSection = true;
    HidMaestroAdapter adapter(prov, prov.log);
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT(prov.signalSectionAlive(1));

    // Initial neutral frame ran with caps == 0 -> both doorbells rang.
    EXPECT(prov.inputRang(1));
    EXPECT(prov.companionRang(1));

    uint8_t* sig = prov.signalView(1);
    storeU32(sig + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
    storeU32(sig + SIGNAL_OFFSET_COMPANION_CAPS, SIGNAL_CAP_COMPANION_PARKED);
    storeU32(sig + SIGNAL_OFFSET_INPUT_WAITERS, 0U);
    storeU32(sig + SIGNAL_OFFSET_INPUT_HANDOFF, 0U);
    storeU32(sig + SIGNAL_OFFSET_COMPANION_PARKED, 0U);

    // Driver idle + companion not parked: both SetEvents skipped, handoff stores even SeqNo 4.
    GamepadReport rpt{};
    rpt.wButtons = 0x1000U;
    EXPECT(adapter.submitReport(1, rpt));
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)4);
    EXPECT_EQ(u32at(sig, SIGNAL_OFFSET_INPUT_HANDOFF), (uint32_t)4);
    EXPECT(!prov.inputRang(1));
    EXPECT(!prov.companionRang(1));

    // Second frame coalesces onto owed handoff 4 -> 6 with zero SetEvents.
    rpt.wButtons = 0x2000U;
    EXPECT(adapter.submitReport(1, rpt));
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)6);
    EXPECT_EQ(u32at(sig, SIGNAL_OFFSET_INPUT_HANDOFF), (uint32_t)6);
    EXPECT(!prov.inputRang(1));
    EXPECT(!prov.companionRang(1));

    // Worker takes handoff (clears to 0) and parks (InputWaiters == 1); companion parks too.
    storeU32(sig + SIGNAL_OFFSET_INPUT_HANDOFF, 0U);
    storeU32(sig + SIGNAL_OFFSET_INPUT_WAITERS, 1U);
    storeU32(sig + SIGNAL_OFFSET_COMPANION_PARKED, 1U);
    EXPECT(adapter.submitReport(1, rpt));
    EXPECT_EQ(prov.inputSeq(1), (uint32_t)8);
    EXPECT_EQ(u32at(sig, SIGNAL_OFFSET_INPUT_HANDOFF), (uint32_t)0);
    EXPECT(prov.inputRang(1));
    EXPECT(prov.companionRang(1));

    // Companion not parked while driver waits: input rings, companion skipped.
    storeU32(sig + SIGNAL_OFFSET_COMPANION_PARKED, 0U);
    EXPECT(adapter.submitReport(1, rpt));
    EXPECT(prov.inputRang(1));
    EXPECT(!prov.companionRang(1));

    TEST("signal gate: signal handle is closed on unplug and closeBus");
    EXPECT(adapter.unplugDevice(1));
    EXPECT(!prov.signalSectionAlive(1));
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DS4));
    EXPECT(prov.signalSectionAlive(2));
    adapter.closeBus();
    EXPECT(!prov.signalSectionAlive(2));
}

static void test_signal_gate_fallback_without_section_or_invalid_layout() {
    TEST("signal gate: absent signal section falls back to unconditional SetEvent");
    {
        FakeProvisioner prov;
        prov.withSignalSection = false;
        HidMaestroAdapter adapter(prov, prov.log);
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
        EXPECT(prov.inputRang(1));
        EXPECT(prov.companionRang(1));
        EXPECT(adapter.submitReport(1, GamepadReport{}));
        EXPECT(prov.inputRang(1));
        EXPECT(prov.companionRang(1));
    }

    TEST("signal gate: invalid LayoutVersion unmaps signal section and falls back to SetEvent");
    {
        FakeProvisioner prov;
        prov.withSignalSection = true;
        prov.signalLayout = 99;
        HidMaestroAdapter adapter(prov, prov.log);
        EXPECT(adapter.ensureBusOpen());
        EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
        // Even with driver/companion caps set in the fake's own mapping, the
        // adapter rejected layout 99 and rings unconditionally.
        uint8_t* sig = prov.signalView(1);
        storeU32(sig + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
        storeU32(sig + SIGNAL_OFFSET_COMPANION_CAPS, SIGNAL_CAP_COMPANION_PARKED);
        EXPECT(prov.inputRang(1));
        EXPECT(prov.companionRang(1));
        EXPECT(adapter.submitReport(1, GamepadReport{}));
        EXPECT(prov.inputRang(1));
        EXPECT(prov.companionRang(1));
    }
}

static void test_driver_version_observed_and_slot_released() {
    TEST("provisioner hooks: onDriverVersionObserved fires once at plug and on change, "
         "onSlotReleased fires on unplug, discard, and closeBus");
    FakeProvisioner prov;
    HidMaestroAdapter adapter(prov, prov.log, audioOn());
    EXPECT(adapter.ensureBusOpen());
    EXPECT(adapter.pluginDevice(1, GamepadIdentity::Xbox));
    EXPECT_EQ(prov.observedDrivers.size(), (size_t)1);
    if (prov.observedDrivers.size() == 1) {
        EXPECT_EQ(prov.observedDrivers[0].first, (uint32_t)1);
        EXPECT_EQ(prov.observedDrivers[0].second, std::string("2.4.3"));
    }

    // Repeated rechecks with the same driver produce no duplicate notifications.
    adapter.recheckDrivers();
    adapter.recheckDrivers();
    EXPECT_EQ(prov.observedDrivers.size(), (size_t)1);

    // Changing the running driver in the version section notifies once with the new release.
    fx::VersionImage changed = fx::pinnedDriverImage(FakeProvisioner::tagFor(1), true);
    fx::putVersion(changed, VERSION_DRIVER_VERSION_OFFSET, 2, 1, 0);
    prov.writeVersion(1, changed);
    adapter.recheckDrivers();
    adapter.recheckDrivers();
    EXPECT_EQ(prov.observedDrivers.size(), (size_t)2);
    if (prov.observedDrivers.size() == 2) {
        EXPECT_EQ(prov.observedDrivers[1].first, (uint32_t)1);
        EXPECT_EQ(prov.observedDrivers[1].second, std::string("2.1.0"));
    }

    // USB/IP composite has no UMDF2 driver half (0.0.0) and must not report one.
    EXPECT(adapter.pluginDevice(2, GamepadIdentity::DualSense));
    EXPECT(adapter.hasSpeakerEndpoint(2));
    EXPECT_EQ(prov.observedDrivers.size(), (size_t)2);

    // A refused plug releases its slot via discardSlot without observing a driver.
    prov.editVersion = [](fx::VersionImage& image) {
        fx::putU64(image, VERSION_IDENTITY_TAG_OFFSET, FOREIGN_TAG);
    };
    EXPECT(!adapter.pluginDevice(3, GamepadIdentity::Xbox));
    prov.editVersion = nullptr;
    EXPECT_EQ(prov.observedDrivers.size(), (size_t)2);
    EXPECT(prov.releasedSlots == std::vector<uint32_t>({3}));

    // Unplug releases serial 1; closeBus releases serial 2.
    EXPECT(adapter.unplugDevice(1));
    EXPECT(prov.releasedSlots == std::vector<uint32_t>({3, 1}));
    adapter.closeBus();
    EXPECT(prov.releasedSlots == std::vector<uint32_t>({3, 1, 2}));
}

int main() {
    return satellite::test::runMain("hidmaestro_adapter", [] {
        test_probe_a_read_only_duplicate_refuses_a_write_view();
        test_probe_a_short_section_maps_its_page_and_reads_zeros_past_its_end();
        test_bus_open_probe_only();
        test_identity_support();
        test_plugin_lifecycle();
        test_plugin_denied_elevation();
        test_plugin_provision_failure();
        test_unplug_unconfirmed();
        test_xbox_submit_bytes();
        test_extended_buttons_dropped_by_xbox_and_ds4();
        test_ds4_submit_merges_motion_touch_battery();
        test_ds5_submit();
        test_idle_sony_pads_keep_reporting();
        test_switch_submit();
        test_ds5_edge_submit();
        test_switch_capture_from_misc1();
        test_motion_support_matrix();
        test_rumble_worker_xbox();
        test_rumble_and_lightbar_worker_ds4();
        test_audio_request_matrix();
        test_composite_plug_hooks();
        test_audio_provision_failure_falls_back();
        test_speaker_ring_to_callback();
        test_haptic_ring_to_callback();
        test_speaker_rate_conversion();
        test_mic_submit_to_ring();
        test_mic_submit_without_endpoint();
        test_mic_rate_conversion();
        test_mic_led_from_output_ring();
        test_speaker_ring_concurrent_producer();
        test_audio_workers_stop_with_the_pad();
        test_close_bus();
        test_plugged_pad_answers_while_another_provisions(GamepadIdentity::Xbox,
                                                          GamepadIdentity::DualSense);
        test_plugged_pad_answers_while_another_provisions(GamepadIdentity::DualSense,
                                                          GamepadIdentity::Xbox);
        test_plugged_pad_answers_while_another_deprovisions(GamepadIdentity::Xbox,
                                                            GamepadIdentity::DualSense);
        test_plugged_pad_answers_while_another_deprovisions(GamepadIdentity::DualSense,
                                                            GamepadIdentity::Xbox);
        test_idle_republish_never_tears_a_frame();
        test_a_plug_without_a_version_section_is_refused_before_any_write();
        test_a_plug_whose_section_names_another_controller_is_refused();
        test_a_plug_whose_driver_failed_its_start_is_refused();
        test_a_plug_whose_driver_half_is_still_to_come_is_held_until_it_comes();
        test_a_held_pad_whose_driver_half_never_comes_is_refused_at_the_deadline();
        test_a_composite_persona_plugs_without_a_driver_half();
        test_an_unverified_driver_that_serves_4_is_written_with_one_line_per_change();
        test_every_verified_release_is_written_without_a_word();
        test_the_recheck_stops_every_write_to_a_pad_whose_section_changed();
        test_a_live_pad_whose_driver_half_goes_missing_is_held_then_refused();
        test_a_refused_pad_relays_nothing_from_its_rings();
        test_the_helper_says_which_profile_has_a_companion();
        test_the_companion_slice_follows_the_helpers_report();
        test_an_unwritten_companion_pair_does_not_hold_the_pad();
        test_the_hold_scales_with_the_sdks_timeout_scale();
        test_a_helper_too_old_to_report_the_section_is_named();
        test_a_composite_refused_at_plug_still_restores_the_default_endpoint();
        test_a_held_pad_still_delivers_its_output();
        test_the_version_handle_goes_with_the_pad();
        test_the_recheck_passes_over_a_busy_pad();
        test_no_frame_follows_a_hold_under_a_racing_writer();
        test_no_mic_window_follows_a_refusal_under_a_racing_writer();
        test_probe_a_reduced_access_duplicate_refuses_a_write_view();
        test_a_disabled_pad_is_held_and_written_again_when_enabled();
        test_a_composites_microphone_follows_its_audio_function();
        test_an_xbox_pad_with_its_companion_disabled_is_written_on();
        test_a_stale_look_freezes_the_grace();
        test_an_xbox_pad_whose_companion_failed_is_plugged_again();
        test_a_pad_whose_helper_connection_is_gone_is_given_up_at_once();
        test_a_refused_pad_is_still_watched();
        test_a_pad_away_within_its_grace_is_still_written();
        test_a_pad_away_past_its_grace_is_given_up();
        test_a_silent_helper_gives_up_every_pad();
        test_a_pad_let_go_by_its_client_is_removed_as_asked();
        test_a_helper_without_the_watch_leaves_pads_as_they_were();
        test_a_pad_without_a_watch_block_still_goes_with_its_connection();
        test_a_composite_waits_longer_than_a_umdf2_pad();
        test_the_watch_and_the_version_section_hold_a_pad_together();
        test_a_disable_waits_for_a_busy_pad();
        test_no_frame_follows_a_disable_under_a_racing_writer();
        test_the_watch_handle_goes_with_the_pad();
        test_signal_gate_skips_and_rings_doorbells();
        test_signal_gate_fallback_without_section_or_invalid_layout();
        test_driver_version_observed_and_slot_released();
    });
}
