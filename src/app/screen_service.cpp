// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_service.h"

#include "core/cast/cast_feedback.h"
#include "core/cast/webrtc_sdp.h"
#include "core/json.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/session_service.h"
#include "net/media_crypto.h"
#include "net/srtp_session.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <mutex>
#include <type_traits>
#include <utility>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {

// While a stream is live the worker looks this often, so a picture that stopped is
// noticed within a second and a quarter.
constexpr auto LOOK_EVERY = 250ms;
constexpr auto SENDER_STUCK_AFTER = 2s;
constexpr auto PICTURE_OWED_FOR = 1s;
constexpr auto RECLAIM_AGAIN_AFTER = 20ms;
// Three ENDs 20 ms apart, and time to spare.
constexpr auto LAST_WORDS = 300ms;
constexpr auto ROOM_WAIT = 1s;
constexpr auto ROOM_LOOK_EVERY = 5ms;
constexpr auto CHECK_RUNS_FOR = 1s;
constexpr auto CHECK_HEARS_WITHIN = 300ms;
constexpr auto CHECK_LOOK_EVERY = 50ms;
constexpr auto LIVE_LOOK_EVERY = 20ms;
// Native stream IDs always carry the top two bits set (>= 0xC0000000), so 1 and 2
// uniquely identify attached Cast WebRTC and external GameStream pipelines without collision.
constexpr uint32_t CAST_ATTACHMENT_ID = 1;
constexpr uint32_t GAMESTREAM_ATTACHMENT_ID = 2;
constexpr uint32_t LOOPBACK_IPV4_NBO = 0x0100007FU;

SendLimits limitsFor(const VideoParams& video, uint8_t reportEveryFrames,
                     uint32_t maxReferenceDistance,
                     std::optional<uint32_t> maxBitrateKbpsOverride = std::nullopt,
                     PacingMode pacingMode = PacingMode::Balanced) {
    const PictureRates rates = pickRates(video);
    uint64_t initialUserCap = 0ULL;
    if (maxBitrateKbpsOverride && *maxBitrateKbpsOverride >= 5'000U &&
        *maxBitrateKbpsOverride <= 250'000U) {
        const uint64_t userCap = uint64_t{*maxBitrateKbpsOverride} * 1'000ULL;
        initialUserCap = std::clamp(userCap, rates.floorBps, uint64_t{250'000'000ULL});
    }
    SendLimits limits;
    limits.bitrate = {1'000'000 / std::max(video.fps, 1U), rates.startBps, rates.floorBps,
                      rates.capBps};
    limits.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
    limits.maxReferenceDistance = maxReferenceDistance;
    limits.wireless = reportEveryFrames > 1;
    limits.initialUserCapBps = initialUserCap;
    limits.pacingMode = pacingMode;
    return limits;
}

uint64_t userCapBpsFor(std::optional<uint32_t> maxBitrateKbps) noexcept {
    if (!maxBitrateKbps || *maxBitrateKbps < 5'000U || *maxBitrateKbps > 250'000U) return 0ULL;
    return uint64_t{*maxBitrateKbps} * 1'000ULL;
}

SendLimits castLimitsFor(const VideoParams& video, uint32_t maxReferenceDistance) {
    SendLimits limits = limitsFor(video, 2, maxReferenceDistance);
    limits.parityEnabled = false;
    return limits;
}

std::string randomIceToken(size_t length) {
    static constexpr std::string_view ALPHABET =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out(length, 'A');
    std::vector<uint8_t> raw(length, 0);
    randombytes_buf(raw.data(), raw.size());
    for (size_t i = 0; i < length; ++i) out[i] = ALPHABET[raw[i] & 0x3FU];
    return out;
}

uint32_t randomNonZero32() {
    uint32_t value = 0;
    while (value == 0) value = randombytes_random();
    return value;
}

uint64_t unixEpochNowUs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
}

std::optional<uint32_t> parseIpv4Nbo(std::string_view text) noexcept {
    std::array<uint8_t, 4> octets{};
    size_t pos = 0;
    for (size_t i = 0; i < 4; ++i) {
        if (pos >= text.size()) return std::nullopt;
        uint32_t val = 0;
        size_t digits = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            val = val * 10U + static_cast<uint32_t>(text[pos] - '0');
            if (val > 255U) return std::nullopt;
            ++pos;
            ++digits;
        }
        if (digits == 0) return std::nullopt;
        octets[i] = static_cast<uint8_t>(val);
        if (i < 3) {
            if (pos >= text.size() || text[pos] != '.') return std::nullopt;
            ++pos;
        }
    }
    if (pos != text.size()) return std::nullopt;
    // Network byte order in host uint32_t memory matches sockaddr_in::sin_addr.s_addr.
    uint32_t out = 0;
    out |= static_cast<uint32_t>(octets[0]);
    out |= static_cast<uint32_t>(octets[1]) << 8U;
    out |= static_cast<uint32_t>(octets[2]) << 16U;
    out |= static_cast<uint32_t>(octets[3]) << 24U;
    return out;
}

EndReason reasonFor(PictureStage stage) {
    return stage == PictureStage::Capture ? EndReason::CaptureFailed : EndReason::EncoderFailed;
}

const char* stageName(PictureStage stage) {
    return stage == PictureStage::Capture ? "capture" : "encode";
}

HostPlatform currentHostPlatform() noexcept {
#if defined(_WIN32)
    return HostPlatform::Windows;
#elif defined(__APPLE__)
    return HostPlatform::MacOS;
#else
    return HostPlatform::Linux;
#endif
}

} // namespace

// Why a pipeline that was started has given nothing, or no more.
struct ScreenService::PictureBreak {
    PictureStage stage = PictureStage::Capture;
    std::string words;
    int64_t code = 0;
};

std::optional<ScreenService::PictureBreak> ScreenService::whatBroke(const PictureLink& link,
                                                                    uint32_t frames) {
    if (const std::optional<PictureLink::Failure> failure = link.failure()) {
        return PictureBreak{failure->stage, "it stopped by itself", failure->code};
    }
    if (frames != 0) return std::nullopt;
    const std::optional<PictureLink::Owed> owed = link.owed(Clock::now());
    return PictureBreak{owed ? owed->stage : PictureStage::Capture, "no frame came", 0};
}

ScreenService::ScreenService(const ScreenPorts& ports, ScreenSettings settings,
                             SessionService& sessions, ScreenEpoch& epoch, ILogPort& log,
                             GfMultiplyAdd parityKernel, const ScreenWaits& waits,
                             std::shared_ptr<cast::CastMediaBridge> castMedia)
    : ports_(ports), settings_(std::move(settings)), waits_(waits), sessions_(sessions),
      epoch_(epoch), log_(log), wake_(std::make_shared<satellite::TimedWake>()),
      castMediaBridge_(std::move(castMedia)),
      lanes_(ports.socket, parityKernel,
             {[](void* wake) noexcept { static_cast<satellite::TimedWake*>(wake)->notify(); },
              wake_.get()}),
      director_(epoch, static_cast<uint64_t>(waits.appCloses.count())), registry_(epoch),
      blankConfirm_(waits.blankConfirmTimeout.count()), poolWakePort_(orderWakeHub_),
      encodePool_(std::in_place, ports_.encodePoolFactories, &orderWakeHub_) {
    if (castMediaBridge_) castMediaBridge_->attachWake(wake_);
}

ScreenService::~ScreenService() {
    joinWorker();
    if (castMediaBridge_) castMediaBridge_->attachWake(nullptr);
    for (auto& [id, device] : devices_) {
        sodium_memzero(device.pairingKey.data(), device.pairingKey.size());
    }
}

void ScreenService::note(LogLevel level, const std::string& message) const {
    log_.logMsg(level, "screen", message);
}

uint64_t ScreenService::nowUs() const noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - startedAt_).count());
}

int64_t ScreenService::steadyNowMs() const noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
        .count();
}

IVirtualDisplayPort& ScreenService::vdisplayPort() noexcept {
    return ports_.virtualDisplay != nullptr ? *ports_.virtualDisplay : nullVirtualDisplay_;
}

IDisplayTopologyPort& ScreenService::topologyPort() noexcept {
    return ports_.topology != nullptr ? *ports_.topology : nullTopology_;
}

const IDisplayTopologyPort& ScreenService::topologyPort() const noexcept {
    if (ports_.topology != nullptr) return *ports_.topology;
    return nullTopology_;
}

DisplayStrategy ScreenService::configuredDisplayStrategy() const {
    return settings_.displayStrategy ? settings_.displayStrategy() : DisplayStrategy::Auto;
}

bool ScreenService::configuredMatchClientMode() const {
    return settings_.matchClientMode ? settings_.matchClientMode() : true;
}

RefreshMultiplier ScreenService::configuredRefreshMultiplier() const {
    return settings_.refreshMultiplier ? settings_.refreshMultiplier() : RefreshMultiplier::X2;
}

bool ScreenService::configuredBlankPhysicalMonitors() const {
    return settings_.blankPhysicalMonitors ? settings_.blankPhysicalMonitors() : false;
}

HdrMode ScreenService::configuredHdrMode() const {
    return settings_.hdrMode ? settings_.hdrMode() : HdrMode::Auto;
}

std::string ScreenService::configuredPhysicalDisplayId() const {
    return settings_.physicalDisplayId ? settings_.physicalDisplayId() : std::string();
}

SoundStrategy ScreenService::configuredSoundStrategy() const {
    return settings_.soundStrategy ? settings_.soundStrategy() : SoundStrategy::Auto;
}

OnGameExit ScreenService::configuredOnGameExit() const {
    if (onGameExitOverride_) return *onGameExitOverride_;
    return settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
}

SessionModeKind ScreenService::configuredSessionMode() const {
    if (sessionModeOverride_) return *sessionModeOverride_;
    return settings_.sessionMode ? settings_.sessionMode() : SessionModeKind::Auto;
}

std::string ScreenService::resolveActiveSessionModeLocked(const ScreenView& view,
                                                          SessionModeKind settingsMode) const {
    const SessionModeKind cfgMode = sessionModeOverride_.value_or(settingsMode);
    if (cfgMode == SessionModeKind::Game) return "game";
    if (cfgMode == SessionModeKind::Desktop) return "desktop";
    if (!view.app || *view.app == DESKTOP_APP) return "desktop";
    const FoundApp& app = apps_.entry(*view.app);
    return app.sessionModeHint == "desktop" ? "desktop" : "game";
}

void ScreenService::recomputeStrategyDecisionsLocked(DisplayStrategyDecision& displayOut,
                                                     SoundStrategyDecision& soundOut) const {
    DisplayStrategyProbe dprobe;
    dprobe.platform = currentHostPlatform();
    dprobe.windowsBuild = dprobe.platform == HostPlatform::Windows ? WIN11_24H2_BUILD : 0U;
    if (virtualDisplayDriver_.id == VirtualDisplayDriverId::Satellite) {
        dprobe.satelliteVddInstalled = virtualDisplayDriver_.installed;
        dprobe.satelliteVddHealthy = virtualDisplayDriver_.installed;
        dprobe.satelliteVddInDriverEncode = virtualDisplayDriver_.inDriverEncode;
        dprobe.satelliteVddCaptureOnly = virtualDisplayDriver_.installed;
    } else if (virtualDisplayDriver_.id == VirtualDisplayDriverId::SudoVda ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::MttVdd) {
        dprobe.thirdPartyVddId = virtualDisplayDriver_.id;
        dprobe.thirdPartyVddAvailable = virtualDisplayDriver_.installed;
    } else if (virtualDisplayDriver_.id == VirtualDisplayDriverId::KWin ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Mutter ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Hyprland ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Sway ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Gamescope) {
        dprobe.linuxVddId = virtualDisplayDriver_.id;
        dprobe.linuxVddAvailable = virtualDisplayDriver_.installed;
    } else if (virtualDisplayDriver_.id == VirtualDisplayDriverId::CgVirtualDisplay) {
        dprobe.macVddAvailable = virtualDisplayDriver_.installed;
    }
    const PictureReason picReason = pictureReason_.load(std::memory_order_seq_cst);
    dprobe.physicalDisplayAvailable =
        picReason != PictureReason::NoDisplay && picReason != PictureReason::NotOnThisSystem;
    dprobe.encoderAvailable = (rawHostScreen_.encoderCount != 0 || hostScreen_.encoderCount != 0) &&
                              picReason != PictureReason::NoEncoder &&
                              picReason != PictureReason::NotOnThisSystem;
    dprobe.hostDisplayHdr10 = hdr10Supported_;
    dprobe.hostEncoderHdr10 = hdr10Supported_;
    dprobe.blankPhysicalSupported = blankPhysicalSupported_;

    DisplayStrategyRequest dreq;
    dreq.configured = configuredDisplayStrategy();
    dreq.matchClientMode = configuredMatchClientMode();
    dreq.refreshMultiplier = configuredRefreshMultiplier();
    dreq.blankPhysicalMonitors = configuredBlankPhysicalMonitors();
    dreq.hdrMode = configuredHdrMode();
    dreq.viewerSupportsHdr10 = hdr10Supported_;
    displayOut = resolveDisplayStrategy(dprobe, dreq);

    SoundStrategyProbe sprobe;
    sprobe.platform = dprobe.platform;
    const SoundReason sndReason = soundReason_.load(std::memory_order_seq_cst);
    const bool sndSupported = faultOf(sndReason) != MediaFault::NotSupported;
    const bool sndAvailable = sndReason == SoundReason::None &&
                              soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;
    sprobe.virtualSinkSupported = soundVirtualSinkSupported_;
    sprobe.virtualSinkAvailable = soundVirtualSinkAvailable_ && sndAvailable;
    sprobe.loopbackSupported = sndSupported;
    sprobe.loopbackAvailable = sndAvailable;
    sprobe.muteBreaksLoopback = soundMuteBreaksLoopback_;
    sprobe.periodMs = soundPeriodMs_;
    soundOut = resolveSoundStrategy(sprobe, configuredSoundStrategy());
}

DisplayStrategy ScreenService::effectiveDisplayStrategyForLocked(
    std::optional<DisplayStrategyPreference> pref) const {
    DisplayStrategyDecision liveDisplay;
    SoundStrategyDecision liveSound;
    recomputeStrategyDecisionsLocked(liveDisplay, liveSound);
    const DisplayStrategy ownerCfg = configuredDisplayStrategy();
    if (ownerCfg != DisplayStrategy::Auto || !pref || *pref == DisplayStrategyPreference::Auto) {
        return liveDisplay.active;
    }
    if (*pref == DisplayStrategyPreference::Physical) {
        const PictureReason picReason = pictureReason_.load(std::memory_order_seq_cst);
        const bool physicalOk = picReason != PictureReason::NoDisplay &&
                                picReason != PictureReason::NotOnThisSystem &&
                                physicalScreenWidth_ >= 2U && physicalScreenHeight_ >= 2U;
        return physicalOk ? DisplayStrategy::PhysicalMirror : liveDisplay.active;
    }
    if (*pref == DisplayStrategyPreference::Virtual) {
        if (isVirtualDisplayStrategy(liveDisplay.active)) return liveDisplay.active;
        if (virtualDisplayDriver_.installed &&
            virtualDisplayDriver_.id != VirtualDisplayDriverId::None) {
            return virtualDisplayDriver_.inDriverEncode ? DisplayStrategy::VirtualDriverEncode
                                                        : DisplayStrategy::VirtualCapture;
        }
    }
    return liveDisplay.active;
}

SoundStrategy
ScreenService::effectiveSoundStrategyForLocked(std::optional<SoundStrategy> pref) const {
    DisplayStrategyDecision liveDisplay;
    SoundStrategyDecision liveSound;
    recomputeStrategyDecisionsLocked(liveDisplay, liveSound);
    const SoundStrategy ownerCfg = configuredSoundStrategy();
    if (ownerCfg != SoundStrategy::Auto || !pref || *pref == SoundStrategy::Auto) {
        return liveSound.active;
    }
    if (*pref == SoundStrategy::LoopbackShared) return SoundStrategy::LoopbackShared;
    if (*pref == SoundStrategy::VirtualSink) {
        const SoundReason sndReason = soundReason_.load(std::memory_order_seq_cst);
        const bool sndAvailable =
            sndReason == SoundReason::None &&
            soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;
        if (soundVirtualSinkSupported_ && soundVirtualSinkAvailable_ && sndAvailable) {
            return SoundStrategy::VirtualSink;
        }
    }
    return liveSound.active;
}

HostScreen ScreenService::effectiveHostScreenForLocked(DisplayStrategy activeStrategy) const {
    HostScreen out = rawHostScreen_;
    out.hdr10 = hdr10Supported_;
    out.hdrMode = configuredHdrMode();
    out.displayMode = activeStrategy;
    const bool virtualActive = isVirtualDisplayStrategy(activeStrategy);
    const bool matchClient = virtualActive && configuredMatchClientMode();
    out.matchClientMode = matchClient;
    if (matchClient) {
        uint32_t encMaxW = 0U;
        uint32_t encMaxH = 0U;
        const size_t encCount = std::min<size_t>(out.encoderCount, out.encoders.size());
        for (size_t i = 0U; i < encCount; ++i) {
            encMaxW = std::max(encMaxW, out.encoders[i].maxWidth);
            encMaxH = std::max(encMaxH, out.encoders[i].maxHeight);
        }
        const uint32_t maxVirtualW =
            encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : uint32_t{7680U};
        const uint32_t maxVirtualH =
            encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U) : uint32_t{4320U};
        out.width = std::max(out.width, maxVirtualW);
        out.height = std::max(out.height, maxVirtualH);
        out.width -= out.width % 2U;
        out.height -= out.height % 2U;
        const uint32_t vddMaxHz =
            virtualDisplayDriver_.maxRefreshHz > 0U ? virtualDisplayDriver_.maxRefreshHz : 240U;
        out.virtualRefreshHz = vddMaxHz;
        out.refreshHz = std::max(out.refreshHz, vddMaxHz);
    } else if (virtualActive && virtualDisplayDriver_.maxRefreshHz > 0U) {
        out.virtualRefreshHz = virtualDisplayDriver_.maxRefreshHz;
        out.refreshHz = std::max(out.refreshHz, virtualDisplayDriver_.maxRefreshHz);
    } else {
        out.virtualRefreshHz = out.refreshHz;
    }
    return out;
}

template <typename Call> auto ScreenService::onPort(Call&& call) {
    struct Inside {
        std::atomic<int64_t>& since;
        explicit Inside(std::atomic<int64_t>& s) : since(s) {
            since.store(Clock::now().time_since_epoch().count(), std::memory_order_seq_cst);
        }
        ~Inside() { since.store(0, std::memory_order_seq_cst); }
        Inside(const Inside&) = delete;
        Inside& operator=(const Inside&) = delete;
    };
    const Inside inside(onPortSince_);
    blockingRegion("screen.port");
    return std::forward<Call>(call)();
}

// ---- start and stop ----------------------------------------------------------------

void ScreenService::start() {
    if (worker_.joinable()) return;
    std::string recoveryErr;
    if (!topologyPort().recoverFromDirtyJournalOnStartup(recoveryErr)) {
        note(LogLevel::WARN, "Display topology crash recovery reported an error: " + recoveryErr);
    }
    const auto wakeFor = [this](std::atomic<bool>& what) {
        return [this, &what] {
            what.store(true, std::memory_order_seq_cst);
            wake_->notify();
        };
    };
    ports_.picture.setChangeCallback(wakeFor(supportChanged_));
    ports_.sound.setChangeCallback(wakeFor(supportChanged_));
    ports_.apps.setChangeCallback(wakeFor(appsChanged_));
    ports_.cast.setChangeCallback(wakeFor(castChanged_));
    ports_.cast.setFailedCallback([this](const CastEnding& ending) { endCast(ending); });
    refreshSupport();
    refreshApps();
    const HostMediaSupport support = mediaSupport();
    if (!support.screenSupported && !support.soundSupported) return;
    stopping_.store(false, std::memory_order_seq_cst);
    const auto body = [this] {
        const ScopedThreadRole role(ThreadRole::ScreenWorker);
        run();
    };
    worker_ = std::thread(body);
}

void ScreenService::stop() {
    if (!worker_.joinable()) return;
    stopExternalMedia();
    change([this] {
        // End any Protocol v8 streams alongside legacy ScreenDirector streams.
        const auto snap = registry_.adminSnapshot();
        for (const StreamEntry& s : snap.streams) {
            const DeleteStreamOutcome del =
                registry_.deleteStream(0U, DeviceRole::Admin, s.streamId, EndReason::Shutdown);
            if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
                pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
            }
            if (s.transport == StreamTransport::NativeUdp) {
                lanes_.end(s.streamId, EndReason::Shutdown);
                streams_.erase(s.streamId);
            }
        }
        return director_.stopEverywhere(EndReason::Shutdown);
    });
    joinWorker();
}

void ScreenService::joinWorker() noexcept {
    if (!worker_.joinable()) return;
    stopping_.store(true, std::memory_order_seq_cst);
    wake_->notify();
    worker_.join();
    ports_.cast.close(); // a TV is told that it is over, and nobody calls this any more
}

bool ScreenService::aCallHangs() const noexcept {
    const int64_t since = onPortSince_.load(std::memory_order_seq_cst);
    return since != 0 &&
           Clock::now() - Clock::time_point{Clock::duration(since)} > waits_.portReturns;
}

LaneTrouble ScreenService::trouble() const noexcept {
    return {portTaken_.load(std::memory_order_seq_cst),
            aCallHangs() || senderStuck_.load(std::memory_order_seq_cst)};
}

HostMediaSupport ScreenService::mediaSupport() const noexcept {
    const PictureReason picture = pictureReason_.load(std::memory_order_seq_cst);
    const SoundReason sound = soundReason_.load(std::memory_order_seq_cst);
    const LaneTrouble now = trouble();
    const bool lane = !now.portTaken && !now.stoppedResponding;
    HostMediaSupport out;
    out.screenSupported = faultOf(picture) != MediaFault::NotSupported;
    out.screenAvailable = picture == PictureReason::None && lane;
    out.soundSupported = faultOf(sound) != MediaFault::NotSupported;
    out.soundAvailable = sound == SoundReason::None &&
                         soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None && lane;
    return out;
}

HostMediaCapabilities ScreenService::hostCapabilities() {
    HostMediaCapabilities out;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    DisplayStrategyDecision displayDecision{};
    SoundStrategyDecision soundDecision{};
    recomputeStrategyDecisionsLocked(displayDecision, soundDecision);

    out.screen.strategyConfigured = displayDecision.configured;
    out.screen.strategyActive = displayDecision.active;
    out.screen.strategies = displayDecision.strategies;
    out.screen.virtualDisplayDriver = virtualDisplayDriver_;
    out.screen.hdrMode = configuredHdrMode();
    out.screen.hdr10Supported = hdr10Supported_;
    out.screen.matchClientMode = configuredMatchClientMode();
    out.screen.refreshMultiplier = configuredRefreshMultiplier();
    out.screen.blankPhysicalSupported = blankPhysicalSupported_;
    out.screen.blankPhysicalEnabled = configuredBlankPhysicalMonitors();
    out.screen.encoderName = encoderName_;
    out.screen.softwareEncoder = softwareEncoder_;
    out.screen.displays = displays_;
    const size_t encCount = std::min<size_t>(hostScreen_.encoderCount, hostScreen_.encoders.size());
    out.screen.encoders.assign(hostScreen_.encoders.begin(),
                               hostScreen_.encoders.begin() +
                                   static_cast<std::ptrdiff_t>(encCount));
    uint32_t encMaxW = 0U;
    uint32_t encMaxH = 0U;
    for (const HostEncoder& enc : out.screen.encoders) {
        encMaxW = std::max(encMaxW, enc.maxWidth);
        encMaxH = std::max(encMaxH, enc.maxHeight);
    }
    if (virtualDisplayDriver_.installed &&
        virtualDisplayDriver_.id != VirtualDisplayDriverId::None) {
        out.screen.virtualDisplayMaxWidth =
            encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : uint32_t{7680U};
        out.screen.virtualDisplayMaxHeight =
            encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U) : uint32_t{4320U};
        out.screen.virtualDisplayMaxRefreshHz = virtualDisplayDriver_.maxRefreshHz;
    }
    uint32_t physMaxHz = physicalScreenRefreshHz_;
    for (const DisplayDescriptor& disp : displays_) {
        if (!disp.isVirtual) physMaxHz = std::max(physMaxHz, disp.refreshHz);
    }
    out.screen.physicalMaxRefreshHz = physMaxHz;
    out.screen.liveReconfigureSupported = true;

    out.sound.strategyConfigured = soundDecision.configured;
    out.sound.strategyActive = soundDecision.active;
    out.sound.strategies = soundDecision.strategies;
    out.sound.periodMs = soundDecision.periodMs;
    return out;
}

void ScreenService::change(const std::function<ScreenEffects()>& make) {
    bool moved = false;
    bool work = false;
    std::function<void()> onChange;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const uint32_t before = epoch_.current();
        const ScreenEffects effects = make();
        applyLocked(effects);
        moved = epoch_.current() != before;
        work = moved || !effects.empty();
        if (moved) onChange = changeCallback_;
    }
    if (work) wake_->notify();
    if (moved) {
        sessions_.notifyScreenEpochMoved();
        if (onChange) onChange();
    }
}

void ScreenService::setChangeCallback(std::function<void()> callback) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    changeCallback_ = std::move(callback);
}

void ScreenService::notifyChanged() {
    std::function<void()> onChange;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        onChange = changeCallback_;
    }
    if (onChange) onChange();
}

DeviceRef ScreenService::refOfLocked(const std::string& deviceId) {
    Device& device = devices_[deviceId];
    if (device.ref == 0) device.ref = nextDevice_++;
    return device.ref;
}

ScreenService::Device* ScreenService::deviceOfLocked(DeviceRef ref) {
    const auto it = std::find_if(devices_.begin(), devices_.end(),
                                 [ref](const auto& entry) { return entry.second.ref == ref; });
    return it == devices_.end() ? nullptr : &it->second;
}

const std::string* ScreenService::idOfLocked(DeviceRef ref) const {
    const auto it = std::find_if(devices_.begin(), devices_.end(),
                                 [ref](const auto& entry) { return entry.second.ref == ref; });
    return it == devices_.end() ? nullptr : &it->first;
}

uint32_t ScreenService::freshStreamIdLocked() const {
    uint32_t id = 0;
    while (id == 0 || lanes_.find(id) != nullptr || streams_.contains(id)) {
        id = nativeStreamId(randombytes_random());
    }
    return id;
}

bool ScreenService::hasRoomLocked() const { return lanesUp_ && lanes_.liveCount() < MAX_LANES; }

bool ScreenService::hasActiveVideoDisplayOverrideLocked() const {
    for (const auto& [sid, stream] : streams_) {
        (void)sid;
        if (stream.params.video.has_value() && stream.quickSettings.displayStrategy.has_value()) {
            return true;
        }
    }
    return false;
}

void ScreenService::applyLocked(const ScreenEffects& effects) {
    for (const ScreenEffect& effect : effects) {
        switch (effect.kind) {
        case ScreenEffectKind::MakeStream:
            makeStreamLocked(effect);
            break;
        case ScreenEffectKind::EndStream:
            lanes_.end(effect.stream, effect.reason);
            streams_.erase(effect.stream);
            {
                const DeleteStreamOutcome del =
                    registry_.deleteStream(0U, DeviceRole::Admin, effect.stream, effect.reason);
                if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
                    pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
                }
            }
            if (!hasActiveVideoDisplayOverrideLocked() && director_.hostScreen() != hostScreen_) {
                director_.updateHostScreenInPlace(hostScreen_);
            }
            note(LogLevel::INFO, "Stream " + std::to_string(effect.stream) +
                                     " ended: " + endReasonName(effect.reason));
            break;
        case ScreenEffectKind::SetSound:
            lanes_.setSound(effect.stream, effect.sound);
            streams_[effect.stream].params = effect.params;
            break;
        case ScreenEffectKind::SetPicture:
            streams_[effect.stream].params = effect.params;
            if (!effect.params.video.has_value()) {
                streams_[effect.stream].quickSettings.displayStrategy.reset();
            }
            if (!hasActiveVideoDisplayOverrideLocked() && director_.hostScreen() != hostScreen_) {
                director_.updateHostScreenInPlace(hostScreen_);
            }
            break;
        case ScreenEffectKind::UpdatePicture:
            streams_[effect.stream].params = effect.params;
            streams_[effect.stream].quickSettings = effect.quickSettings;
            if (!hasActiveVideoDisplayOverrideLocked() && director_.hostScreen() != hostScreen_) {
                director_.updateHostScreenInPlace(hostScreen_);
            }
            break;
        case ScreenEffectKind::StartApp:
        case ScreenEffectKind::BringAppForward:
        case ScreenEffectKind::AskAppToClose:
        case ScreenEffectKind::CancelAppStart:
        case ScreenEffectKind::StartCast:
        case ScreenEffectKind::SetCastSound:
        case ScreenEffectKind::StopCast: {
            countCastLocked(effect.kind);
            Job job;
            job.jobKind = Job::Kind::DirectorEffect;
            job.kind = effect.kind;
            job.app = effect.app;
            job.appId = apps_.entry(effect.app).id;
            job.cast = effect.cast;
            job.sound = effect.sound;
            job.force = effect.force;
            job.reason = effect.reason;
            job.castPlay = castPlay_;
            job.overlay = castOverlay_;
            job.captureStrategy = captureStrategy_;
            if (effect.kind == ScreenEffectKind::StartCast) {
                const ScreenView cur = director_.view(0);
                if (cur.app && *cur.app != DESKTOP_APP) {
                    const FoundApp& entry = apps_.entry(*cur.app);
                    cast::LaunchAppInfo info;
                    info.title = entry.name;
                    job.launchApp = std::move(info);
                }
            } else if (effect.kind == ScreenEffectKind::StartApp && director_.view(0).cast != 0 &&
                       effect.app != DESKTOP_APP) {
                Job prep;
                prep.jobKind = Job::Kind::PrepareCastApp;
                prep.cast = director_.view(0).cast;
                const FoundApp& entry = apps_.entry(effect.app);
                prep.launchApp = cast::LaunchAppInfo{entry.name, {}, {}, {}};
                jobs_.push_back(std::move(prep));
            }
            jobs_.push_back(std::move(job));
            break;
        }
        }
    }
}

void ScreenService::countCastLocked(ScreenEffectKind effect) {
    if (effect == ScreenEffectKind::StopCast) {
        castPlay_ = 0;
        castOverlay_ = cast::StreamOverlayMode::Off;
    }
    if (effect != ScreenEffectKind::StartCast) return;
    castPlay_ = ++castPlays_;
    castPicture_.reset();
    castFailure_.reset();
}

void ScreenService::makeStreamLocked(const ScreenEffect& effect) {
    Stream& stream = streams_[effect.stream];
    stream.device = effect.device;
    stream.params = effect.params;
    stream.quickSettings = effect.quickSettings;
    randombytes_buf(stream.salt.data(), stream.salt.size());
    const Device* device = deviceOfLocked(effect.device);
    if (device == nullptr) return; // a device that asked has a record until it is unpaired
    stream.viewerTag = viewerTag(effect.viewerSalt);
    const auto key = [&](MediaDirection direction) {
        return deriveMediaKey(device->pairingKey, stream.salt, effect.viewerSalt, direction,
                              effect.stream);
    };
    LaneSetup setup;
    setup.streamId = effect.stream;
    setup.cipher = effect.params.cipher;
    setup.hostToClient = key(MediaDirection::HostToClient);
    setup.clientToHost = key(MediaDirection::ClientToHost);
    setup.viewer = {device->ipv4, effect.params.viewerPort};
    setup.wireless = effect.params.reportEveryFrames > 1;
    setup.sound = effect.params.audioChannels != 0;
    setup.silence = waits_.silence;
    const bool opened = lanes_.open(setup) != nullptr;
    sodium_memzero(setup.hostToClient.data(), setup.hostToClient.size());
    sodium_memzero(setup.clientToHost.data(), setup.clientToHost.size());
    // Without a lane the stream is one nobody can open; watch() ends it.
    note(opened ? LogLevel::INFO : LogLevel::WARN,
         "Stream " + std::to_string(effect.stream) + (opened ? " offered" : " found no room"));
}

// ---- what the routes ask ------------------------------------------------------------

std::vector<ShownApp> ScreenService::shownAppsLocked(const ScreenView& view) const {
    std::vector<ShownApp> out;
    for (const AppRef app : apps_.shown()) {
        ShownApp shown{apps_.entry(app), view.closing[app], view.closeState[app]};
        shown.app.running = view.apps[app].running;
        out.push_back(std::move(shown));
    }
    return out;
}

ScreenDocument ScreenService::view(const std::string& deviceId) {
    // B-2 lock-law fix: read all config-backed settings BEFORE acquiring mutex_
    // (screen.state) so screen.state -> config.snapshot never nests.
    const SessionModeKind settingsSessionMode =
        settings_.sessionMode ? settings_.sessionMode() : SessionModeKind::Auto;
    const OnGameExit settingsOnGameExit =
        settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    ScreenDocument out;
    // A device that only reads needs no record.
    const auto known = devices_.find(deviceId);
    out.view = director_.view(known != devices_.end() ? known->second.ref : 0);
    out.apps = shownAppsLocked(out.view);
    if (out.view.app) out.app = apps_.entry(*out.view.app);
    if (out.view.ended && out.view.ended->app) {
        out.endedApp = apps_.entry(*out.view.ended->app).id;
    }
    const auto cast = castKnown_.find(out.view.cast);
    if (cast != castKnown_.end()) out.cast = cast->second;
    if (out.view.stream) {
        const Stream& stream = streams_[out.view.stream->id];
        out.salt = stream.salt;
        out.viewerTag = stream.viewerTag;
        out.port = lanes_.port();
        if (out.view.stream->params.video) out.captureStrategy = captureStrategy_;
        const SoundStrategy activeSoundStrat =
            effectiveSoundStrategyForLocked(stream.quickSettings.soundStrategy);
        out.soundStrategyActive = activeSoundStrat;

        StreamTelemetry tel;
        if (stream.params.video) {
            tel.codec = stream.params.video->codec;
            tel.hdr10 = stream.params.video->hdr10;
            tel.displayMode = stream.params.video->displayMode;
        }
        tel.strategyActive = displayDecision_.active;
        tel.soundStrategyActive = activeSoundStrat;
        tel.encoderName = encoderName_;
        tel.softwareEncoder = softwareEncoder_;
        if (const ScreenLane* lane = lanes_.find(out.view.stream->id)) {
            const uint64_t laneUs = lane->clockUs(Clock::now());
            tel.captureUs = lane->status.captureUs.load(std::memory_order_relaxed);
            tel.encodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            tel.hostQueueUs = lane->status.hostQueueUs.load(std::memory_order_relaxed);
            tel.networkRttUs = lane->status.roundTripUs.load(std::memory_order_relaxed);
            tel.clientDecodeUs = lane->status.clientDecodeUs.load(std::memory_order_relaxed);
            tel.clientPipelineUs = lane->status.clientPipelineUs.load(std::memory_order_relaxed);
            tel.fps = lane->status.sentFrames.inLastSecond(laneUs);
            tel.bitrateBps = lane->status.sentFrames.bitsInLastSecond(laneUs);
            tel.targetBitrateBps = lane->status.bitsPerSecond.load(std::memory_order_relaxed);
            if (lane->status.lossMeasured.load(std::memory_order_relaxed)) {
                tel.lossPerMillion = lane->status.lossPerMillion.load(std::memory_order_relaxed);
            }
        }
        out.telemetry = std::move(tel);
    }
    out.sessionMode = resolveActiveSessionModeLocked(out.view, settingsSessionMode);
    out.onGameExit = onGameExitOverride_.value_or(settingsOnGameExit);
    out.cursorSeparate = out.view.stream && out.view.stream->params.video &&
                         out.view.stream->params.video->cursorChannel;
    out.refreshMultiplier = configuredRefreshMultiplier();
    out.hdrMode = configuredHdrMode();
    const DeviceRef callerRef = known != devices_.end() ? known->second.ref : 0U;
    // Client GET /api/screen must never disclose peer deviceIds, peer names, or peer stream IDs
    // (peer-privacy invariant). Scope multiStream strictly to the caller's own streams here;
    // full Admin rosters are served via GET /api/screen/streams and loopback admin GET /api/screen.
    out.callerIsAdmin = false;
    out.multiStream = registry_.snapshotFor(callerRef, DeviceRole::Guest);
    return out;
}

ScreenService::LibraryDocument ScreenService::library() {
    LibraryDocument doc;
    // Read catalogVersion outside screen.state so screen.state and library.cache
    // are never nested in either order.
    doc.catalogVersion = ports_.apps.catalogVersion();
    const std::lock_guard<TrackedMutex> lock(mutex_);
    doc.epoch = epoch_.current();
    if (!libraryApps_.empty()) {
        doc.apps = libraryApps_;
        // Overlay live running status from AppTable onto the cached library snapshot.
        for (FoundApp& app : doc.apps) {
            if (const std::optional<AppRef> ref = apps_.find(app.id)) {
                app.running = apps_.entry(*ref).running;
            }
        }
    } else {
        for (const AppRef ref : apps_.shown()) doc.apps.push_back(apps_.entry(ref));
    }
    return doc;
}

ArtLookupResult ScreenService::lookupArt(std::string_view appId, AppArtVariant variant,
                                         std::string_view ifNoneMatch, bool allowFallback) {
    // Strictly off onPort() and off screen.state so concurrent HTTP artwork fetches
    // can never race with ScreenWorker on onPortSince_ or trigger false watchdog faults.
    return ports_.apps.lookupArt(std::string(appId), appArtVariantName(variant), ifNoneMatch,
                                 allowFallback);
}

uint64_t ScreenService::catalogVersion() const { return ports_.apps.catalogVersion(); }

std::optional<AppArtFile> ScreenService::appArt(const std::string& appId,
                                                std::string_view variant) {
    ArtLookupResult res = lookupArt(appId, parseAppArtVariant(variant), {});
    if (res.status == ArtLookupStatus::Found && res.file && !res.file->bytes.empty()) {
        return std::move(res.file);
    }
    return std::nullopt;
}

ScreenPut ScreenService::resolveLocked(const ScreenRequest& request) const {
    ScreenPut write;
    if (request.app) write.app = apps_.find(*request.app).value_or(UNLISTED_APP);
    write.video = request.video;
    for (const auto& [ref, device] : castKnown_) {
        if (device.target == request.castTarget) write.cast = ref;
    }
    write.audio = request.audio;
    write.keep = request.keep;
    write.viewer = request.viewer;
    write.quickSettings = request.quickSettings;
    return write;
}

ScreenAnswer ScreenService::put(const ScreenCaller& caller, const ScreenRequest& request) {
    const uint64_t grant = sessions_.screenGrantOf(caller.deviceId);
    if (grant == 0) return ScreenAnswer::NotGranted;
    const bool mayMakeStream = request.viewer || request.video == PictureTarget::Self ||
                               request.audio == SoundTarget::Self;
    const auto giveUpAt = Clock::now() + ROOM_WAIT;
    PutResult result = PutResult::Ok;
    bool written = false;
    bool soundIsBack = false;
    const auto write = [&]() -> ScreenEffects {
        // Streams that are saying END hold their places for a moment.
        if (mayMakeStream && !hasRoomLocked()) return {};
        written = true;
        bool metaMoved = false;
        if (request.sessionMode && sessionModeOverride_ != request.sessionMode) {
            sessionModeOverride_ = request.sessionMode;
            metaMoved = true;
        }
        if (request.onGameExit && onGameExitOverride_ != request.onGameExit) {
            onGameExitOverride_ = request.onGameExit;
            director_.setOnGameExit(*request.onGameExit);
            metaMoved = true;
        }
        // Promote a library app into the top MAX_APPS slots on demand when the
        // client launches an app discovered via GET /api/screen/library.
        if (request.app && !apps_.find(*request.app)) {
            const auto libIt =
                std::find_if(libraryApps_.begin(), libraryApps_.end(),
                             [&](const FoundApp& a) { return a.id == *request.app; });
            if (libIt != libraryApps_.end()) {
                pinnedAppId_ = libIt->id;
                std::vector<FoundApp> promoted;
                promoted.reserve(MAX_APPS);
                promoted.push_back(*libIt);
                for (const AppRef existing : apps_.shown()) {
                    const FoundApp& e = apps_.entry(existing);
                    if (e.id != libIt->id && e.id != DESKTOP_APP_ID) promoted.push_back(e);
                }
                (void)apps_.update(promoted, [this](AppRef app) { return director_.names(app); });
                (void)director_.setApps(apps_.presences(), apps_.revision());
            }
        }
        const DeviceRef ref = refOfLocked(caller.deviceId);
        Device& device = devices_[caller.deviceId];
        device.name = caller.name;
        device.pairingKey = caller.pairingKey;
        device.ipv4 = caller.ipv4;

        // Synchronize ScreenDirector's effective HostScreen envelope before put() so
        // displayStrategy quickSettings renegotiate in place on the same streamId AND a
        // new viewer / takeover / stream without a displayStrategy override never inherits
        // a prior viewer's PhysicalMirror clamp.
        const HostScreen prevDirectorHost = director_.hostScreen();
        bool updatedDirectorHost = false;
        if (request.quickSettings && request.quickSettings->displayStrategy) {
            const DisplayStrategy targetStrategy =
                effectiveDisplayStrategyForLocked(request.quickSettings->displayStrategy);
            const HostScreen targetHost = effectiveHostScreenForLocked(targetStrategy);
            if (targetHost != prevDirectorHost) {
                director_.updateHostScreenInPlace(targetHost);
                updatedDirectorHost = true;
            }
        } else {
            const uint32_t callerSid = director_.activeStreamOf(ref);
            const bool negotiatingVideo =
                request.viewer.has_value() || request.video == PictureTarget::Self;
            const bool resetToDefault = !hasActiveVideoDisplayOverrideLocked() ||
                                        request.viewer.has_value() ||
                                        (callerSid == 0U && negotiatingVideo);
            if (resetToDefault && prevDirectorHost != hostScreen_) {
                director_.updateHostScreenInPlace(hostScreen_);
                updatedDirectorHost = true;
            }
        }

        const ScreenPut resolvedPut = resolveLocked(request);
        const ScreenDirector::PutOutcome outcome =
            director_.put(ref, resolvedPut, freshStreamIdLocked(), nowUs());
        result = outcome.result;
        if (result == PutResult::Ok) {
            device.grant = grant;
            // Fast Path 1: propagate live bitrate cap (including 0 -> Auto) and pacing mode
            // directly onto the active LanePicture lock-free atomics with zero restart.
            if (const uint32_t sid = director_.activeStreamOf(ref); sid != 0U) {
                const QuickSettings activeQs =
                    director_.streamQuickSettings(sid).value_or(QuickSettings{});
                if (const auto it = streams_.find(sid); it != streams_.end()) {
                    if (it->second.quickSettings.soundStrategy != activeQs.soundStrategy) {
                        metaMoved = true;
                    }
                    it->second.quickSettings = activeQs;
                }
                lanes_.setPictureRateTuning(sid, userCapBpsFor(activeQs.maxBitrateKbps),
                                            activeQs.pacingMode.value_or(PacingMode::Balanced));
                // Mirror legacy stream into StreamRegistry so GET /api/screen/streams &
                // Dashboard multi-stream roster stay consistent without evicting v8 siblings.
                const CreateStreamOutcome upserted = registry_.upsertLegacyStream(
                    ref, caller.deviceId, caller.name, DeviceRole::Admin, resolvedPut, false, sid,
                    nowUs());
                for (const uint64_t leaseId : upserted.releasedVirtualLeases) {
                    if (leaseId != 0ULL) pendingVirtualLeaseReleases_.push_back(leaseId);
                }
            } else if (request.video == PictureTarget::None && request.audio == SoundTarget::None) {
                for (const DeleteStreamOutcome& del :
                     registry_.endDeviceStreams(ref, EndReason::Stopped)) {
                    if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
                        pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
                    }
                }
            }
            if (metaMoved) epoch_.move();
            // It tries again, whatever it was that failed.
            if (outcome.asksForSound &&
                soundFailure_.exchange(SoundReason::None, std::memory_order_seq_cst) !=
                    SoundReason::None) {
                soundUnavailable_.clear();
                soundIsBack = true;
            }
        } else if (updatedDirectorHost) {
            director_.updateHostScreenInPlace(prevDirectorHost);
        }
        return outcome.effects;
    };
    change(write);
    while (!written) {
        if (Clock::now() >= giveUpAt) return ScreenAnswer::NotReady;
        std::this_thread::sleep_for(ROOM_LOOK_EVERY);
        change(write);
    }
    // The session may have ended between the first look and the write, and whoever
    // ended it found no stream to stop. A refused write leaves nothing on a TV
    // either, whoever ended the session.
    if (!sessions_.holdsScreenGrant(caller.deviceId)) {
        const bool sentToTv = request.video == PictureTarget::Cast;
        onSessionsEnded({{caller.deviceId, grant}},
                        sentToTv ? SessionEnding::Kicked : SessionEnding::Closed);
        return ScreenAnswer::NotGranted;
    }
    if (soundIsBack) sessions_.notifyScreenPolicyChanged();
    switch (result) {
    case PutResult::Ok:
        break;
    case PutResult::UnknownApp:
        return ScreenAnswer::UnknownApp;
    case PutResult::UnknownTarget:
        return ScreenAnswer::UnknownTarget;
    case PutResult::ViewerNeeded:
        return ScreenAnswer::ViewerNeeded;
    case PutResult::NothingPlayable:
        return ScreenAnswer::NothingPlayable;
    }
    return ScreenAnswer::Ok;
}

CloseResult ScreenService::closeApp(const std::string& deviceId, const std::string& appId,
                                    bool force) {
    if (isAppIdDenylisted(appId)) return CloseResult::NotClosable;
    CloseResult result = CloseResult::Ok;
    change([&]() -> ScreenEffects {
        const std::optional<AppRef> found = apps_.find(appId);
        if (found) {
            const FoundApp& entry = apps_.entry(*found);
            if (*found == DESKTOP_APP || !entry.closable || isAppIdDenylisted(entry.id) ||
                isProcessNameDenylisted(entry.name)) {
                result = CloseResult::NotClosable;
                return {};
            }
        }
        // One with no record never viewed, so it has no ending to leave out.
        const auto known = devices_.find(deviceId);
        const DeviceRef caller = known != devices_.end() ? known->second.ref : 0;
        const auto outcome = director_.closeApp(caller, found, nowUs(), force);
        result = outcome.result;
        return outcome.effects;
    });
    return result;
}

bool ScreenService::setCastOverlay(cast::StreamOverlayMode overlay) {
    bool appliedToCast = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        castOverlay_ = overlay;
        const CastRef cast = director_.view(0).cast;
        if (cast != 0) {
            Job job;
            job.jobKind = Job::Kind::SetCastOverlay;
            job.cast = cast;
            job.overlay = overlay;
            jobs_.push_back(std::move(job));
            appliedToCast = true;
        }
    }
    if (appliedToCast) wake_->notify();
    return appliedToCast;
}

bool ScreenService::startCastAdmin(const std::string& targetId, bool sound,
                                   cast::StreamOverlayMode overlay) {
    bool ok = false;
    change([&]() -> ScreenEffects {
        CastRef targetRef = 0;
        for (const auto& [ref, dev] : castKnown_) {
            if (dev.target == targetId) {
                targetRef = ref;
                break;
            }
        }
        if (targetRef == 0) return {};
        castOverlay_ = overlay;
        const DeviceRef adminRef = refOfLocked("host-admin");
        devices_["host-admin"].name = "This PC";
        ScreenPut req;
        req.video = PictureTarget::Cast;
        req.cast = targetRef;
        req.audio = sound ? SoundTarget::Picture : SoundTarget::None;
        const ScreenDirector::PutOutcome outcome =
            director_.put(adminRef, req, freshStreamIdLocked(), nowUs());
        ok = (outcome.result == PutResult::Ok);
        return outcome.effects;
    });
    return ok;
}

bool ScreenService::sendCastNotice(const std::string& kind, const std::string& text,
                                   uint32_t durationMs) {
    bool queued = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const CastRef cast = director_.view(0).cast;
        if (cast != 0) {
            Job job;
            job.jobKind = Job::Kind::SendCastNotice;
            job.cast = cast;
            job.noticeKind = kind;
            job.noticeText = text;
            job.noticeDurationMs = durationMs;
            jobs_.push_back(std::move(job));
            queued = true;
        }
    }
    if (queued) wake_->notify();
    return queued;
}

void ScreenService::stopShowing() {
    bool hasExt = false;
    change([this, &hasExt] {
        hasExt = externalMedia_.has_value();
        const StreamRegistrySnapshot snap = registry_.adminSnapshot();
        for (const StreamEntry& s : snap.streams) {
            const DeleteStreamOutcome del =
                registry_.deleteStream(0U, DeviceRole::Admin, s.streamId, EndReason::Stopped);
            if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
                pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
            }
            if (s.transport == StreamTransport::NativeUdp) {
                lanes_.end(s.streamId, EndReason::Stopped);
                streams_.erase(s.streamId);
            }
        }
        return director_.stopEverywhere(EndReason::Stopped);
    });
    if (hasExt) {
        stopExternalRequested_.store(true, std::memory_order_release);
        wake_->notify();
    }
}

void ScreenService::CursorLaneFanout::onCursor(const CursorUpdate& update) noexcept {
    ScreenLane* const lane = target_.load(std::memory_order_acquire);
    if (lane == nullptr) return;
    const size_t totalBytes = update.shapeChanged ? update.rgbaShape.size() : 0U;
    const uint16_t chunkCount =
        totalBytes == 0U
            ? 1U
            : static_cast<uint16_t>((totalBytes + CursorPacket::MAX_SHAPE_CHUNK_BYTES - 1U) /
                                    CursorPacket::MAX_SHAPE_CHUNK_BYTES);
    bool pushed = false;
    for (uint16_t idx = 0U; idx < chunkCount; ++idx) {
        CursorPacket* cell = lane->cursor.claim();
        if (cell == nullptr) break;
        cell->header = {};
        cell->header.shapeGen = static_cast<uint16_t>(update.seq);
        cell->header.flags =
            static_cast<uint8_t>((update.visible ? CURSOR_FLAG_VISIBLE : 0U) |
                                 (update.shapeChanged ? CURSOR_FLAG_HAS_SHAPE : 0U));
        cell->header.x = update.x;
        cell->header.y = update.y;
        cell->header.width = update.width;
        cell->header.height = update.height;
        cell->header.hotspotX = update.hotspotX;
        cell->header.hotspotY = update.hotspotY;
        cell->header.chunkIdx = static_cast<uint8_t>(idx);
        cell->header.chunkTotal = static_cast<uint8_t>(chunkCount);
        if (totalBytes > 0U) {
            const size_t off = size_t{idx} * CursorPacket::MAX_SHAPE_CHUNK_BYTES;
            const size_t len =
                std::min<size_t>(totalBytes - off, CursorPacket::MAX_SHAPE_CHUNK_BYTES);
            std::copy_n(update.rgbaShape.data() + off, len, cell->shapeBytes.data());
            cell->shapeSize = static_cast<uint16_t>(len);
        } else {
            cell->shapeSize = 0U;
        }
        lane->cursor.publish();
        pushed = true;
    }
    if (pushed && wake_.wake != nullptr) wake_.wake(wake_.target);
}

ScreenOverview ScreenService::restorePhysicalDisplays() {
    if (!worker_.joinable()) {
        std::string err;
        (void)ports_.picture.restorePhysicalDisplays();
        (void)topologyPort().restorePhysicalMonitors(err);
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            blankConfirm_.cancel();
            physicalMonitorsBlanked_ = topologyPort().physicalMonitorsBlanked();
        }
        notifyChanged();
        return overview();
    }
    uint64_t targetGen = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        targetGen = restoreDisplaysDoneGen_ + 1U;
    }
    restoreDisplaysRequested_.store(true, std::memory_order_release);
    wake_->notify();
    {
        std::unique_lock<TrackedMutex> lock(mutex_);
        restoreDisplaysCv_.wait_for(
            lock, 5s, [this, targetGen] { return restoreDisplaysDoneGen_ >= targetGen; });
    }
    return overview();
}

void ScreenService::restorePhysicalDisplaysAsync() noexcept {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blankConfirm_.cancel();
    }
    restoreDisplaysRequested_.store(true, std::memory_order_release);
    wake_->notify();
}

void ScreenService::convergeRestoreDisplays() {
    if (!restoreDisplaysRequested_.exchange(false, std::memory_order_acq_rel)) return;
    std::string err;
    const bool picRestored = onPort([this] { return ports_.picture.restorePhysicalDisplays(); });
    const bool topoRestored =
        onPort([this, &err] { return topologyPort().restorePhysicalMonitors(err); });
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blankConfirm_.cancel();
        physicalMonitorsBlanked_ = topologyPort().physicalMonitorsBlanked();
        ++restoreDisplaysDoneGen_;
    }
    restoreDisplaysCv_.notify_all();
    if (!picRestored || !topoRestored) {
        note(LogLevel::WARN, "Physical display restore reported an issue: " + err);
    } else {
        note(LogLevel::INFO, "Physical displays restored");
    }
    notifyChanged();
}

ScreenOverview ScreenService::beginBlankMonitorsConfirmation() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blankConfirm_.beginPending(steadyNowMs());
    }
    wake_->notify();
    notifyChanged();
    return overview();
}

ScreenOverview ScreenService::confirmBlankMonitors() {
    bool confirmed = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        confirmed = blankConfirm_.confirm(steadyNowMs());
    }
    if (confirmed) note(LogLevel::INFO, "Physical monitor blanking confirmed");
    notifyChanged();
    return overview();
}

void ScreenService::tickBlankConfirm() {
    bool rolledBack = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        rolledBack = blankConfirm_.tick(steadyNowMs());
    }
    if (!rolledBack) return;
    note(LogLevel::WARN,
         "Physical monitor blanking was not confirmed within the timeout; restoring displays");
    std::string err;
    onPort([this] { return ports_.picture.restorePhysicalDisplays(); });
    onPort([this, &err] { return topologyPort().restorePhysicalMonitors(err); });
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        physicalMonitorsBlanked_ = topologyPort().physicalMonitorsBlanked();
    }
    if (settings_.onBlankMonitorsRolledBack) settings_.onBlankMonitorsRolledBack();
    configChanged_.store(true, std::memory_order_seq_cst);
    notifyChanged();
}

CastSearch ScreenService::castTargets(uint32_t askerIpv4) {
    if (!ports_.cast.supported() || !mediaSupport().screenSupported) return {};
    CastSearch out;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        castAsked_ = true;
        out = castSearch_;
    }
    wake_->notify();
    out.searching = !out.blocked;
    out.found = withoutAsker(std::move(out.found), askerIpv4);

    // Enrich Cast targets with Native Dish TV deduplication metadata using live
    // sessions + paired TV devices (never acquiring screen.state across sessions_).
    const SessionService::ConnectionsSnapshot snap = sessions_.getConnectionsSnapshot();
    const std::vector<PairedDevice> paired =
        settings_.pairedDevices ? settings_.pairedDevices() : std::vector<PairedDevice>{};
    const auto classifyCastTier = [](const std::string& model) -> std::string {
        std::string lower = model;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower.find("google tv") != std::string::npos ||
            lower.find("android tv") != std::string::npos ||
            lower.find("shield") != std::string::npos ||
            lower.find("bravia") != std::string::npos ||
            lower.find("chromecast hd") != std::string::npos) {
            return "android-tv";
        }
        if (lower.find("audio") != std::string::npos ||
            lower.find("nest mini") != std::string::npos ||
            lower.find("home mini") != std::string::npos) {
            return "audio-only";
        }
        return "cast-os";
    };

    for (CastDevice& dev : out.found) {
        dev.capabilityTier = classifyCastTier(dev.model);
        dev.nativeDish.reset();
        for (const SessionService::ConnectionSnapshot& conn : snap.connections) {
            const std::optional<uint32_t> connIp = parseIpv4Nbo(conn.clientIP);
            if (!connIp) continue;
            if (std::find(dev.addresses.begin(), dev.addresses.end(), *connIp) ==
                dev.addresses.end()) {
                continue;
            }
            CastNativeMatch match;
            match.deviceId = conn.deviceId;
            match.name = conn.deviceName;
            match.online = true;
            for (const PairedDevice& pd : paired) {
                if (pd.id == conn.deviceId) {
                    match.platform = pd.platform;
                    if (!pd.name.empty()) match.name = pd.name;
                    break;
                }
            }
            dev.nativeDish = std::move(match);
            break;
        }
        if (!dev.nativeDish) {
            for (const PairedDevice& pd : paired) {
                const std::optional<uint32_t> lastIp = parseIpv4Nbo(pd.lastIP);
                if (!lastIp) continue;
                if (std::find(dev.addresses.begin(), dev.addresses.end(), *lastIp) ==
                    dev.addresses.end()) {
                    continue;
                }
                CastNativeMatch match;
                match.deviceId = pd.id;
                match.name = pd.name;
                match.online = false;
                match.platform = pd.platform;
                dev.nativeDish = std::move(match);
                break;
            }
        }
    }
    return out;
}

size_t ScreenService::streamCount() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return streams_.size();
}

bool ScreenService::hasActiveMedia() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return !streams_.empty() || externalMedia_.has_value();
}

ScreenOverview::Spot ScreenService::spotLocked(const Place& place, DeviceRef castSender) const {
    ScreenOverview::Spot out;
    out.on = place.kind;
    if (place.kind == Place::Kind::None) return out;
    const bool isCast = place.kind == Place::Kind::Cast;
    if (const std::string* id = idOfLocked(isCast ? castSender : place.ref)) {
        out.deviceId = *id;
        out.name = devices_.at(*id).name;
    }
    if (!isCast) return out;
    const auto tv = castKnown_.find(place.ref);
    out.name = tv != castKnown_.end() ? tv->second.name : std::string();
    return out;
}

ScreenOverview ScreenService::overview() {
    ScreenOverview out;
    out.allowed = settings_.allowed();
    out.support = mediaSupport();
    out.portInSettings = settings_.port();
    const auto orFailure = [](const auto& says, const auto& failure) {
        const auto reason = says.load(std::memory_order_seq_cst);
        return reason != decltype(reason){} ? reason : failure.load(std::memory_order_seq_cst);
    };
    const LaneTrouble now = trouble();
    const std::string physDisplayId = configuredPhysicalDisplayId();
    const std::lock_guard<TrackedMutex> lock(mutex_);
    out.reason = lineReason(orFailure(pictureReason_, pictureFailure_), now);
    out.soundReason = lineReason(orFailure(soundReason_, soundFailure_), now);
    out.screen = hostScreen_;
    out.encoder = encoderName_;
    out.captureStrategy = captureStrategy_;
    out.softwareEncoder = softwareEncoder_;
    out.fedoraStockMesa = fedoraStockMesa_;
    out.canChooseScreen = canChooseScreen_;
    out.unavailable = unavailable_;
    out.soundUnavailable = soundUnavailable_;
    out.soundOutput = soundOutput_;
    DisplayStrategyDecision displayDecision{};
    SoundStrategyDecision soundDecision{};
    recomputeStrategyDecisionsLocked(displayDecision, soundDecision);
    out.displayStrategyConfigured = displayDecision.configured;
    out.displayStrategyActive = displayDecision.active;
    out.strategies = displayDecision.strategies;
    out.virtualDisplayDriver = virtualDisplayDriver_;
    out.matchClientMode = configuredMatchClientMode();
    out.refreshMultiplier = configuredRefreshMultiplier();
    out.blankPhysicalSupported = blankPhysicalSupported_;
    out.blankPhysicalEnabled = configuredBlankPhysicalMonitors();
    out.physicalMonitorsBlanked =
        physicalMonitorsBlanked_ || topologyPort().physicalMonitorsBlanked();
    const int64_t nowMs = steadyNowMs();
    out.blankConfirmPending = blankConfirm_.pending();
    out.blankConfirmRemainingMs = blankConfirm_.remainingMs(nowMs);
    out.hdrMode = configuredHdrMode();
    out.hdr10Supported = hdr10Supported_;
    out.physicalDisplayId = physDisplayId;
    out.displays = displays_;
    out.soundStrategyConfigured = soundDecision.configured;
    out.soundStrategyActive = soundDecision.active;
    out.soundStrategies = soundDecision.strategies;
    out.soundFallbackFromMuteGuard = soundDecision.fallbackFromMuteGuard;
    out.soundPeriodMs = soundDecision.periodMs;
    out.sendBufferBytes = sendBufferBytes();
    out.port = lanes_.port();
    const ScreenView state = director_.view(0);
    out.apps = shownAppsLocked(state);
    if (state.app) out.app = apps_.entry(*state.app);
    out.appStarting = state.appStarting;
    const ScreenPlaces places = director_.places();
    out.picture = spotLocked(places.picture, places.castSender);
    out.sound = spotLocked(places.sound, places.castSender);
    out.soundRoute = state.soundRoute;
    for (const auto& [id, stream] : streams_) {
        ScreenOverview::Viewer viewer;
        const ScreenOverview::Spot device = spotLocked({Place::Kind::Device, stream.device}, 0);
        viewer.deviceId = device.deviceId;
        viewer.name = device.name;
        viewer.stream = id;
        viewer.params = stream.params;
        if (const ScreenLane* lane = lanes_.find(id)) {
            viewer.opened = lane->status.opened.load(std::memory_order_relaxed);
            viewer.bitsPerSecond = lane->status.bitsPerSecond.load(std::memory_order_relaxed);
            viewer.roundTripUs = lane->status.roundTripUs.load(std::memory_order_relaxed);
            if (lane->status.lossMeasured.load(std::memory_order_relaxed)) {
                viewer.lossPerMillion = lane->status.lossPerMillion.load(std::memory_order_relaxed);
            }
            viewer.framesSent = lane->status.framesSent.load(std::memory_order_relaxed);
            viewer.bytesSent = lane->status.bytesSent.load(std::memory_order_relaxed);
            viewer.captureUs = lane->status.captureUs.load(std::memory_order_relaxed);
            viewer.encodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            viewer.hostQueueUs = lane->status.hostQueueUs.load(std::memory_order_relaxed);
            viewer.clientDecodeUs = lane->status.clientDecodeUs.load(std::memory_order_relaxed);
            viewer.clientPipelineUs = lane->status.clientPipelineUs.load(std::memory_order_relaxed);
            const uint64_t laneUs = lane->clockUs(std::chrono::steady_clock::now());
            viewer.sentFps = lane->status.sentFrames.inLastSecond(laneUs);
            viewer.sentBitsPerSecond = lane->status.sentFrames.bitsInLastSecond(laneUs);
            viewer.orderedFps = lane->status.orderedFps.load(std::memory_order_relaxed);
            if (stream.params.video) {
                viewer.orderedFps = std::min(viewer.orderedFps, stream.params.video->fps);
            }
            viewer.behind = lane->status.behind.load(std::memory_order_relaxed);
        }
        viewer.strategyActive = displayDecision.active;
        viewer.soundStrategyActive =
            effectiveSoundStrategyForLocked(stream.quickSettings.soundStrategy);
        out.viewers.push_back(std::move(viewer));
    }
    const auto cast = castKnown_.find(state.cast);
    if (cast != castKnown_.end()) {
        out.cast = cast->second;
        CastPicture pic = castPicture_.value_or(CastPicture{});
        if (const CastLane* lane = lanes_.cast()) {
            CastSenderFigures sender;
            const uint64_t laneUs = lane->clockUs(std::chrono::steady_clock::now());
            sender.bitsPerSecond = lane->status.bitsPerSecond.load(std::memory_order_relaxed);
            sender.sentBitsPerSecond = lane->status.sentFrames.bitsInLastSecond(laneUs);
            sender.roundTripUs = lane->status.roundTripUs.load(std::memory_order_relaxed);
            if (lane->status.lossMeasured.load(std::memory_order_relaxed)) {
                sender.lossPerMillion = lane->status.lossPerMillion.load(std::memory_order_relaxed);
            }
            sender.framesSent = lane->status.framesSent.load(std::memory_order_relaxed);
            sender.bytesSent = lane->status.bytesSent.load(std::memory_order_relaxed);
            sender.captureUs = lane->status.captureUs.load(std::memory_order_relaxed);
            sender.encodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            sender.hostQueueUs = lane->status.hostQueueUs.load(std::memory_order_relaxed);
            sender.hdr10 = lane->status.hdr10.load(std::memory_order_relaxed);
            sender.sentFps = lane->status.sentFrames.inLastSecond(laneUs);
            sender.orderedFps = lane->status.orderedFps.load(std::memory_order_relaxed);
            sender.behind = lane->status.behind.load(std::memory_order_relaxed);
            pic.sender = sender;
        }
        out.castPicture = std::move(pic);
    }
    out.castDevices = castSearch_;
    if (Clock::now() - castFailedAt_ < waits_.castFailureStays) out.castFailure = castFailure_;
    out.multiStream = registry_.adminSnapshot();
    return out;
}

ScreenOverview ScreenService::chooseScreen() {
    std::shared_future<void> answer;
    if (worker_.joinable()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!consent_) {
            consent_ = std::make_shared<std::promise<void>>();
            consentAnswer_ = consent_->get_future().share();
        }
        answer = consentAnswer_;
    }
    if (!answer.valid()) return overview();
    wake_->notify();
    answer.wait_for(waits_.consentAnswersWithin);
    return overview();
}

ScreenCheck ScreenService::check() {
    std::shared_future<ScreenCheck> answer;
    if (worker_.joinable()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!check_) {
            check_ = std::make_shared<std::promise<ScreenCheck>>();
            checkAnswer_ = check_->get_future().share();
        }
        answer = checkAnswer_;
    }
    ScreenCheck out;
    if (!answer.valid()) {
        const PictureReason why = pictureReason_.load(std::memory_order_seq_cst);
        const std::lock_guard<TrackedMutex> lock(mutex_);
        out.fail(stepOf(why), reasonName(why), unavailable_);
        return out;
    }
    wake_->notify();
    const auto started = Clock::now();
    const auto consentGiveUpAt = started + waits_.consentAnswersWithin;
    auto giveUpAt = started + waits_.checkAnswersWithin;
    while (answer.wait_for(CHECK_LOOK_EVERY) != std::future_status::ready) {
        const auto now = Clock::now();
        if (waitingForConsent_.load(std::memory_order_seq_cst)) {
            giveUpAt = now + waits_.checkAnswersWithin;
            if (now < consentGiveUpAt) continue;
        } else if (!aCallHangs() && now < giveUpAt) {
            continue;
        }
        const CheckStep step = checkStep_.load(std::memory_order_seq_cst);
        out.fail(step == CheckStep::None ? CheckStep::Capture : step, NOT_RESPONDING);
        return out;
    }
    return answer.get();
}

// ---- what the sessions tell ----------------------------------------------------------

ScreenEffects ScreenService::endSessionLocked(const EndedSession& session, SessionEnding how) {
    const auto known = devices_.find(session.deviceId);
    if (known == devices_.end()) return {};
    // The news can come after the device opened another session and viewed again: what
    // it has now is that one's.
    if (known->second.grant > session.grant) return {};
    const DeviceRef ref = known->second.ref;

    const EndReason regReason =
        how == SessionEnding::Shutdown ? EndReason::Shutdown : EndReason::SessionClosed;
    // End every Protocol v8 stream owned by this disconnecting/kicked/unpaired device and
    // queue any virtual display leases whose refcount hit 0 for teardown on ScreenWorker.
    std::vector<uint32_t> ownedV8Ids;
    for (const StreamEntry& s : registry_.adminSnapshot().streams) {
        if (s.ownerDevice == ref) ownedV8Ids.push_back(s.streamId);
    }
    const std::vector<DeleteStreamOutcome> endedV8 = registry_.endDeviceStreams(ref, regReason);
    for (const uint32_t sid : ownedV8Ids) {
        if (streams_.contains(sid)) {
            lanes_.end(sid, regReason);
            streams_.erase(sid);
        }
    }
    for (const DeleteStreamOutcome& del : endedV8) {
        if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
            pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
        }
    }

    switch (how) {
    case SessionEnding::Shutdown:
        return director_.sessionEnded(ref, EndReason::Shutdown);
    case SessionEnding::Closed:
    case SessionEnding::TimedOut:
        break;
    case SessionEnding::Kicked:
        return director_.deviceRemoved(ref);
    case SessionEnding::Unpaired: {
        const ScreenEffects effects = director_.deviceRemoved(ref);
        director_.forgetDevice(ref);
        sodium_memzero(known->second.pairingKey.data(), known->second.pairingKey.size());
        devices_.erase(known);
        return effects;
    }
    }
    return director_.sessionEnded(ref, EndReason::SessionClosed);
}

void ScreenService::onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) {
    for (const EndedSession& session : ended) {
        change([&] { return endSessionLocked(session, how); });
    }
}

void ScreenService::onScreenGrantLost(const EndedSession& session) {
    onSessionsEnded({session}, SessionEnding::Closed);
}

void ScreenService::onScreenPolicyChanged() {
    if (!settings_.allowed()) {
        change([this] { return director_.stopEverywhere(EndReason::DisabledByHost); });
    } else if (!mediaSupport().screenAvailable) {
        change([this] { return director_.stopEverywhere(EndReason::EncoderFailed); });
    }
    wake_->notify(); // the lane opens or closes, whether or not a stream was live
}

void ScreenService::settingsChanged() {
    configChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

// ---- external media sinks & attachment (opt-in GameStream host) ------------------------

void ScreenService::ExternalPictureSink::reset(IExternalMediaSink* sink, uint64_t targetBps,
                                               uint32_t fps, uint32_t maxBytes) noexcept {
    targetBps_.store(std::max<uint64_t>(targetBps, 500'000ULL), std::memory_order_release);
    fps_.store(std::max<uint32_t>(fps, 1U), std::memory_order_release);
    maxBytes_.store(std::max<uint32_t>(maxBytes, 65536U), std::memory_order_release);
    wantKeyframe_.store(true, std::memory_order_release);
    wantRepair_.store(false, std::memory_order_release);
    repairRefFrame_.store(0U, std::memory_order_release);
    nextFrame_.store(1U, std::memory_order_release);
    lastFrame_.store(0U, std::memory_order_release);
    framesSent_.store(0U, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    sink_.store(sink, std::memory_order_seq_cst);
}

void ScreenService::ExternalPictureSink::reconfigure(uint64_t targetBps, uint32_t fps,
                                                     uint32_t maxBytes) noexcept {
    targetBps_.store(std::max<uint64_t>(targetBps, 500'000ULL), std::memory_order_release);
    fps_.store(std::max<uint32_t>(fps, 1U), std::memory_order_release);
    maxBytes_.store(std::max<uint32_t>(maxBytes, 65536U), std::memory_order_release);
    wantKeyframe_.store(true, std::memory_order_release);
    wantRepair_.store(false, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
}

void ScreenService::ExternalPictureSink::detachSink() noexcept {
    sink_.store(nullptr, std::memory_order_seq_cst);
    while (inFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
}

void ScreenService::ExternalPictureSink::requestKeyframe() noexcept {
    wantKeyframe_.store(true, std::memory_order_release);
}

void ScreenService::ExternalPictureSink::requestRepair(uint32_t refFrame) noexcept {
    repairRefFrame_.store(refFrame, std::memory_order_relaxed);
    wantRepair_.store(true, std::memory_order_release);
}

void ScreenService::ExternalPictureSink::setTargetBitrateBps(uint64_t bps) noexcept {
    targetBps_.store(std::clamp<uint64_t>(bps, 500'000ULL, 250'000'000ULL),
                     std::memory_order_release);
}

std::optional<PictureOrder> ScreenService::ExternalPictureSink::takeOrder(bool fresh) noexcept {
    const uint64_t bps = targetBps_.load(std::memory_order_acquire);
    const uint32_t fps = fps_.load(std::memory_order_acquire);
    const uint32_t maxBytes = maxBytes_.load(std::memory_order_acquire);
    const uint32_t targetBytes = static_cast<uint32_t>(
        std::min<uint64_t>(bps / 8ULL / std::max<uint32_t>(fps, 1U), uint64_t{maxBytes}));

    if (wantKeyframe_.exchange(false, std::memory_order_acq_rel)) {
        PictureOrder order;
        order.kind = PictureOrderKind::Keyframe;
        order.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
        order.refFrame = 0U;
        order.bitsPerSecond = bps;
        order.targetBytes = targetBytes;
        order.maxBytes = maxBytes;
        return order;
    }
    if (wantRepair_.exchange(false, std::memory_order_acq_rel)) {
        const uint32_t ref = repairRefFrame_.load(std::memory_order_relaxed);
        PictureOrder order;
        order.kind = ref != 0U ? PictureOrderKind::Repair : PictureOrderKind::Keyframe;
        order.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
        order.refFrame = ref;
        order.bitsPerSecond = bps;
        order.targetBytes = targetBytes;
        order.maxBytes = maxBytes;
        return order;
    }
    if (!fresh) return std::nullopt;
    PictureOrder order;
    order.kind = PictureOrderKind::Next;
    order.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
    order.refFrame = lastFrame_.load(std::memory_order_relaxed);
    order.bitsPerSecond = bps;
    order.targetBytes = targetBytes;
    order.maxBytes = maxBytes;
    return order;
}

void ScreenService::ExternalPictureSink::onPicture(const EncodedPicture& picture) noexcept {
    lastFrame_.store(picture.frame, std::memory_order_relaxed);
    inFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (IExternalMediaSink* const s = sink_.load(std::memory_order_seq_cst); s != nullptr) {
        framesSent_.fetch_add(1U, std::memory_order_relaxed);
        s->onExternalVideoFrame(picture);
    }
    inFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

void ScreenService::ExternalPictureSink::onCannot() noexcept {
    wantKeyframe_.store(true, std::memory_order_release);
}

void ScreenService::ExternalPictureSink::onFailed(PictureStage, int64_t) noexcept {
    failed_.store(true, std::memory_order_release);
}

void ScreenService::ExternalSoundSink::reset(IExternalMediaSink* sink, uint8_t channels) noexcept {
    channels_.store((channels == 6U || channels == 8U) ? channels : uint8_t{2U},
                    std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    sink_.store(sink, std::memory_order_seq_cst);
}

void ScreenService::ExternalSoundSink::detachSink() noexcept {
    sink_.store(nullptr, std::memory_order_seq_cst);
    while (inFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
}

void ScreenService::ExternalSoundSink::onSound(PcSoundBlock block,
                                               std::chrono::steady_clock::time_point) noexcept {
    inFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (IExternalMediaSink* const s = sink_.load(std::memory_order_seq_cst); s != nullptr) {
        const uint8_t ch = channels_.load(std::memory_order_acquire);
        if (ch == 2U) {
            s->onExternalAudioPcm5ms(block.data(), block.size());
        } else {
            // Upmix stereo capture into Vorbis 5.1 [FL, FC, FR, RL, RR, LFE] or
            // 7.1 [FL, FC, FR, SL, SR, RL, RR, LFE] layout with zero allocations.
            const size_t total = PC_SOUND_BLOCK_FRAMES * size_t{ch};
            std::fill_n(upmixBuf_.begin(), total, 0.0F);
            for (size_t i = 0; i < PC_SOUND_BLOCK_FRAMES; ++i) {
                upmixBuf_[i * ch + 0U] = block[i * 2U + 0U]; // FL
                upmixBuf_[i * ch + 2U] = block[i * 2U + 1U]; // FR
            }
            s->onExternalAudioPcm5ms(upmixBuf_.data(), total);
        }
    }
    inFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

void ScreenService::ExternalSoundSink::onSoundFailed(int64_t) noexcept {
    failed_.store(true, std::memory_order_release);
}

void ScreenService::launchExternalApp(const std::string& appId) {
    if (appId.empty() || appId == DESKTOP_APP_ID) return;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        Job job;
        job.jobKind = Job::Kind::DirectorEffect;
        job.kind = ScreenEffectKind::StartApp;
        job.app = DESKTOP_APP;
        job.appId = appId;
        jobs_.push_back(std::move(job));
    }
    wake_->notify();
}

bool ScreenService::startExternalMedia(const ExternalMediaRequest& req, IExternalMediaSink* sink) {
    if (sink == nullptr) return false;
    const std::string physDisplayId = configuredPhysicalDisplayId();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        ++externalGen_;
        externalMedia_ = ActiveExternalMedia{req, sink};
        (void)registry_.unregisterExternalPeer(GAMESTREAM_ATTACHMENT_ID, EndReason::Restarted);
        (void)registry_.registerExternalPeer(GAMESTREAM_ATTACHMENT_ID, "gamestream",
                                             "Moonlight / GameStream", physDisplayId, req.video,
                                             req.audioChannels > 0U, nowUs());
        if (req.launchApp && !req.appId.empty() && req.appId != DESKTOP_APP_ID) {
            Job job;
            job.jobKind = Job::Kind::DirectorEffect;
            job.kind = ScreenEffectKind::StartApp;
            job.app = DESKTOP_APP;
            job.appId = req.appId;
            jobs_.push_back(std::move(job));
        }
    }
    wake_->notify();
    notifyChanged();
    return true;
}

bool ScreenService::updateExternalMedia(const ExternalMediaRequest& req) {
    bool needsImmediateKeyframe = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!externalMedia_) return false;
        const ExternalMediaRequest& prev = externalMedia_->req;
        needsImmediateKeyframe = (prev.video == req.video && prev.hdrMode == req.hdrMode &&
                                  prev.displayStrategy == req.displayStrategy &&
                                  prev.matchClientMode == req.matchClientMode &&
                                  prev.refreshMultiplier == req.refreshMultiplier);
        externalMedia_->req = req;
    }
    externalPictureSink_.setTargetBitrateBps(req.initialBitrateBps);
    if (needsImmediateKeyframe) {
        externalPictureSink_.requestKeyframe();
        ports_.picture.orderChanged();
    }
    wake_->notify();
    return true;
}

void ScreenService::stopExternalMedia() {
    externalPictureSink_.detachSink();
    externalSoundSink_.detachSink();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        ++externalGen_;
        externalMedia_.reset();
        (void)registry_.unregisterExternalPeer(GAMESTREAM_ATTACHMENT_ID, EndReason::Stopped);
    }
    if (worker_.joinable()) {
        wake_->notify();
        std::unique_lock<TrackedMutex> lock(mutex_);
        externalStopCv_.wait_for(
            lock, 2s, [this] { return !externalPictureActive_ && !externalSoundActive_; });
    }
    notifyChanged();
}

void ScreenService::setExternalStopCallback(std::function<void()> cb) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    externalStopCallback_ = std::move(cb);
}

CreateStreamOutcome ScreenService::createStreamV8(const ScreenCaller& caller, DeviceRole role,
                                                  const CreateStreamRequest& req,
                                                  StreamEntry* outStream, StreamSalt* outSalt,
                                                  ViewerTag* outViewerTag, uint16_t* outPort) {
    CreateStreamOutcome outcome;
    std::string syncDeviceId;
    bool syncInteractive = false;
    bool syncGamepad = false;
    uint32_t syncDisplayKey = 0U;
    std::string startCastTarget;
    bool startCastSound = true;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const DeviceRef ref = refOfLocked(caller.deviceId);
        Device& dev = devices_[caller.deviceId];
        dev.name = caller.name;
        dev.pairingKey = caller.pairingKey;
        dev.ipv4 = caller.ipv4;

        CreateStreamRequest resolvedReq = req;
        // Resolve optional "app" launch target (promoting from libraryApps_ if needed).
        if (!resolvedReq.appId.empty()) {
            std::optional<AppRef> appRef = apps_.find(resolvedReq.appId);
            if (!appRef) {
                const auto libIt =
                    std::find_if(libraryApps_.begin(), libraryApps_.end(),
                                 [&](const FoundApp& a) { return a.id == resolvedReq.appId; });
                if (libIt != libraryApps_.end()) {
                    pinnedAppId_ = libIt->id;
                    std::vector<FoundApp> promoted;
                    promoted.reserve(MAX_APPS);
                    promoted.push_back(*libIt);
                    for (const AppRef existing : apps_.shown()) {
                        const FoundApp& e = apps_.entry(existing);
                        if (e.id != libIt->id && e.id != DESKTOP_APP_ID) promoted.push_back(e);
                    }
                    (void)apps_.update(promoted, [this](AppRef a) { return director_.names(a); });
                    (void)director_.setApps(apps_.presences(), apps_.revision());
                    appRef = apps_.find(resolvedReq.appId);
                }
            }
            if (!appRef) {
                outcome.error = RegistryError::UnknownApp;
                return outcome;
            }
            resolvedReq.app = appRef;
        }

        // Resolve optional Cast target ("cast:<id>").
        if (!resolvedReq.castTarget.empty()) {
            CastRef matched = 0U;
            for (const auto& [cref, cdev] : castKnown_) {
                if (cdev.target == resolvedReq.castTarget) {
                    matched = cref;
                    break;
                }
            }
            if (matched == 0U) {
                outcome.error = RegistryError::UnknownTarget;
                return outcome;
            }
            resolvedReq.castRef = matched;
            resolvedReq.transport = StreamTransport::CastWebRtc;
        }

        const uint32_t freshId = freshStreamIdLocked();
        outcome = registry_.createStream(ref, caller.deviceId, caller.name, role, resolvedReq,
                                         freshId, nowUs());
        if (outcome.error == RegistryError::None) {
            for (const uint32_t evicted : outcome.evictedStreams) {
                lanes_.end(evicted, EndReason::TakenOver);
                streams_.erase(evicted);
            }
            for (const uint64_t leaseId : outcome.releasedVirtualLeases) {
                pendingVirtualLeaseReleases_.push_back(leaseId);
            }
            if (resolvedReq.app && *resolvedReq.app != DESKTOP_APP &&
                !apps_.entry(*resolvedReq.app).running) {
                Job job;
                job.jobKind = Job::Kind::DirectorEffect;
                job.kind = ScreenEffectKind::StartApp;
                job.app = *resolvedReq.app;
                job.appId = apps_.entry(*resolvedReq.app).id;
                jobs_.push_back(std::move(job));
            }
            if (outcome.needsVirtualDisplayCreate) {
                VirtualDisplayAcquireSpec vspec;
                vspec.mode.width = resolvedReq.virtualWidth;
                vspec.mode.height = resolvedReq.virtualHeight;
                vspec.mode.virtualRefreshHz = resolvedReq.virtualRefreshHz;
                vspec.mode.hdr10 = resolvedReq.virtualHdr10;
                vspec.hdr10 = resolvedReq.virtualHdr10;
                vspec.wideColor = resolvedReq.virtualHdr10;
                vspec.clientIdentitySlot = deriveClientIdentitySlot("satellite", caller.deviceId);
                vspec.label = caller.name;
                pendingVirtualAcquires_.push_back(
                    PendingVirtualAcquire{outcome.streamId, outcome.displaySourceId, vspec});
            }
            if (const StreamEntry* entry = registry_.findStream(outcome.streamId)) {
                if (outStream != nullptr) *outStream = *entry;
                syncDeviceId = caller.deviceId;
                syncInteractive =
                    entry->inputPolicy.allowPointer || entry->inputPolicy.allowKeyboard;
                syncGamepad = entry->inputPolicy.allowGamepad;
                syncDisplayKey = entry->displayKey;

                if (entry->transport == StreamTransport::CastWebRtc && entry->castRef != 0U) {
                    startCastTarget = resolvedReq.castTarget;
                    startCastSound = entry->hasAudio;
                } else if (entry->transport == StreamTransport::NativeUdp) {
                    Stream st;
                    st.device = ref;
                    st.params = entry->params;
                    st.quickSettings = entry->quickSettings;
                    randombytes_buf(st.salt.data(), st.salt.size());
                    st.viewerTag = viewerTag(entry->baseViewer.salt);
                    if (outSalt != nullptr) *outSalt = st.salt;
                    if (outViewerTag != nullptr) *outViewerTag = st.viewerTag;
                    if (outPort != nullptr) *outPort = lanes_.port();

                    LaneSetup setup;
                    setup.streamId = entry->streamId;
                    setup.cipher = entry->params.cipher;
                    setup.hostToClient =
                        deriveMediaKey(caller.pairingKey, st.salt, entry->baseViewer.salt,
                                       MediaDirection::HostToClient, entry->streamId);
                    setup.clientToHost =
                        deriveMediaKey(caller.pairingKey, st.salt, entry->baseViewer.salt,
                                       MediaDirection::ClientToHost, entry->streamId);
                    setup.viewer = {caller.ipv4, entry->params.viewerPort};
                    setup.wireless = entry->params.reportEveryFrames > 1U;
                    setup.sound = entry->params.audioChannels != 0U;
                    setup.silence = waits_.silence;
                    (void)lanes_.open(setup);
                    sodium_memzero(setup.hostToClient.data(), setup.hostToClient.size());
                    sodium_memzero(setup.clientToHost.data(), setup.clientToHost.size());
                    lanes_.setPictureRateTuning(
                        entry->streamId, userCapBpsFor(entry->quickSettings.maxBitrateKbps),
                        entry->quickSettings.pacingMode.value_or(PacingMode::Balanced));
                    streams_[entry->streamId] = st;
                }
            }
        }
    }
    if (outcome.error == RegistryError::None) {
        if (!startCastTarget.empty()) {
            (void)startCastAdmin(startCastTarget, startCastSound, cast::StreamOverlayMode::Intro);
        }
        if (!syncDeviceId.empty()) {
            sessions_.setSessionInputPolicy(syncDeviceId, syncInteractive, syncGamepad,
                                            syncDisplayKey);
        }
        sessions_.notifyScreenEpochMoved();
        wake_->notify();
        notifyChanged();
    }
    return outcome;
}

PatchStreamOutcome ScreenService::patchStreamV8(const std::string& callerDeviceId, DeviceRole role,
                                                uint32_t streamId, const PatchStreamRequest& patch,
                                                StreamEntry* outStream) {
    PatchStreamOutcome outcome;
    std::string syncDeviceId;
    bool syncInteractive = false;
    bool syncGamepad = false;
    uint32_t syncDisplayKey = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef = devIt != devices_.end() ? devIt->second.ref : 0U;
        outcome = registry_.patchStream(callerRef, role, streamId, patch);
        if (outcome.error == RegistryError::None) {
            if (const StreamEntry* entry = registry_.findStream(streamId)) {
                if (outStream != nullptr) *outStream = *entry;
                syncDeviceId = entry->ownerDeviceId;
                syncInteractive =
                    entry->inputPolicy.allowPointer || entry->inputPolicy.allowKeyboard;
                syncGamepad = entry->inputPolicy.allowGamepad;
                syncDisplayKey = entry->displayKey;
                if (auto sit = streams_.find(streamId); sit != streams_.end()) {
                    sit->second.params = entry->params;
                    sit->second.quickSettings = entry->quickSettings;
                    lanes_.setPictureRateTuning(
                        streamId, userCapBpsFor(entry->quickSettings.maxBitrateKbps),
                        entry->quickSettings.pacingMode.value_or(PacingMode::Balanced));
                    lanes_.setSound(streamId, entry->hasAudio);
                }
            }
        }
    }
    if (outcome.error == RegistryError::None) {
        if (!syncDeviceId.empty()) {
            sessions_.setSessionInputPolicy(syncDeviceId, syncInteractive, syncGamepad,
                                            syncDisplayKey);
        }
        sessions_.notifyScreenEpochMoved();
        wake_->notify();
        notifyChanged();
    }
    return outcome;
}

DeleteStreamOutcome ScreenService::deleteStreamV8(const std::string& callerDeviceId,
                                                  DeviceRole role, uint32_t streamId,
                                                  bool /*stopApp*/) {
    DeleteStreamOutcome outcome;
    bool triggerExternalStop = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef =
            callerDeviceId.empty() ? 0U : (devIt != devices_.end() ? devIt->second.ref : 0U);
        CastRef castRefToStop = 0U;
        if (const StreamEntry* existing = registry_.findStream(streamId)) {
            castRefToStop = existing->castRef;
        }
        outcome = registry_.deleteStream(callerRef, role, streamId, EndReason::Stopped);
        if (outcome.error == RegistryError::None) {
            if (outcome.releaseVirtualDisplay && outcome.releasedVirtualLeaseId != 0ULL) {
                pendingVirtualLeaseReleases_.push_back(outcome.releasedVirtualLeaseId);
            }
            if (outcome.transport == StreamTransport::GameStream ||
                streamId == GAMESTREAM_ATTACHMENT_ID) {
                triggerExternalStop = true;
            } else if (outcome.transport == StreamTransport::CastWebRtc) {
                if (castRefToStop != 0U) pendingCastStop_ = castRefToStop;
            } else if (outcome.transport == StreamTransport::NativeUdp) {
                lanes_.end(streamId, EndReason::Stopped);
                streams_.erase(streamId);
            }
        }
    }
    if (outcome.error == RegistryError::None) {
        if (triggerExternalStop) {
            // Dispatch GameStream teardown onto ScreenWorker OFF screen.state (lock-law safe!).
            stopExternalRequested_.store(true, std::memory_order_release);
        }
        sessions_.notifyScreenEpochMoved();
        wake_->notify();
        notifyChanged();
    }
    return outcome;
}

RegistryError ScreenService::setStreamInputPolicy(const std::string& callerDeviceId,
                                                  DeviceRole role, uint32_t streamId,
                                                  InputControlMode mode) {
    RegistryError err = RegistryError::None;
    std::string targetDeviceId;
    bool interactive = false;
    bool gamepad = false;
    uint32_t displayKey = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef =
            callerDeviceId.empty() ? 0U : (devIt != devices_.end() ? devIt->second.ref : 0U);
        err = registry_.setInputPolicy(callerRef, role, streamId, mode);
        if (err == RegistryError::None) {
            if (const StreamEntry* entry = registry_.findStream(streamId)) {
                targetDeviceId = entry->ownerDeviceId;
                interactive = entry->inputPolicy.allowPointer || entry->inputPolicy.allowKeyboard;
                gamepad = entry->inputPolicy.allowGamepad;
                displayKey = entry->displayKey;
            }
        }
    }
    if (err == RegistryError::None) {
        if (!targetDeviceId.empty()) {
            sessions_.setSessionInputPolicy(targetDeviceId, interactive, gamepad, displayKey);
        }
        sessions_.notifyScreenEpochMoved();
        notifyChanged();
    }
    return err;
}

RegistryError ScreenService::setPanicMuteGuests(DeviceRole role, bool muted) {
    struct PolicyUpdate {
        std::string deviceId;
        bool interactive = false;
        bool gamepad = false;
        uint32_t displayKey = 0U;
    };
    std::vector<PolicyUpdate> updates;
    RegistryError err = RegistryError::None;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        err = registry_.setPanicMuteGuests(role, muted);
        if (err == RegistryError::None) {
            const StreamRegistrySnapshot snap = registry_.adminSnapshot();
            for (const StreamEntry& s : snap.streams) {
                if (s.ownerRole != DeviceRole::Guest || s.ownerDeviceId.empty()) continue;
                updates.push_back(PolicyUpdate{
                    s.ownerDeviceId,
                    s.inputPolicy.allowPointer || s.inputPolicy.allowKeyboard,
                    s.inputPolicy.allowGamepad,
                    s.displayKey,
                });
            }
        }
    }
    if (err == RegistryError::None) {
        for (const PolicyUpdate& u : updates) {
            sessions_.setSessionInputPolicy(u.deviceId, u.interactive, u.gamepad, u.displayKey);
        }
        sessions_.notifyScreenEpochMoved();
        notifyChanged();
    }
    return err;
}

StreamRegistrySnapshot ScreenService::registrySnapshot(const std::string& callerDeviceId,
                                                       DeviceRole role) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    const auto devIt = devices_.find(callerDeviceId);
    const DeviceRef callerRef = devIt != devices_.end() ? devIt->second.ref : 0U;
    return registry_.snapshotFor(callerRef, role);
}

StreamRegistrySnapshot ScreenService::adminRegistrySnapshot() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return registry_.adminSnapshot();
}

void ScreenService::setSessionModeFromClient(SessionModeKind mode) {
    // Lock-free on ThreadRole::Receive: ScreenWorker applies under screen.state.
    uint8_t code = 1U;
    if (mode == SessionModeKind::Game) {
        code = 2U;
    } else if (mode == SessionModeKind::Desktop) {
        code = 3U;
    }
    clientSessionModeRequested_.store(code, std::memory_order_release);
    wake_->notify();
}

void ScreenService::requestExternalKeyframe() noexcept {
    externalPictureSink_.requestKeyframe();
    ports_.picture.orderChanged();
}

void ScreenService::requestExternalRepair(uint32_t refFrame) noexcept {
    externalPictureSink_.requestRepair(refFrame);
    ports_.picture.orderChanged();
}

void ScreenService::setExternalTargetBitrateBps(uint64_t bps) noexcept {
    externalPictureSink_.setTargetBitrateBps(bps);
    ports_.picture.orderChanged();
}

// ---- what the Cast port tells --------------------------------------------------------

void ScreenService::endCast(const CastEnding& ending) {
    bool isThere = false; // the word about an earlier picture can come late
    change([&]() -> ScreenEffects {
        isThere = ending.play == castPlay_;
        if (!isThere) return {};
        castOverlay_ = cast::StreamOverlayMode::Off;
        castFailure_ = {castKnown_[ending.device].name, ending.reason, ending.trouble, ending.why};
        castFailedAt_ = Clock::now();
        return director_.castFailed(ending.device, ending.reason);
    });
    if (!isThere) return;
    // The operator's page names the TV; a log that is sent to somebody does not.
    const bool isProof = ending.trouble == cast::CastTrouble::NotProven;
    note(ending.reason == EndReason::Stopped ? LogLevel::INFO : LogLevel::WARN,
         (isProof ? "The Cast device did not prove that it is one: "
                  : "The picture on the Cast device ended: ") +
             ending.why);
}

// ---- the worker ------------------------------------------------------------------------

void ScreenService::run() {
    while (true) {
        const bool stopping = stopping_.load(std::memory_order_seq_cst);
        const bool needSupport = supportChanged_.exchange(false, std::memory_order_seq_cst);
        const bool needConfig = configChanged_.exchange(false, std::memory_order_seq_cst);
        if (needSupport || needConfig) refreshSupport();
        if (appsChanged_.exchange(false, std::memory_order_seq_cst)) refreshApps();
        tickBlankConfirm();
        convergeRestoreDisplays();
        if (const uint8_t reqMode =
                clientSessionModeRequested_.exchange(0U, std::memory_order_acq_rel);
            reqMode != 0U) {
            const SessionModeKind nextMode =
                reqMode == 2U ? SessionModeKind::Game
                              : (reqMode == 3U ? SessionModeKind::Desktop : SessionModeKind::Auto);
            bool moved = false;
            {
                const std::lock_guard<TrackedMutex> lock(mutex_);
                if (sessionModeOverride_ != nextMode) {
                    sessionModeOverride_ = nextMode;
                    epoch_.move();
                    moved = true;
                }
            }
            if (moved) {
                sessions_.notifyScreenEpochMoved();
                notifyChanged();
            }
        }
        if (stopExternalRequested_.exchange(false, std::memory_order_acq_rel)) {
            std::function<void()> stopExt;
            {
                const std::lock_guard<TrackedMutex> lock(mutex_);
                stopExt = externalStopCallback_;
            }
            if (stopExt) {
                stopExt();
            } else {
                stopExternalMedia();
            }
        }
        change([this] { return director_.tick(nowUs()); });
        runJobs();
        convergeCastMedia();
        convergeVirtualAcquires();
        convergePicture();
        convergeVirtualReleases();
        convergeSound();
        convergeKeepAwake();
        convergeCast();
        watch();
        collectClosed();
        tellDestinations();
        convergeLanes();
        answerConsent();
        answerCheck();
        if (stopping && !lanes_.running()) {
            detachMultiPictures();
            encodePool_.get().shutdownAll();
            convergeVirtualReleases();
            detachSound();
            return;
        }
        wake_->wait(nextLook());
    }
}

std::optional<ScreenService::Clock::time_point> ScreenService::nextLook() {
    const auto now = Clock::now();
    std::optional<Clock::time_point> next;
    const auto by = [&next](Clock::time_point at) { next = next ? std::min(*next, at) : at; };
    if (lanes_.retiredCount() != 0) by(now + RECLAIM_AGAIN_AFTER);
    if (bindAgainAt_) by(*bindAgainAt_);
    if (stopBy_) by(*stopBy_);
    if (activeCast_ && activeCast_->dtlsTimeoutAt) by(*activeCast_->dtlsTimeoutAt);
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (blankConfirm_.pending()) {
        const int64_t remain = blankConfirm_.remainingMs(steadyNowMs());
        by(now + std::chrono::milliseconds(std::max<int64_t>(remain, 1)));
    }
    if (lanes_.liveCount() != 0 || lanes_.hasCast() || !streams_.empty() ||
        externalMedia_.has_value()) {
        by(now + LOOK_EVERY);
    }
    if (const std::optional<uint64_t> due = director_.nextDueUs()) {
        by(startedAt_ + std::chrono::microseconds(*due));
    }
    return next;
}

ScreenService::HostSupport ScreenService::refreshSupport() {
    PictureSupport picture = onPort([this] { return ports_.picture.support(); });
    const SoundSupport sound = onPort([this] { return ports_.sound.support(); });
    VirtualDisplayDriverInfo probedDriver = onPort([this] {
        if (ports_.virtualDisplayPool != nullptr) return ports_.virtualDisplayPool->probeDriver();
        return vdisplayPort().probeDriver();
    });
    std::vector<DisplayDescriptor> probedDisplays =
        onPort([this] { return topologyPort().listDisplays(); });
    const bool topoBlankSupported = topologyPort().supportsBlankingPhysical();
    const bool topoBlanked = topologyPort().physicalMonitorsBlanked();
    const HostMediaSupport was = mediaSupport();
    const MediaFault pictureFault = faultOf(picture.reason);
    const MediaFault soundFault = faultOf(sound.reason);
    const bool ready = pictureFault == MediaFault::None;
    picture.screen.hasAes = aes256GcmAvailable();
    maxReferenceDistance_ = picture.maxReferenceDistance;
    if (picture.virtualDisplayDriver.id == VirtualDisplayDriverId::None &&
        probedDriver.id != VirtualDisplayDriverId::None) {
        picture.virtualDisplayDriver = std::move(probedDriver);
    }
    if (picture.displays.empty() && !probedDisplays.empty()) {
        picture.displays = std::move(probedDisplays);
    }
    if (pictureFault == MediaFault::BackendUnavailable) {
        note(LogLevel::WARN,
             "The screen cannot be shown now (" + std::to_string(picture.code) + ")");
    }
    if (soundFault == MediaFault::BackendUnavailable) {
        note(LogLevel::WARN,
             "The PC's sound cannot be taken now (" + std::to_string(sound.code) + ")");
    }
    change([&] { return director_.setHostSound(soundFault == MediaFault::None); });
    change([&]() -> ScreenEffects {
        // What failed before this changed may work now.
        const bool pictureChanged =
            pictureReason_.load(std::memory_order_seq_cst) != picture.reason;
        const bool soundChanged = soundReason_.load(std::memory_order_seq_cst) != sound.reason;
        if (pictureChanged) pictureFailure_.store(PictureReason::None, std::memory_order_seq_cst);
        if (soundChanged) soundFailure_.store(SoundReason::None, std::memory_order_seq_cst);
        // What made the last start fail says more than that one could be tried.
        if (!ready || pictureFailure_.load(std::memory_order_seq_cst) == PictureReason::None) {
            unavailable_ = picture.detail;
        }
        if (soundFault != MediaFault::None ||
            soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None) {
            soundUnavailable_ = sound.detail;
        }
        soundOutput_ = sound.outputName;
        encoderName_ = picture.encoderName;
        softwareEncoder_ = picture.softwareEncoder;
        fedoraStockMesa_ = picture.fedoraStockMesa;
        canChooseScreen_ = picture.canChooseScreen;
        virtualDisplayDriver_ = picture.virtualDisplayDriver;
        displays_ = picture.displays;
        hdr10Supported_ = picture.hdr10Supported || picture.screen.hdr10;
        blankPhysicalSupported_ = picture.blankPhysicalSupported || topoBlankSupported;
        physicalMonitorsBlanked_ = picture.physicalMonitorsBlanked || topoBlanked;
        soundVirtualSinkSupported_ = sound.virtualSinkSupported;
        soundVirtualSinkAvailable_ = sound.virtualSinkAvailable;
        soundMuteBreaksLoopback_ = sound.muteBreaksLoopback;
        soundPeriodMs_ = sound.periodMs > 0.0 ? sound.periodMs : 5.0;
        if (ready) {
            rawHostScreen_ = picture.screen;
            physicalScreenWidth_ = picture.screen.width;
            physicalScreenHeight_ = picture.screen.height;
            physicalScreenRefreshHz_ = picture.screen.refreshHz;
        }
        // Publish the reason atomics after all overview fields are updated under
        // mutex_ so callers polling mediaSupport() never observe a new reason
        // before soundOutput_, unavailable_, and soundUnavailable_ match.
        pictureReason_.store(picture.reason, std::memory_order_seq_cst);
        soundReason_.store(sound.reason, std::memory_order_seq_cst);
        recomputeStrategyDecisionsLocked(displayDecision_, soundDecision_);
        captureStrategy_ = (picture.captureStrategy == CaptureStrategy::Virtual ||
                            isVirtualDisplayStrategy(displayDecision_.active))
                               ? CaptureStrategy::Virtual
                               : CaptureStrategy::Mirror;
        if (!ready) return {};
        hostScreen_ = effectiveHostScreenForLocked(displayDecision_.active);
        // Preserve any active stream's client-requested displayStrategy override within
        // owner policy when support refreshes mid-stream.
        DisplayStrategy directorStrategy = displayDecision_.active;
        for (const auto& [id, stream] : streams_) {
            if (stream.params.video && stream.quickSettings.displayStrategy) {
                directorStrategy =
                    effectiveDisplayStrategyForLocked(stream.quickSettings.displayStrategy);
                break;
            }
        }
        const HostScreen directorHost = effectiveHostScreenForLocked(directorStrategy);
        StreamRegistryConfig regCfg = registry_.config();
        regCfg.virtualDisplayDriverAvailable = virtualDisplayDriver_.installed;
        if (ports_.virtualDisplayPool != nullptr) {
            regCfg.maxVirtualDisplays = ports_.virtualDisplayPool->maxDisplays();
        }
        registry_.setConfig(regCfg);
        registry_.setHostScreen(hostScreen_);
        registry_.setHostSoundAvailable(soundFault == MediaFault::None);
        registry_.syncPhysicalDisplays(displays_);
        return director_.setHostScreen(directorHost, freshStreamIdLocked());
    });
    if (ready && activeCast_) {
        if (const std::optional<VideoParams> next =
                cast::pickCastVideo(activeCast_->display, picture.screen)) {
            activeCast_->video = *next;
        } else {
            failCast(EndReason::EncoderFailed, "the host can no longer encode H.264 for Cast");
            dropActiveCastMedia(true);
        }
    }
    if (mediaSupport() != was) {
        sessions_.notifyScreenPolicyChanged();
        notifyChanged();
    }
    return {std::move(picture), sound};
}

void ScreenService::refreshApps() {
    if (settings_.discoverLocalGames) {
        onPort([this] { ports_.apps.setDiscoverLocalGames(settings_.discoverLocalGames()); });
    }
    std::vector<FoundApp> found = onPort([this] { return ports_.apps.list(); });
    std::vector<FoundApp> fullLib = onPort([this] { return ports_.apps.library(); });
    if (fullLib.empty()) fullLib = found;
    // Ensure desktop is always present first in fullLib for GET /api/screen/library.
    const bool hasDesktop = std::any_of(fullLib.begin(), fullLib.end(),
                                        [](const FoundApp& a) { return a.id == DESKTOP_APP_ID; });
    if (!hasDesktop) {
        FoundApp desktop;
        desktop.id = std::string(DESKTOP_APP_ID);
        desktop.kind = std::string(DESKTOP_APP_ID);
        desktop.name = "Desktop";
        desktop.running = true;
        desktop.source = "system";
        desktop.category = "desktop";
        desktop.closable = false;
        desktop.sessionModeHint = "desktop";
        desktop.sortTitle = "desktop";
        fullLib.insert(fullLib.begin(), std::move(desktop));
    }
    const OnGameExit settingsOnGameExit =
        settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
    size_t leftOut = 0;
    change([&] {
        libraryApps_ = fullLib;
        if (!pinnedAppId_.empty()) {
            const bool inFound = std::any_of(found.begin(), found.end(), [&](const FoundApp& a) {
                return a.id == pinnedAppId_;
            });
            if (!inFound) {
                const auto libIt =
                    std::find_if(libraryApps_.begin(), libraryApps_.end(),
                                 [&](const FoundApp& a) { return a.id == pinnedAppId_; });
                if (libIt != libraryApps_.end()) found.insert(found.begin(), *libIt);
            }
        }
        director_.setOnGameExit(onGameExitOverride_.value_or(settingsOnGameExit));
        if (waits_.launcherHandoffGrace.count() > 0) {
            director_.setExitGraceUs(static_cast<uint64_t>(waits_.launcherHandoffGrace.count()));
        }
        leftOut = apps_.update(found, [this](AppRef app) { return director_.names(app); });
        // Identify the primary launcher (Steam Big Picture or Playnite) for onGameExit="launcher".
        std::optional<AppRef> launcher;
        for (const AppRef ref : apps_.shown()) {
            const FoundApp& entry = apps_.entry(ref);
            if (entry.kind == "steamBigPicture" || entry.kind == "playnite") {
                launcher = ref;
                break;
            }
        }
        director_.setLauncherApp(launcher);
        return director_.setApps(apps_.presences(), apps_.revision());
    });
    if (leftOut != 0) {
        note(LogLevel::WARN, std::to_string(leftOut) + " apps found no place in a list of " +
                                 std::to_string(MAX_APPS));
    }
}

void ScreenService::runJobs() {
    std::vector<Job> jobs;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        jobs.swap(jobs_);
    }
    for (const Job& job : jobs) {
        if (job.jobKind == Job::Kind::SetCastOverlay) {
            onPort([&] { ports_.cast.setOverlay(job.cast, job.overlay); });
            continue;
        }
        if (job.jobKind == Job::Kind::PrepareCastApp && job.launchApp) {
            onPort([&] { ports_.cast.prepareApp(job.cast, *job.launchApp); });
            continue;
        }
        if (job.jobKind == Job::Kind::SendCastNotice) {
            onPort([&] {
                ports_.cast.sendNotice(job.cast, job.noticeKind, job.noticeText,
                                       job.noticeDurationMs);
            });
            continue;
        }
        switch (job.kind) {
        case ScreenEffectKind::StartApp: {
            const std::optional<int64_t> failed =
                onPort([&] { return ports_.apps.start(job.appId); });
            if (!failed) break;
            note(LogLevel::WARN, "An app could not be started (" + std::to_string(*failed) + ")");
            if (job.app != DESKTOP_APP) {
                change([&] { return director_.appStartFailed(job.app); });
            }
            break;
        }
        case ScreenEffectKind::BringAppForward:
            onPort([&] { ports_.apps.bringForward(job.appId); });
            break;
        case ScreenEffectKind::AskAppToClose: {
            const AppCloseAttempt attempt =
                onPort([&] { return ports_.apps.askToClose(job.appId, job.force); });
            if (attempt == AppCloseAttempt::Refused) {
                change([&] { return director_.appCloseRefused(job.app); });
            } else if (attempt == AppCloseAttempt::AlreadyStopped) {
                refreshApps();
            }
            break;
        }
        case ScreenEffectKind::CancelAppStart:
            onPort([&] { ports_.apps.cancelStart(job.appId, job.force); });
            break;
        case ScreenEffectKind::StartCast: {
            const bool hostSoundOk =
                soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
            onPort([&] {
                ports_.cast.startWith(job.cast, job.castPlay, job.sound, job.overlay,
                                      job.captureStrategy, hostSoundOk, job.launchApp);
            });
            break;
        }
        case ScreenEffectKind::SetCastSound:
            onPort([&] { ports_.cast.setSound(job.cast, job.sound); });
            break;
        case ScreenEffectKind::StopCast:
            if (activeCast_ && activeCast_->device == job.cast) dropActiveCastMedia(true);
            onPort([&] { ports_.cast.stop(job.cast, job.reason); });
            break;
        case ScreenEffectKind::MakeStream:
        case ScreenEffectKind::EndStream:
        case ScreenEffectKind::SetSound:
        case ScreenEffectKind::SetPicture:
        case ScreenEffectKind::UpdatePicture:
            break; // done where the state changed
        }
    }
}

// The lanes stop when nothing wants them any more, or for another port, which nothing that
// plays can follow: it ends, and says so on the old one. False while they are saying it.
bool ScreenService::leaveLanes(bool forAnotherPort) {
    if (!stopBy_) {
        if (forAnotherPort) {
            change([this] { return director_.stopEverywhere(EndReason::Stopped); });
        }
        stopBy_ = Clock::now() + LAST_WORDS;
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanesUp_ = false; // a write waits for them
        if (lanes_.liveCount() != 0 && Clock::now() < *stopBy_) return false;
    }
    detachPicture();
    detachSound();
    dropActiveCastMedia(true);
    lanes_.stop();
    toldDestinations_.clear(); // the next socket has been told nothing
    const std::lock_guard<TrackedMutex> lock(mutex_);
    lanes_.clear();
    stopBy_.reset();
    return true;
}

void ScreenService::convergeLanes() {
    const bool wanted = !stopping_.load(std::memory_order_seq_cst) && settings_.allowed() &&
                        pictureReason_.load(std::memory_order_seq_cst) == PictureReason::None;
    const uint16_t port = settings_.port();
    const bool moves = port != portAsked_;
    if (lanes_.running() && (!wanted || moves) && !leaveLanes(wanted)) return;
    if (!wanted) {
        bindAgainAt_.reset();
        portTaken_.store(false, std::memory_order_seq_cst);
        return;
    }
    stopBy_.reset();
    if (lanes_.running()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanesUp_ = true; // wanted again before they stopped
        return;
    }
    // Another port is tried at once: the wait is for the one that is taken.
    if (!moves && bindAgainAt_ && Clock::now() < *bindAgainAt_) return;
    std::string error;
    portAsked_ = port;
    if (lanes_.start(port, error)) {
        bindAgainAt_.reset();
        lastTurnAt_ = Clock::now();
        note(LogLevel::INFO, "Listening on UDP port " + std::to_string(lanes_.port()));
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanesUp_ = true;
    } else {
        bindAgainAt_ = Clock::now() + waits_.udpPortFrees;
        if (moves || !portTaken_.load(std::memory_order_seq_cst)) {
            note(LogLevel::ERR,
                 "UDP port " + std::to_string(port) + " cannot be opened for the screen: " + error);
        }
    }
    const bool taken = !lanes_.running();
    if (portTaken_.exchange(taken, std::memory_order_seq_cst) != taken) {
        sessions_.notifyScreenPolicyChanged();
    }
}

void ScreenService::dropActiveCastMedia(bool sendCloseNotify) {
    if (!activeCast_) return;
    if (sendCloseNotify && activeCast_->dtls) {
        activeCast_->dtls->shutdown();
        if (CastLane* lane = lanes_.cast()) {
            std::array<uint8_t, net::DtlsTransport::MAX_DATAGRAM_BYTES> out{};
            size_t n = 0;
            while ((n = activeCast_->dtls->pollOutgoing(out)) > 0) {
                DtlsDatagram* cell = lane->dtlsOutbound.claim();
                if (cell == nullptr) break;
                std::copy_n(out.begin(), n, cell->bytes.begin());
                cell->size = static_cast<uint16_t>(n);
                lane->dtlsOutbound.publish();
            }
            lanes_.wakeSender();
        }
    }
    if (picture_.stream == CAST_ATTACHMENT_ID) detachPicture();
    if (soundStream_ == CAST_ATTACHMENT_ID) detachSound();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanes_.dropCast();
    }
    activeCast_.reset();
    lastCastFigures_.reset();
}

void ScreenService::handleCastOffer(CastRef device, const cast::OfferedStream& offered) {
    dropActiveCastMedia(false);
    if (!lanes_.running()) convergeLanes();
    if (!lanes_.running()) {
        castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }

    HostScreen host{};
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        host = hostScreen_;
    }
    const std::optional<VideoParams> video = cast::pickCastVideo(offered.display, host);
    if (!video) {
        note(LogLevel::WARN, "Cast offer declined: host cannot encode H.264");
        castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }
    const std::optional<cast::ParsedSdpOffer> parsed = cast::parseOfferSdp(offered.offer.sdp);
    if (!parsed) {
        note(LogLevel::WARN, "Cast offer declined: unreadable or incompatible WebRTC SDP");
        castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }
    const std::optional<net::EphemeralDtlsIdentity> id = net::EphemeralDtlsIdentity::generate();
    if (!id) {
        castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }

    const std::string localUfrag = randomIceToken(8);
    const std::string localPwd = randomIceToken(24);
    const std::string cname = "satellite-" + randomIceToken(8);
    const uint32_t videoSsrc = randomNonZero32();
    const uint32_t audioSsrc = randomNonZero32();

    cast::SdpAnswerConfig answerConfig;
    answerConfig.localUfrag = localUfrag;
    answerConfig.localPwd = localPwd;
    answerConfig.localFingerprint = id->fingerprint;
    answerConfig.cname = cname;
    answerConfig.videoSsrc = videoSsrc;
    answerConfig.audioSsrc = audioSsrc;
    answerConfig.wantAudio = (offered.audioTrack || offered.sound) &&
                             soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
    answerConfig.enableDataChannel = true;
    answerConfig.port = lanes_.port();
    answerConfig.candidateIpv4s = {offered.ownAddress != 0 ? offered.ownAddress
                                                           : LOOPBACK_IPV4_NBO};
    const std::optional<cast::BuiltSdpAnswer> built = cast::buildAnswerSdp(*parsed, answerConfig);
    if (!built) {
        note(LogLevel::WARN, "Cast offer declined: no usable H.264/ICE/DTLS parameters");
        castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }
    auto dtls = net::DtlsTransport::createServer(*id, built->remoteFingerprint);
    if (!dtls) {
        castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }

    CastLaneSetup laneSetup;
    laneSetup.id = nextCastLaneId_++;
    laneSetup.localUfrag = localUfrag;
    laneSetup.localPwd = localPwd;
    laneSetup.remoteUfrag = built->remoteUfrag;
    laneSetup.videoPt = built->videoPayloadType;
    laneSetup.videoSsrc = videoSsrc;
    laneSetup.videoMid = built->videoMid;
    laneSetup.hasAudio = built->audioAccepted;
    if (built->audioAccepted) {
        laneSetup.audioPt = built->audioPayloadType;
        laneSetup.audioSsrc = audioSsrc;
        laneSetup.audioMid = built->audioMid;
        laneSetup.audioPtimeMs = built->audioPtimeMs;
    }
    laneSetup.videoExtensions = built->videoExtensions;
    laneSetup.audioExtensions = built->audioExtensions;
    laneSetup.cname = cname;
    laneSetup.videoCname = cname + "-v";
    laneSetup.audioCname = cname + "-a";
    laneSetup.ntpEpochAtStartUs = unixEpochNowUs();
    laneSetup.sound = offered.sound;
    laneSetup.videoStartSeq = static_cast<uint16_t>(randombytes_random() & 0xFFFFU);
    laneSetup.videoStartTs = randombytes_random();
    laneSetup.audioStartSeq = static_cast<uint16_t>(randombytes_random() & 0xFFFFU);
    laneSetup.audioStartTs = randombytes_random();

    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanes_.openCast(laneSetup);
    }

    ActiveCastMedia active;
    active.device = device;
    active.laneId = laneSetup.id;
    active.streamId = offered.offer.stream;
    active.display = offered.display;
    active.video = *video;
    active.hasAudio = built->audioAccepted;
    active.audioPtimeMs = built->audioPtimeMs;
    active.audioInbandFec = built->audioInbandFec;
    active.soundWanted = offered.sound;
    active.sctpEnabled = built->dataChannelAccepted;
    active.dtls = std::move(dtls);
    activeCast_ = std::move(active);
    lastCastFigures_.reset();

    castMediaBridge_->sendAnswer(device, offered.offer.stream, built->sdp);
}

void ScreenService::stepCastDtls() {
    if (!activeCast_ || !activeCast_->dtls) return;
    CastLane* lane = lanes_.findCast(activeCast_->laneId);
    if (lane == nullptr) {
        dropActiveCastMedia(false);
        return;
    }

    const auto flushDtlsOut = [&]() {
        bool sentAny = false;
        std::array<uint8_t, net::DtlsTransport::MAX_DATAGRAM_BYTES> out{};
        size_t n = 0;
        while ((n = activeCast_->dtls->pollOutgoing(out)) > 0) {
            DtlsDatagram* cell = lane->dtlsOutbound.claim();
            if (cell == nullptr) break;
            std::copy_n(out.begin(), n, cell->bytes.begin());
            cell->size = static_cast<uint16_t>(n);
            lane->dtlsOutbound.publish();
            sentAny = true;
        }
        if (sentAny) lanes_.wakeSender();
    };

    // 1. Feed any incoming DTLS datagrams from ScreenReceive.
    while (const DtlsDatagram* pkt = lane->dtlsInbound.front()) {
        activeCast_->dtls->feed(pkt->span());
        lane->dtlsInbound.release();
    }

    // 2. Drive OpenSSL DTLS retransmission timeout when armed and due.
    const auto now = Clock::now();
    if (activeCast_->dtlsTimeoutAt && now >= *activeCast_->dtlsTimeoutAt) {
        activeCast_->dtlsTimeoutAt.reset();
        activeCast_->dtls->handleTimeout();
    }
    if (const std::optional<uint32_t> timeoutMs = activeCast_->dtls->nextTimeoutMs()) {
        activeCast_->dtlsTimeoutAt = now + std::chrono::milliseconds(*timeoutMs);
    } else {
        activeCast_->dtlsTimeoutAt.reset();
    }

    // 3. Queue any outgoing DTLS flight packets onto ScreenSend.
    flushDtlsOut();

    // 4. Transition to SRTP once DTLS completes, or report failure/close.
    const net::DtlsTransport::State st = activeCast_->dtls->state();
    if (st == net::DtlsTransport::State::Established && !activeCast_->srtpReady) {
        const std::optional<net::SrtpKeyMaterial>& keys = activeCast_->dtls->srtpKeys();
        if (!keys) {
            const CastRef dev = activeCast_->device;
            const std::string sid = activeCast_->streamId;
            dropActiveCastMedia(false);
            castMediaBridge_->sendLoseStream(dev, sid);
            return;
        }
        auto sealer = net::SrtpSession::create(
            keys->profile, std::span(keys->localOutbound.key).first(keys->localOutbound.keyLen),
            std::span(keys->localOutbound.salt).first(keys->localOutbound.saltLen),
            net::SrtpSession::Direction::Protect);
        auto opener = net::SrtpSession::create(
            keys->profile, std::span(keys->remoteInbound.key).first(keys->remoteInbound.keyLen),
            std::span(keys->remoteInbound.salt).first(keys->remoteInbound.saltLen),
            net::SrtpSession::Direction::Unprotect);
        if (!sealer || !opener) {
            const CastRef dev = activeCast_->device;
            const std::string sid = activeCast_->streamId;
            dropActiveCastMedia(false);
            castMediaBridge_->sendLoseStream(dev, sid);
            return;
        }
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            lanes_.installCastSrtp(activeCast_->laneId, std::move(sealer), std::move(opener));
        }
        if (activeCast_->sctpEnabled && !activeCast_->sctp) {
            cast::SctpConfig sctpCfg;
            sctpCfg.localInitiateTag = randomNonZero32();
            sctpCfg.localInitialTsn = randombytes_random();
            randombytes_buf(sctpCfg.cookieSecret.data(), sctpCfg.cookieSecret.size());
            activeCast_->sctp = std::make_unique<cast::SctpAssociation>(sctpCfg);
        }
        activeCast_->srtpReady = true;
    }

    // 5. Pump WebRTC DataChannel ('meta' clock sync + per-frame drawMs/rtpTs telemetry)
    // over DTLS application records once established.
    if (activeCast_->srtpReady && activeCast_->sctp) {
        const uint64_t nowUs = lane->clockUs(Clock::now());
        std::array<uint8_t, cast::SCTP_MAX_DATAGRAM_BYTES> appBuf{};
        size_t appLen = 0;
        while ((appLen = activeCast_->dtls->readApplicationData(appBuf)) > 0) {
            activeCast_->sctp->onInboundPacket(appBuf.data(), appLen, nowUs);
        }

        // Answer 'meta' clock-sync pings with sender wall-clock ms.
        cast::SctpMessageMeta msgMeta{};
        std::array<uint8_t, cast::SCTP_MAX_MESSAGE_BYTES> msgBuf{};
        size_t msgLen = 0;
        while (
            activeCast_->sctp->pollInboundMessage(msgMeta, msgBuf.data(), msgBuf.size(), msgLen)) {
            const cast::SctpDataChannel* ch =
                activeCast_->sctp->findChannelByStream(msgMeta.streamId);
            if (ch == nullptr || ch->labelView() != "meta" ||
                msgMeta.ppid != cast::SCTP_PPID_STRING || msgLen == 0) {
                continue;
            }
            const std::string_view payload(reinterpret_cast<const char*>(msgBuf.data()), msgLen);
            const auto parsedMsg = Json::parse(payload, nullptr, false);
            if (parsedMsg.is_object() && jsonStr(parsedMsg, "t") == "ping") {
                JsonOut pong;
                pong["t"] = "pong";
                if (parsedMsg.contains("id")) pong["id"] = parsedMsg["id"];
                if (parsedMsg.contains("t0")) pong["t0"] = parsedMsg["t0"];
                pong["senderNowMs"] = unixEpochNowUs() / 1000ULL;
                const std::string reply = pong.dump();
                activeCast_->sctp->sendMessage(msgMeta.streamId, cast::SCTP_PPID_STRING,
                                               reinterpret_cast<const uint8_t*>(reply.data()),
                                               reply.size(), nowUs);
            }
        }

        // Emit per-frame drawMs / rtpTs metadata whenever the 'meta' channel is open.
        const cast::SctpDataChannel* metaCh = activeCast_->sctp->findChannelByLabel("meta");
        while (const CastFrameMeta* fm = lane->frameMeta.front()) {
            if (metaCh != nullptr && metaCh->open &&
                activeCast_->sctp->state() == cast::SctpState::Established) {
                JsonOut frameMsg;
                frameMsg["t"] = "frame";
                frameMsg["drawMs"] = fm->drawMs;
                frameMsg["rtpTs"] = fm->rtpTimestamp;
                const std::string line = frameMsg.dump();
                activeCast_->sctp->sendMessage(metaCh->streamId, cast::SCTP_PPID_STRING,
                                               reinterpret_cast<const uint8_t*>(line.data()),
                                               line.size(), nowUs);
            }
            lane->frameMeta.release();
        }

        // Flush outbound SCTP packets through DTLS onto ScreenSend.
        cast::SctpDatagram outPkt{};
        while (activeCast_->sctp->pollOutboundPacket(nowUs, outPkt)) {
            if (outPkt.length > 0) {
                activeCast_->dtls->writeApplicationData(
                    std::span<const uint8_t>(outPkt.data.data(), outPkt.length));
            }
        }
        flushDtlsOut();
    }

    if (st == net::DtlsTransport::State::Failed || st == net::DtlsTransport::State::Closed ||
        lane->lost.load(std::memory_order_acquire)) {
        const CastRef dev = activeCast_->device;
        const std::string sid = activeCast_->streamId;
        dropActiveCastMedia(false);
        castMediaBridge_->sendLoseStream(dev, sid);
    }
}

void ScreenService::convergeCastMedia() {
    std::optional<CastRef> castToStop;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (pendingCastStop_) {
            castToStop = pendingCastStop_;
            pendingCastStop_.reset();
        }
    }
    if (castToStop) {
        onPort([&] { ports_.cast.stop(*castToStop, EndReason::Stopped); });
        if (activeCast_ && activeCast_->device == *castToStop) { dropActiveCastMedia(true); }
    }
    if (!castMediaBridge_) return;
    if (stopping_.load(std::memory_order_seq_cst)) {
        dropActiveCastMedia(true);
        return;
    }
    const std::vector<cast::CastMediaBridge::Command> cmds = castMediaBridge_->takeCommands();
    for (const cast::CastMediaBridge::Command& cmd : cmds) {
        switch (cmd.kind) {
        case cast::CastMediaBridge::CommandKind::TakeOffer:
            handleCastOffer(cmd.device, cmd.offered);
            break;
        case cast::CastMediaBridge::CommandKind::SetSound:
            if (activeCast_ && activeCast_->device == cmd.device) {
                activeCast_->soundWanted = cmd.sound;
                const std::lock_guard<TrackedMutex> lock(mutex_);
                lanes_.setCastSound(cmd.sound);
            }
            break;
        case cast::CastMediaBridge::CommandKind::Drop:
            if (activeCast_ && activeCast_->device == cmd.device) { dropActiveCastMedia(true); }
            break;
        }
    }
    stepCastDtls();
}

void ScreenService::convergeVirtualAcquires() {
    std::vector<PendingVirtualAcquire> batch;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (pendingVirtualAcquires_.empty()) return;
        batch.swap(pendingVirtualAcquires_);
    }
    for (const PendingVirtualAcquire& req : batch) {
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            if (registry_.findStream(req.streamId) == nullptr) continue;
        }
        if (ports_.virtualDisplayPool == nullptr) {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            (void)registry_.deleteStream(0U, DeviceRole::Admin, req.streamId,
                                         EndReason::EncoderFailed);
            lanes_.end(req.streamId, EndReason::EncoderFailed);
            streams_.erase(req.streamId);
            continue;
        }
        VirtualDisplayHandleInfo hinfo{};
        std::string err;
        const VirtualDisplayHandle handle =
            onPort([&] { return ports_.virtualDisplayPool->acquire(req.spec, hinfo, err); });
        if (handle == INVALID_VIRTUAL_DISPLAY_HANDLE) {
            note(LogLevel::WARN, "Virtual display acquisition failed for stream " +
                                     std::to_string(req.streamId) + ": " + err);
            const std::lock_guard<TrackedMutex> lock(mutex_);
            (void)registry_.deleteStream(0U, DeviceRole::Admin, req.streamId,
                                         EndReason::EncoderFailed);
            lanes_.end(req.streamId, EndReason::EncoderFailed);
            streams_.erase(req.streamId);
            continue;
        }
        bool stillAlive = false;
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            stillAlive = (registry_.findStream(req.streamId) != nullptr);
            if (stillAlive) {
                registry_.bindVirtualDisplayLease(req.displaySourceId, handle, hinfo.width,
                                                  hinfo.height, hinfo.refreshHz, hinfo.hdr10);
            }
        }
        if (!stillAlive) {
            onPort([&] { ports_.virtualDisplayPool->release(handle); });
            continue;
        }
        sessions_.notifyScreenEpochMoved();
        notifyChanged();
    }
}

void ScreenService::convergeVirtualReleases() {
    std::vector<uint64_t> leases;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (pendingVirtualLeaseReleases_.empty()) return;
        leases.swap(pendingVirtualLeaseReleases_);
    }
    if (ports_.virtualDisplayPool == nullptr) return;
    for (const uint64_t leaseId : leases) {
        if (leaseId == 0ULL) continue;
        onPort([&] { ports_.virtualDisplayPool->release(leaseId); });
    }
}

void ScreenService::detachMultiPictures() {
    if (multiPictures_.empty()) return;
    auto& pool = encodePool_.get();
    for (const auto& [sid, att] : multiPictures_) {
        onPort([&] { pool.detachStream(sid); });
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        for (const auto& [sid, att] : multiPictures_) { lanes_.clearPicture(sid); }
    }
    multiPictures_.clear();
}

void ScreenService::detachPicture() {
    if (picture_.stream == 0) return;
    const bool wasExternal = (picture_.stream == GAMESTREAM_ATTACHMENT_ID);
    ports_.picture.setCursorSink(nullptr);
    cursorFanout_.setTarget(nullptr, {});
    onPort([this] { ports_.picture.stop(); });
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (picture_.stream == CAST_ATTACHMENT_ID) {
            lanes_.clearCastPicture();
        } else if (picture_.stream != GAMESTREAM_ATTACHMENT_ID) {
            lanes_.clearPicture(picture_.stream);
        }
        if (wasExternal) {
            externalPictureActive_ = false;
            externalPictureGen_ = 0U;
        }
        picture_ = {};
    }
    if (wasExternal) externalStopCv_.notify_all();
}

void ScreenService::convergePicture() {
    const bool hasEncodePool = static_cast<bool>(ports_.encodePoolFactories.makeCaptureHub) &&
                               static_cast<bool>(ports_.encodePoolFactories.makeEncodePipeline);
    if (hasEncodePool) {
        struct WantedMultiStream {
            uint32_t streamId = 0U;
            std::string displaySourceId;
            DisplaySourceKind displayKind = DisplaySourceKind::Physical;
            uint64_t virtualLeaseId = 0ULL;
            StreamParams params{};
            VideoParams video{};
            ViewerDescriptor viewer{};
            QuickSettings quickSettings{};
            HdrMode hdrMode = HdrMode::Auto;
            bool allocatingDisplay = false;
            bool nonPrimaryAttach = false;
        };
        std::map<uint32_t, WantedMultiStream> wantedMulti;
        const HdrMode ownerHdr = configuredHdrMode();
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            for (const auto& [id, stream] : streams_) {
                if (!stream.params.video || lanes_.find(id) == nullptr) continue;
                WantedMultiStream w;
                w.streamId = id;
                w.params = stream.params;
                w.video = *stream.params.video;
                w.quickSettings = stream.quickSettings;
                w.hdrMode = (ownerHdr != HdrMode::Sdr && stream.quickSettings.hdr)
                                ? *stream.quickSettings.hdr
                                : ownerHdr;
                if (const StreamEntry* entry = registry_.findStream(id)) {
                    w.displaySourceId = entry->displaySourceId;
                    w.displayKind = entry->displayKind;
                    w.viewer = entry->baseViewer;
                    w.allocatingDisplay = (entry->state == StreamLifecycleState::AllocatingDisplay);
                    if (const DisplaySourceState* disp =
                            registry_.findDisplay(entry->displaySourceId)) {
                        w.virtualLeaseId = disp->virtualLeaseId;
                        w.nonPrimaryAttach =
                            (disp->kind == DisplaySourceKind::Physical && !disp->primary &&
                             entry->displaySourceId != "primary");
                    }
                }
                if (w.displaySourceId.empty()) w.displaySourceId = "primary";
                wantedMulti.emplace(id, std::move(w));
            }
        }

        // Preserve single-stream primary/legacy sessions on ports_.picture (WindowsPicturePort
        // physical blanking, legacy DisplayStrategy::Auto, and satdisplay::RingReader). Engage
        // EncodePipelinePool for 2+ concurrent streams, explicit v8 CreateVirtual streams,
        // explicit non-primary Attach streams, or a sole survivor already running on the pool.
        bool useMultiPool = wantedMulti.size() > 1U;
        if (!useMultiPool && wantedMulti.size() == 1U) {
            const auto& [onlySid, onlyW] = *wantedMulti.begin();
            if (onlyW.displayKind == DisplaySourceKind::Virtual || onlyW.nonPrimaryAttach ||
                multiPictures_.contains(onlySid)) {
                useMultiPool = true;
            }
        }

        if (!useMultiPool) {
            detachMultiPictures();
        } else {
            auto& pool = encodePool_.get();
            // Detach any multi-stream pipeline whose stream ended, or whose display/video profile
            // changed.
            for (auto it = multiPictures_.begin(); it != multiPictures_.end();) {
                const auto wit = wantedMulti.find(it->first);
                const bool keep = wit != wantedMulti.end() && !wit->second.allocatingDisplay &&
                                  wit->second.displaySourceId == it->second.displaySourceId &&
                                  wit->second.video == it->second.video;
                if (!keep) {
                    const uint32_t sid = it->first;
                    onPort([&] { pool.detachStream(sid); });
                    {
                        const std::lock_guard<TrackedMutex> lock(mutex_);
                        lanes_.clearPicture(sid);
                    }
                    it = multiPictures_.erase(it);
                } else {
                    const uint64_t capBps = userCapBpsFor(wit->second.quickSettings.maxBitrateKbps);
                    if (capBps != it->second.capBps) {
                        const SendLimits limits = limitsFor(
                            wit->second.video, wit->second.params.reportEveryFrames,
                            maxReferenceDistance_, wit->second.quickSettings.maxBitrateKbps,
                            wit->second.quickSettings.pacingMode.value_or(PacingMode::Balanced));
                        const uint64_t nextBps =
                            limits.initialUserCapBps > 0ULL
                                ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                                : limits.bitrate.startBps;
                        pool.updateStreamBitrate(it->first, nextBps);
                        it->second.capBps = capBps;
                    }
                    ++it;
                }
            }

            // Attach every newly active native stream through EncodePipelinePool (zero-copy
            // fan-out).
            for (const auto& [sid, w] : wantedMulti) {
                if (w.allocatingDisplay || multiPictures_.contains(sid)) continue;
                // Ensure legacy single-stream picture_ is not holding a native stream
                // simultaneously.
                if (picture_.stream != 0U && picture_.stream != CAST_ATTACHMENT_ID &&
                    picture_.stream != GAMESTREAM_ATTACHMENT_ID) {
                    detachPicture();
                }
                const SendLimits limits =
                    limitsFor(w.video, w.params.reportEveryFrames, maxReferenceDistance_,
                              w.quickSettings.maxBitrateKbps,
                              w.quickSettings.pacingMode.value_or(PacingMode::Balanced));
                PictureLink* link = nullptr;
                {
                    const std::lock_guard<TrackedMutex> lock(mutex_);
                    link = lanes_.setPicture(sid, poolWakePort_, limits);
                }
                if (link == nullptr) continue;
                const uint64_t initialBps =
                    limits.initialUserCapBps > 0ULL
                        ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                        : limits.bitrate.startBps;
                DisplayCaptureHubStart hubSpec;
                hubSpec.sourceId = w.displaySourceId;
                hubSpec.kind = w.displayKind;
                hubSpec.virtualLeaseId = w.virtualLeaseId;
                hubSpec.cursorChannel = w.video.cursorChannel;
                if (w.displayKind == DisplaySourceKind::Virtual && w.virtualLeaseId != 0ULL &&
                    ports_.virtualDisplayPool != nullptr) {
                    if (const auto vinfo = onPort(
                            [&] { return ports_.virtualDisplayPool->info(w.virtualLeaseId); })) {
                        hubSpec.captureDisplayId = vinfo->displayId;
                    }
                }
                EncodeProfileKey profileKey;
                profileKey.displaySourceKey = displayKeyFromId(w.displaySourceId);
                profileKey.codec = w.video.codec;
                profileKey.width = w.video.width;
                profileKey.height = w.video.height;
                profileKey.fps = w.video.fps;
                profileKey.hdr10 = w.video.hdr10;
                profileKey.chroma = w.video.chroma;
                profileKey.bitrateBucketMbps = quantizeBitrateBucketMbps(initialBps);

                std::string attachErr;
                const AttachedPipelineInfo attached = onPort([&] {
                    return pool.attachStream(sid, hubSpec, profileKey, w.viewer, w.video,
                                             initialBps, limits.maxFrameBytes, w.hdrMode, *link,
                                             attachErr);
                });
                if (attached.pipelineId != 0U) {
                    multiPictures_.emplace(
                        sid,
                        AttachedMultiPicture{sid, attached.pipelineId, w.displaySourceId, w.video,
                                             userCapBpsFor(w.quickSettings.maxBitrateKbps), link,
                                             Clock::now()});
                    pictureWorks();
                } else {
                    {
                        const std::lock_guard<TrackedMutex> lock(mutex_);
                        lanes_.clearPicture(sid);
                    }
                    note(LogLevel::WARN, "EncodePipelinePool attach failed for stream " +
                                             std::to_string(sid) + ": " + attachErr);
                    // Fall back to legacy single-stream IPicturePort if this is the only stream.
                    if (wantedMulti.size() == 1U && multiPictures_.empty()) { break; }
                    failStream(sid, EndReason::EncoderFailed, attachErr);
                }
            }

            // If EncodePipelinePool is actively serving all native streams, only run legacy
            // ports_.picture below if Cast or GameStream needs it.
            if (!multiPictures_.empty() && !(activeCast_ && activeCast_->srtpReady) &&
                !externalMedia_) {
                return;
            }
        }
    }

    uint32_t wanted = 0;
    StreamParams params;
    VideoParams wantedVideo;
    QuickSettings wantedQs;
    std::string viewerDeviceId;
    DisplayStrategy wantedStrategy = configuredDisplayStrategy();
    bool wantedMatchMode = configuredMatchClientMode();
    RefreshMultiplier wantedMult = configuredRefreshMultiplier();
    const bool wantedBlank = configuredBlankPhysicalMonitors();
    HdrMode wantedHdrMode = configuredHdrMode();
    const HdrMode baseHdrMode = wantedHdrMode;
    const std::string wantedPhysicalDisplayId = configuredPhysicalDisplayId();
    uint64_t externalBitrateBps = 20'000'000;
    uint8_t externalSlot = 1U;
    uint64_t externalGen = 0U;
    if (activeCast_ && activeCast_->srtpReady) {
        wanted = CAST_ATTACHMENT_ID;
        wantedVideo = activeCast_->video;
    } else {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        for (const auto& [id, stream] : streams_) {
            if (!stream.params.video || lanes_.find(id) == nullptr) continue;
            if (multiPictures_.contains(id)) continue;
            if (const StreamEntry* entry = registry_.findStream(id)) {
                if (entry->state == StreamLifecycleState::AllocatingDisplay) continue;
            }
            wanted = id;
            params = stream.params;
            wantedVideo = *stream.params.video;
            wantedQs = stream.quickSettings;
            if (const std::string* devId = idOfLocked(stream.device)) viewerDeviceId = *devId;
            if (stream.quickSettings.displayStrategy) {
                wantedStrategy =
                    effectiveDisplayStrategyForLocked(stream.quickSettings.displayStrategy);
            }
            if (baseHdrMode != HdrMode::Sdr && stream.quickSettings.hdr) {
                wantedHdrMode = *stream.quickSettings.hdr;
            }
        }
        if (wanted == 0 && externalMedia_ && !stopping_.load(std::memory_order_seq_cst) &&
            pictureReason_.load(std::memory_order_seq_cst) == PictureReason::None) {
            wanted = GAMESTREAM_ATTACHMENT_ID;
            wantedVideo = externalMedia_->req.video;
            wantedStrategy = externalMedia_->req.displayStrategy;
            wantedMatchMode = externalMedia_->req.matchClientMode;
            wantedMult = externalMedia_->req.refreshMultiplier;
            wantedHdrMode = externalMedia_->req.hdrMode;
            externalBitrateBps = externalMedia_->req.initialBitrateBps;
            externalSlot = externalMedia_->req.clientIdentitySlot;
            externalGen = externalGen_;
        }
    }
    const bool sameConfig =
        wantedStrategy == picture_.strategy && wantedMatchMode == picture_.matchClientMode &&
        wantedMult == picture_.refreshMultiplier && wantedBlank == picture_.blankPhysicalMonitors &&
        wantedHdrMode == picture_.hdrMode && wantedPhysicalDisplayId == picture_.physicalDisplayId;
    const bool sameExternalGen =
        (wanted != GAMESTREAM_ATTACHMENT_ID || externalPictureGen_ == externalGen);
    if (wanted == picture_.stream && wantedVideo == picture_.video && sameConfig &&
        sameExternalGen) {
        return;
    }

    // Fast Path 2: same active streamId with updated VideoParams or display/HDR config ->
    // reconfigure in place via IPicturePort::reconfigure() without unplugging virtual displays
    // or tearing down the UDP lane / AEAD keys. For external media, require matching generation
    // so a fresh startExternalMedia() resets the sink cleanly rather than reusing a detached sink.
    const bool inPlaceReconfigure =
        (picture_.stream != 0U && wanted == picture_.stream &&
         (wanted != GAMESTREAM_ATTACHMENT_ID || externalPictureGen_ == externalGen));
    if (!inPlaceReconfigure) {
        detachPicture();
        if (wanted == 0) return;
    }

    if (wanted == GAMESTREAM_ATTACHMENT_ID) {
        bool staleExternal = false;
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            if (!externalMedia_ || externalGen_ != externalGen || externalMedia_->sink == nullptr) {
                staleExternal = true;
            } else if (inPlaceReconfigure) {
                externalPictureSink_.reconfigure(externalBitrateBps, wantedVideo.fps,
                                                 STREAM_MAX_FRAME_BYTES);
            } else {
                externalPictureSink_.reset(externalMedia_->sink, externalBitrateBps,
                                           wantedVideo.fps, STREAM_MAX_FRAME_BYTES);
                externalPictureActive_ = true;
                externalPictureGen_ = externalGen;
            }
        }
        if (staleExternal) {
            if (inPlaceReconfigure) detachPicture();
            return;
        }
        picture_ = {wanted,          wantedVideo, wantedStrategy, wantedHdrMode,
                    wantedMatchMode, wantedMult,  wantedBlank,    wantedPhysicalDisplayId,
                    nullptr,         Clock::now()};
        PictureStart what;
        what.video = wantedVideo;
        what.bitsPerSecond = externalBitrateBps;
        what.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
        what.displayStrategy = wantedStrategy;
        what.matchClientMode = wantedMatchMode;
        what.refreshMultiplier = wantedMult;
        what.blankPhysicalMonitors = wantedBlank;
        what.hdrMode = wantedHdrMode;
        what.physicalDisplayId = wantedPhysicalDisplayId;
        what.clientIdentitySlot = externalSlot;
        what.cursorChannel = false;
        const PictureStartResult started = onPort([&] {
            return inPlaceReconfigure ? ports_.picture.reconfigure(what, externalPictureSink_)
                                      : ports_.picture.start(what, externalPictureSink_);
        });
        picture_.startedAt = Clock::now();
        if (started.started) return;
        detachPicture();
        failPicture(started.reason, started.detail);
        return;
    }
    const SendLimits limits = wanted == CAST_ATTACHMENT_ID
                                  ? castLimitsFor(wantedVideo, maxReferenceDistance_)
                                  : limitsFor(wantedVideo, params.reportEveryFrames,
                                              maxReferenceDistance_, wantedQs.maxBitrateKbps,
                                              wantedQs.pacingMode.value_or(PacingMode::Balanced));
    PictureLink* link = nullptr;
    ScreenLane* nativeCursorLane = nullptr;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        link = wanted == CAST_ATTACHMENT_ID ? lanes_.setCastPicture(ports_.picture, limits)
                                            : lanes_.setPicture(wanted, ports_.picture, limits);
        if (wanted != CAST_ATTACHMENT_ID && wantedVideo.cursorChannel) {
            nativeCursorLane = lanes_.find(wanted);
        }
    }
    if (link == nullptr) {
        if (inPlaceReconfigure) detachPicture();
        return;
    }
    if (nativeCursorLane != nullptr) {
        cursorFanout_.setTarget(nativeCursorLane, lanes_.senderWake());
        ports_.picture.setCursorSink(&cursorFanout_);
    } else {
        ports_.picture.setCursorSink(nullptr);
        cursorFanout_.setTarget(nullptr, {});
    }
    picture_ = {wanted,     wantedVideo, wantedStrategy,          wantedHdrMode, wantedMatchMode,
                wantedMult, wantedBlank, wantedPhysicalDisplayId, link,          Clock::now()};
    PictureStart what;
    what.video = wantedVideo;
    what.bitsPerSecond = limits.initialUserCapBps > 0ULL
                             ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                             : limits.bitrate.startBps;
    what.maxFrameBytes = limits.maxFrameBytes;
    what.displayStrategy = wantedStrategy;
    what.matchClientMode = wantedMatchMode;
    what.refreshMultiplier = wantedMult;
    what.blankPhysicalMonitors = wantedBlank;
    what.hdrMode = wantedHdrMode;
    what.physicalDisplayId = wantedPhysicalDisplayId;
    what.clientIdentitySlot = deriveClientIdentitySlot("satellite", viewerDeviceId);
    what.cursorChannel = wantedVideo.cursorChannel;
    const PictureStartResult started = onPort([&] {
        return inPlaceReconfigure ? ports_.picture.reconfigure(what, *link)
                                  : ports_.picture.start(what, *link);
    });
    picture_.startedAt = Clock::now();
    if (started.started) return;
    detachPicture();
    failPicture(started.reason, started.detail);
    const std::string detail = std::string("the ") + stageName(started.stage) + " did not start (" +
                               std::to_string(started.code) + ")";
    if (wanted == CAST_ATTACHMENT_ID) {
        failCast(reasonFor(started.stage), detail);
        dropActiveCastMedia(true);
    } else {
        failStream(wanted, reasonFor(started.stage), detail);
    }
}

void ScreenService::detachSound() {
    if (!audioPortStarted_ && soundStream_ == 0U && audioSubscribers_.empty()) return;
    const bool hadExternal = audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) ||
                             (soundStream_ == GAMESTREAM_ATTACHMENT_ID);
    if (audioPortStarted_) {
        onPort([this] { ports_.sound.stop(); });
        audioPortStarted_ = false;
    }
    audioHub_.clearSubscribers();
    audioHub_.clearFailure();
    audioSubscribers_.clear();
    soundFeed_.reset();
    soundStream_ = 0U;
    soundChannels_ = 0U;
    soundPtimeMs_ = 5U;
    soundStrategyStarted_ = SoundStrategy::Auto;
    if (hadExternal) {
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            externalSoundActive_ = false;
            externalSoundGen_ = 0U;
        }
        externalStopCv_.notify_all();
    }
}

void ScreenService::convergeSound() {
    struct WantedAudioSub {
        uint8_t channels = 2U;
        uint32_t ptimeMs = 5U;
        bool inbandFec = false;
        bool isExternal = false;
        uint64_t externalGen = 0U;
        SoundRing* ring = nullptr;
    };

    std::map<uint32_t, WantedAudioSub> wantedSubs;
    std::optional<SoundStrategy> wantedSoundPref;
    const bool soundHealthy = soundReason_.load(std::memory_order_seq_cst) == SoundReason::None &&
                              soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;

    if (soundHealthy && !stopping_.load(std::memory_order_seq_cst)) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (activeCast_ && activeCast_->srtpReady && activeCast_->hasAudio &&
            activeCast_->soundWanted) {
            if (CastLane* cast = lanes_.cast()) {
                wantedSubs.emplace(CAST_ATTACHMENT_ID, WantedAudioSub{2U, activeCast_->audioPtimeMs,
                                                                      activeCast_->audioInbandFec,
                                                                      false, 0U, &cast->sound});
            }
        }
        for (const auto& [id, stream] : streams_) {
            ScreenLane* lane = lanes_.find(id);
            if (stream.params.audioChannels == 0U || lane == nullptr) continue;
            if (const StreamEntry* entry = registry_.findStream(id)) {
                if (entry->audioRoute == AudioRouteMode::Off ||
                    entry->audioRoute == AudioRouteMode::PcOnly) {
                    continue;
                }
            }
            wantedSubs.emplace(id, WantedAudioSub{stream.params.audioChannels, 5U, false, false, 0U,
                                                  &lane->sound});
            if (!wantedSoundPref && stream.quickSettings.soundStrategy) {
                wantedSoundPref = stream.quickSettings.soundStrategy;
            }
        }
        if (externalMedia_ && externalMedia_->req.audioChannels > 0U &&
            externalMedia_->sink != nullptr) {
            wantedSubs.emplace(GAMESTREAM_ATTACHMENT_ID,
                               WantedAudioSub{externalMedia_->req.audioChannels, 5U, false, true,
                                              externalGen_, nullptr});
        }
    }

    if (wantedSubs.empty()) {
        detachSound();
        return;
    }

    SoundStrategy wantedSoundStrategy = configuredSoundStrategy();
    if (wantedSoundPref) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        wantedSoundStrategy = effectiveSoundStrategyForLocked(wantedSoundPref);
    }

    uint8_t maxChannels = 2U;
    for (const auto& [sid, sub] : wantedSubs) { maxChannels = std::max(maxChannels, sub.channels); }

    // Remove departed or reconfigured subscribers from AudioCaptureHub without stopping capture.
    bool externalRemoved = false;
    for (auto it = audioSubscribers_.begin(); it != audioSubscribers_.end();) {
        const auto wit = wantedSubs.find(it->first);
        const bool same = wit != wantedSubs.end() && wit->second.channels == it->second.channels &&
                          wit->second.ptimeMs == it->second.ptimeMs &&
                          wit->second.inbandFec == it->second.inbandFec &&
                          wit->second.isExternal == it->second.isExternal &&
                          wit->second.externalGen == it->second.externalGen;
        if (!same) {
            if (it->first == GAMESTREAM_ATTACHMENT_ID) externalRemoved = true;
            audioHub_.removeSubscriber(it->first);
            it = audioSubscribers_.erase(it);
        } else {
            ++it;
        }
    }
    if (externalRemoved && !wantedSubs.contains(GAMESTREAM_ATTACHMENT_ID)) {
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            externalSoundActive_ = false;
            externalSoundGen_ = 0U;
        }
        externalStopCv_.notify_all();
    }

    // Add newly active subscribers to AudioCaptureHub (supporting simultaneous Native + Cast +
    // GameStream with per-subscriber 2.0/5.1/7.1 Opus encoding & BS.775 downmix).
    for (const auto& [sid, sub] : wantedSubs) {
        if (audioSubscribers_.contains(sid)) continue;
        if (sub.isExternal) {
            bool staleExternal = false;
            {
                const std::lock_guard<TrackedMutex> lock(mutex_);
                if (!externalMedia_ || externalGen_ != sub.externalGen ||
                    externalMedia_->sink == nullptr) {
                    staleExternal = true;
                } else {
                    externalSoundSink_.reset(externalMedia_->sink, sub.channels);
                    externalSoundActive_ = true;
                    externalSoundGen_ = sub.externalGen;
                }
            }
            if (staleExternal) continue;
            if (audioHub_.addSubscriber(
                    std::make_unique<AudioHubSubscriber>(sid, externalSoundSink_, sub.channels))) {
                audioSubscribers_.emplace(
                    sid, ActiveAudioSub{sub.channels, sub.ptimeMs, false, true, sub.externalGen});
            }
            continue;
        }
        if (sub.ring == nullptr) continue;
        std::optional<PcSoundEncoder> encoder =
            PcSoundEncoder::create(sub.channels, sub.ptimeMs, sub.inbandFec);
        if (!encoder) {
            failSound(SoundReason::CaptureFailed, 0, "the encoder could not be made");
            return;
        }
        if (audioHub_.addSubscriber(std::make_unique<AudioHubSubscriber>(
                sid, std::move(*encoder), *sub.ring, lanes_.senderWake(), sub.ptimeMs,
                sub.channels))) {
            audioSubscribers_.emplace(
                sid, ActiveAudioSub{sub.channels, sub.ptimeMs, sub.inbandFec, false, 0U});
        }
    }

    if (audioSubscribers_.empty()) {
        detachSound();
        return;
    }

    soundStream_ = audioSubscribers_.begin()->first;
    const bool needPortRestart = !audioPortStarted_ ||
                                 wantedSoundStrategy != soundStrategyStarted_ ||
                                 maxChannels != soundChannels_;
    if (!needPortRestart) return;

    if (audioPortStarted_) {
        onPort([this] { ports_.sound.stop(); });
        audioPortStarted_ = false;
    }
    audioHub_.clearFailure();
    soundChannels_ = maxChannels;
    soundPtimeMs_ = wantedSubs.begin()->second.ptimeMs;
    soundStrategyStarted_ = wantedSoundStrategy;

    SoundStart soundWhat;
    soundWhat.strategy = wantedSoundStrategy;
    soundWhat.requestedChannels = maxChannels;
    const SoundStartResult started =
        onPort([&] { return ports_.sound.start(soundWhat, audioHub_); });
    if (!started.started) {
        detachSound();
        failSound(started.reason, started.code, started.detail);
        return;
    }
    audioPortStarted_ = true;
}

// A picture goes on without its sound; a stream that is only sound has nothing left. The
// next write that asks for the sound tries again.
void ScreenService::failSound(SoundReason reason, int64_t code, const std::string& detail) {
    detachSound();
    note(LogLevel::WARN, "The PC's sound stopped (" + std::to_string(code) + ")");
    takeSoundAway(reason, detail);
}

void ScreenService::takeSoundAway(SoundReason reason, const std::string& detail) {
    change([&] {
        soundUnavailable_ = detail;
        soundFailure_.store(reason, std::memory_order_seq_cst);
        return director_.soundFailed();
    });
    sessions_.notifyScreenPolicyChanged();
}

void ScreenService::giveSoundBack() {
    if (soundFailure_.exchange(SoundReason::None, std::memory_order_seq_cst) == SoundReason::None) {
        return;
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        soundUnavailable_.clear();
    }
    sessions_.notifyScreenPolicyChanged();
}

void ScreenService::convergeKeepAwake() {
    bool shown = picture_.stream != 0 || !multiPictures_.empty();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        shown = shown || director_.view(0).video == Where::Cast;
    }
    if (shown == heldAwake_) return;
    heldAwake_ = shown;
    onPort([&] { ports_.keepAwake.hold(shown); });
}

void ScreenService::convergeCast() {
    bool asked = false;
    CastRef shows = 0;
    uint32_t play = 0;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        asked = std::exchange(castAsked_, false);
        shows = director_.view(0).cast;
        play = castPlay_;
    }
    if (!castChanged_.exchange(false, std::memory_order_seq_cst) && !asked) return;
    CastSearch found = onPort([&] { return asked ? ports_.cast.search() : ports_.cast.found(); });
    const std::optional<CastPicture> picture = onPort([&] { return ports_.cast.picture(shows); });
    bool newlyBlocked = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (play == castPlay_) {
            castPicture_ = picture;
            if (picture && lanes_.hasCast() &&
                (!lastCastFigures_ || *lastCastFigures_ != picture->figures)) {
                lastCastFigures_ = picture->figures;
                const cast::StreamFigures& f = picture->figures;
                const auto decodeUs =
                    static_cast<uint32_t>(std::max(0.0, f.decodeMs.value_or(0.0)) * 1000.0);
                const auto bufferUs =
                    static_cast<uint32_t>(std::max(0.0, f.bufferMs.value_or(0.0)) * 1000.0);
                const auto fpsMilli =
                    static_cast<uint32_t>(std::max(0.0, f.framesPerSecond.value_or(0.0)) * 1000.0);
                const uint64_t dropped = f.framesDropped.value_or(0);
                lanes_.updateCastMetrics(decodeUs, bufferUs, fpsMilli, dropped);
            }
        }
        const CastRef inUse = director_.view(0).cast;
        std::erase_if(castKnown_, [inUse](const auto& known) { return known.first != inUse; });
        for (const CastDevice& device : found.found) castKnown_[device.ref] = device;
        newlyBlocked = found.blocked && !castSearch_.blocked;
        castSearch_ = std::move(found);
    }
    if (newlyBlocked) { note(LogLevel::WARN, "Satellite cannot ask the network for Cast devices"); }
}

void ScreenService::collectClosed() {
    std::vector<ScreenLanes::Closed> closed;
    std::vector<ScreenLanes::Closed> unasked; // the lane gave the viewer up by itself
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        closed = lanes_.closed();
        for (const ScreenLanes::Closed& lane : closed) {
            if (streams_.contains(lane.streamId)) unasked.push_back(lane);
        }
    }
    for (const ScreenLanes::Closed& lane : unasked) {
        change([&] {
            const DeleteStreamOutcome del =
                registry_.deleteStream(0U, DeviceRole::Admin, lane.streamId, lane.reason);
            if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
                pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
            }
            streams_.erase(lane.streamId);
            return director_.streamFailed(lane.streamId, lane.reason);
        });
    }
    if (!unasked.empty()) {
        convergePicture();
        convergeVirtualReleases();
        convergeSound();
    }
    const std::lock_guard<TrackedMutex> lock(mutex_);
    for (const ScreenLanes::Closed& lane : closed) {
        if (lane.streamId != picture_.stream && !multiPictures_.contains(lane.streamId) &&
            !audioSubscribers_.contains(lane.streamId) && lane.streamId != soundStream_) {
            lanes_.forget(lane.streamId);
        }
    }
    lanes_.reclaim();
}

void ScreenService::tellDestinations() {
    std::vector<MediaAddress> to;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        to = lanes_.destinations();
    }
    if (to == toldDestinations_) return;
    onPort([&] { ports_.socket.setDestinations(to); });
    toldDestinations_ = std::move(to);
}

// ---- nothing freezes silently ------------------------------------------------------------

// For the operator to read. No device loses its permission for a try that failed, or none
// could try again.
void ScreenService::failPicture(PictureReason reason, const std::string& detail) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    pictureFailure_.store(reason, std::memory_order_seq_cst);
    unavailable_ = detail;
}

void ScreenService::pictureWorks() {
    const PictureReason before =
        pictureFailure_.exchange(PictureReason::None, std::memory_order_seq_cst);
    if (before == PictureReason::None) return;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    unavailable_.clear();
}

void ScreenService::failStream(uint32_t stream, EndReason reason, const std::string& why) {
    note(LogLevel::ERR, "Stream " + std::to_string(stream) + ": " + why);
    change([&] {
        const DeleteStreamOutcome del =
            registry_.deleteStream(0U, DeviceRole::Admin, stream, reason);
        if (del.releaseVirtualDisplay && del.releasedVirtualLeaseId != 0ULL) {
            pendingVirtualLeaseReleases_.push_back(del.releasedVirtualLeaseId);
        }
        if (streams_.contains(stream)) {
            lanes_.end(stream, reason);
            streams_.erase(stream);
        }
        return director_.streamFailed(stream, reason);
    });
    // What broke may be gone for good: ask again what can be done.
    supportChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

void ScreenService::failCast(EndReason reason, const std::string& why) {
    CastRef device = 0;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        device = director_.view(0).cast;
    }
    if (device == 0) return;
    note(LogLevel::ERR, "Cast media failed: " + why);
    change([&] { return director_.castFailed(device, reason); });
    supportChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

void ScreenService::watch() {
    watchSender();
    watchPicture();
    watchSound();
    std::vector<uint32_t> homeless;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        for (const auto& [id, stream] : streams_) {
            if (lanes_.find(id) == nullptr) homeless.push_back(id);
        }
    }
    for (const uint32_t id : homeless) {
        failStream(id, EndReason::EncoderFailed, "there was no room for it");
    }
}

void ScreenService::watchSender() {
    const auto now = Clock::now();
    const uint64_t turns = lanes_.senderTurns();
    std::vector<uint32_t> streams;
    size_t live = 0;
    bool hasCast = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        live = lanes_.liveCount();
        hasCast = lanes_.hasCast();
        for (const auto& [id, stream] : streams_) streams.push_back(id);
    }
    if (turns != lastTurns_ || (live == 0 && !hasCast)) {
        lastTurns_ = turns;
        lastTurnAt_ = now;
        if (senderStuck_.exchange(false, std::memory_order_seq_cst)) {
            sessions_.notifyScreenPolicyChanged();
        }
        return;
    }
    if (now - lastTurnAt_ < SENDER_STUCK_AFTER) return;
    if (senderStuck_.exchange(true, std::memory_order_seq_cst)) return;
    // It cannot say END either: the state and the epoch's notice tell the viewer.
    for (const uint32_t id : streams) {
        failStream(id, EndReason::EncoderFailed, "the send thread stopped turning");
    }
    if (hasCast) failCast(EndReason::EncoderFailed, "the send thread stopped turning");
    sessions_.notifyScreenPolicyChanged();
}

void ScreenService::watchPicture() {
    if (!multiPictures_.empty()) {
        std::vector<std::tuple<uint32_t, PictureStage, std::string>> broken;
        for (const auto& [sid, att] : multiPictures_) {
            if (att.link == nullptr) continue;
            if (const std::optional<PictureLink::Failure> failure = att.link->failure()) {
                broken.emplace_back(
                    sid, failure->stage,
                    failure->unusable
                        ? std::string("the encoder gave hardly a frame that can be sent")
                        : std::string("the ") + stageName(failure->stage) + " stopped by itself (" +
                              std::to_string(failure->code) + ")");
            }
        }
        for (const auto& [sid, stage, why] : broken) { failStream(sid, reasonFor(stage), why); }
        if (!broken.empty()) {
            convergePicture();
            convergeVirtualReleases();
        }
    }
    if (picture_.stream == 0) return;
    if (picture_.stream == GAMESTREAM_ATTACHMENT_ID) {
        if (externalPictureSink_.failed()) {
            failPicture(PictureReason::GraphicsFailed, "the external picture pipeline failed");
            detachPicture();
        }
        return;
    }
    if (picture_.link == nullptr) return;
    const auto failed = [this](PictureStage stage, const std::string& why) {
        failPicture(PictureReason::GraphicsFailed, why);
        if (picture_.stream == CAST_ATTACHMENT_ID) {
            failCast(reasonFor(stage), why);
            dropActiveCastMedia(true);
        } else {
            failStream(picture_.stream, reasonFor(stage), why);
        }
        convergePicture();
    };
    if (const std::optional<PictureLink::Failure> failure = picture_.link->failure()) {
        failed(failure->stage, failure->unusable
                                   ? std::string("the encoder gave hardly a frame that can be sent")
                                   : std::string("the ") + stageName(failure->stage) +
                                         " stopped by itself (" + std::to_string(failure->code) +
                                         ")");
        return;
    }
    const auto now = Clock::now();
    const std::optional<PictureLink::Owed> owed = picture_.link->owed(now);
    // The time the pipeline took to start is not time it kept a frame waiting.
    const auto runs = now - picture_.startedAt;
    if (owed && std::min(owed->waited, runs) >= PICTURE_OWED_FOR) {
        failed(owed->stage,
               std::string("the ") + stageName(owed->stage) + " did not answer for a second");
        return;
    }
    if (runs >= PICTURE_OWED_FOR) pictureWorks();
}

void ScreenService::watchSound() {
    if (audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) && externalSoundSink_.failed()) {
        audioHub_.removeSubscriber(GAMESTREAM_ATTACHMENT_ID);
        audioSubscribers_.erase(GAMESTREAM_ATTACHMENT_ID);
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            externalSoundActive_ = false;
            externalSoundGen_ = 0U;
        }
        externalStopCv_.notify_all();
        if (audioSubscribers_.empty()) {
            detachSound();
            takeSoundAway(SoundReason::CaptureFailed, "the capture stopped by itself");
        }
        return;
    }
    if (!audioPortStarted_) return;
    const std::optional<int64_t> failure = audioHub_.lastFailure();
    if (!failure) return;
    failSound(SoundReason::CaptureFailed, *failure, "the capture stopped by itself");
}

// ---- the operator's consent and check ------------------------------------------------------

void ScreenService::answerConsent() {
    std::shared_ptr<std::promise<void>> asked;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        asked = consent_;
    }
    if (!asked) return;
    blockingRegion("screen.consent");
    waitingForConsent_.store(true, std::memory_order_seq_cst);
    const PictureSupport after = ports_.picture.requestConsent();
    waitingForConsent_.store(false, std::memory_order_seq_cst);
    if (after.reason == PictureReason::None) note(LogLevel::INFO, "Screen permission granted");
    refreshSupport();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        consent_.reset();
    }
    asked->set_value();
}

void ScreenService::answerCheck() {
    std::shared_ptr<std::promise<ScreenCheck>> asked;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        asked = check_;
    }
    if (!asked) return;
    const ScreenCheck answer = runCheck();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        check_.reset();
    }
    asked->set_value(answer);
}

ScreenCheck ScreenService::runCheck() {
    ScreenCheck out;
    const auto step = [this](CheckStep now) { checkStep_.store(now, std::memory_order_seq_cst); };
    step(CheckStep::Capture);
    // Read again, so the lines beside the button say what the check does.
    HostSupport host = refreshSupport();
    if (host.picture.reason == PictureReason::NotPermitted) {
        blockingRegion("screen.consent");
        waitingForConsent_.store(true, std::memory_order_seq_cst);
        ports_.picture.requestConsent();
        waitingForConsent_.store(false, std::memory_order_seq_cst);
        host = refreshSupport();
    }
    out.encoder = host.picture.encoderName;
    out.softwareEncoder = host.picture.softwareEncoder;
    if (picture_.stream != 0 || !multiPictures_.empty()) {
        checkLivePicture(host.picture, out);
    } else {
        checkPicture(host.picture, out);
    }
    step(CheckStep::Sound);
    checkSound(host.sound, out);
    step(CheckStep::Send);
    checkPort(out);
    step(CheckStep::None);
    out.sendBufferBytes = sendBufferBytes();
    wake_->notify(); // whatever came in while this used the wake
    if (out.ok()) {
        note(LogLevel::INFO, "The check of the screen and the sound worked");
    } else {
        note(LogLevel::WARN, std::string("The check of the screen and the sound failed: ") +
                                 checkStepName(out.failedStep) + ", " + out.reason + " (" +
                                 std::to_string(out.code) + ")");
    }
    return out;
}

void ScreenService::checkPicture(const PictureSupport& support, ScreenCheck& out) {
    const bool encodes = support.screen.encoderCount != 0;
    if (support.reason != PictureReason::None || !encodes) {
        const PictureReason why =
            support.reason != PictureReason::None ? support.reason : PictureReason::NoEncoder;
        out.fail(stepOf(why), reasonName(why), support.detail, support.code);
        return;
    }
    const HostEncoder& encoder = support.screen.encoders[0];
    out.codec = encoder.codec;
    const auto even = [](uint32_t size) { return size - size % 2; };
    const VideoParams video{encoder.codec, even(std::min(support.screen.width, encoder.maxWidth)),
                            even(std::min(support.screen.height, encoder.maxHeight)),
                            std::max(support.screen.refreshHz, 1U)};
    const SendLimits limits = limitsFor(video, 1, support.maxReferenceDistance);
    const auto wake = [](void* target) noexcept {
        static_cast<satellite::TimedWake*>(target)->notify();
    };
    PictureLink link(limits.maxFrameBytes, ports_.picture, {wake, wake_.get()});
    PictureStart checkStart;
    checkStart.video = video;
    checkStart.bitsPerSecond = limits.bitrate.startBps;
    checkStart.maxFrameBytes = limits.maxFrameBytes;
    const PictureStartResult started =
        onPort([&] { return ports_.picture.start(checkStart, link); });
    if (!started.started) {
        out.fail(stepOf(started.stage), reasonName(started.reason), started.detail, started.code);
        failPicture(started.reason, started.detail);
        return;
    }
    const uint32_t meanEncodeUs = runPicture(link, video, limits, out);
    const std::optional<PictureBreak> broke = whatBroke(link, out.frames);
    onPort([this] { ports_.picture.stop(); });
    if (broke) return failPictureCheck(*broke, support, out);
    out.captured = support.screen;
    out.meanEncodeUs = meanEncodeUs;
    pictureWorks();
}

// One frame after another for a second, as a stream asks for them. The mean time to encode one.
uint32_t ScreenService::runPicture(PictureLink& link, const VideoParams& video,
                                   const SendLimits& limits, ScreenCheck& out) {
    const auto frameTime = std::chrono::microseconds(limits.bitrate.frameIntervalUs);
    const auto endsAt = Clock::now() + CHECK_RUNS_FOR;
    auto nextAt = Clock::now();
    uint64_t encodeUs = 0;
    bool waiting = false;
    while (Clock::now() < endsAt && !link.failure() && !stopping_.load(std::memory_order_seq_cst)) {
        if (!waiting && Clock::now() >= nextAt) {
            PictureOrder order;
            order.kind = out.frames == 0 ? PictureOrderKind::Keyframe : PictureOrderKind::Again;
            order.frame = out.frames + 1;
            order.refFrame = out.frames;
            order.bitsPerSecond = limits.bitrate.startBps;
            order.targetBytes = static_cast<uint32_t>(order.bitsPerSecond / 8 / video.fps);
            order.maxBytes = limits.maxFrameBytes;
            link.offer(order);
            waiting = true;
            nextAt = std::max(nextAt + frameTime, Clock::now());
        }
        wake_->wait(waiting ? endsAt : nextAt);
        if (link.answer() == PictureLink::Answer::None) continue;
        waiting = false;
        if (const PictureRing::Cell* cell = link.ring().next()) {
            encodeUs += cell->encodeUs;
            out.frames++;
            link.ring().take();
        }
    }
    return out.frames == 0 ? 0 : static_cast<uint32_t>(encodeUs / out.frames);
}

// What a device is being shown proves it, and is left alone.
void ScreenService::checkLivePicture(const PictureSupport& support, ScreenCheck& out) {
    if (picture_.stream == 0 && !multiPictures_.empty()) {
        const AttachedMultiPicture& live = multiPictures_.begin()->second;
        out.codec = live.video.codec;
        const auto endsAt = Clock::now() + CHECK_RUNS_FOR;
        while (out.frames == 0 && Clock::now() < endsAt && live.link != nullptr &&
               !live.link->failure()) {
            {
                const std::lock_guard<TrackedMutex> lock(mutex_);
                if (const ScreenLane* lane = lanes_.find(live.stream)) {
                    out.frames = static_cast<uint32_t>(
                        lane->status.framesSent.load(std::memory_order_relaxed));
                    out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
                }
            }
            if (out.frames == 0) wake_->wait(Clock::now() + LIVE_LOOK_EVERY);
        }
        if (live.link != nullptr) {
            if (const std::optional<PictureBreak> broke = whatBroke(*live.link, out.frames)) {
                out.meanEncodeUs.reset();
                return failPictureCheck(*broke, support, out);
            }
        }
        out.captured = support.screen;
        pictureWorks();
        return;
    }
    out.codec = picture_.video.codec;
    if (picture_.stream == GAMESTREAM_ATTACHMENT_ID) {
        const auto endsAt = Clock::now() + CHECK_RUNS_FOR;
        while (out.frames == 0 && Clock::now() < endsAt && !externalPictureSink_.failed()) {
            out.frames = externalPictureSink_.framesSent();
            if (out.frames == 0) wake_->wait(Clock::now() + LIVE_LOOK_EVERY);
        }
        if (externalPictureSink_.failed() || out.frames == 0) {
            return failPictureCheck(PictureBreak{PictureStage::Capture, "no frame came", 0},
                                    support, out);
        }
        out.captured = support.screen;
        pictureWorks();
        return;
    }
    const auto endsAt = Clock::now() + CHECK_RUNS_FOR;
    while (out.frames == 0 && Clock::now() < endsAt && !picture_.link->failure()) {
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            if (picture_.stream == CAST_ATTACHMENT_ID) {
                if (const CastLane* lane = lanes_.cast()) {
                    out.frames = static_cast<uint32_t>(
                        lane->status.framesSent.load(std::memory_order_relaxed));
                    out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
                }
            } else if (const ScreenLane* lane = lanes_.find(picture_.stream)) {
                out.frames =
                    static_cast<uint32_t>(lane->status.framesSent.load(std::memory_order_relaxed));
                out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            }
        }
        if (out.frames == 0) wake_->wait(Clock::now() + LIVE_LOOK_EVERY);
    }
    if (const std::optional<PictureBreak> broke = whatBroke(*picture_.link, out.frames)) {
        out.meanEncodeUs.reset();
        return failPictureCheck(*broke, support, out);
    }
    out.captured = support.screen;
    pictureWorks();
}

// The PC said that it could. Why it did not is what it says now, or the last of the reasons.
void ScreenService::failPictureCheck(const PictureBreak& broke, const PictureSupport& support,
                                     ScreenCheck& out) {
    PictureReason why = refreshSupport().picture.reason;
    if (why == PictureReason::None) {
        why = PictureReason::GraphicsFailed;
        failPicture(why, broke.words);
    }
    if (broke.stage == PictureStage::Encode) out.captured = support.screen;
    out.fail(stepOf(broke.stage), reasonName(why), broke.words, broke.code);
}

void ScreenService::checkSound(const SoundSupport& support, ScreenCheck& out) {
    const auto failed = [&](SoundReason why, const std::string& words, int64_t code) {
        out.fail(CheckStep::Sound, reasonName(why), words, code);
    };
    // SAT-P0-4: never stop or restart ports_.sound while ANY stream (native, Cast,
    // AudioCaptureHub subscriber, or GameStream external audio) is actively capturing.
    if (audioPortStarted_ && audioHub_.hasActiveSubscribers()) {
        if (audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) && externalSoundSink_.failed()) {
            return failed(SoundReason::CaptureFailed, "it stopped by itself", 0);
        }
        if (const std::optional<int64_t> code = audioHub_.lastFailure()) {
            return failed(SoundReason::CaptureFailed, "it stopped by itself", *code);
        }
        out.heard = true;
        return;
    }
    if (soundFeed_) { // a device is being played it, which is left alone too
        const std::optional<int64_t> code = soundFeed_->failure();
        if (code) return failed(SoundReason::CaptureFailed, "it stopped by itself", *code);
        out.heard = true;
        return;
    }
    if (support.reason != SoundReason::None) {
        return failed(support.reason, support.detail, support.code);
    }
    FirstSound sound(*wake_);
    const SoundStartResult started = onPort([&] { return ports_.sound.start(sound); });
    if (!started.started) {
        takeSoundAway(started.reason, started.detail);
        return failed(started.reason, started.detail, started.code);
    }
    // A source that gives nothing while nothing plays on the PC has not failed.
    const auto endsAt = Clock::now() + CHECK_HEARS_WITHIN;
    while (!sound.isOver() && Clock::now() < endsAt) wake_->wait(endsAt);
    onPort([this] { ports_.sound.stop(); });
    if (const std::optional<int64_t> code = sound.failure()) {
        takeSoundAway(SoundReason::CaptureFailed, "it stopped by itself");
        return failed(SoundReason::CaptureFailed, "it stopped by itself", *code);
    }
    out.heard = true;
    giveSoundBack();
}

// Whether the port is free. The lane has it while the switch is on; otherwise it is opened
// for a moment, and nothing is sent.
void ScreenService::checkPort(ScreenCheck& out) {
    if (trouble().stoppedResponding) return out.fail(CheckStep::Send, NOT_RESPONDING);
    bindAgainAt_.reset(); // now, and not when it was due
    convergeLanes();
    if (lanes_.running()) return;
    std::string error;
    const bool isFree = !portTaken_.load(std::memory_order_seq_cst) &&
                        onPort([&] { return ports_.socket.open(settings_.port(), error); });
    ports_.socket.close();
    if (!isFree) out.fail(CheckStep::Send, PORT_IN_USE, error);
}

} // namespace satellite::screen
