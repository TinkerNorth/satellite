// SPDX-License-Identifier: LGPL-3.0-or-later

// Unified pure-core screen domain reducer composing 6 orthogonal sub-domains:
//   * DisplayCatalog     — physical/virtual display sources, opaque IDs, SAT-P0-2 GC
//   * AppSessionState    — app launch, close grace / force escalation, D-99 exit grace
//   * InputGovernance    — least-privilege input policies, MS-SAT-5 close auth, panic mute
//   * StreamNegotiator   — parameter resolution, bitrate buckets, atomic PATCH classifier
//   * EndedStreamLog     — ended-stream audit records & lapse timers
//   * LegacyScreenBridge — quarantined Protocol v6/v7 single-picture semantics
//
// Zero OS headers, zero sockets, zero locks.
#pragma once

#include "core/screen/app_session_state.h"
#include "core/screen/display_catalog.h"
#include "core/screen/ended_stream_log.h"
#include "core/screen/input_governance.h"
#include "core/screen/legacy_screen_bridge.h"
#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_domain_types.h"
#include "core/screen/screen_epoch.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

struct DomainCreateStreamOutcome {
    DomainError error = DomainError::None;
    uint32_t streamId = 0U;
    std::string displaySourceId;
    bool needsVirtualDisplayCreate = false;
    uint32_t maxVirtualDisplays = DEFAULT_MAX_VIRTUAL_DISPLAYS;
    std::string fallbackAttachDisplayId;
    std::string installedVersion;
    std::string bundledVersion;
    std::vector<uint32_t> evictedStreams;
    std::vector<uint64_t> releasedVirtualLeases;
    DomainEffects effects;
};

struct DomainPatchStreamOutcome {
    DomainError error = DomainError::None;
    uint8_t fastPath = 1U; // 1: rate/pacing/audioRoute, 2: in-place rebind, 3: new streamId
    uint32_t streamId = 0U;
    uint32_t replacedStreamId = 0U;
    bool displayChanged = false;
    std::string detachedDisplayId;
    bool releaseDetachedVirtualDisplay = false;
    uint64_t releasedVirtualLeaseId = 0ULL;
    bool needsVirtualDisplayCreate = false;
    DomainEffects effects;
};

struct DomainDeleteStreamOutcome {
    DomainError error = DomainError::None;
    bool existed = false;
    StreamTransport transport = StreamTransport::NativeUdp;
    std::string detachedDisplayId;
    bool releaseVirtualDisplay = false;
    uint64_t releasedVirtualLeaseId = 0ULL;
    DomainEffects effects;
};

struct DomainCloseAppOutcome {
    DomainCloseResult result = DomainCloseResult::Ok;
    DomainEffects effects;
};

class ScreenDomain {
  public:
    explicit ScreenDomain(ScreenEpoch& epoch, uint64_t closeWaitUs = APP_CLOSE_WAIT_US) noexcept;
    ScreenDomain(const ScreenDomain&) = delete;
    ScreenDomain& operator=(const ScreenDomain&) = delete;

    // ---- Configuration & host capability updates ----
    void setCapabilities(const HostCapabilitiesState& caps);
    const HostCapabilitiesState& capabilities() const noexcept { return caps_; }
    void setHostSoundAvailable(bool available) noexcept { caps_.hostSoundAvailable = available; }
    void setAudioRuntimeState(uint8_t capturedChannels, bool audioRecovering,
                              bool soundStrategyLocked) noexcept {
        caps_.capturedAudioChannels = capturedChannels;
        caps_.audioRecovering = audioRecovering;
        caps_.soundStrategyLocked = soundStrategyLocked;
    }
    void setActiveDisplayStrategy(DisplayStrategy strategy) noexcept {
        caps_.activeDisplayStrategy = strategy;
    }

    void setOnGameExit(OnGameExit mode) noexcept { apps_.setOnGameExit(mode); }
    OnGameExit onGameExit() const noexcept { return apps_.onGameExit(); }
    void setExitGraceUs(uint64_t graceUs) noexcept { apps_.setExitGraceUs(graceUs); }
    void setLauncherApp(std::optional<AppRef> app) noexcept { apps_.setLauncherApp(app); }

    void syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical) {
        displays_.syncPhysicalDisplays(physical);
    }

    DomainEffects onHostScreenChanged(const HostScreen& physicalHost, const HostScreen& virtualHost,
                                      uint32_t freshStreamId);
    void updateHostScreenInPlace(const HostScreen& physicalHost,
                                 const HostScreen& virtualHost) noexcept;

    HostScreen envelopeForDisplay(std::string_view displayId, bool forVirtual) const noexcept {
        return displays_.envelopeForDisplay(caps_, displayId, forVirtual);
    }

    // ---- Commands ----
    DomainLegacyPutOutcome cmdLegacyPut(DeviceRef caller, std::string_view callerDeviceId,
                                        std::string_view callerDeviceName, DeviceRole callerRole,
                                        const ScreenPut& write, uint32_t freshStreamId,
                                        uint64_t nowUs, uint32_t freshCastStreamId = 0U);

    DomainCreateStreamOutcome cmdCreateStream(DeviceRef caller, std::string_view callerDeviceId,
                                              std::string_view callerDeviceName,
                                              DeviceRole callerRole, const CreateStreamRequest& req,
                                              uint32_t freshStreamId, uint64_t nowUs);

    DomainPatchStreamOutcome cmdPatchStream(DeviceRef caller, DeviceRole callerRole,
                                            uint32_t streamId, const PatchStreamRequest& patch,
                                            uint32_t freshStreamId, uint64_t nowUs);

    DomainDeleteStreamOutcome cmdDeleteStream(DeviceRef caller, DeviceRole callerRole,
                                              uint32_t streamId, bool stopApp, uint64_t nowUs);

    DomainCloseAppOutcome cmdCloseApp(DeviceRef caller, DeviceRole callerRole,
                                      std::optional<AppRef> app, uint64_t nowUs,
                                      bool force = false);

    DomainError cmdSetInputPolicy(DeviceRef caller, DeviceRole callerRole, uint32_t streamId,
                                  InputControlMode requestedMode, DomainEffects& effects);
    DomainError cmdSetPanicMute(DeviceRole callerRole, bool muted, DomainEffects& effects);

    DomainCreateStreamOutcome cmdStartCastAdmin(CastRef castRef, bool sound, uint32_t freshStreamId,
                                                uint64_t nowUs);
    DomainEffects cmdStopEverywhere(EndReason reason);

    DomainCreateStreamOutcome cmdRegisterExternalPeer(uint32_t streamId, std::string_view clientId,
                                                      std::string_view clientName,
                                                      const std::string& targetDisplayId,
                                                      const VideoParams& video, bool withAudio,
                                                      uint8_t audioChannels, uint64_t nowUs);
    DomainDeleteStreamOutcome cmdUnregisterExternalPeer(uint32_t streamId, EndReason reason);

    // ---- Asynchronous / platform events ----
    DomainEffects onAppsUpdated(const AppPresences& apps, uint32_t revision = 0U);
    DomainEffects onAppStartFailed(AppRef app);
    DomainEffects onAppCloseRefused(AppRef app);

    void onVirtualDisplayAcquired(const std::string& sourceId, uint64_t leaseId, uint32_t width,
                                  uint32_t height, uint32_t refreshHz, bool hdr10);
    DomainEffects onVirtualDisplayAcquireFailed(const std::string& sourceId, EndReason reason);
    void onVirtualDisplayFirstFrame(const std::string& sourceId) noexcept {
        displays_.onVirtualDisplayFirstFrame(sourceId);
    }
    void onPhysicalMonitorsBlankedChanged(bool blanked) noexcept {
        caps_.physicalMonitorsBlanked = blanked;
    }

    DomainEffects onStreamFailed(uint32_t streamId, EndReason reason);
    DomainEffects onCastFailed(CastRef castRef, EndReason reason);
    DomainEffects onHostSoundAvailabilityChanged(bool available, uint8_t maxChannels = 2U,
                                                 uint8_t capturedChannels = 2U);
    DomainEffects onSoundFailed();

    DomainEffects onSessionEnded(DeviceRef device, EndReason reason);
    DomainEffects onDeviceRemoved(DeviceRef device);

    DomainEffects onTick(uint64_t nowUs);
    std::optional<uint64_t> nextDueUs() const noexcept;
    void forgetDevice(DeviceRef device);

    // ---- Read-only queries ----
    ScreenEpoch& epoch() noexcept { return epoch_; }
    uint32_t currentEpoch() const noexcept { return epoch_.current(); }
    const std::vector<DisplaySourceState>& displays() const noexcept {
        return displays_.displays();
    }
    const std::vector<ManagedStream>& managedStreams() const noexcept { return streams_; }
    const std::vector<EndedStreamRecord>& endedRecords() const noexcept { return ended_.records(); }
    std::optional<ScreenView::Ended> latestEndedFor(DeviceRef caller) const noexcept {
        return ended_.latestFor(caller);
    }

    const StreamEntry* findStream(uint32_t streamId) const noexcept;
    const StreamEntry* findDevicePrimaryStream(DeviceRef device) const noexcept;
    const StreamEntry* findCastStream(CastRef castRef) const noexcept;
    const StreamEntry* findAnyCastStream() const noexcept;
    const DisplaySourceState* findDisplay(std::string_view sourceId) const noexcept {
        return displays_.find(sourceId);
    }
    std::string primaryPhysicalDisplayId() const {
        return displays_.primaryPhysicalDisplayId(caps_);
    }

    uint32_t activeVirtualDisplayCount() const noexcept {
        return displays_.activeVirtualDisplayCount();
    }
    uint32_t activeCastStreamCount() const noexcept;
    uint32_t activeStreamCount() const noexcept { return static_cast<uint32_t>(streams_.size()); }
    bool panicMutedGuests() const noexcept { return governance_.panicMutedGuests(); }

    bool shouldBlankPhysicalMonitors() const noexcept {
        return displays_.shouldBlankPhysicalMonitors(streams_);
    }
    bool shouldMuteHostSpeakers() const noexcept;
    bool hasAnyActiveAudioStream() const noexcept;
    bool hasAnyActiveMedia() const noexcept { return !streams_.empty(); }
    uint8_t requiredCaptureChannels() const noexcept;
    bool canResetDisplayMode(std::string_view sourceId) const noexcept {
        return displays_.canResetDisplayMode(sourceId);
    }

    // Legacy projection helpers consumed by screen_projections.cpp.
    const AppPresences& apps() const noexcept { return apps_.apps(); }
    const AppFlags& closingApps() const noexcept { return apps_.closingApps(); }
    const AppCloseStates& closeStates() const noexcept { return apps_.closeStates(); }
    std::optional<AppRef> currentApp() const noexcept { return apps_.currentApp(); }
    bool appStarting() const noexcept { return apps_.appStarting(); }
    bool namesApp(AppRef app) const noexcept { return apps_.namesApp(app) || ended_.namesApp(app); }
    ScreenPlaces legacyPlaces() const noexcept { return legacy_.places(); }
    SoundRoute legacySoundRoute() const noexcept { return legacy_.soundRoute(); }
    Place legacyPicturePlace() const noexcept { return legacy_.picturePlace(); }
    Place legacySoundPlace() const noexcept { return legacy_.soundPlace(); }
    DeviceRef legacyCastSender() const noexcept { return legacy_.castSender(); }

    std::optional<QuickSettings> streamQuickSettings(uint32_t streamId) const noexcept;
    uint32_t activeStreamOf(DeviceRef device) const noexcept;
    StreamInputPolicy defaultInputPolicyFor(DeviceRole role) const noexcept {
        return governance_.defaultInputPolicyFor(caps_, role);
    }

    // Declarative plan consumed by PicturePipelineSupervisor & AudioPipelineSupervisor.
    ConvergencePlan convergencePlan() const;

  private:
    ManagedStream* findManagedMut(uint32_t streamId) noexcept;
    void emitCastViewerCountNoticeIfNeeded(const std::string& displaySourceId, bool joined,
                                           DomainEffects& effects) const;
    bool soundPlays() const noexcept { return caps_.hostSoundAvailable && !soundFailed_; }
    void eraseStreamInternal(size_t idx, EndReason reason, bool recordForOwner,
                             DomainEffects& effects, bool* releasedVirtual = nullptr,
                             uint64_t* releasedLeaseId = nullptr);
    LegacyBridgeContext makeLegacyContext();
    bool endAppTiedStreams(std::optional<AppRef> exitedApp, DomainEffects& effects);
    void bumpEpochAndStampEnded() noexcept;

    ScreenEpoch& epoch_;
    HostCapabilitiesState caps_{};
    bool soundFailed_ = false;

    DisplayCatalog displays_;
    AppSessionState apps_;
    InputGovernance governance_;
    EndedStreamLog ended_;
    LegacyScreenBridge legacy_;
    std::vector<ManagedStream> streams_;
};

} // namespace satellite::screen
