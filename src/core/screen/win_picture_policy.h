// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Windows encoder selection table and DXGI capture recovery state machine.
// Runs on every platform's test suite without Windows headers.
#pragma once

#include "core/screen/picture_port.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace satellite::screen {

inline constexpr uint32_t PCI_VENDOR_NVIDIA = 0x10DEU;
inline constexpr uint32_t PCI_VENDOR_AMD = 0x1002U;
inline constexpr uint32_t PCI_VENDOR_INTEL = 0x8086U;
inline constexpr uint32_t PCI_VENDOR_MICROSOFT = 0x1414U;
inline constexpr uint32_t PCI_VENDOR_QUALCOMM_A = 0x5143U;
inline constexpr uint32_t PCI_VENDOR_QUALCOMM_B = 0x4D4FU;

// NVENC API 11.1 (Windows driver 471.41+).
inline constexpr uint32_t MIN_NVENC_API_MAJOR = 11U;
inline constexpr uint32_t MIN_NVENC_API_MINOR = 1U;
inline constexpr uint32_t MIN_NVENC_PACKED_VERSION =
    (MIN_NVENC_API_MAJOR << 4U) | MIN_NVENC_API_MINOR;

// AMF runtime 1.4.24.0+ carries full ultra-low-latency AVC/HEVC support.
inline constexpr uint64_t MIN_AMF_RUNTIME_VERSION =
    (uint64_t{1} << 48U) | (uint64_t{4} << 32U) | (uint64_t{24} << 16U);

enum class WinEncoderBackend : uint8_t {
    None,
    Nvenc,
    Amf,
    OneVpl,
    MftHardware,
    MftSoftware,
};

const char* winEncoderBackendName(WinEncoderBackend backend) noexcept;
const char* winEncoderDisplayTag(WinEncoderBackend backend) noexcept;

// Returns true only when a converted desktop frame is ready to answer an order.
// Never poll sink_->takeOrder() before Frame 0 is held, or the initial Keyframe
// order would be consumed and discarded with no answer (Frame-0 deadlock).
constexpr bool canPollWinPictureOrder(bool hasConvertedFrame) noexcept { return hasConvertedFrame; }

constexpr uint32_t maxWinRefDistanceForBackend(WinEncoderBackend backend) noexcept {
    switch (backend) {
    case WinEncoderBackend::Nvenc:
        return 32U;
    case WinEncoderBackend::Amf:
    case WinEncoderBackend::OneVpl:
        return 16U;
    case WinEncoderBackend::MftHardware:
    case WinEncoderBackend::MftSoftware:
    case WinEncoderBackend::None:
        break;
    }
    return 1U;
}

enum class WinProbeStatus : uint8_t {
    NotPresent,
    Ready,
    DriverTooOld,
    NoSupportedCodecs,
    Failed,
};

struct WinAdapterInfo {
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t luidLow = 0;
    int32_t luidHigh = 0;
    std::string name;
    std::string driverVersion;
    bool isDisplayOwner = false;
    bool isSoftwareAdapter = false;
};

struct WinEncoderProbeResult {
    WinEncoderBackend backend = WinEncoderBackend::None;
    WinProbeStatus status = WinProbeStatus::NotPresent;
    uint32_t adapterLuidLow = 0;
    int32_t adapterLuidHigh = 0;
    std::string adapterName;
    std::string runtimeVersion;
    std::string detail;
    int64_t code = 0;
    uint8_t codecCount = 0;
    std::array<HostEncoder, HostScreen::MAX_ENCODERS> codecs{};
};

struct WinEncoderChoiceInput {
    bool displayPresent = false;
    bool shadersCompiled = false;
    std::string shaderError;
    int64_t shaderErrorCode = 0;
    WinAdapterInfo displayAdapter;
    std::vector<WinEncoderProbeResult> probes;
};

struct WinEncoderChoice {
    WinEncoderBackend backend = WinEncoderBackend::None;
    bool isSoftware = false;
    bool crossAdapter = false;
    uint32_t adapterLuidLow = 0;
    int32_t adapterLuidHigh = 0;
    PictureReason reason = PictureReason::NoEncoder;
    std::string detail;
    int64_t code = 0;
    std::string encoderName;
    uint8_t encoderCount = 0;
    std::array<HostEncoder, HostScreen::MAX_ENCODERS> encoders{};
};

WinEncoderBackend nativeBackendForVendor(uint32_t vendorId) noexcept;
std::string formatUmdVersion(uint64_t umdQuadPart);
bool isNvencApiNewEnough(uint32_t packedMaxApiVersion) noexcept;
std::string formatAmfVersion(uint64_t amfFullVersion);
bool isAmfVersionNewEnough(uint64_t amfFullVersion) noexcept;

WinEncoderChoice chooseWindowsEncoder(const WinEncoderChoiceInput& input);

enum class DxgiEvent : uint8_t {
    FrameAcquired,
    TimeoutNoUpdate,
    AccessLost,
    AccessDeniedSecureDesktop,
    SessionDisconnected,
    ModeOrRotationChanged,
    DeviceRemoved,
    UnsupportedFallbackWgc,
    OutputGone,
    FatalError,
};

enum class DxgiActionKind : uint8_t {
    Continue,
    ReacquireDuplication,
    RecreateDevice,
    SwitchToWgc,
    FailCapture,
};

struct DxgiRecoveryDecision {
    DxgiActionKind action = DxgiActionKind::Continue;
    uint32_t backoffMs = 0;
    bool blockedChanged = false;
    bool blocked = false;
    bool supportChanged = false;
};

class DxgiRecoveryState {
  public:
    static constexpr uint32_t INITIAL_BACKOFF_MS = 50U;
    static constexpr uint32_t MAX_BACKOFF_MS = 1000U;
    static constexpr uint32_t MAX_DEVICE_REMOVED_RETRIES = 5U;

    DxgiRecoveryDecision onEvent(DxgiEvent event) noexcept;
    bool blocked() const noexcept { return blocked_; }
    uint32_t consecutiveFailures() const noexcept { return consecutiveFailures_; }
    void reset() noexcept;

  private:
    uint32_t nextBackoffMs() noexcept;

    bool blocked_ = false;
    uint32_t consecutiveFailures_ = 0;
    uint32_t deviceRemovedCount_ = 0;
};

} // namespace satellite::screen
