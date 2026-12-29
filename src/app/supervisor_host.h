// SPDX-License-Identifier: LGPL-3.0-or-later

// Narrow host interfaces for the four RoleOwned<..., ThreadRole::ScreenWorker>
// supervisors. Decouples every supervisor from ScreenService internals (zero
// `friend class` declarations), routes declarative ConvergencePlan snapshots,
// and enables < 1 ms single-threaded deterministic unit testing.
#pragma once

#include "adapters/screen/audio_capture_hub.h"
#include "adapters/screen/encode_pipeline_pool.h"
#include "app/cast_media_bridge.h"
#include "app/screen_check.h"
#include "app/screen_worker_context.h"
#include "core/ports.h"
#include "core/screen/cast_port.h"
#include "core/screen/keep_awake_port.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_api.h"
#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_crypto_port.h"
#include "core/screen/sound_port.h"
#include "core/screen/virtual_display_pool.h"
#include "core/screen/virtual_display_port.h"
#include "core/sys/timed_wake.h"

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace satellite::screen {

class CastLane;
struct CastLaneSetup;
class ScreenLane;

template <typename Host, typename Fn> auto invokeOnPort(Host& host, Fn&& fn) {
    if constexpr (std::is_void_v<std::invoke_result_t<Fn>>) {
        host.runOnPort([&] { std::forward<Fn>(fn)(); });
    } else {
        std::optional<std::invoke_result_t<Fn>> result;
        host.runOnPort([&] { result.emplace(std::forward<Fn>(fn)()); });
        if (!result.has_value()) { std::abort(); }
        return std::move(*result);
    }
}

// ---- AudioPipelineSupervisor narrow host ----

struct WantedAudioRuntime {
    uint8_t channels = 2U;
    uint32_t ptimeMs = 5U;
    bool inbandFec = false;
    bool isExternal = false;
    uint64_t externalGen = 0U;
    AudioRouteMode route = AudioRouteMode::WithStream;
    AudioSourceKind source = AudioSourceKind::SystemDefault;
    uint32_t targetPid = 0U;
    SoundRing* ring = nullptr;
};

struct AudioConvergenceSnapshot {
    ConvergencePlan plan{};
    bool soundHealthy = false;
    bool stopping = false;
    std::map<uint32_t, WantedAudioRuntime> wanted;
    SoundStrategy configuredStrategy = SoundStrategy::Auto;
    SoundStrategy effectiveStrategy = SoundStrategy::Auto;
    bool anyRouteBoth = false;
    AudioSourceKind wantedSource = AudioSourceKind::SystemDefault;
    uint32_t wantedTargetPid = 0U;
};

class IAudioSupervisorHost {
  public:
    virtual ~IAudioSupervisorHost() = default;

    virtual AudioConvergenceSnapshot snapshotAudioConvergence() = 0;
    virtual bool tryActivateExternalAudio(uint64_t externalGen, uint8_t channels) = 0;
    virtual void onExternalAudioDetached() = 0;

    virtual ISoundPort& soundPort() noexcept = 0;
    virtual AudioCaptureHub& audioHub() noexcept = 0;
    virtual ExternalSoundSink& externalSoundSink() noexcept = 0;
    virtual PictureLink::Wake senderWake() noexcept = 0;

    virtual void updateAudioRuntimeState(uint8_t capturedChannels, bool audioRecovering,
                                         bool soundStrategyLocked) = 0;
    virtual void onSoundFailed(SoundReason reason, int64_t code, const std::string& detail) = 0;
    virtual void onSoundTemporarilyUnavailable(SoundReason reason, const std::string& detail) = 0;
    virtual void runOnPort(const std::function<void()>& fn) = 0;
};

// ---- CastSessionSupervisor narrow host ----

struct CastDiscoveryDemand {
    bool asked = false;
    bool castChanged = false;
    CastRef activeCastRef = 0U;
    uint32_t castPlay = 0U;
};

class ICastSupervisorHost {
  public:
    virtual ~ICastSupervisorHost() = default;

    virtual ICastPort& castPort() noexcept = 0;
    virtual IScreenCryptoPort& crypto() noexcept = 0;
    virtual cast::CastMediaBridge* castMediaBridge() noexcept = 0;
    virtual bool isStopping() const noexcept = 0;
    virtual bool isSoundHealthy() const noexcept = 0;

    virtual bool ensureLanesRunning() = 0;
    virtual uint16_t boundMediaPort() const noexcept = 0;
    virtual HostScreen currentHostScreen() = 0;
    virtual ArtLookupResult lookupArtOffLock(std::string_view appId, AppArtVariant variant) = 0;

    virtual void openCastLane(const CastLaneSetup& setup) = 0;
    virtual void dropCastLane() = 0;
    virtual CastLane* findCastLane(uint64_t laneId) noexcept = 0;
    virtual CastLane* activeCastLane() noexcept = 0;
    virtual bool installCastSrtpKeys(uint64_t laneId, const SrtpKeyMaterial& keys) = 0;
    virtual void setCastLaneSound(bool sound) = 0;
    virtual void wakeSender() noexcept = 0;
    virtual void detachCastFromPipelines() = 0;

    virtual std::optional<CastRef> takePendingCastStop() = 0;
    virtual CastDiscoveryDemand takeCastDiscoveryDemand() = 0;
    virtual bool applyCastDiscoveryResult(uint32_t castPlay, CastSearch found,
                                          const std::optional<CastPicture>& picture,
                                          bool updateMetrics) = 0;

    virtual void onCastFailed(EndReason reason, const std::string& why) = 0;
    virtual void runOnPort(const std::function<void()>& fn) = 0;
    virtual void log(LogLevel level, const std::string& msg) const = 0;
};

// ---- PicturePipelineSupervisor narrow host ----

struct WantedVideoRuntime {
    uint32_t streamId = 0U;
    bool isCast = false;
    bool isExternal = false;
    std::string displaySourceId;
    DisplaySourceKind displayKind = DisplaySourceKind::Physical;
    bool nonPrimaryAttach = false;
    uint64_t virtualLeaseId = 0ULL;
    StreamParams params{};
    VideoParams video{};
    ViewerDescriptor viewer{};
    QuickSettings quickSettings{};
    HdrMode hdrMode = HdrMode::Auto;
    DisplayStrategy effectiveDisplayStrategy = DisplayStrategy::Auto;
    bool matchClientMode = true;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    std::string viewerDeviceId;
    uint64_t externalBitrateBps = 20'000'000ULL;
    uint8_t externalSlot = 1U;
    uint64_t externalGen = 0ULL;
    bool allocatingDisplay = false;
};

struct PictureConvergenceSnapshot {
    ConvergencePlan plan{};
    bool hasEncodePool = false;
    bool castReady = false;
    bool hasExternalMedia = false;
    bool stopping = false;
    bool pictureHealthy = false;
    uint32_t maxReferenceDistance = 1U;
    uint32_t windowsBuild = 0U;
    VirtualDisplayDriverId virtualDriverId = VirtualDisplayDriverId::None;
    bool blankPhysicalSupported = false;
    DisplayStrategy configuredDisplayStrategy = DisplayStrategy::Auto;
    bool configuredMatchClientMode = true;
    RefreshMultiplier configuredRefreshMultiplier = RefreshMultiplier::X2;
    bool configuredBlankPhysicalMonitors = false;
    HdrMode configuredHdrMode = HdrMode::Auto;
    std::string configuredPhysicalDisplayId;
    uint64_t externalPictureGen = 0ULL;
    std::map<uint32_t, WantedVideoRuntime> wantedMulti;
    std::optional<WantedVideoRuntime> wantedCastSingle;
    std::optional<WantedVideoRuntime> wantedExternalSingle;
};

class IPictureSupervisorHost {
  public:
    virtual ~IPictureSupervisorHost() = default;

    virtual bool takeRestoreDisplaysRequested() noexcept = 0;
    virtual bool isRestoreDisplaysRequested() const noexcept = 0;
    virtual void onPhysicalDisplaysRestored(bool physicalBlanked) = 0;

    virtual std::vector<PendingVirtualAcquire> takePendingVirtualAcquires() = 0;
    virtual std::vector<uint64_t> takePendingVirtualLeaseReleases() = 0;
    virtual bool streamStillExists(uint32_t streamId) = 0;
    virtual bool commitVirtualDisplayAcquired(uint32_t streamId, const std::string& sourceId,
                                              VirtualDisplayHandle handle,
                                              const VirtualDisplayHandleInfo& info) = 0;
    virtual void onVirtualDisplayAcquireFailed(const std::string& sourceId, EndReason reason) = 0;
    virtual void onVirtualDisplayFirstFrames(const std::vector<std::string>& sourceIds) = 0;
    // Item 7: Layer 1-4 physical monitor blanking driven strictly off ScreenPicture
    // (on ThreadRole::ScreenWorker via onPort) once the virtual display delivers Frame 1+.
    virtual bool maybeBlankPhysicalMonitorsForVirtual(const std::string& osVirtualDisplayId,
                                                      uint64_t virtualFramesDelivered) {
        (void)osVirtualDisplayId;
        (void)virtualFramesDelivered;
        return false;
    }

    virtual PictureConvergenceSnapshot snapshotPictureConvergence() = 0;
    virtual bool hasAnyCastStream() = 0;

    virtual IPicturePort& picturePort() noexcept = 0;
    virtual IPicturePort& poolWakePort() noexcept = 0;
    virtual IDisplayTopologyPort& topologyPort() noexcept = 0;
    virtual IVirtualDisplayPool* virtualDisplayPool() noexcept = 0;
    virtual IKeepAwakePort& keepAwakePort() noexcept = 0;
    virtual ScreenWorkerEncodePool& encodePool() noexcept = 0;
    virtual CursorLaneFanout& cursorFanout() noexcept = 0;
    virtual ExternalPictureSink& externalPictureSink() noexcept = 0;
    virtual PictureLink::Wake senderWake() noexcept = 0;

    virtual PictureLink* bindLanePicture(uint32_t streamId, bool isCast, IPicturePort& orderPort,
                                         const SendLimits& limits,
                                         ScreenLane** outCursorLane = nullptr) = 0;
    virtual void clearLanePicture(uint32_t streamId, bool isCast) = 0;
    virtual ScreenLane* findNativeLane(uint32_t streamId) = 0;

    virtual bool tryActivateExternalPicture(uint64_t externalGen, bool inPlaceReconfigure,
                                            uint64_t bitrateBps, uint32_t fps,
                                            uint32_t maxFrameBytes) = 0;
    virtual void onExternalPictureDetached() = 0;

    virtual void recordActiveDisplayStrategy(DisplayStrategy activeStrategy,
                                             std::optional<DisplayStrategyPreference> viewerPref,
                                             bool physicalBlanked) = 0;
    virtual void onPictureFailed(PictureReason reason, const std::string& detail) = 0;
    virtual void onPictureWorking() = 0;
    virtual void onStreamFailed(uint32_t streamId, EndReason reason, const std::string& why) = 0;
    virtual void onCastPictureFailed(EndReason reason, const std::string& why) = 0;

    virtual void runOnPort(const std::function<void()>& fn) = 0;
    virtual void log(LogLevel level, const std::string& msg) const = 0;
};

// ---- ScreenSelfCheckRunner narrow host (includes ERR-R4-04 orderWakePort & VDD) ----

struct SelfCheckHostSupport {
    PictureSupport picture{};
    SoundSupport sound{};
};

struct LivePictureProgress {
    uint32_t frames = 0U;
    std::optional<uint32_t> meanEncodeUs;
};

class ISelfCheckHost {
  public:
    virtual ~ISelfCheckHost() = default;

    virtual void setCheckStep(CheckStep step) noexcept = 0;
    virtual void setWaitingForConsent(bool waiting) noexcept = 0;
    virtual SelfCheckHostSupport refreshHostSupport() = 0;
    virtual bool isStopping() const noexcept = 0;

    virtual bool hasActivePicture() noexcept = 0;
    virtual const AttachedPicture& activeSinglePicture() noexcept = 0;
    virtual const std::map<uint32_t, AttachedMultiPicture>& activeMultiPictures() noexcept = 0;
    virtual LivePictureProgress readLivePictureProgress(uint32_t streamId, bool isCast) = 0;

    // SAT-P0-4: never stop/restart ISoundPort while any audio stream is active.
    virtual bool hasActiveAudio() noexcept = 0;
    virtual bool hasExternalAudioSubscriber() noexcept = 0;

    virtual bool hasEncodePool() const noexcept = 0;
    virtual ScreenWorkerEncodePool& encodePool() noexcept = 0;
    virtual IPicturePort& picturePort() noexcept = 0;
    // ERR-R4-04: order wake port matching the active encode pipeline (poolWakePort_ or
    // picturePort).
    virtual IPicturePort& orderWakePort() noexcept = 0;
    virtual IVirtualDisplayPool* virtualDisplayPool() noexcept = 0;
    virtual ISoundPort& soundPort() noexcept = 0;
    virtual AudioCaptureHub& audioHub() noexcept = 0;
    virtual ExternalPictureSink& externalPictureSink() noexcept = 0;
    virtual ExternalSoundSink& externalSoundSink() noexcept = 0;
    virtual IMediaSocket& mediaSocket() noexcept = 0;
    virtual satellite::TimedWake& workerWake() noexcept = 0;

    virtual bool isStoppedResponding() const noexcept = 0;
    virtual bool isPortTaken() const noexcept = 0;
    virtual uint16_t configuredPort() const = 0;
    virtual size_t sendBufferBytes() const noexcept = 0;
    virtual bool ensureLanesRunningForCheck() = 0;

    virtual void onPictureFailed(PictureReason reason, const std::string& detail) = 0;
    virtual void onPictureWorking() = 0;
    virtual void onSoundTemporarilyUnavailable(SoundReason reason, const std::string& detail) = 0;
    virtual void onSoundRecovered() = 0;

    virtual void runOnPort(const std::function<void()>& fn) = 0;
    virtual void log(LogLevel level, const std::string& msg) const = 0;
};

} // namespace satellite::screen
