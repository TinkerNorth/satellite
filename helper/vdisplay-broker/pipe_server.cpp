// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "pipe_server.h"

#include "core/screen/vdisplay_wire.h"

#include <sddl.h>

#include <cstring>
#include <cwchar>
#include <exception>
#include <iterator>
#include <vector>

namespace satellite::vdisplay {

namespace {

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const wchar_t* s, size_t len) {
    if (s == nullptr || len == 0U) return {};
    const int n =
        WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n, nullptr, nullptr);
    return out;
}

std::string queryProcessImagePathUtf8(HANDLE process) {
    wchar_t buf[32768];
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (QueryFullProcessImageNameW(process, 0U, buf, &len) == FALSE || len == 0U) return {};
    return wideToUtf8(buf, len);
}

std::string queryCurrentExePathUtf8() {
    wchar_t buf[32768];
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0U || len >= std::size(buf)) return {};
    return wideToUtf8(buf, len);
}

std::string queryProcessUserSid(HANDLE process) {
    HANDLE token = nullptr;
    if (OpenProcessToken(process, TOKEN_QUERY, &token) == FALSE || token == nullptr) return {};
    DWORD needed = 0U;
    GetTokenInformation(token, TokenUser, nullptr, 0U, &needed);
    if (needed == 0U || needed > 4096U) {
        CloseHandle(token);
        return {};
    }
    std::vector<uint8_t> buf(needed, 0U);
    if (GetTokenInformation(token, TokenUser, buf.data(), needed, &needed) == FALSE) {
        CloseHandle(token);
        return {};
    }
    CloseHandle(token);
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPWSTR sidW = nullptr;
    if (ConvertSidToStringSidW(user->User.Sid, &sidW) == FALSE || sidW == nullptr) return {};
    std::string out = wideToUtf8(sidW, std::wcslen(sidW));
    LocalFree(sidW);
    return out;
}

bool writePipeLine(HANDLE pipe, const std::string& jsonLine) {
    std::string payload = jsonLine + "\n";
    DWORD written = 0U;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ov.hEvent == nullptr) return false;
    BOOL ok = WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written, &ov);
    if (ok == FALSE && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 5000U) == WAIT_OBJECT_0) {
            ok = GetOverlappedResult(pipe, &ov, &written, FALSE);
        } else {
            CancelIoEx(pipe, &ov);
            ok = FALSE;
        }
    }
    CloseHandle(ov.hEvent);
    return ok != FALSE && written == payload.size();
}

} // namespace

BrokerPipeServer::~BrokerPipeServer() {
    requestStop();
    try {
        emergencyCleanupSession();
    } catch (const std::exception&) { swDevice_.destroySession(); }
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
}

void BrokerPipeServer::requestStop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_ != nullptr) SetEvent(stopEvent_);
}

void BrokerPipeServer::emergencyCleanupSession() {
    std::string err;
    int64_t code = 0;
    (void)topologyGuard_.restorePhysicalMonitors(err, code);
    (void)audioGuard_.restoreAudio(err, code);
    swDevice_.destroySession();
}

bool BrokerPipeServer::verifyPeer(HANDLE pipe, DWORD& outClientPid, HANDLE& outClientProcess,
                                  std::string& outClientSid, std::string& outRejectReason) const {
    outClientPid = 0U;
    outClientProcess = nullptr;
    outClientSid.clear();

    ULONG pid = 0U;
    if (GetNamedPipeClientProcessId(pipe, &pid) == FALSE || pid == 0U) {
        outRejectReason = "GetNamedPipeClientProcessId failed";
        return false;
    }

    DWORD sessionId = 0U;
    if (ProcessIdToSessionId(pid, &sessionId) == FALSE) {
        outRejectReason = "ProcessIdToSessionId failed";
        return false;
    }
    // Reject Session 0 non-interactive callers unless debugging in same session.
    DWORD activeConsole = WTSGetActiveConsoleSessionId();
    if (sessionId == 0U && activeConsole != 0U && activeConsole != 0xFFFFFFFFU) {
        outRejectReason = "Session 0 client rejected";
        return false;
    }

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE,
                              FALSE, pid);
    if (proc == nullptr) {
        outRejectReason = "OpenProcess failed for peer";
        return false;
    }

    const std::string peerImage = queryProcessImagePathUtf8(proc);
    if (!isTrustedSatelliteImagePath(peerImage, brokerExePath_)) {
        CloseHandle(proc);
        outRejectReason = "Untrusted peer image path";
        return false;
    }

    outClientPid = pid;
    outClientProcess = proc;
    outClientSid = queryProcessUserSid(proc);
    return true;
}

BrokerResponse BrokerPipeServer::handleRequest(const BrokerRequest& req, DWORD clientPid,
                                               HANDLE clientProcess, const std::string& clientSid,
                                               uint64_t& lastHeartbeatMs, bool& shouldClose) {
    BrokerResponse resp{};
    resp.requestId = req.requestId;
    lastHeartbeatMs = GetTickCount64();

    switch (req.op) {
    case BrokerOp::Hello:
    case BrokerOp::Probe:
        (void)swDevice_.probeDriver(resp);
        resp.physicalMonitorsBlanked = topologyGuard_.physicalMonitorsBlanked();
        return resp;

    case BrokerOp::CreateSession: {
        DuplicatedClientHandles handles{};
        VDisplayDriverStatusReply st{};
        if (!swDevice_.createSession(clientProcess, clientSid, req, handles, st, resp.error,
                                     resp.code)) {
            resp.ok = false;
            return resp;
        }
        resp.ok = true;
        resp.driverInstalled = true;
        resp.driverHealthy = true;
        resp.capabilitiesMask = st.capabilitiesMask;
        resp.activeWidth = st.activeWidth > 0U ? st.activeWidth : req.width;
        resp.activeHeight = st.activeHeight > 0U ? st.activeHeight : req.height;
        resp.activeRefreshHz = st.activeRefreshHz > 0U ? st.activeRefreshHz : req.refreshHz;
        resp.inDriverEncode = req.inDriverEncode;
        resp.hdr10Supported = (st.capabilitiesMask & satellite::screen::VDISPLAY_CAP_HDR10) != 0U;
        resp.controlSectionHandle = handles.controlSection;
        resp.auRingSectionHandle = handles.auRingSection;
        resp.cursorSectionHandle = handles.cursorSection;
        resp.orderEventHandle = handles.orderEvent;
        resp.auReadyEventHandle = handles.auReadyEvent;
        resp.cursorEventHandle = handles.cursorEvent;
        resp.auRingBytes = handles.auRingBytes;
        return resp;
    }

    case BrokerOp::UpdateMode:
        resp.ok = swDevice_.updateMode(req, resp.error, resp.code);
        resp.activeWidth = req.width;
        resp.activeHeight = req.height;
        resp.activeRefreshHz = req.refreshHz;
        return resp;

    case BrokerOp::ResetPipeline:
        resp.ok = swDevice_.resetPipeline(static_cast<VDisplayResetKind>(req.resetKind), resp.error,
                                          resp.code);
        return resp;

    case BrokerOp::DestroySession:
        emergencyCleanupSession();
        resp.ok = true;
        resp.physicalMonitorsBlanked = false;
        return resp;

    case BrokerOp::BlankPhysical:
        resp.ok = topologyGuard_.blankPhysicalMonitors(
            clientPid, req.virtualDisplayId, req.virtualFramesDelivered, resp.error, resp.code);
        resp.physicalMonitorsBlanked = topologyGuard_.physicalMonitorsBlanked();
        return resp;

    case BrokerOp::RestorePhysical:
        resp.ok = topologyGuard_.restorePhysicalMonitors(resp.error, resp.code);
        resp.physicalMonitorsBlanked = topologyGuard_.physicalMonitorsBlanked();
        return resp;

    case BrokerOp::AudioSwitch:
        resp.ok = audioGuard_.switchToVirtualSink(clientPid, req.audioTargetDeviceId,
                                                  req.audioMuteSpeakers, resp.error, resp.code);
        return resp;

    case BrokerOp::AudioRestore:
        resp.ok = audioGuard_.restoreAudio(resp.error, resp.code);
        return resp;

    case BrokerOp::Heartbeat:
        resp.ok = true;
        resp.physicalMonitorsBlanked = topologyGuard_.physicalMonitorsBlanked();
        return resp;

    case BrokerOp::Shutdown:
        emergencyCleanupSession();
        shouldClose = true;
        resp.ok = true;
        return resp;

    case BrokerOp::Unknown:
        break;
    }

    resp.ok = false;
    resp.error = "unknown broker op";
    return resp;
}

void BrokerPipeServer::serveConnection(HANDLE pipe, DWORD clientPid, HANDLE clientProcess,
                                       const std::string& clientSid) {
    HANDLE readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (readEvent == nullptr) return;

    std::string pending;
    std::vector<char> chunk(4096U, '\0');
    uint64_t lastHeartbeatMs = GetTickCount64();
    bool shouldClose = false;

    while (!stopRequested_.load(std::memory_order_acquire) && !shouldClose) {
        ResetEvent(readEvent);
        OVERLAPPED ov{};
        ov.hEvent = readEvent;
        DWORD bytesRead = 0U;
        BOOL ok = ReadFile(pipe, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, &ov);
        if (ok == FALSE) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) break;

            // Layer-2 process-death + heartbeat watchdog: wait simultaneously on
            // pipe read, stop event, and client process termination!
            const HANDLE handles[3] = {readEvent, stopEvent_, clientProcess};
            bool readDone = false;
            while (!readDone) {
                const DWORD wait = WaitForMultipleObjects(3U, handles, FALSE, 500U);
                if (wait == WAIT_OBJECT_0) {
                    if (GetOverlappedResult(pipe, &ov, &bytesRead, FALSE) == FALSE) {
                        shouldClose = true;
                    }
                    readDone = true;
                } else if (wait == WAIT_OBJECT_0 + 1U || wait == WAIT_OBJECT_0 + 2U) {
                    CancelIoEx(pipe, &ov);
                    shouldClose = true;
                    readDone = true;
                } else if (wait == WAIT_TIMEOUT) {
                    const bool active =
                        swDevice_.sessionActive() || topologyGuard_.physicalMonitorsBlanked();
                    if (brokerWatchdogExpired(active, false, lastHeartbeatMs, GetTickCount64())) {
                        CancelIoEx(pipe, &ov);
                        emergencyCleanupSession();
                        shouldClose = true;
                        readDone = true;
                    }
                } else {
                    CancelIoEx(pipe, &ov);
                    shouldClose = true;
                    readDone = true;
                }
            }
            if (shouldClose) break;
        }

        if (bytesRead == 0U) break;
        pending.append(chunk.data(), bytesRead);
        if (pending.size() > 131072U) break;

        size_t nl = std::string::npos;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0U, nl);
            pending.erase(0U, nl + 1U);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;

            const auto req = parseBrokerRequest(line);
            BrokerResponse resp{};
            if (!req) {
                resp.ok = false;
                resp.error = "malformed broker request";
            } else {
                resp = handleRequest(*req, clientPid, clientProcess, clientSid, lastHeartbeatMs,
                                     shouldClose);
            }
            if (!writePipeLine(pipe, serializeBrokerResponse(resp))) {
                shouldClose = true;
                break;
            }
            if (shouldClose) break;
        }
    }

    CloseHandle(readEvent);
    // Layer-2 guarantee: pipe disconnect / client death ALWAYS restores displays & audio!
    emergencyCleanupSession();
}

int BrokerPipeServer::run(bool idleTimeoutEnabled) {
    brokerExePath_ = queryCurrentExePathUtf8();
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr) return 1;

    // Startup crash/reboot recovery before opening the pipe.
    std::string recoverErr;
    (void)topologyGuard_.recoverDirtyJournalOnStartup(recoverErr);
    (void)audioGuard_.recoverDirtyJournalOnStartup(recoverErr);

    const std::wstring pipeNameW = utf8ToWide(BROKER_PIPE_NAME);
    const std::wstring sddlW = utf8ToWide(buildBrokerPipeSddl());
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddlW.c_str(), SDDL_REVISION_1, &sd,
                                                             nullptr) == FALSE ||
        sd == nullptr) {
        return 2;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        HANDLE pipe = CreateNamedPipeW(
            pipeNameW.c_str(),
            static_cast<DWORD>(PIPE_ACCESS_DUPLEX) | static_cast<DWORD>(FILE_FLAG_OVERLAPPED),
            static_cast<DWORD>(PIPE_TYPE_BYTE) | static_cast<DWORD>(PIPE_READMODE_BYTE) |
                static_cast<DWORD>(PIPE_WAIT) | static_cast<DWORD>(PIPE_REJECT_REMOTE_CLIENTS),
            1U, 65536U, 65536U, 0U, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(250U);
            continue;
        }

        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool connected = false;
        if (ov.hEvent != nullptr) {
            if (ConnectNamedPipe(pipe, &ov) != FALSE) {
                connected = true;
            } else {
                const DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    connected = true;
                } else if (err == ERROR_IO_PENDING) {
                    const HANDLE waits[2] = {ov.hEvent, stopEvent_};
                    const DWORD timeout = idleTimeoutEnabled ? BROKER_IDLE_EXIT_MS : INFINITE;
                    const DWORD w = WaitForMultipleObjects(2U, waits, FALSE, timeout);
                    if (w == WAIT_OBJECT_0) {
                        DWORD unused = 0U;
                        connected = GetOverlappedResult(pipe, &ov, &unused, FALSE) != FALSE;
                    } else if (w == WAIT_TIMEOUT && idleTimeoutEnabled) {
                        CancelIoEx(pipe, &ov);
                        stopRequested_.store(true, std::memory_order_release);
                    } else {
                        CancelIoEx(pipe, &ov);
                    }
                }
            }
            CloseHandle(ov.hEvent);
        }

        if (connected && !stopRequested_.load(std::memory_order_acquire)) {
            DWORD clientPid = 0U;
            HANDLE clientProcess = nullptr;
            std::string clientSid;
            std::string rejectReason;
            if (verifyPeer(pipe, clientPid, clientProcess, clientSid, rejectReason)) {
                serveConnection(pipe, clientPid, clientProcess, clientSid);
                CloseHandle(clientProcess);
            } else {
                BrokerResponse reject{};
                reject.ok = false;
                reject.error = rejectReason;
                (void)writePipeLine(pipe, serializeBrokerResponse(reject));
            }
            FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
        }

        CloseHandle(pipe);
    }

    LocalFree(sd);
    emergencyCleanupSession();
    return 0;
}

} // namespace satellite::vdisplay

#endif
