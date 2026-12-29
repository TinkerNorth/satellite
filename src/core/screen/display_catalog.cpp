// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/display_catalog.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

void DisplayCatalog::syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical) {
    std::vector<DisplaySourceState> next;
    next.reserve(std::min<size_t>(MAX_DISPLAY_SOURCES, physical.size() + displays_.size()));

    size_t idx = 0U;
    for (const DisplayDescriptor& d : physical) {
        if (d.isVirtual || d.id.empty()) { continue; }
        if (next.size() >= MAX_DISPLAY_SOURCES) { break; }
        DisplaySourceState s;
        s.sourceId = d.id;
        s.displayKey = displayKeyFromId(d.id);
        s.kind = DisplaySourceKind::Physical;
        s.label = d.label.empty() ? ("Display " + std::to_string(++idx)) : d.label;
        s.friendlyName = d.friendlyName.empty() ? s.label : d.friendlyName;
        s.width = d.width;
        s.height = d.height;
        s.refreshHz = d.refreshHz > 0U ? d.refreshHz : 60U;
        s.hdr10 = d.hdr10;
        s.primary = d.primary;
        if (const DisplaySourceState* prev = find(d.id)) { s.attachCount = prev->attachCount; }
        next.push_back(std::move(s));
    }

    // Preserve active virtual displays; never keep 0-attach orphans.
    for (const DisplaySourceState& prev : displays_) {
        if (prev.kind != DisplaySourceKind::Virtual) { continue; }
        if (prev.attachCount == 0U && prev.virtualLeaseId == 0ULL) { continue; }
        if (next.size() >= MAX_DISPLAY_SOURCES) { break; }
        next.push_back(prev);
    }

    displays_ = std::move(next);
}

const DisplaySourceState* DisplayCatalog::find(std::string_view sourceId) const noexcept {
    for (const DisplaySourceState& d : displays_) {
        if (d.sourceId == sourceId) { return &d; }
    }
    return nullptr;
}

DisplaySourceState* DisplayCatalog::findMut(std::string_view sourceId) noexcept {
    for (DisplaySourceState& d : displays_) {
        if (d.sourceId == sourceId) { return &d; }
    }
    return nullptr;
}

bool DisplayCatalog::useVirtualEnvelopeFor(const HostCapabilitiesState& caps,
                                           std::optional<DisplayStrategyPreference> pref) noexcept {
    // Owner pinning PhysicalMirror always wins over client preference (D-103).
    if (caps.configuredDisplayStrategy == DisplayStrategy::PhysicalMirror) { return false; }
    if (pref == DisplayStrategyPreference::Physical) { return false; }
    if (pref == DisplayStrategyPreference::Virtual) {
        return caps.virtualDisplayPoolReady || isVirtualDisplayStrategy(caps.activeDisplayStrategy);
    }
    return isVirtualDisplayStrategy(caps.activeDisplayStrategy);
}

HostScreen DisplayCatalog::envelopeForDisplay(const HostCapabilitiesState& caps,
                                              std::string_view displayId,
                                              bool forVirtual) const noexcept {
    if (forVirtual) {
        HostScreen env =
            caps.virtualEnvelope.encoderCount > 0U ? caps.virtualEnvelope : caps.rawHostScreen;
        if (!isVirtualDisplayStrategy(env.displayMode)) {
            env.displayMode = DisplayStrategy::VirtualCapture;
        }
        env.matchClientMode = caps.matchClientMode;
        env.hdrMode = caps.hdrMode;
        return env;
    }

    HostScreen env =
        caps.physicalEnvelope.encoderCount > 0U ? caps.physicalEnvelope : caps.rawHostScreen;
    env.displayMode = DisplayStrategy::PhysicalMirror;
    env.matchClientMode = false;
    env.hdrMode = caps.hdrMode;

    if (!displayId.empty()) {
        if (const DisplaySourceState* disp = find(displayId)) {
            if (disp->kind == DisplaySourceKind::Physical && disp->width > 0U &&
                disp->height > 0U) {
                env.width = disp->width;
                env.height = disp->height;
                env.refreshHz = disp->refreshHz > 0U ? disp->refreshHz : env.refreshHz;
                env.hdr10 = disp->hdr10;
            }
        }
    }
    return env;
}

std::string DisplayCatalog::primaryPhysicalDisplayId(const HostCapabilitiesState& caps) const {
    if (!caps.preferredPhysicalDisplayId.empty()) {
        if (const DisplaySourceState* pref = find(caps.preferredPhysicalDisplayId)) {
            if (pref->kind == DisplaySourceKind::Physical) { return pref->sourceId; }
        }
    }
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Physical && d.primary) { return d.sourceId; }
    }
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Physical) { return d.sourceId; }
    }
    return {};
}

std::string DisplayCatalog::allocateOpaqueVirtualDisplayId() {
    // Opaque monotonic ID: never leaks deviceId, deviceName, or streamId (ERR-WIRE-06).
    return "virtual:disp-" + std::to_string(nextVirtualDisplaySeq_++);
}

uint32_t DisplayCatalog::nextVirtualDisplayNumber() const noexcept {
    uint32_t count = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Virtual) { ++count; }
    }
    return count + 1U;
}

DisplaySourceState& DisplayCatalog::ensureDisplayAttached(const std::string& sourceId,
                                                          DisplaySourceKind kind, uint32_t width,
                                                          uint32_t height, uint32_t refreshHz,
                                                          bool hdr10, bool* createdNew) {
    if (createdNew != nullptr) { *createdNew = false; }
    DisplaySourceState* disp = findMut(sourceId);
    if (disp == nullptr) {
        DisplaySourceState created;
        created.sourceId = sourceId;
        created.displayKey = displayKeyFromId(sourceId);
        created.kind = kind;
        // Privacy invariant (ERR-WIRE-06): ALWAYS generic "Virtual Display N" / "Display N".
        created.label = kind == DisplaySourceKind::Virtual
                            ? ("Virtual Display " + std::to_string(nextVirtualDisplayNumber()))
                            : ("Display " + std::to_string(displays_.size() + 1U));
        created.friendlyName = created.label;
        created.width = width > 0U ? width : 1920U;
        created.height = height > 0U ? height : 1080U;
        created.refreshHz = refreshHz > 0U ? refreshHz : 60U;
        created.hdr10 = hdr10;
        created.primary = displays_.empty() && kind == DisplaySourceKind::Physical;
        displays_.push_back(std::move(created));
        disp = &displays_.back();
        if (createdNew != nullptr) { *createdNew = true; }
    }
    ++disp->attachCount;
    return *disp;
}

DisplayCatalog::CreateDisplayTarget
DisplayCatalog::resolveCreateTarget(const HostCapabilitiesState& caps,
                                    const CreateStreamRequest& req) {
    CreateDisplayTarget out;
    if (req.displayMode == DisplayRequestMode::CreateVirtual) {
        const SeparateScreenReason reason = caps.separateScreenReason(activeVirtualDisplayCount());
        if (reason == SeparateScreenReason::DriverOutdated) {
            out.error = DomainError::VirtualDisplayDriverOutdated;
            out.installedVersion = caps.virtualDisplayDriver.version;
            out.bundledVersion = caps.virtualDisplayDriver.bundledVersion;
            out.fallbackAttachDisplayId = primaryPhysicalDisplayId(caps);
            return out;
        }
        if (reason == SeparateScreenReason::LimitReached ||
            displays_.size() >= MAX_DISPLAY_SOURCES) {
            out.error = DomainError::VirtualDisplayLimitReached;
            out.maxVirtualDisplays = caps.maxVirtualDisplays;
            out.fallbackAttachDisplayId = primaryPhysicalDisplayId(caps);
            return out;
        }
        if (reason != SeparateScreenReason::None) {
            out.error = DomainError::VirtualDisplayDriverUnavailable;
            out.fallbackAttachDisplayId = primaryPhysicalDisplayId(caps);
            return out;
        }
        out.sourceId = allocateOpaqueVirtualDisplayId();
        out.kind = DisplaySourceKind::Virtual;
        out.needsVirtualCreate = true;
        return out;
    }
    if (req.displayMode == DisplayRequestMode::Attach && !req.targetDisplayId.empty()) {
        const DisplaySourceState* disp = find(req.targetDisplayId);
        if (disp == nullptr) {
            out.error = DomainError::UnknownDisplay;
            return out;
        }
        out.sourceId = disp->sourceId;
        out.kind = disp->kind;
        return out;
    }
    if (!req.targetDisplayId.empty()) {
        if (const DisplaySourceState* disp = find(req.targetDisplayId)) {
            out.sourceId = disp->sourceId;
            out.kind = disp->kind;
            return out;
        }
    }
    out.sourceId = primaryPhysicalDisplayId(caps);
    if (const DisplaySourceState* disp = find(out.sourceId)) {
        out.kind = disp->kind;
    } else {
        out.sourceId = "primary";
        out.kind = DisplaySourceKind::Physical;
    }
    return out;
}

void DisplayCatalog::maybeEmitRestoreBeforeLastVirtualRelease(const HostCapabilitiesState& caps,
                                                              const DisplaySourceState& departing,
                                                              DomainEffects& effects) const {
    if (departing.kind != DisplaySourceKind::Virtual) { return; }
    uint32_t otherVirtual = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.sourceId == departing.sourceId) { continue; }
        if (d.kind == DisplaySourceKind::Virtual &&
            (d.attachCount > 0U || d.virtualLeaseId != 0ULL)) {
            ++otherVirtual;
        }
    }
    if (otherVirtual == 0U && caps.physicalMonitorsBlanked) {
        DomainEffect restore;
        restore.kind = DomainEffectKind::RestorePhysicalMonitors;
        effects.push_back(restore);
    }
}

void DisplayCatalog::detachDisplayAndMaybeGc(const HostCapabilitiesState& caps,
                                             const std::string& sourceId, DomainEffects& effects,
                                             bool* releasedVirtual, uint64_t* releasedLeaseId) {
    if (releasedVirtual != nullptr) { *releasedVirtual = false; }
    if (releasedLeaseId != nullptr) { *releasedLeaseId = 0ULL; }
    if (sourceId.empty()) { return; }

    for (auto it = displays_.begin(); it != displays_.end(); ++it) {
        if (it->sourceId != sourceId) { continue; }
        if (it->attachCount > 0U) { --it->attachCount; }
        if (it->kind == DisplaySourceKind::Virtual && it->attachCount == 0U) {
            // SAT-P0-2 ordering law: restore blanked physical monitors STRICTLY BEFORE
            // releasing the last active virtual display!
            maybeEmitRestoreBeforeLastVirtualRelease(caps, *it, effects);
            if (it->virtualLeaseId != 0ULL) {
                DomainEffect rel;
                rel.kind = DomainEffectKind::ReleaseVirtualDisplay;
                rel.displaySourceId = it->sourceId;
                rel.virtualLeaseId = it->virtualLeaseId;
                effects.push_back(rel);
                if (releasedVirtual != nullptr) { *releasedVirtual = true; }
                if (releasedLeaseId != nullptr) { *releasedLeaseId = it->virtualLeaseId; }
            }
            // MS-SAT-4C: immediate 0-attach virtual display GC (zero zombie display rows).
            displays_.erase(it);
        }
        return;
    }
}

void DisplayCatalog::onVirtualDisplayAcquired(const std::string& sourceId, uint64_t leaseId,
                                              uint32_t width, uint32_t height, uint32_t refreshHz,
                                              bool hdr10) noexcept {
    if (DisplaySourceState* disp = findMut(sourceId)) {
        disp->virtualLeaseId = leaseId;
        if (width > 0U) { disp->width = width; }
        if (height > 0U) { disp->height = height; }
        if (refreshHz > 0U) { disp->refreshHz = refreshHz; }
        disp->hdr10 = hdr10;
    }
}

void DisplayCatalog::onVirtualDisplayFirstFrame(const std::string& sourceId) noexcept {
    if (DisplaySourceState* disp = findMut(sourceId)) { disp->deliveredFirstFrame = true; }
}

uint32_t DisplayCatalog::activeVirtualDisplayCount() const noexcept {
    uint32_t count = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Virtual &&
            (d.attachCount > 0U || d.virtualLeaseId != 0ULL)) {
            ++count;
        }
    }
    return count;
}

std::vector<std::string> DisplayCatalog::activeVirtualDisplayIds() const {
    std::vector<std::string> ids;
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Virtual &&
            (d.attachCount > 0U || d.virtualLeaseId != 0ULL)) {
            ids.push_back(d.sourceId);
        }
    }
    return ids;
}

bool DisplayCatalog::shouldBlankPhysicalMonitors(
    const std::vector<ManagedStream>& streams) const noexcept {
    bool anyVideo = false;
    bool anyVirtualDelivered = false;
    for (const ManagedStream& ms : streams) {
        const StreamEntry& s = ms.entry;
        if (!s.hasVideo) { continue; }
        anyVideo = true;
        if (s.displayKind == DisplaySourceKind::Physical) { return false; }
        if (const DisplaySourceState* disp = find(s.displaySourceId)) {
            if (disp->kind == DisplaySourceKind::Virtual && disp->deliveredFirstFrame) {
                anyVirtualDelivered = true;
            }
        }
    }
    return anyVideo && anyVirtualDelivered;
}

bool DisplayCatalog::canResetDisplayMode(std::string_view sourceId) const noexcept {
    const DisplaySourceState* disp = find(sourceId);
    return disp == nullptr || disp->attachCount == 0U;
}

} // namespace satellite::screen
