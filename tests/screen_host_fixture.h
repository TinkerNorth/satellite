// SPDX-License-Identifier: LGPL-3.0-or-later

// A PC whose screen can be shown, without one: the real screen service, session
// service, media lane and socket, over synthetic ports a test can break.
#pragma once

#include "adapters/screen/desktop_only.h"
#include "core/screen/gf_kernel.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "app/screen_service.h"
#include "core/screen/library_index.h"
#include "core/session_service.h"
#include "net/session_crypto.h"
#include "net/udp_media_socket.h"
#include "screen_lane_viewer.h"
#include "test_util.h"

#include <sodium.h>

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace satellite::screen::test {

struct QuietGamepad : IGamepadPort {
    bool ensureBusOpen() override { return true; }
    void closeBus() override {}
    bool isBusOpen() const override { return true; }
    bool pluginDevice(uint32_t, GamepadIdentity) override { return true; }
    bool supportsIdentity(GamepadIdentity) const override { return true; }
    bool unplugDevice(uint32_t) override { return true; }
    bool submitReport(uint32_t, const GamepadReport&) override { return true; }
    void setRumbleCallback(RumbleCallback) override {}
};

struct QuietClient : IClientPort {
    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {}
    void sendSessionClose(const Connection&, uint8_t) override {}
    void sendRumble(const Connection&, uint8_t, const RumbleReport&) override {}
    void sendLightbar(const Connection&, uint8_t, uint8_t, uint8_t, uint8_t) override {}
    void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {}
    void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override {}
    void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                          size_t) override {}
    void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                         size_t) override {}
    void sendMicLed(const Connection&, uint8_t, uint8_t) override {}
    void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
};

// Which of the media lane's two threads this is, known by what only they call.
enum class LaneThread : uint8_t { None, Sender, Receiver };
inline thread_local LaneThread laneThread = LaneThread::None;

// The real socket, which marks the threads that use it.
class MarkingSocket final : public IMediaSocket {
  public:
    std::atomic<uint64_t> sends{0};
    std::atomic<uint64_t> receives{0};

    bool open(uint16_t port, std::string& error) override { return inner_.open(port, error); }
    uint16_t port() const noexcept override { return inner_.port(); }
    void stopReceiving() override { inner_.stopReceiving(); }
    void close() override { inner_.close(); }
    ReceiveOutcome receive(std::span<uint8_t> into, IncomingDatagram& out) noexcept override {
        laneThread = LaneThread::Receiver;
        receives++;
        return inner_.receive(into, out);
    }
    SendOutcome send(std::span<const OutgoingDatagram> run) noexcept override {
        laneThread = LaneThread::Sender;
        sends++;
        return inner_.send(run);
    }
    bool waitForRoom(std::chrono::microseconds limit) noexcept override {
        return inner_.waitForRoom(limit);
    }
    void setSendBuffer(size_t bytes) noexcept override { inner_.setSendBuffer(bytes); }
    size_t sendBufferBytes() const noexcept override { return inner_.sendBufferBytes(); }
    void setDestinations(std::span<const MediaAddress> to) override {
        if (laneThread != LaneThread::None) toldOnALaneThread = true;
        inner_.setDestinations(to);
        const std::lock_guard<std::mutex> lock(mutex_);
        destinations_.assign(to.begin(), to.end());
    }

    std::atomic<bool> toldOnALaneThread{false};
    std::vector<MediaAddress> destinations() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return destinations_;
    }

  private:
    UdpMediaSocket inner_;
    mutable std::mutex mutex_;
    std::vector<MediaAddress> destinations_;
};

struct KeptLog : ILogPort {
    std::atomic<uint32_t> fromTheLane{0};

    void logMsg(LogLevel, const std::string&, const std::string& message) override {
        if (laneThread != LaneThread::None) fromTheLane++;
        const std::lock_guard<std::mutex> lock(mutex_);
        lines_ += message + '\n';
    }
    bool has(const std::string& part) { return count(part) != 0; }
    int count(const std::string& part) {
        const std::lock_guard<std::mutex> lock(mutex_);
        int out = 0;
        for (size_t at = lines_.find(part); at != std::string::npos;
             at = lines_.find(part, at + 1)) {
            out++;
        }
        return out;
    }

  private:
    std::mutex mutex_;
    std::string lines_;
};

struct KeptNotices : IScreenNoticePort {
    std::atomic<uint32_t> lastEpoch{0};
    std::atomic<uint32_t> sent{0};
    void sendScreenState(const SessionEndpoint& /*to*/, uint32_t epoch) override {
        lastEpoch = epoch;
        sent++;
    }
};

// What a platform says, and could say of the PC it runs on. Never in a log.
inline constexpr const char* PLATFORM_WORDS = "canary words of the platform";

// People name their speakers after themselves. For the dashboard alone.
inline constexpr const char* OUTPUT_NAME = "canary speakers of somebody";

// The synthetic picture, and what a driver can do wrong.
class BreakablePicture final : public IPicturePort {
  public:
    enum class Break : uint8_t {
        No,
        Refuses,
        HangsInStart,
        GoesDeaf,
        FailsLater,
        OversizedCastFrame
    };

    std::atomic<Break> how{Break::No};
    std::atomic<bool> unavailable{false};
    std::atomic<bool> notPermitted{false};
    std::atomic<bool> letGo{false};
    std::atomic<CaptureStrategy> strategy{CaptureStrategy::Mirror};
    std::atomic<uint32_t> starts{0};
    std::atomic<uint32_t> reconfigures{0};
    std::atomic<uint32_t> stops{0};
    std::atomic<uint32_t> supportReads{0};
    std::atomic<uint32_t> consentCalls{0};
    std::atomic<uint32_t> startsBeforeConsent{0};
    std::atomic<uint32_t> consentDelayMs{0};
    std::atomic<bool> hdr10Supported{false};
    std::atomic<bool> cursorChannel{false};
    std::atomic<bool> customVdd{false};
    VirtualDisplayDriverInfo vddInfo;
    std::optional<PictureStart> lastStart;
    std::mutex stateMutex;
    SyntheticPicture inner;

    PictureSupport support() override {
        supportReads++;
        PictureSupport out = inner.support();
        out.captureStrategy = strategy.load();
        if (cursorChannel.load()) { out.screen.cursorChannel = true; }
        if (hdr10Supported.load()) {
            out.hdr10Supported = true;
            out.screen.hdr10 = true;
            for (uint8_t i = 0; i < out.screen.encoderCount; ++i) {
                if (out.screen.encoders[i].codec == VideoCodec::Hevc ||
                    out.screen.encoders[i].codec == VideoCodec::Av1) {
                    out.screen.encoders[i].hdr10 = true;
                }
            }
        }
        if (customVdd.load()) {
            const std::lock_guard<std::mutex> lk(stateMutex);
            out.virtualDisplayDriver = vddInfo;
        }
        if (notPermitted) {
            out.reason = PictureReason::NotPermitted;
            out.detail = "consent needed";
            return out;
        }
        if (unavailable) {
            out.reason = PictureReason::GraphicsFailed;
            out.detail = PLATFORM_WORDS;
            out.code = -12908;
        }
        return out;
    }
    PictureSupport requestConsent() override {
        startsBeforeConsent = starts.load();
        consentCalls++;
        const uint32_t delay = consentDelayMs.load();
        if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        notPermitted = false;
        return support();
    }
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override {
        starts++;
        {
            const std::lock_guard<std::mutex> lk(stateMutex);
            lastStart = what;
        }
        switch (how.load()) {
        case Break::No:
            break;
        case Break::Refuses: {
            PictureStartResult out;
            out.stage = PictureStage::Encode;
            out.code = -12903;
            out.detail = PLATFORM_WORDS;
            return out;
        }
        case Break::HangsInStart:
            while (!letGo) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            break;
        case Break::GoesDeaf: {
            PictureStartResult out;
            out.started = true;
            return out;
        }
        case Break::FailsLater: {
            sink.onFailed(PictureStage::Capture, -3821);
            PictureStartResult out;
            out.started = true;
            return out;
        }
        case Break::OversizedCastFrame: {
            stopOversized();
            oversizedStop_.store(false, std::memory_order_release);
            oversizedThread_ = std::thread([this, &sink]() {
                // Build a ~700 KB Annex-B H.264 IDR frame (SPS + PPS + large IDR slice)
                // so the Cast RTP packetizer splits it into >560 RTP packets (>
                // RETRANSMIT_RING=512).
                static constexpr uint8_t spsPps[] = {
                    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xE0, 0x1F, 0x8C, 0x8D, 0x40,
                    0x50, 0x1E, 0xD0, 0x0F, 0x08, 0x84, 0x6A, 0x00, 0x00, 0x00, 0x01,
                    0x68, 0xCE, 0x3C, 0x80, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84};
                std::vector<uint8_t> big(size_t{700} * 1024U, 0x5AU);
                std::copy(std::begin(spsPps), std::end(spsPps), big.begin());
                // Avoid accidental 0x000001 start codes inside payload bytes.
                while (!oversizedStop_.load(std::memory_order_acquire)) {
                    const auto order = sink.takeOrder(true);
                    if (!order) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        continue;
                    }
                    EncodedPicture pic;
                    pic.annexB = big;
                    pic.frame = order->frame;
                    pic.refFrame = 0U;
                    pic.capturedAt = std::chrono::steady_clock::now();
                    pic.encodeUs = 500U;
                    sink.onPicture(pic);
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }
            });
            PictureStartResult out;
            out.started = true;
            return out;
        }
        }
        return inner.start(what, sink);
    }
    PictureStartResult reconfigure(const PictureStart& next, IPictureSink& sink) override {
        reconfigures++;
        {
            const std::lock_guard<std::mutex> lk(stateMutex);
            lastStart = next;
        }
        if (how.load() == Break::Refuses) {
            PictureStartResult out;
            out.stage = PictureStage::Encode;
            out.code = -12903;
            out.detail = PLATFORM_WORDS;
            return out;
        }
        inner.stop();
        return inner.start(next, sink);
    }
    void stop() override {
        stops++;
        stopOversized();
        inner.stop();
    }
    ~BreakablePicture() override { stopOversized(); }
    void setChangeCallback(std::function<void()> changed) override {
        changed_ = changed;
        inner.setChangeCallback(std::move(changed));
    }
    void orderChanged() noexcept override { inner.orderChanged(); }
    void setUnavailable(bool gone) {
        unavailable = gone;
        changed_();
    }

  private:
    void stopOversized() {
        oversizedStop_.store(true, std::memory_order_release);
        if (oversizedThread_.joinable()) oversizedThread_.join();
    }
    std::atomic<bool> oversizedStop_{false};
    std::thread oversizedThread_;
    std::function<void()> changed_;
};

class BreakableSound final : public ISoundPort {
  public:
    enum class Break : uint8_t { No, Refuses, FailsLater, HangsInStart, GivesNothing };

    std::atomic<Break> how{Break::No};
    std::atomic<bool> unavailable{false};
    std::atomic<bool> letGo{false};
    std::atomic<bool> virtualSink{false};
    std::atomic<SoundStrategy> lastStrategy{SoundStrategy::Auto};
    std::atomic<uint32_t> starts{0};

    SoundSupport support() override {
        if (unavailable) return {SoundReason::NoOutput, PLATFORM_WORDS, -10875, {}};
        SoundSupport out = inner_.support();
        out.outputName = OUTPUT_NAME;
        if (virtualSink.load()) {
            out.virtualSinkSupported = true;
            out.virtualSinkAvailable = true;
        }
        return out;
    }
    SoundStartResult start(const SoundStart& what, ISoundSink& sink) override {
        lastStrategy.store(what.strategy);
        return start(sink);
    }
    SoundStartResult start(ISoundSink& sink) override {
        starts++;
        switch (how.load()) {
        case Break::No:
            break;
        case Break::Refuses:
            return {false, SoundReason::CaptureFailed, PLATFORM_WORDS, -10863};
        case Break::FailsLater:
            sink.onSoundFailed(-66748);
            return {true, SoundReason::None, {}, 0};
        case Break::HangsInStart:
            while (!letGo) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            break;
        case Break::GivesNothing: // as some systems do while nothing plays
            return {true, SoundReason::None, {}, 0};
        }
        return inner_.start(sink);
    }
    void stop() override { inner_.stop(); }
    void setChangeCallback(std::function<void()> changed) override {
        changed_ = std::move(changed);
    }
    void setUnavailable(bool gone) {
        unavailable = gone;
        changed_();
    }

  private:
    SyntheticSound inner_;
    std::function<void()> changed_;
};

class ListedApps final : public IAppsPort {
  public:
    std::atomic<bool> refuses{false};
    std::atomic<bool> hangs{false}; // in start(), for as long as it is set
    std::atomic<AppCloseAttempt> closeResult{AppCloseAttempt::Requested};
    std::atomic<uint32_t> artLookupDelayMs{0};
    std::atomic<uint32_t> artLookups{0};

    void set(std::vector<FoundApp> apps) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            apps_ = std::move(apps);
        }
        if (changed_) changed_();
    }
    void setLibrary(std::vector<FoundApp> apps, uint64_t version = 1) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            libraryApps_ = std::move(apps);
            hasCustomLibrary_ = true;
            catalogVersion_.store(version, std::memory_order_release);
        }
        if (changed_) changed_();
    }
    void setCatalogVersion(uint64_t version) {
        catalogVersion_.store(version, std::memory_order_release);
    }
    void setArt(const std::string& id, AppArtVariant variant, AppArtFile file) {
        const std::lock_guard<std::mutex> lock(mutex_);
        art_[{id, appArtVariantIndex(variant)}] = std::move(file);
    }
    void attachLibraryIndex(LibraryIndexService* index) {
        const std::lock_guard<std::mutex> lock(mutex_);
        libraryIndex_ = index;
    }
    std::string calls() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    std::vector<FoundApp> list() override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return apps_;
    }
    std::vector<FoundApp> library() override {
        LibraryIndexService* idx = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (hasCustomLibrary_) return libraryApps_;
            idx = libraryIndex_;
            if (idx == nullptr) return apps_;
        }
        const auto snap = idx->snapshot();
        return snap ? snap->apps : std::vector<FoundApp>{};
    }
    std::optional<AppArtFile> appArt(const std::string& id, std::string_view variant) override {
        const ArtLookupResult res = lookupArt(id, variant, {});
        if (res.status == ArtLookupStatus::Found) return res.file;
        return std::nullopt;
    }
    ArtLookupResult lookupArt(const std::string& id, std::string_view variant,
                              std::string_view ifNoneMatch = {},
                              bool allowFallback = true) override {
        artLookups.fetch_add(1U, std::memory_order_relaxed);
        const uint32_t delay = artLookupDelayMs.load(std::memory_order_acquire);
        if (delay > 0U) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        const AppArtVariant requested = parseAppArtVariant(variant);
        LibraryIndexService* idx = nullptr;
        std::optional<AppArtFile> found;
        AppArtVariant resolved = requested;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            idx = libraryIndex_;
            if (idx == nullptr) {
                size_t orderCount = 1U;
                const std::array<AppArtVariant, 3> order = artFallbackOrder(requested, orderCount);
                const size_t limit = allowFallback ? orderCount : 1U;
                for (size_t i = 0; i < limit; ++i) {
                    const auto it = art_.find({id, appArtVariantIndex(order[i])});
                    if (it != art_.end()) {
                        found = it->second;
                        resolved = order[i];
                        break;
                    }
                }
            }
        }
        if (idx != nullptr) return idx->getArt(id, variant, ifNoneMatch, allowFallback);
        if (!found || found->bytes.empty()) {
            return {ArtLookupStatus::NotFound, std::nullopt, {}, requested, {}};
        }
        const std::string aspect = appArtVariantAspect(resolved);
        if (!ifNoneMatch.empty() && !found->etag.empty() && ifNoneMatch == found->etag) {
            return {ArtLookupStatus::NotModified, std::nullopt, found->etag, resolved, aspect};
        }
        std::string etag = found->etag;
        return {ArtLookupStatus::Found, std::move(found), std::move(etag), resolved, aspect};
    }
    uint64_t catalogVersion() const override {
        LibraryIndexService* idx = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            idx = libraryIndex_;
        }
        if (idx != nullptr) {
            const auto snap = idx->snapshot();
            return snap ? snap->catalogVersion : 0U;
        }
        return catalogVersion_.load(std::memory_order_acquire);
    }
    std::optional<int64_t> start(const std::string& id) override {
        note("start " + id);
        while (hangs) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return refuses ? std::optional<int64_t>(-10814) : std::nullopt;
    }
    void bringForward(const std::string& id) override { note("forward " + id); }
    AppCloseAttempt askToClose(const std::string& id, bool force) override {
        note(std::string(force ? "force-close " : "close ") + id);
        return closeResult.load();
    }
    void cancelStart(const std::string& id, bool force) override {
        note(std::string(force ? "force-cancel " : "cancel ") + id);
    }
    void setChangeCallback(std::function<void()> changed) override {
        changed_ = std::move(changed);
    }

  private:
    void note(const std::string& call) {
        const std::lock_guard<std::mutex> lock(mutex_);
        calls_ += call + ";";
    }
    mutable std::mutex mutex_;
    std::vector<FoundApp> apps_;
    std::vector<FoundApp> libraryApps_;
    bool hasCustomLibrary_ = false;
    std::atomic<uint64_t> catalogVersion_{0};
    std::map<std::pair<std::string, size_t>, AppArtFile> art_;
    LibraryIndexService* libraryIndex_ = nullptr;
    std::string calls_;
    std::function<void()> changed_;
};

// Cast devices that are found as soon as someone looks, and what one can answer.
class ListedCast final : public ICastPort {
  public:
    std::atomic<bool> blocked{false};
    std::atomic<int> searches{0};

    void set(std::vector<CastDevice> devices) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            supported_ = true;
            devices_ = std::move(devices);
        }
        if (changed_) changed_();
    }
    std::string calls() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    // The picture there ends by itself, on the caller's thread, as a port's own would say.
    void fail(CastRef device, EndReason reason,
              cast::CastTrouble trouble = cast::CastTrouble::LinkLost) {
        EXPECT(waitUntil([&] { return playOn(device) != 0; }));
        failPlay(device, playOn(device), reason, trouble);
    }
    void failPlay(CastRef device, uint32_t play, EndReason reason,
                  cast::CastTrouble trouble = cast::CastTrouble::LinkLost) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (plays_[device] == play) plays_[device] = 0;
        }
        failed_({device, play, reason, trouble, "it is a test"});
    }
    uint32_t playOn(CastRef device) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return plays_[device];
    }
    void show(const std::optional<CastPicture>& picture) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            picture_ = picture;
        }
        changed_();
    }

    bool supported() const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return supported_;
    }
    CastSearch search() override {
        searches++;
        return found();
    }
    CastSearch found() const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return {!blocked, devices_, blocked};
    }
    void start(CastRef device, uint32_t play, bool sound) override {
        note("start " + std::to_string(device) + (sound ? " with sound" : ""));
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            plays_[device] = play;
        }
        changed_(); // how it goes there can be read from now on
    }
    void startWith(CastRef device, uint32_t play, bool sound, cast::StreamOverlayMode overlay,
                   std::optional<CaptureStrategy> captureStrategy, bool /*hostSoundCapable*/ = true,
                   const std::optional<cast::LaunchAppInfo>& /*app*/ = std::nullopt,
                   std::optional<uint32_t> /*viewerCount*/ = std::nullopt) override {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            lastStartOverlay_ = overlay;
            lastCaptureStrategy_ = captureStrategy;
        }
        start(device, play, sound);
    }
    void setSound(CastRef device, bool sound) override {
        note("sound " + std::to_string(device) + (sound ? " on" : " off"));
    }
    void setOverlay(CastRef device, cast::StreamOverlayMode overlay) override {
        note("overlay " + std::to_string(device) + " " + cast::streamOverlayModeName(overlay));
        const std::lock_guard<std::mutex> lock(mutex_);
        lastOverlay_ = overlay;
    }
    cast::StreamOverlayMode lastStartOverlay() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return lastStartOverlay_;
    }
    std::optional<CaptureStrategy> lastCaptureStrategy() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return lastCaptureStrategy_;
    }
    std::optional<cast::StreamOverlayMode> lastOverlay() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return lastOverlay_;
    }
    void stop(CastRef device, EndReason reason) override {
        note("stop " + std::to_string(device) + " " + endReasonName(reason));
        const std::lock_guard<std::mutex> lock(mutex_);
        plays_[device] = 0;
    }
    std::optional<CastPicture> picture(CastRef device) const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto play = plays_.find(device);
        if (play == plays_.end() || play->second == 0) return std::nullopt;
        return picture_;
    }
    void close() override { note("close"); }
    void setFailedCallback(FailedCallback failed) override { failed_ = std::move(failed); }
    void setChangeCallback(std::function<void()> changed) override {
        changed_ = std::move(changed);
    }

  private:
    void note(const std::string& call) {
        const std::lock_guard<std::mutex> lock(mutex_);
        calls_ += call + ";";
    }
    mutable std::mutex mutex_;
    bool supported_ = false;
    std::vector<CastDevice> devices_;
    std::map<CastRef, uint32_t> plays_;
    std::optional<CastPicture> picture_;
    cast::StreamOverlayMode lastStartOverlay_ = cast::StreamOverlayMode::Off;
    std::optional<CaptureStrategy> lastCaptureStrategy_;
    std::optional<cast::StreamOverlayMode> lastOverlay_;
    std::string calls_;
    FailedCallback failed_;
    std::function<void()> changed_;
};

class HeldAwake final : public IKeepAwakePort {
  public:
    std::atomic<bool> awake{false};
    void hold(bool on) override { awake = on; }
};

struct ScreenHostFixture {
    QuietGamepad gamepad;
    QuietClient client;
    KeptLog log;
    KeptNotices notices;
    SessionService sessions;
    BreakablePicture picture;
    BreakableSound sound;
    ListedApps apps;
    ListedCast cast;
    HeldAwake keepAwake;
    MarkingSocket socket;
    ScreenEpoch epoch{41};
    std::atomic<bool> allowed{true};
    std::atomic<uint16_t> port{0};
    ScreenService screen;

    explicit ScreenHostFixture(const ScreenSettings& settings = {}, const ScreenWaits& waits = {},
                               ICastPort* realCast = nullptr,
                               std::shared_ptr<cast::CastMediaBridge> castMedia = nullptr,
                               IVirtualDisplayPool* vdisplayPool = nullptr,
                               EncodePoolFactories encodePoolFactories = {},
                               IDisplayTopologyPort* topologyPort = nullptr)
        : sessions(gamepad, client, log),
          screen({picture, sound, apps, realCast != nullptr ? *realCast : cast, keepAwake, socket,
                  nullptr, topologyPort, vdisplayPool, std::move(encodePoolFactories)},
                 orOwn(settings), sessions, epoch, log, fastestGfKernel().multiplyAdd, waits,
                 std::move(castMedia)) {
        sessions.setRandomBytes(fillRandomBytes);
        SessionService::ScreenHost host;
        host.support = [this] { return screen.mediaSupport(); };
        host.allowed = orOwn(settings).allowed;
        host.epoch = &epoch;
        host.notices = &notices;
        host.sessions = &screen;
        sessions.setScreenHost(host);
    }
    ~ScreenHostFixture() {
        picture.letGo = true;
        sound.letGo = true;
        apps.hangs = false;
        screen.stop();
    }
    ScreenHostFixture(const ScreenHostFixture&) = delete;
    ScreenHostFixture& operator=(const ScreenHostFixture&) = delete;

    ScreenSettings orOwn(const ScreenSettings& given) {
        ScreenSettings out = given;
        if (!out.allowed) out.allowed = [this] { return allowed.load(); };
        if (!out.port) out.port = [this] { return port.load(); };
        return out;
    }
    void allow(bool on) {
        allowed = on;
        sessions.notifyScreenPolicyChanged();
    }
};

// For what happens when a wait is over. That the waits are as long as they should be is
// in test_stream_life and test_screen_domain, whose clock is a number. Long enough
// that a machine that stalls does not end a stream which is only slow.
inline ScreenWaits shortWaits() {
    using namespace std::chrono_literals;
    ScreenWaits waits;
    waits.silence = {1'000'000, 2'000'000};
    waits.appCloses = 1s;
    waits.portReturns = 1s;
    waits.udpPortFrees = 200ms;
    return waits;
}

inline Bytes syntheticFrame(const VideoHeader& header) {
    Bytes out(header.frameBytes);
    SyntheticPicture::fill(out, header.frame, header.refFrame == 0);
    return out;
}

inline ViewerDescriptor phone(uint16_t port) {
    ViewerDescriptor viewer;
    viewer.port = port;
    viewer.videoCount = 1;
    viewer.video[0] = {VideoCodec::H264, 1280, 720, 60};
    viewer.displayWidth = 1280;
    viewer.displayHeight = 720;
    viewer.displayRefreshHz = 60;
    viewer.maxAudioChannels = 2;
    viewer.runsAes256Gcm = true;
    viewer.link = ViewerLink::Ethernet;
    return viewer;
}

// One device: its key, its session with the screen grant, its socket behind a relay.
struct ScreenDevice {
    ScreenHostFixture& host;
    ScreenCaller caller;
    std::string connectionId;
    TestSocket socket;
    std::unique_ptr<LossyRelay> relay;
    std::unique_ptr<LaneViewer> viewer;
    uint32_t stream = 0;
    ViewerSalt salt{};

    ScreenDevice(ScreenHostFixture& h, const std::string& id) : host(h) {
        caller.deviceId = id;
        caller.name = "Phone " + id;
        caller.role = DeviceRole::Admin;
        randombytes_buf(caller.pairingKey.data(), caller.pairingKey.size());
        caller.ipv4 = htonl(INADDR_LOOPBACK);
        randombytes_buf(salt.data(), salt.size());
        connect();
    }
    ~ScreenDevice() { viewer.reset(); }
    ScreenDevice(const ScreenDevice&) = delete;
    ScreenDevice& operator=(const ScreenDevice&) = delete;

    void connect() {
        const SessionUpsertResult session =
            host.sessions.upsertSession(caller.deviceId, caller.name, "127.0.0.1",
                                        caller.pairingKey, {}, false, PROTOCOL_VERSION, true);
        connectionId = session.connectionId;
    }
    // One that names no viewer: nothing it asks for is on this device.
    ScreenRequest elsewhere(std::optional<PictureTarget> video, std::optional<SoundTarget> audio,
                            const std::string& target = {}) const {
        ScreenRequest out;
        out.app = "desktop";
        out.video = video;
        out.castTarget = target;
        out.audio = audio;
        return out;
    }
    ScreenDocument read() { return host.screen.view(caller.deviceId); }

    uint16_t relayPort() {
        if (!relay) {
            // The relay needs the lane's port, which is bound soon after the start.
            EXPECT(waitUntil([this] { return host.socket.port() != 0; }));
            relay = std::make_unique<LossyRelay>(host.socket.port());
            relay->setViewerPort(socket.port());
        }
        return relay->hostSide();
    }
    ScreenRequest request(std::optional<PictureTarget> video = PictureTarget::Self,
                          std::optional<SoundTarget> audio = SoundTarget::Picture,
                          const std::string& app = "desktop") {
        ScreenRequest out;
        out.app = app;
        out.video = video;
        out.audio = audio;
        out.keep = stream;
        out.viewer = phone(relayPort());
        out.viewer->salt = salt;
        return out;
    }
    // Asks, and opens the stream the answer offers when it is another one.
    ScreenAnswer ask(const ScreenRequest& what) {
        const ScreenAnswer answer = host.screen.put(caller, what);
        follow();
        return answer;
    }
    void follow() {
        const ScreenDocument now = read();
        if (!now.view.stream) {
            stream = 0; // the last viewer stays, to hear why
            return;
        }
        const auto& offered = *now.view.stream;
        if (offered.id == stream) return;
        stream = offered.id;
        StreamOffer offer;
        offer.id = offered.id;
        offer.cipher = offered.params.cipher;
        offer.pairingKey = caller.pairingKey;
        offer.salt = now.salt;
        offer.viewerSalt = salt;
        offer.reportEveryFrames = offered.params.reportEveryFrames;
        viewer.reset();
        viewer = std::make_unique<LaneViewer>(offer, socket, relay->viewerSide(), syntheticFrame);
    }
    ScreenAnswer play() { return ask(request()); }
    bool sees(uint32_t frames = 5) {
        return viewer && waitUntil([&] { return viewer->frames >= frames; });
    }
    bool hears(uint32_t packets = 20) {
        return viewer && waitUntil([&] { return viewer->sounds >= packets; });
    }
    bool wasTold(EndReason reason) {
        return viewer && waitUntil([&] { return viewer->ends > 0; }) &&
               viewer->endReason == static_cast<uint32_t>(reason);
    }
    EndReason endedWith() {
        const ScreenDocument now = read();
        return now.view.ended && !now.view.stream ? now.view.ended->reason : EndReason::None;
    }
};

} // namespace satellite::screen::test
