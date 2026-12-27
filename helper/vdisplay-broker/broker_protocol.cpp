// SPDX-License-Identifier: LGPL-3.0-or-later
#include "broker_protocol.h"

#include "core/json.h"

#include <algorithm>
#include <cctype>

namespace satellite::vdisplay {

namespace {

std::string_view stripNtPrefix(std::string_view raw) noexcept {
    if (raw.starts_with(R"(\\?\)") || raw.starts_with(R"(\??\)")) { raw.remove_prefix(4U); }
    return raw;
}

char normalizePathChar(char ch) noexcept {
    const char slash = (ch == '/') ? '\\' : ch;
    return static_cast<char>(std::tolower(static_cast<unsigned char>(slash)));
}

bool pathsEqualNormalized(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0U; i < a.size(); ++i) {
        if (normalizePathChar(a[i]) != normalizePathChar(b[i])) return false;
    }
    return true;
}

bool hasParentTraversal(std::string_view p) noexcept {
    size_t start = 0U;
    while (start <= p.size()) {
        size_t end = start;
        while (end < p.size() && p[end] != '\\' && p[end] != '/') ++end;
        if (end - start == 2U && p[start] == '.' && p[start + 1U] == '.') return true;
        if (end == p.size()) break;
        start = end + 1U;
    }
    return false;
}

size_t findLastSeparator(std::string_view p) noexcept {
    for (size_t i = p.size(); i-- > 0U;) {
        if (p[i] == '\\' || p[i] == '/') return i;
    }
    return std::string_view::npos;
}

} // namespace

const char* brokerOpName(BrokerOp op) noexcept {
    switch (op) {
    case BrokerOp::Hello:
        return "hello";
    case BrokerOp::Probe:
        return "probe";
    case BrokerOp::CreateSession:
        return "create_session";
    case BrokerOp::UpdateMode:
        return "update_mode";
    case BrokerOp::DestroySession:
        return "destroy_session";
    case BrokerOp::BlankPhysical:
        return "blank_physical";
    case BrokerOp::RestorePhysical:
        return "restore_physical";
    case BrokerOp::AudioSwitch:
        return "audio_switch";
    case BrokerOp::AudioRestore:
        return "audio_restore";
    case BrokerOp::Heartbeat:
        return "heartbeat";
    case BrokerOp::ResetPipeline:
        return "reset_pipeline";
    case BrokerOp::Shutdown:
        return "shutdown";
    case BrokerOp::Unknown:
        break;
    }
    return "unknown";
}

BrokerOp parseBrokerOp(std::string_view name) noexcept {
    if (name == "hello") return BrokerOp::Hello;
    if (name == "probe") return BrokerOp::Probe;
    if (name == "create_session") return BrokerOp::CreateSession;
    if (name == "update_mode") return BrokerOp::UpdateMode;
    if (name == "destroy_session") return BrokerOp::DestroySession;
    if (name == "blank_physical") return BrokerOp::BlankPhysical;
    if (name == "restore_physical") return BrokerOp::RestorePhysical;
    if (name == "audio_switch") return BrokerOp::AudioSwitch;
    if (name == "audio_restore") return BrokerOp::AudioRestore;
    if (name == "heartbeat") return BrokerOp::Heartbeat;
    if (name == "reset_pipeline") return BrokerOp::ResetPipeline;
    if (name == "shutdown") return BrokerOp::Shutdown;
    return BrokerOp::Unknown;
}

std::string serializeBrokerRequest(const BrokerRequest& req) {
    Json j = {
        {"version", req.version},
        {"requestId", req.requestId},
        {"op", brokerOpName(req.op)},
        {"width", req.width},
        {"height", req.height},
        {"refreshHz", req.refreshHz},
        {"renderAdapterLuidLow", req.renderAdapterLuidLow},
        {"renderAdapterLuidHigh", req.renderAdapterLuidHigh},
        {"clientIdentitySlot", req.clientIdentitySlot},
        {"clientSerial", req.clientSerial},
        {"hdr10", req.hdr10},
        {"inDriverEncode", req.inDriverEncode},
        {"cursorSeparate", req.cursorSeparate},
        {"realtimeGpuPrio", req.realtimeGpuPrio},
        {"resetKind", req.resetKind},
        {"virtualDisplayId", req.virtualDisplayId},
        {"virtualFramesDelivered", req.virtualFramesDelivered},
        {"audioTargetDeviceId", req.audioTargetDeviceId},
        {"audioMuteSpeakers", req.audioMuteSpeakers},
        {"heartbeatUs", req.heartbeatUs},
    };
    return j.dump();
}

std::optional<BrokerRequest> parseBrokerRequest(std::string_view line) {
    if (line.empty() || line.size() > 65536U) return std::nullopt;
    const Json parsed = Json::parse(line, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return std::nullopt;

    BrokerRequest req;
    req.version = parsed.value("version", 0U);
    if (req.version != BROKER_PROTOCOL_VERSION) return std::nullopt;
    req.requestId = parsed.value("requestId", 0ULL);
    req.op = parseBrokerOp(parsed.value("op", std::string()));
    if (req.op == BrokerOp::Unknown) return std::nullopt;

    req.width = parsed.value("width", 1920U);
    req.height = parsed.value("height", 1080U);
    req.refreshHz = parsed.value("refreshHz", 120U);
    req.renderAdapterLuidLow = parsed.value("renderAdapterLuidLow", 0U);
    req.renderAdapterLuidHigh = parsed.value("renderAdapterLuidHigh", 0);
    req.clientIdentitySlot = static_cast<uint8_t>(parsed.value("clientIdentitySlot", 1U));
    req.clientSerial = parsed.value("clientSerial", 0U);
    req.hdr10 = parsed.value("hdr10", false);
    req.inDriverEncode = parsed.value("inDriverEncode", true);
    req.cursorSeparate = parsed.value("cursorSeparate", false);
    req.realtimeGpuPrio = parsed.value("realtimeGpuPrio", true);
    req.resetKind = parsed.value("resetKind", 0U);
    req.virtualDisplayId = parsed.value("virtualDisplayId", std::string());
    req.virtualFramesDelivered = parsed.value("virtualFramesDelivered", 0ULL);
    req.audioTargetDeviceId = parsed.value("audioTargetDeviceId", std::string());
    req.audioMuteSpeakers = parsed.value("audioMuteSpeakers", false);
    req.heartbeatUs = parsed.value("heartbeatUs", 0ULL);
    return req;
}

std::string serializeBrokerResponse(const BrokerResponse& resp) {
    Json j = {
        {"version", resp.version},
        {"requestId", resp.requestId},
        {"ok", resp.ok},
        {"error", resp.error},
        {"code", resp.code},
        {"driverInstalled", resp.driverInstalled},
        {"driverHealthy", resp.driverHealthy},
        {"driverVersion", resp.driverVersion},
        {"capabilitiesMask", resp.capabilitiesMask},
        {"maxRefreshHz", resp.maxRefreshHz},
        {"inDriverEncode", resp.inDriverEncode},
        {"hdr10Supported", resp.hdr10Supported},
        {"displayId", resp.displayId},
        {"activeWidth", resp.activeWidth},
        {"activeHeight", resp.activeHeight},
        {"activeRefreshHz", resp.activeRefreshHz},
        {"physicalMonitorsBlanked", resp.physicalMonitorsBlanked},
        {"controlSectionHandle", resp.controlSectionHandle},
        {"auRingSectionHandle", resp.auRingSectionHandle},
        {"cursorSectionHandle", resp.cursorSectionHandle},
        {"orderEventHandle", resp.orderEventHandle},
        {"auReadyEventHandle", resp.auReadyEventHandle},
        {"cursorEventHandle", resp.cursorEventHandle},
        {"auRingBytes", resp.auRingBytes},
    };
    return j.dump();
}

std::optional<BrokerResponse> parseBrokerResponse(std::string_view line) {
    if (line.empty() || line.size() > 65536U) return std::nullopt;
    const Json parsed = Json::parse(line, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return std::nullopt;

    BrokerResponse resp;
    resp.version = parsed.value("version", 0U);
    if (resp.version != BROKER_PROTOCOL_VERSION) return std::nullopt;
    resp.requestId = parsed.value("requestId", 0ULL);
    resp.ok = parsed.value("ok", false);
    resp.error = parsed.value("error", std::string());
    resp.code = parsed.value("code", 0LL);

    resp.driverInstalled = parsed.value("driverInstalled", false);
    resp.driverHealthy = parsed.value("driverHealthy", false);
    resp.driverVersion = parsed.value("driverVersion", std::string());
    resp.capabilitiesMask = parsed.value("capabilitiesMask", 0U);
    resp.maxRefreshHz = parsed.value("maxRefreshHz", 0U);
    resp.inDriverEncode = parsed.value("inDriverEncode", false);
    resp.hdr10Supported = parsed.value("hdr10Supported", false);

    resp.displayId = parsed.value("displayId", std::string());
    resp.activeWidth = parsed.value("activeWidth", 0U);
    resp.activeHeight = parsed.value("activeHeight", 0U);
    resp.activeRefreshHz = parsed.value("activeRefreshHz", 0U);
    resp.physicalMonitorsBlanked = parsed.value("physicalMonitorsBlanked", false);

    resp.controlSectionHandle = parsed.value("controlSectionHandle", 0ULL);
    resp.auRingSectionHandle = parsed.value("auRingSectionHandle", 0ULL);
    resp.cursorSectionHandle = parsed.value("cursorSectionHandle", 0ULL);
    resp.orderEventHandle = parsed.value("orderEventHandle", 0ULL);
    resp.auReadyEventHandle = parsed.value("auReadyEventHandle", 0ULL);
    resp.cursorEventHandle = parsed.value("cursorEventHandle", 0ULL);
    resp.auRingBytes = parsed.value("auRingBytes", 0U);
    return resp;
}

bool isValidWindowsSidString(std::string_view sid) noexcept {
    if (sid.size() < 6U || sid.size() > 184U) return false;
    if (!sid.starts_with("S-1-")) return false;
    bool prevDash = true;
    for (size_t i = 4U; i < sid.size(); ++i) {
        const char c = sid[i];
        if (c == '-') {
            if (prevDash) return false;
            prevDash = true;
        } else if (c >= '0' && c <= '9') {
            prevDash = false;
        } else {
            return false;
        }
    }
    return !prevDash;
}

std::string buildRestrictedSidSddl(std::string_view userSid) {
    if (!isValidWindowsSidString(userSid)) { return "D:P(A;;GA;;;SY)(A;;GA;;;BA)"; }
    return "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;" + std::string(userSid) + ")";
}

std::string buildBrokerPipeSddl() {
    // Allow LocalSystem + Administrators full access and Interactive Users
    // read/write connect; PipeServer immediately enforces strict peer image-path
    // and session-ID checks on every accepted connection before answering.
    return "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)";
}

bool isTrustedSatelliteImagePath(std::string_view peerImagePath,
                                 std::string_view brokerExePath) noexcept {
    if (peerImagePath.empty() || brokerExePath.empty()) return false;
    const std::string_view peer = stripNtPrefix(peerImagePath);
    const std::string_view broker = stripNtPrefix(brokerExePath);
    if (hasParentTraversal(peer) || hasParentTraversal(broker)) return false;

    const size_t peerSlash = findLastSeparator(peer);
    const size_t brokerSlash = findLastSeparator(broker);
    if (peerSlash == std::string_view::npos || brokerSlash == std::string_view::npos) return false;

    const std::string_view peerDir = peer.substr(0U, peerSlash);
    const std::string_view peerFile = peer.substr(peerSlash + 1U);
    const std::string_view brokerDir = broker.substr(0U, brokerSlash);

    return pathsEqualNormalized(peerDir, brokerDir) &&
           pathsEqualNormalized(peerFile, "satellite.exe");
}

bool brokerWatchdogExpired(bool sessionActive, bool clientProcessExited, uint64_t lastHeartbeatMs,
                           uint64_t nowMs, uint64_t timeoutMs) noexcept {
    if (!sessionActive) return false;
    if (clientProcessExited) return true;
    if (lastHeartbeatMs == 0ULL || nowMs <= lastHeartbeatMs) return false;
    return (nowMs - lastHeartbeatMs) >= timeoutMs;
}

} // namespace satellite::vdisplay
