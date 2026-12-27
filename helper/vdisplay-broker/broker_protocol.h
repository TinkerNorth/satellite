// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure C++20 wire protocol, restricted DACL SDDL builder, peer image-path
// verification, and heartbeat watchdog logic shared between
// satellite-vdisplay-broker.exe and satellite.exe (vdisplay_broker_client).
// Zero <windows.h>: compiled and unit-tested on macOS, Linux, and Windows.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::vdisplay {

inline constexpr const char* BROKER_SERVICE_NAME = "SatelliteVDisplayBroker";
inline constexpr const char* BROKER_PIPE_NAME = R"(\\.\pipe\satellite-vdisplay-broker)";
inline constexpr uint32_t BROKER_PROTOCOL_VERSION = 1U;
inline constexpr uint64_t BROKER_HEARTBEAT_TIMEOUT_MS = 5'000ULL;
inline constexpr uint32_t BROKER_IDLE_EXIT_MS = 300'000U; // 5 min demand-start idle timeout

enum class BrokerOp : uint8_t {
    Unknown = 0,
    Hello,
    Probe,
    CreateSession,
    UpdateMode,
    DestroySession,
    BlankPhysical,
    RestorePhysical,
    AudioSwitch,
    AudioRestore,
    Heartbeat,
    ResetPipeline,
    Shutdown,
};

const char* brokerOpName(BrokerOp op) noexcept;
BrokerOp parseBrokerOp(std::string_view name) noexcept;

struct BrokerRequest {
    uint32_t version = BROKER_PROTOCOL_VERSION;
    uint64_t requestId = 0ULL;
    BrokerOp op = BrokerOp::Unknown;
    uint32_t width = 1920U;
    uint32_t height = 1080U;
    uint32_t refreshHz = 120U;
    uint32_t renderAdapterLuidLow = 0U;
    int32_t renderAdapterLuidHigh = 0;
    uint8_t clientIdentitySlot = 1U;
    uint32_t clientSerial = 0U;
    bool hdr10 = false;
    bool inDriverEncode = true;
    bool cursorSeparate = false;
    bool realtimeGpuPrio = true;
    uint32_t resetKind = 0U;
    std::string virtualDisplayId;
    uint64_t virtualFramesDelivered = 0ULL;
    std::string audioTargetDeviceId;
    bool audioMuteSpeakers = false;
    uint64_t heartbeatUs = 0ULL;
};

struct BrokerResponse {
    uint32_t version = BROKER_PROTOCOL_VERSION;
    uint64_t requestId = 0ULL;
    bool ok = false;
    std::string error;
    int64_t code = 0;

    bool driverInstalled = false;
    bool driverHealthy = false;
    std::string driverVersion;
    uint32_t capabilitiesMask = 0U;
    uint32_t maxRefreshHz = 0U;
    bool inDriverEncode = false;
    bool hdr10Supported = false;

    std::string displayId;
    uint32_t activeWidth = 0U;
    uint32_t activeHeight = 0U;
    uint32_t activeRefreshHz = 0U;
    bool physicalMonitorsBlanked = false;

    // Duplicated handle values (valid in the calling satellite.exe process).
    uint64_t controlSectionHandle = 0ULL;
    uint64_t auRingSectionHandle = 0ULL;
    uint64_t cursorSectionHandle = 0ULL;
    uint64_t orderEventHandle = 0ULL;
    uint64_t auReadyEventHandle = 0ULL;
    uint64_t cursorEventHandle = 0ULL;
    uint32_t auRingBytes = 0U;
};

std::string serializeBrokerRequest(const BrokerRequest& req);
std::optional<BrokerRequest> parseBrokerRequest(std::string_view line);

std::string serializeBrokerResponse(const BrokerResponse& resp);
std::optional<BrokerResponse> parseBrokerResponse(std::string_view line);

// Builds a strict SDDL granting LocalSystem + Administrators full control and
// restricting client access solely to the authenticated Satellite user SID
// (or Interactive Users for the initial broker pipe connect before PID verify).
std::string buildRestrictedSidSddl(std::string_view userSid);
std::string buildBrokerPipeSddl();

// Validates a SID string (e.g. "S-1-5-21-...") before splicing into SDDL so
// untrusted characters can never inject ACEs.
bool isValidWindowsSidString(std::string_view sid) noexcept;

// Verifies that a connected named-pipe peer executable lives in the exact same
// directory as the broker executable and is named "satellite.exe" (case-insensitive,
// stripping any \\?\ or \??\ NT path prefix).
bool isTrustedSatelliteImagePath(std::string_view peerImagePath,
                                 std::string_view brokerExePath) noexcept;

// Pure Layer-2 watchdog decision: true iff an active session's client process
// died OR its heartbeat went silent beyond BROKER_HEARTBEAT_TIMEOUT_MS.
bool brokerWatchdogExpired(bool sessionActive, bool clientProcessExited, uint64_t lastHeartbeatMs,
                           uint64_t nowMs,
                           uint64_t timeoutMs = BROKER_HEARTBEAT_TIMEOUT_MS) noexcept;

} // namespace satellite::vdisplay
