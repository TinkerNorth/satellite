// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/vdisplay_broker_client.h"

#include "broker_protocol.h"
#include "platform/windows/screen/win_display_enum.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <cstring>
#include <vector>

namespace satellite::screen::win {

namespace {

constexpr DWORD BROKER_PIPE_CONNECT_TIMEOUT_MS = 2500U;
constexpr DWORD BROKER_IO_TIMEOUT_MS = 10000U;

uint32_t queryWindowsBuild() noexcept {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return 0U;
    auto* fn = procAddress<RtlGetVersionFn>(ntdll, "RtlGetVersion");
    if (fn == nullptr) return 0U;
    OSVERSIONINFOEXW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (fn(&info) != 0) return 0U;
    return static_cast<uint32_t>(info.dwBuildNumber);
}

bool brokerServiceRegistered() noexcept {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"SatelliteVDisplayBroker", SERVICE_QUERY_STATUS);
    const bool found = (svc != nullptr);
    if (svc != nullptr) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return found;
}

bool writeAndReadPipeLine(HANDLE pipe, const std::string& reqJson, std::string& outRespJson,
                          std::string& errorDetail) {
    outRespJson.clear();
    const std::string line = reqJson + "\n";

    OVERLAPPED wov{};
    wov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (wov.hEvent == nullptr) {
        errorDetail = "CreateEventW failed for broker write";
        return false;
    }
    DWORD written = 0U;
    BOOL wok = WriteFile(pipe, line.data(), static_cast<DWORD>(line.size()), &written, &wov);
    if (wok == FALSE && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(wov.hEvent, BROKER_IO_TIMEOUT_MS) == WAIT_OBJECT_0) {
            wok = GetOverlappedResult(pipe, &wov, &written, FALSE);
        } else {
            CancelIoEx(pipe, &wov);
            wok = FALSE;
        }
    }
    CloseHandle(wov.hEvent);
    if (wok == FALSE || written != line.size()) {
        errorDetail = "WriteFile to SatelliteVDisplayBroker pipe failed";
        return false;
    }

    OVERLAPPED rov{};
    rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (rov.hEvent == nullptr) {
        errorDetail = "CreateEventW failed for broker read";
        return false;
    }

    std::string buf;
    std::vector<char> chunk(4096U, '\0');
    const ULONGLONG deadline = GetTickCount64() + BROKER_IO_TIMEOUT_MS;

    while (GetTickCount64() < deadline) {
        ResetEvent(rov.hEvent);
        DWORD readBytes = 0U;
        BOOL rok = ReadFile(pipe, chunk.data(), static_cast<DWORD>(chunk.size()), &readBytes, &rov);
        if (rok == FALSE) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                const ULONGLONG now = GetTickCount64();
                const DWORD remain = (deadline > now) ? static_cast<DWORD>(deadline - now) : 1U;
                if (WaitForSingleObject(rov.hEvent, remain) == WAIT_OBJECT_0) {
                    rok = GetOverlappedResult(pipe, &rov, &readBytes, FALSE);
                } else {
                    CancelIoEx(pipe, &rov);
                    rok = FALSE;
                }
            }
        }
        if (rok == FALSE || readBytes == 0U) {
            CloseHandle(rov.hEvent);
            errorDetail = "ReadFile from SatelliteVDisplayBroker pipe failed";
            return false;
        }
        buf.append(chunk.data(), readBytes);
        const size_t nl = buf.find('\n');
        if (nl != std::string::npos) {
            outRespJson = buf.substr(0U, nl);
            if (!outRespJson.empty() && outRespJson.back() == '\r') outRespJson.pop_back();
            CloseHandle(rov.hEvent);
            return true;
        }
        if (buf.size() > 131072U) break;
    }

    CloseHandle(rov.hEvent);
    errorDetail = "Timed out waiting for SatelliteVDisplayBroker response";
    return false;
}

} // namespace

WindowsVirtualDisplayPort::~WindowsVirtualDisplayPort() { stopVirtualDisplay(); }

void WindowsVirtualDisplayPort::setTestTransport(TestTransport transport) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    testTransport_ = std::move(transport);
    hasTestTransport_ = static_cast<bool>(testTransport_.roundTrip);
}

bool WindowsVirtualDisplayPort::brokerAvailable() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (hasTestTransport_ || pipe_) return true;
    return brokerServiceRegistered();
}

bool WindowsVirtualDisplayPort::tryStartBrokerServiceLocked() const noexcept {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) return false;
    SC_HANDLE svc =
        OpenServiceW(scm, L"SatelliteVDisplayBroker", SERVICE_START | SERVICE_QUERY_STATUS);
    bool started = false;
    if (svc != nullptr) {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD bytes = 0U;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                 sizeof(ssp), &bytes) != FALSE) {
            if (ssp.dwCurrentState == SERVICE_RUNNING) {
                started = true;
            } else if (StartServiceW(svc, 0U, nullptr) != FALSE ||
                       GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
                started = true;
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return started;
}

bool WindowsVirtualDisplayPort::ensureConnectedLocked(std::string& errorDetail) {
    if (hasTestTransport_ || pipe_) return true;

    const std::wstring pipeW = utf8ToWide(satellite::vdisplay::BROKER_PIPE_NAME);
    auto tryOpen = [&]() noexcept -> HANDLE {
        return CreateFileW(pipeW.c_str(), GENERIC_READ | GENERIC_WRITE, 0U, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                           nullptr);
    };

    HANDLE h = tryOpen();
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            (void)tryStartBrokerServiceLocked();
            if (WaitNamedPipeW(pipeW.c_str(), BROKER_PIPE_CONNECT_TIMEOUT_MS) != FALSE) {
                h = tryOpen();
            }
        } else if (err == ERROR_PIPE_BUSY) {
            if (WaitNamedPipeW(pipeW.c_str(), BROKER_PIPE_CONNECT_TIMEOUT_MS) != FALSE) {
                h = tryOpen();
            }
        }
    }

    if (h == INVALID_HANDLE_VALUE) {
        errorDetail = "SatelliteVDisplayBroker service pipe unavailable";
        return false;
    }

    pipe_.reset(h);
    return true;
}

bool WindowsVirtualDisplayPort::roundTripLocked(const std::string& requestJson,
                                                std::string& responseJson,
                                                std::string& errorDetail) {
    if (hasTestTransport_) {
        responseJson = testTransport_.roundTrip(requestJson);
        if (responseJson.empty()) {
            errorDetail = "Test broker transport returned empty response";
            return false;
        }
        return true;
    }
    if (!ensureConnectedLocked(errorDetail)) return false;
    if (!writeAndReadPipeLine(pipe_.get(), requestJson, responseJson, errorDetail)) {
        closePipeLocked();
        return false;
    }
    return true;
}

bool WindowsVirtualDisplayPort::mapDuplicatedHandlesLocked(uint64_t controlH, uint64_t auRingH,
                                                           uint64_t cursorH, uint64_t orderEvH,
                                                           uint64_t auReadyEvH, uint64_t cursorEvH,
                                                           uint32_t auRingBytes,
                                                           std::string& errorDetail) {
    unmapIpcLocked();

    if (hasTestTransport_ && testTransport_.mapSections) {
        if (!testTransport_.mapSections(mapped_) || !mapped_.valid()) {
            errorDetail = "Test broker section mapping failed";
            return false;
        }
        return true;
    }

    const auto toHandle = [](uint64_t raw) noexcept -> HANDLE {
        return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(raw));
    };

    controlSection_.reset(toHandle(controlH));
    auRingSection_.reset(toHandle(auRingH));
    cursorSection_.reset(toHandle(cursorH));
    orderEvent_.reset(toHandle(orderEvH));
    auReadyEvent_.reset(toHandle(auReadyEvH));
    cursorEvent_.reset(toHandle(cursorEvH));

    if (!controlSection_ || !auRingSection_ || !cursorSection_ || !orderEvent_ || !auReadyEvent_) {
        errorDetail = "Broker returned incomplete shared-memory handles";
        unmapIpcLocked();
        return false;
    }

    const size_t ringBytes =
        auRingBytes >= vdisplayAuRingBytes() ? auRingBytes : vdisplayAuRingBytes();
    mapped_.control = static_cast<VDisplayControlBlock*>(
        MapViewOfFile(controlSection_.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0U, 0U,
                      VDISPLAY_CONTROL_SECTION_BYTES));
    mapped_.auRing = static_cast<uint8_t*>(
        MapViewOfFile(auRingSection_.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0U, 0U, ringBytes));
    mapped_.cursorSection = static_cast<uint8_t*>(
        MapViewOfFile(cursorSection_.get(), FILE_MAP_READ, 0U, 0U, VDISPLAY_CURSOR_SECTION_BYTES));
    mapped_.auRingBytes = ringBytes;
    mapped_.orderEvent = orderEvent_.get();
    mapped_.auReadyEvent = auReadyEvent_.get();
    mapped_.cursorEvent = cursorEvent_.get();
    mapped_.ownedHandles = true;

    if (!mapped_.valid() || !validateControlBlock(*mapped_.control) ||
        !validateAuRing(std::span<const uint8_t>(mapped_.auRing, mapped_.auRingBytes))) {
        errorDetail = "Mapped SatelliteVDisplay shared-memory headers failed validation";
        unmapIpcLocked();
        return false;
    }
    return true;
}

void WindowsVirtualDisplayPort::unmapIpcLocked() noexcept {
    if (mapped_.ownedHandles) {
        if (mapped_.control != nullptr) UnmapViewOfFile(mapped_.control);
        if (mapped_.auRing != nullptr) UnmapViewOfFile(mapped_.auRing);
        if (mapped_.cursorSection != nullptr) UnmapViewOfFile(mapped_.cursorSection);
    }
    mapped_ = {};
    controlSection_.reset();
    auRingSection_.reset();
    cursorSection_.reset();
    orderEvent_.reset();
    auReadyEvent_.reset();
    cursorEvent_.reset();
}

void WindowsVirtualDisplayPort::closePipeLocked() noexcept { pipe_.reset(); }

VirtualDisplayDriverInfo WindowsVirtualDisplayPort::probeDriver() {
    const std::lock_guard<TrackedMutex> lock(mtx_);

    // 1. Prefer native SatelliteVDisplay when broker is reachable and driver installed.
    if (hasTestTransport_ || brokerServiceRegistered() || pipe_) {
        satellite::vdisplay::BrokerRequest req{};
        req.requestId = nextRequestId_++;
        req.op = satellite::vdisplay::BrokerOp::Probe;
        std::string respJson;
        std::string err;
        if (roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, err)) {
            if (const auto resp = satellite::vdisplay::parseBrokerResponse(respJson);
                resp && resp->ok && resp->driverInstalled) {
                VirtualDisplayDriverInfo info{};
                info.id = VirtualDisplayDriverId::Satellite;
                info.installed = true;
                info.version = resp->driverVersion;
                info.bundledVersion = "1.0.0.100";
                info.versionState = (info.version == info.bundledVersion)
                                        ? DriverVersionState::Current
                                        : DriverVersionState::Unknown;
                info.inDriverEncode = resp->inDriverEncode;
                info.maxRefreshHz = resp->maxRefreshHz;
                return info;
            }
        }
    }

    // 2. Fallback: detect already-installed signed 3rd-party VDD (SudoVDA / MttVDD / Parsec).
    return thirdPartyVdd_.probeDriver();
}

VirtualDisplayState
WindowsVirtualDisplayPort::startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                               std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    unmapIpcLocked();
    if (usingThirdParty_) {
        thirdPartyVdd_.stop();
        usingThirdParty_ = false;
    }
    state_ = {};

    const bool wantNative = (spec.strategy == DisplayStrategy::VirtualDriverEncode) ||
                            (spec.strategy == DisplayStrategy::Auto) ||
                            (spec.strategy == DisplayStrategy::VirtualCapture);

    if (wantNative && (hasTestTransport_ || brokerServiceRegistered() || pipe_)) {
        const uint32_t build = queryWindowsBuild();
        if (!hasTestTransport_ && build < WIN11_22H2_BUILD) {
            if (spec.strategy == DisplayStrategy::VirtualDriverEncode) {
                errorDetail = "vdisplayOsTooOld";
                return {};
            }
        } else {
            satellite::vdisplay::BrokerRequest req{};
            req.requestId = nextRequestId_++;
            req.op = satellite::vdisplay::BrokerOp::CreateSession;
            req.width = spec.mode.width;
            req.height = spec.mode.height;
            req.refreshHz = spec.mode.virtualRefreshHz;
            req.clientIdentitySlot = spec.clientIdentitySlot;
            req.clientSerial = spec.clientSerial;
            req.hdr10 = spec.mode.hdr10;
            req.inDriverEncode = (spec.strategy != DisplayStrategy::VirtualCapture);
            req.cursorSeparate = spec.cursorSeparate;
            req.realtimeGpuPrio = true;

            std::string respJson;
            std::string brokerErr;
            if (roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson,
                                brokerErr)) {
                if (const auto resp = satellite::vdisplay::parseBrokerResponse(respJson);
                    resp && resp->ok) {
                    if (!req.inDriverEncode ||
                        mapDuplicatedHandlesLocked(
                            resp->controlSectionHandle, resp->auRingSectionHandle,
                            resp->cursorSectionHandle, resp->orderEventHandle,
                            resp->auReadyEventHandle, resp->cursorEventHandle, resp->auRingBytes,
                            brokerErr)) {
                        state_.active = true;
                        state_.driverId = VirtualDisplayDriverId::Satellite;
                        state_.displayId = resp->displayId;
                        state_.width = resp->activeWidth > 0U ? resp->activeWidth : spec.mode.width;
                        state_.height =
                            resp->activeHeight > 0U ? resp->activeHeight : spec.mode.height;
                        state_.refreshHz = resp->activeRefreshHz > 0U ? resp->activeRefreshHz
                                                                      : spec.mode.virtualRefreshHz;
                        state_.hdr10 = spec.mode.hdr10 && resp->hdr10Supported;

                        // Resolve enumerated display ID if driver arrived on desktop.
                        if (state_.displayId.empty()) {
                            for (const auto& d : enumerateWindowsDisplays()) {
                                if (d.virtualDriverId == VirtualDisplayDriverId::Satellite) {
                                    state_.displayId = d.descriptor.id;
                                    break;
                                }
                            }
                        }
                        return state_;
                    }
                } else if (resp && !resp->error.empty()) {
                    brokerErr = resp->error;
                }
            }
            if (spec.strategy == DisplayStrategy::VirtualDriverEncode) {
                errorDetail = brokerErr.empty() ? "vdisplayDriverError" : brokerErr;
                return {};
            }
        }
    } else if (spec.strategy == DisplayStrategy::VirtualDriverEncode) {
        errorDetail = "vdisplayNotInstalled";
        return {};
    }

    // Fallback to signed 3rd-party VDD for Auto / VirtualCapture when SatelliteVDisplay absent.
    const VirtualDisplayState thirdState = thirdPartyVdd_.start(spec, errorDetail);
    if (thirdState.active) {
        usingThirdParty_ = true;
        state_ = thirdState;
        return state_;
    }
    return {};
}

bool WindowsVirtualDisplayPort::updateVirtualDisplayMode(const VirtualDisplayStartSpec& spec,
                                                         std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (!state_.active) {
        errorDetail = "No active virtual display";
        return false;
    }
    if (usingThirdParty_) {
        const VirtualDisplayState updated = thirdPartyVdd_.start(spec, errorDetail);
        if (!updated.active) return false;
        state_ = updated;
        return true;
    }
    satellite::vdisplay::BrokerRequest req{};
    req.requestId = nextRequestId_++;
    req.op = satellite::vdisplay::BrokerOp::UpdateMode;
    req.width = spec.mode.width;
    req.height = spec.mode.height;
    req.refreshHz = spec.mode.virtualRefreshHz;
    req.clientIdentitySlot = spec.clientIdentitySlot;
    req.clientSerial = spec.clientSerial;
    req.hdr10 = spec.mode.hdr10;
    req.cursorSeparate = spec.cursorSeparate;
    std::string respJson;
    if (!roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, errorDetail)) {
        return false;
    }
    const auto resp = satellite::vdisplay::parseBrokerResponse(respJson);
    if (!resp || !resp->ok) {
        errorDetail = resp ? resp->error : "Invalid broker response";
        return false;
    }
    state_.width = spec.mode.width;
    state_.height = spec.mode.height;
    state_.refreshHz = spec.mode.virtualRefreshHz;
    state_.hdr10 = spec.mode.hdr10;
    return true;
}

bool WindowsVirtualDisplayPort::resetDriverPipeline(uint32_t resetKind, std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (usingThirdParty_ || !state_.active) return false;
    satellite::vdisplay::BrokerRequest req{};
    req.requestId = nextRequestId_++;
    req.op = satellite::vdisplay::BrokerOp::ResetPipeline;
    req.resetKind = resetKind;
    std::string respJson;
    if (!roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, errorDetail)) {
        return false;
    }
    const auto resp = satellite::vdisplay::parseBrokerResponse(respJson);
    return resp && resp->ok;
}

bool WindowsVirtualDisplayPort::blankPhysicalMonitorsViaBroker(const std::string& virtualDisplayId,
                                                               uint64_t virtualFramesDelivered,
                                                               std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    satellite::vdisplay::BrokerRequest req{};
    req.requestId = nextRequestId_++;
    req.op = satellite::vdisplay::BrokerOp::BlankPhysical;
    req.virtualDisplayId = virtualDisplayId;
    req.virtualFramesDelivered = virtualFramesDelivered;
    std::string respJson;
    if (!roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, errorDetail)) {
        return false;
    }
    const auto resp = satellite::vdisplay::parseBrokerResponse(respJson);
    if (!resp || !resp->ok) {
        errorDetail = resp ? resp->error : "Broker blanking request failed";
        return false;
    }
    return true;
}

bool WindowsVirtualDisplayPort::restorePhysicalMonitorsViaBroker(std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (!hasTestTransport_ && !pipe_ && !brokerServiceRegistered()) return false;
    satellite::vdisplay::BrokerRequest req{};
    req.requestId = nextRequestId_++;
    req.op = satellite::vdisplay::BrokerOp::RestorePhysical;
    std::string respJson;
    if (!roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, errorDetail)) {
        return false;
    }
    const auto resp = satellite::vdisplay::parseBrokerResponse(respJson);
    return resp && resp->ok;
}

bool WindowsVirtualDisplayPort::sendHeartbeat() {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (usingThirdParty_ || (!pipe_ && !hasTestTransport_)) return true;
    satellite::vdisplay::BrokerRequest req{};
    req.requestId = nextRequestId_++;
    req.op = satellite::vdisplay::BrokerOp::Heartbeat;
    req.heartbeatUs = GetTickCount64() * 1000ULL;
    std::string respJson;
    std::string err;
    return roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, err);
}

void WindowsVirtualDisplayPort::stopVirtualDisplay() {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (usingThirdParty_) {
        thirdPartyVdd_.stop();
        usingThirdParty_ = false;
    }
    if (state_.active && (pipe_ || hasTestTransport_)) {
        satellite::vdisplay::BrokerRequest req{};
        req.requestId = nextRequestId_++;
        req.op = satellite::vdisplay::BrokerOp::DestroySession;
        std::string respJson;
        std::string err;
        (void)roundTripLocked(satellite::vdisplay::serializeBrokerRequest(req), respJson, err);
    }
    unmapIpcLocked();
    closePipeLocked();
    state_ = {};
}

VirtualDisplayState WindowsVirtualDisplayPort::currentState() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    return state_;
}

} // namespace satellite::screen::win

#endif
