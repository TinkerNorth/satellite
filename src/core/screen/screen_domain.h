// SPDX-License-Identifier: LGPL-3.0-or-later

// Unified pure-core screen domain reducer replacing the legacy ScreenDirector +
// StreamRegistry dual-brain architecture.
//
// Single source of truth for:
//   * DisplaySession[0..12] (physical + refcounted virtual displays with immediate
//     0-attach GC, opaque "virtual:disp-<N>" IDs, and privacy-safe "Virtual Display N" labels)
//   * ViewerStream[0..16] (NativeUdp legacy + v8, CastWebRtc first-class, GameStream)
//   * AppSessionState (launch, running, close grace / StillRunning / force, D-99 onGameExit)
//   * HostCapabilitiesState (3-way Preference / Envelope / RuntimeActive)
//   * Ordered DomainEffects (RestorePhysicalMonitors strictly before ReleaseVirtualDisplay)
//
// Zero OS headers, zero sockets, zero locks.
#pragma once

#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_domain_types.h"
#include "core/screen/screen_epoch.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

struct DomainLegacyPutOutcome {
    PutResult result = PutResult::Ok;
    bool asksForSound = false;
    DomainEffects effects;
};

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
    void setCapabilities(const HostCapabilitiesState& caps) noexcept;
    const HostCapabilitiesState& capabilities() const noexcept { return caps_; }
    HostCapabilitiesState& capabilitiesMut() noexcept { return caps_; }

    void setOnGameExit(OnGameExit mode) noexcept { onGameExit_ = mode; }
    OnGameExit onGameExit() const noexcept { return onGameExit_; }
    void setExitGraceUs(uint64_t graceUs) noexcept { exitGraceUs_ = graceUs; }
    void setLauncherApp(std::optional<AppRef> app) noexcept { launcherApp_ = app; }

    // Synchronizes physical OS displays while preserving all active virtual displays
    // and live attach counts.
    void syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical);

    // Updates HostScreen envelopes; re-evaluates legacy active native picture if its
    // negotiated shape no longer matches (using `freshStreamId` for replacement).
    DomainEffects onHostScreenChanged(const HostScreen& physicalHost, const HostScreen& virtualHost,
                                      uint32_t freshStreamId);
    void updateHostScreenInPlace(const HostScreen& physicalHost,
                                 const HostScreen& virtualHost) noexcept;

    // Computes the exact HostScreen envelope for a specific display ID (Monitor 2 uses
    // Monitor 2's own dimensions/refresh/HDR; virtual uses virtualEnvelope).
    HostScreen envelopeForDisplay(std::string_view displayId, bool forVirtual) const noexcept;

    // ---- Commands ----
    // Legacy v6/v7 POST /api/screen (single-active-picture takeover semantics preserved).
    DomainLegacyPutOutcome cmdLegacyPut(DeviceRef caller, std::string_view callerDeviceId,
                                        std::string_view callerDeviceName, DeviceRole callerRole,
                                        const ScreenPut& write, uint32_t freshStreamId,
                                        uint64_t nowUs, uint32_t freshCastStreamId = 0U);

    // Protocol v8 POST /api/screen/streams (additive multi-stream by default; Admin takeOver).
    DomainCreateStreamOutcome cmdCreateStream(DeviceRef caller, std::string_view callerDeviceId,
                                              std::string_view callerDeviceName,
                                              DeviceRole callerRole, const CreateStreamRequest& req,
                                              uint32_t freshStreamId, uint64_t nowUs);

    // Protocol v8 PATCH /api/screen/streams/:id (Fast Path 1 / 2 / 3).
    DomainPatchStreamOutcome cmdPatchStream(DeviceRef caller, DeviceRole callerRole,
                                            uint32_t streamId, const PatchStreamRequest& patch,
                                            uint32_t freshStreamId, uint64_t nowUs);

    // Protocol v8 DELETE /api/screen/streams/:id (Admin stopping peer emits AdminStopped = 14).
    DomainDeleteStreamOutcome cmdDeleteStream(DeviceRef caller, DeviceRole callerRole,
                                              uint32_t streamId, bool stopApp, uint64_t nowUs);

    // Close running/starting app (MS-SAT-5: requires Admin or active Interactive stream).
    DomainCloseAppOutcome cmdCloseApp(DeviceRef caller, DeviceRole callerRole,
                                      std::optional<AppRef> app, uint64_t nowUs,
                                      bool force = false);

    // Input governance & panic mute.
    DomainError cmdSetInputPolicy(DeviceRef caller, DeviceRole callerRole, uint32_t streamId,
                                  InputControlMode requestedMode, DomainEffects& effects);
    DomainError cmdSetPanicMute(DeviceRole callerRole, bool muted, DomainEffects& effects);

    // Operator loopback / tray Cast launch (uses host-admin ownership).
    DomainCreateStreamOutcome cmdStartCastAdmin(CastRef castRef, bool sound, uint32_t freshStreamId,
                                                uint64_t nowUs);

    // Stop all active streams (Native, Cast, GameStream) with the given reason.
    DomainEffects cmdStopEverywhere(EndReason reason);

    // First-class GameStream external peer lifecycle.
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
    void onVirtualDisplayFirstFrame(const std::string& sourceId) noexcept;
    void onPhysicalMonitorsBlankedChanged(bool blanked) noexcept;

    DomainEffects onStreamFailed(uint32_t streamId, EndReason reason);
    DomainEffects onCastFailed(CastRef castRef, EndReason reason);
    DomainEffects onHostSoundAvailabilityChanged(bool available, uint8_t maxChannels = 2U,
                                                 uint8_t capturedChannels = 2U);
    DomainEffects onSoundFailed();

    // Session disconnected: ends native streams (keeps Cast playing per contract).
    DomainEffects onSessionEnded(DeviceRef device, EndReason reason);
    // Device unpaired/removed: ends native streams AND stops Cast owned by device (D-93).
    DomainEffects onDeviceRemoved(DeviceRef device);

    DomainEffects onTick(uint64_t nowUs);
    std::optional<uint64_t> nextDueUs() const noexcept;
    void forgetDevice(DeviceRef device);

    // ---- Read-only queries (used by ScreenProjections & ScreenService) ----
    ScreenEpoch& epoch() noexcept { return epoch_; }
    uint32_t currentEpoch() const noexcept { return epoch_.current(); }
    const std::vector<DisplaySourceState>& displays() const noexcept { return displays_; }
    const std::vector<StreamEntry>& streams() const noexcept { return streams_; }
    const std::vector<EndedStreamRecord>& endedRecords() const noexcept { return ended_; }
    std::optional<ScreenView::Ended> latestEndedFor(DeviceRef caller) const noexcept;

    const StreamEntry* findStream(uint32_t streamId) const noexcept;
    const StreamEntry* findDevicePrimaryStream(DeviceRef device) const noexcept;
    const StreamEntry* findCastStream(CastRef castRef) const noexcept;
    const StreamEntry* findAnyCastStream() const noexcept;
    const DisplaySourceState* findDisplay(std::string_view sourceId) const noexcept;
    std::string primaryPhysicalDisplayId() const;

    uint32_t activeVirtualDisplayCount() const noexcept;
    uint32_t activeCastStreamCount() const noexcept;
    uint32_t activeStreamCount() const noexcept { return static_cast<uint32_t>(streams_.size()); }
    bool panicMutedGuests() const noexcept { return panicMutedGuests_; }

    bool shouldBlankPhysicalMonitors() const noexcept;
    bool shouldMuteHostSpeakers() const noexcept;
    bool hasAnyActiveAudioStream() const noexcept;
    bool hasAnyActiveMedia() const noexcept { return !streams_.empty(); }
    uint8_t requiredCaptureChannels() const noexcept;
    bool canResetDisplayMode(std::string_view sourceId) const noexcept;

    // Legacy projection helpers consumed by screen_projections.cpp.
    const AppPresences& apps() const noexcept { return apps_; }
    const AppFlags& closingApps() const noexcept { return closing_; }
    const AppCloseStates& closeStates() const noexcept { return closeState_; }
    std::optional<AppRef> currentApp() const noexcept { return currentApp_; }
    bool appStarting() const noexcept { return appStarting_; }
    bool namesApp(AppRef app) const noexcept;
    ScreenPlaces legacyPlaces() const noexcept;
    SoundRoute legacySoundRoute() const noexcept { return legacyRoute_; }
    Place legacyPicturePlace() const noexcept { return legacyPicture_; }
    Place legacySoundPlace() const noexcept { return legacySound_; }
    DeviceRef legacyCastSender() const noexcept { return legacyCastSender_; }

    std::optional<QuickSettings> streamQuickSettings(uint32_t streamId) const noexcept;
    uint32_t activeStreamOf(DeviceRef device) const noexcept;
    StreamInputPolicy defaultInputPolicyFor(DeviceRole role) const noexcept;

    // Declarative plan consumed by PicturePipelineSupervisor & AudioPipelineSupervisor.
    ConvergencePlan convergencePlan() const;

  private:
    struct InternalStreamMeta {
        uint32_t streamId = 0U;
        ViewerDescriptor effectiveViewer{};
        std::optional<VideoParams> shape;
        ViewerSalt viewerSalt{};
        bool legacyManaged = false;
    };

    struct EndedEntry {
        DeviceRef device = 0U;
        uint32_t streamId = 0U;
        EndReason reason = EndReason::None;
        EndedWhat what = EndedWhat::Picture;
        std::optional<AppRef> app;
        uint32_t epoch = 0U;
        uint64_t lapsesAtUs = 0ULL;
    };

    DisplaySourceState* findDisplayMut(std::string_view sourceId) noexcept;
    StreamEntry* findStreamMut(uint32_t streamId) noexcept;
    InternalStreamMeta* findMetaMut(uint32_t streamId) noexcept;
    const InternalStreamMeta* findMeta(uint32_t streamId) const noexcept;

    std::string allocateOpaqueVirtualDisplayId();
    uint32_t nextVirtualDisplayNumber() const noexcept;
    DisplaySourceState& ensureDisplayAttached(const std::string& sourceId, DisplaySourceKind kind,
                                              uint32_t width, uint32_t height, uint32_t refreshHz,
                                              bool hdr10, bool* createdNew = nullptr);
    void detachDisplayAndMaybeGc(const std::string& sourceId, DomainEffects& effects,
                                 bool* releasedVirtual = nullptr,
                                 uint64_t* releasedLeaseId = nullptr);
    void emitCastViewerCountNoticeIfNeeded(const std::string& displaySourceId, bool joined,
                                           DomainEffects& effects) const;
    void maybeEmitRestoreBeforeLastVirtualRelease(const DisplaySourceState& departing,
                                                  DomainEffects& effects) const;

    bool soundPlays() const noexcept { return caps_.hostSoundAvailable && !soundFailed_; }
    bool useVirtualEnvelopeFor(std::optional<DisplayStrategyPreference> pref) const noexcept;
    uint8_t resolvedAudioChannels(const ViewerDescriptor& effective) const noexcept;
    std::optional<StreamParams>
    resolveParams(const HostScreen& env, const ViewerDescriptor& baseViewer,
                  const QuickSettings& qs, bool wantsVideo, bool wantsAudio, bool virtualActive,
                  ViewerDescriptor* outEffective = nullptr) const noexcept;

    void eraseStreamInternal(size_t idx, EndReason reason, bool recordForOwner,
                             DomainEffects& effects, bool* releasedVirtual = nullptr,
                             uint64_t* releasedLeaseId = nullptr);
    void recordEnded(DeviceRef device, uint32_t streamId, EndReason reason, EndedWhat what);
    void clearEndedForDevice(DeviceRef device);
    void makeCurrentApp(AppRef app, uint64_t nowUs, DomainEffects& effects);
    void handleAppExited(uint64_t nowUs, bool userClosed, DomainEffects& effects);
    void syncLegacyPlacesFromStreams() noexcept;
    void bumpEpochAndStampEnded() noexcept;

    ScreenEpoch& epoch_;
    uint64_t closeWaitUs_ = APP_CLOSE_WAIT_US;
    uint64_t exitGraceUs_ = 0ULL;
    OnGameExit onGameExit_ = OnGameExit::Desktop;
    std::optional<AppRef> launcherApp_;

    HostCapabilitiesState caps_{};
    bool soundFailed_ = false;
    bool panicMutedGuests_ = false;
    uint64_t nextVirtualDisplaySeq_ = 1ULL;

    // App lifecycle state.
    AppPresences apps_{};
    uint32_t appsRevision_ = 0U;
    AppFlags closing_{};
    AppCloseStates closeState_{};
    std::array<uint64_t, MAX_APPS> closeDeadlinesUs_{};
    std::optional<AppRef> currentApp_;
    bool appStarting_ = false;
    uint64_t startDeadlineUs_ = 0ULL;
    bool exitGracePending_ = false;
    uint64_t exitGraceDeadlineUs_ = 0ULL;

    // Unified display & stream tables (single source of truth).
    std::vector<DisplaySourceState> displays_;
    std::vector<StreamEntry> streams_;
    std::vector<InternalStreamMeta> meta_;
    std::vector<EndedEntry> endedEntries_;
    std::vector<EndedStreamRecord> ended_; // Mirrored public projection slice

    // Legacy single-picture / single-sound-route coordinates for 100% v6/v7 parity.
    Place legacyPicture_{};
    SoundRoute legacyRoute_{};
    Place legacySound_{};
    DeviceRef legacyCastSender_ = 0U;
};

} // namespace satellite::screen
