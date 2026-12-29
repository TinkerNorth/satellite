// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure display source catalog sub-domain for ScreenDomain.
// Manages physical & virtual DisplaySourceState entries, opaque virtual:disp-N
// allocation, refcounted attach lifetimes, immediate 0-attach virtual GC, and
// the SAT-P0-2 RestorePhysicalMonitors-before-ReleaseVirtualDisplay ordering law.
#pragma once

#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_domain_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

class DisplayCatalog {
  public:
    void syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical);

    const std::vector<DisplaySourceState>& displays() const noexcept { return displays_; }
    const DisplaySourceState* find(std::string_view sourceId) const noexcept;
    DisplaySourceState* findMut(std::string_view sourceId) noexcept;

    static bool useVirtualEnvelopeFor(const HostCapabilitiesState& caps,
                                      std::optional<DisplayStrategyPreference> pref) noexcept;
    HostScreen envelopeForDisplay(const HostCapabilitiesState& caps, std::string_view displayId,
                                  bool forVirtual) const noexcept;

    std::string primaryPhysicalDisplayId(const HostCapabilitiesState& caps) const;
    std::string allocateOpaqueVirtualDisplayId();
    uint32_t nextVirtualDisplayNumber() const noexcept;

    DisplaySourceState& ensureDisplayAttached(const std::string& sourceId, DisplaySourceKind kind,
                                              uint32_t width, uint32_t height, uint32_t refreshHz,
                                              bool hdr10, bool* createdNew = nullptr);

    struct CreateDisplayTarget {
        DomainError error = DomainError::None;
        std::string sourceId;
        DisplaySourceKind kind = DisplaySourceKind::Physical;
        bool needsVirtualCreate = false;
        uint32_t maxVirtualDisplays = DEFAULT_MAX_VIRTUAL_DISPLAYS;
        std::string fallbackAttachDisplayId;
        std::string installedVersion;
        std::string bundledVersion;
    };
    CreateDisplayTarget resolveCreateTarget(const HostCapabilitiesState& caps,
                                            const CreateStreamRequest& req);

    void maybeEmitRestoreBeforeLastVirtualRelease(const HostCapabilitiesState& caps,
                                                  const DisplaySourceState& departing,
                                                  DomainEffects& effects) const;

    void detachDisplayAndMaybeGc(const HostCapabilitiesState& caps, const std::string& sourceId,
                                 DomainEffects& effects, bool* releasedVirtual = nullptr,
                                 uint64_t* releasedLeaseId = nullptr);

    void onVirtualDisplayAcquired(const std::string& sourceId, uint64_t leaseId, uint32_t width,
                                  uint32_t height, uint32_t refreshHz, bool hdr10) noexcept;
    void onVirtualDisplayFirstFrame(const std::string& sourceId) noexcept;

    uint32_t activeVirtualDisplayCount() const noexcept;
    std::vector<std::string> activeVirtualDisplayIds() const;
    bool shouldBlankPhysicalMonitors(const std::vector<ManagedStream>& streams) const noexcept;
    bool canResetDisplayMode(std::string_view sourceId) const noexcept;

  private:
    std::vector<DisplaySourceState> displays_;
    uint64_t nextVirtualDisplaySeq_ = 1ULL;
};

} // namespace satellite::screen
