// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/win_picture_policy.h"

#include <algorithm>
#include <array>

namespace satellite::screen {

namespace {

bool matchesAdapter(const WinEncoderProbeResult& probe, const WinAdapterInfo& adapter) noexcept {
    return probe.adapterLuidLow == adapter.luidLow && probe.adapterLuidHigh == adapter.luidHigh;
}

bool isReadyHardware(const WinEncoderProbeResult& probe) noexcept {
    return probe.status == WinProbeStatus::Ready && probe.codecCount > 0 &&
           probe.backend != WinEncoderBackend::None &&
           probe.backend != WinEncoderBackend::MftSoftware;
}

std::string buildEncoderName(const WinEncoderProbeResult& probe,
                             const WinAdapterInfo& displayAdapter) {
    if (probe.backend == WinEncoderBackend::MftSoftware) return "Software encoding";
    const std::string& gpu = !probe.adapterName.empty() ? probe.adapterName : displayAdapter.name;
    const char* const tag = winEncoderDisplayTag(probe.backend);
    if (gpu.empty()) return tag;
    return gpu + " (" + tag + ")";
}

WinEncoderChoice makeChoiceFromProbe(const WinEncoderProbeResult& probe,
                                     const WinAdapterInfo& displayAdapter, bool crossAdapter,
                                     const std::string& fallbackNote) {
    WinEncoderChoice out;
    out.backend = probe.backend;
    out.isSoftware = probe.backend == WinEncoderBackend::MftSoftware;
    out.crossAdapter = crossAdapter;
    out.adapterLuidLow = probe.adapterLuidLow;
    out.adapterLuidHigh = probe.adapterLuidHigh;
    out.reason = PictureReason::None;
    out.detail = fallbackNote;
    out.code = 0;
    out.encoderName = buildEncoderName(probe, displayAdapter);
    out.encoderCount = std::min<uint8_t>(probe.codecCount, HostScreen::MAX_ENCODERS);
    for (uint8_t i = 0; i < out.encoderCount; i++) out.encoders[i] = probe.codecs[i];
    return out;
}

const WinEncoderProbeResult* findReadyOnAdapter(const std::vector<WinEncoderProbeResult>& probes,
                                                const WinAdapterInfo& adapter,
                                                WinEncoderBackend backend) noexcept {
    for (const WinEncoderProbeResult& probe : probes) {
        if (probe.backend == backend && isReadyHardware(probe) && matchesAdapter(probe, adapter)) {
            return &probe;
        }
    }
    return nullptr;
}

const WinEncoderProbeResult* findReadyCrossAdapter(const std::vector<WinEncoderProbeResult>& probes,
                                                   const WinAdapterInfo& displayAdapter) noexcept {
    constexpr std::array<WinEncoderBackend, 4> ORDER = {
        WinEncoderBackend::Nvenc,
        WinEncoderBackend::Amf,
        WinEncoderBackend::OneVpl,
        WinEncoderBackend::MftHardware,
    };
    for (const WinEncoderBackend backend : ORDER) {
        for (const WinEncoderProbeResult& probe : probes) {
            if (probe.backend == backend && isReadyHardware(probe) &&
                !matchesAdapter(probe, displayAdapter)) {
                return &probe;
            }
        }
    }
    return nullptr;
}

const WinEncoderProbeResult* findFailureDiagnostic(const std::vector<WinEncoderProbeResult>& probes,
                                                   const WinAdapterInfo& displayAdapter) noexcept {
    const WinEncoderProbeResult* anyFailure = nullptr;
    for (const WinEncoderProbeResult& probe : probes) {
        const bool isDiag =
            probe.status == WinProbeStatus::DriverTooOld || probe.status == WinProbeStatus::Failed;
        if (!isDiag) continue;
        if (matchesAdapter(probe, displayAdapter)) return &probe;
        if (anyFailure == nullptr) anyFailure = &probe;
    }
    return anyFailure;
}

} // namespace

const char* winEncoderBackendName(WinEncoderBackend backend) noexcept {
    switch (backend) {
    case WinEncoderBackend::None:
        return "none";
    case WinEncoderBackend::Nvenc:
        return "nvenc";
    case WinEncoderBackend::Amf:
        return "amf";
    case WinEncoderBackend::OneVpl:
        return "onevpl";
    case WinEncoderBackend::MftHardware:
        return "mft-hardware";
    case WinEncoderBackend::MftSoftware:
        return "mft-software";
    }
    return "none";
}

const char* winEncoderDisplayTag(WinEncoderBackend backend) noexcept {
    switch (backend) {
    case WinEncoderBackend::None:
        return "";
    case WinEncoderBackend::Nvenc:
        return "NVENC";
    case WinEncoderBackend::Amf:
        return "AMF";
    case WinEncoderBackend::OneVpl:
        return "Quick Sync";
    case WinEncoderBackend::MftHardware:
        return "Media Foundation";
    case WinEncoderBackend::MftSoftware:
        return "Software encoding";
    }
    return "";
}

WinEncoderBackend nativeBackendForVendor(uint32_t vendorId) noexcept {
    switch (vendorId) {
    case PCI_VENDOR_NVIDIA:
        return WinEncoderBackend::Nvenc;
    case PCI_VENDOR_AMD:
        return WinEncoderBackend::Amf;
    case PCI_VENDOR_INTEL:
        return WinEncoderBackend::OneVpl;
    case PCI_VENDOR_QUALCOMM_A:
    case PCI_VENDOR_QUALCOMM_B:
        return WinEncoderBackend::MftHardware;
    default:
        return WinEncoderBackend::None;
    }
}

std::string formatUmdVersion(uint64_t umdQuadPart) {
    const uint64_t p0 = (umdQuadPart >> 48U) & 0xFFFFU;
    const uint64_t p1 = (umdQuadPart >> 32U) & 0xFFFFU;
    const uint64_t p2 = (umdQuadPart >> 16U) & 0xFFFFU;
    const uint64_t p3 = umdQuadPart & 0xFFFFU;
    return std::to_string(p0) + "." + std::to_string(p1) + "." + std::to_string(p2) + "." +
           std::to_string(p3);
}

bool isNvencApiNewEnough(uint32_t packedMaxApiVersion) noexcept {
    const uint32_t major = packedMaxApiVersion >> 4U;
    const uint32_t minor = packedMaxApiVersion & 0xFU;
    if (major > MIN_NVENC_API_MAJOR) return true;
    return major == MIN_NVENC_API_MAJOR && minor >= MIN_NVENC_API_MINOR;
}

std::string formatAmfVersion(uint64_t amfFullVersion) { return formatUmdVersion(amfFullVersion); }

bool isAmfVersionNewEnough(uint64_t amfFullVersion) noexcept {
    return amfFullVersion >= MIN_AMF_RUNTIME_VERSION;
}

WinEncoderChoice chooseWindowsEncoder(const WinEncoderChoiceInput& input) {
    WinEncoderChoice out;
    if (!input.displayPresent) {
        out.reason = PictureReason::NoDisplay;
        out.detail = "no active display found";
        return out;
    }
    if (!input.shadersCompiled) {
        out.reason = PictureReason::GraphicsFailed;
        out.detail = input.shaderError.empty() ? "shader compilation failed" : input.shaderError;
        out.code = input.shaderErrorCode;
        return out;
    }

    const WinEncoderBackend native = nativeBackendForVendor(input.displayAdapter.vendorId);
    if (native != WinEncoderBackend::None && native != WinEncoderBackend::MftHardware) {
        if (const auto* hit = findReadyOnAdapter(input.probes, input.displayAdapter, native)) {
            return makeChoiceFromProbe(*hit, input.displayAdapter, false, {});
        }
    }
    if (const auto* mftHw = findReadyOnAdapter(input.probes, input.displayAdapter,
                                               WinEncoderBackend::MftHardware)) {
        return makeChoiceFromProbe(*mftHw, input.displayAdapter, false, {});
    }
    if (const auto* cross = findReadyCrossAdapter(input.probes, input.displayAdapter)) {
        return makeChoiceFromProbe(*cross, input.displayAdapter, true, {});
    }

    const WinEncoderProbeResult* failure =
        findFailureDiagnostic(input.probes, input.displayAdapter);
    for (const WinEncoderProbeResult& probe : input.probes) {
        if (probe.backend == WinEncoderBackend::MftSoftware &&
            probe.status == WinProbeStatus::Ready && probe.codecCount > 0) {
            const std::string note = failure != nullptr ? failure->detail : std::string();
            return makeChoiceFromProbe(probe, input.displayAdapter, false, note);
        }
    }

    if (failure != nullptr) {
        out.reason = PictureReason::GraphicsFailed;
        out.detail = failure->detail;
        out.code = failure->code;
        return out;
    }
    out.reason = PictureReason::NoEncoder;
    out.detail = "no hardware or software encoder available";
    return out;
}

uint32_t DxgiRecoveryState::nextBackoffMs() noexcept {
    const uint32_t shift = std::min(consecutiveFailures_, 5U);
    consecutiveFailures_++;
    const uint32_t raw = INITIAL_BACKOFF_MS << shift;
    return std::min(raw, MAX_BACKOFF_MS);
}

void DxgiRecoveryState::reset() noexcept {
    blocked_ = false;
    consecutiveFailures_ = 0;
    deviceRemovedCount_ = 0;
}

DxgiRecoveryDecision DxgiRecoveryState::onEvent(DxgiEvent event) noexcept {
    DxgiRecoveryDecision decision;
    decision.blocked = blocked_;

    switch (event) {
    case DxgiEvent::FrameAcquired:
        consecutiveFailures_ = 0;
        deviceRemovedCount_ = 0;
        if (blocked_) {
            blocked_ = false;
            decision.blockedChanged = true;
            decision.blocked = false;
        }
        decision.action = DxgiActionKind::Continue;
        return decision;

    case DxgiEvent::TimeoutNoUpdate:
        consecutiveFailures_ = 0;
        decision.action = DxgiActionKind::Continue;
        return decision;

    case DxgiEvent::AccessLost:
        decision.action = DxgiActionKind::ReacquireDuplication;
        decision.backoffMs = nextBackoffMs();
        return decision;

    case DxgiEvent::ModeOrRotationChanged:
    case DxgiEvent::OutputGone:
        decision.action = DxgiActionKind::ReacquireDuplication;
        decision.backoffMs = nextBackoffMs();
        decision.supportChanged = true;
        return decision;

    case DxgiEvent::AccessDeniedSecureDesktop:
    case DxgiEvent::SessionDisconnected:
        if (!blocked_) {
            blocked_ = true;
            decision.blockedChanged = true;
            decision.blocked = true;
        }
        decision.action = DxgiActionKind::ReacquireDuplication;
        decision.backoffMs = nextBackoffMs();
        return decision;

    case DxgiEvent::DeviceRemoved:
        deviceRemovedCount_++;
        decision.supportChanged = true;
        if (deviceRemovedCount_ <= MAX_DEVICE_REMOVED_RETRIES) {
            decision.action = DxgiActionKind::RecreateDevice;
            decision.backoffMs = nextBackoffMs();
        } else {
            decision.action = DxgiActionKind::FailCapture;
        }
        return decision;

    case DxgiEvent::UnsupportedFallbackWgc:
        decision.action = DxgiActionKind::SwitchToWgc;
        return decision;

    case DxgiEvent::FatalError:
        decision.action = DxgiActionKind::FailCapture;
        return decision;
    }
    decision.action = DxgiActionKind::FailCapture;
    return decision;
}

} // namespace satellite::screen
