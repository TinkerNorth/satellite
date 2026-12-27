// SPDX-License-Identifier: LGPL-3.0-or-later

// Native C++20 LocalSystem broker service (`satellite-vdisplay-broker.exe`).
// Zero .NET dependency. Manages SatelliteVDisplay software device lifecycle,
// restricted shared-memory handle duplication, Layer-2 process-death topology
// & audio recovery, and driver install/uninstall CLI helpers.

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "audio_guard.h"
#include "broker_protocol.h"
#include "pipe_server.h"
#include "topology_guard.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_serviceStatus{};
satellite::vdisplay::BrokerPipeServer* g_server = nullptr;

void setServiceState(DWORD state, DWORD win32ExitCode = NO_ERROR, DWORD waitHint = 0U) noexcept {
    if (g_statusHandle == nullptr) return;
    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = state;
    g_serviceStatus.dwWin32ExitCode = win32ExitCode;
    g_serviceStatus.dwWaitHint = waitHint;
    g_serviceStatus.dwControlsAccepted = (state == SERVICE_RUNNING)
                                             ? (static_cast<DWORD>(SERVICE_ACCEPT_STOP) |
                                                static_cast<DWORD>(SERVICE_ACCEPT_SHUTDOWN))
                                             : 0U;
    SetServiceStatus(g_statusHandle, &g_serviceStatus);
}

DWORD WINAPI serviceCtrlHandler(DWORD control, DWORD /*eventType*/, LPVOID /*eventData*/,
                                LPVOID /*context*/) {
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        setServiceState(SERVICE_STOP_PENDING, NO_ERROR, 5000U);
        if (g_server != nullptr) g_server->requestStop();
        return NO_ERROR;
    }
    if (control == SERVICE_CONTROL_INTERROGATE) return NO_ERROR;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

VOID WINAPI serviceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle =
        RegisterServiceCtrlHandlerExW(L"SatelliteVDisplayBroker", &serviceCtrlHandler, nullptr);
    if (g_statusHandle == nullptr) return;

    setServiceState(SERVICE_START_PENDING, NO_ERROR, 5000U);
    satellite::vdisplay::BrokerPipeServer server;
    g_server = &server;
    setServiceState(SERVICE_RUNNING);

    const int rc = server.run(/*idleTimeoutEnabled=*/true);
    g_server = nullptr;
    setServiceState(SERVICE_STOPPED, rc == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR);
}

int runPnpUtil(const std::wstring& args) {
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0U || n >= MAX_PATH) return 1;
    const std::wstring exe = std::wstring(sysDir, n) + L"\\pnputil.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + args;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi) == FALSE) {
        return 1;
    }
    WaitForSingleObject(pi.hProcess, 60'000U);
    DWORD exitCode = 1U;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    if (argc >= 2 && argv[1] != nullptr) {
        const std::wstring cmd = argv[1];
        if (cmd == L"--console") {
            satellite::vdisplay::BrokerPipeServer server;
            return server.run(/*idleTimeoutEnabled=*/false);
        }
        if (cmd == L"recover-topology") {
            satellite::vdisplay::BrokerTopologyGuard topo;
            satellite::vdisplay::BrokerAudioGuard audio;
            std::string err;
            const bool okT = topo.recoverDirtyJournalOnStartup(err);
            const bool okA = audio.recoverDirtyJournalOnStartup(err);
            return (okT && okA) ? 0 : 1;
        }
        if (cmd == L"install-driver" && argc >= 3 && argv[2] != nullptr) {
            return runPnpUtil(std::wstring(L"/add-driver \"") + argv[2] + L"\" /install");
        }
        if (cmd == L"uninstall-driver" && argc >= 3 && argv[2] != nullptr) {
            return runPnpUtil(std::wstring(L"/delete-driver \"") + argv[2] + L"\" /uninstall");
        }
        if (cmd == L"selftest") {
            satellite::vdisplay::SwDeviceOwner sw;
            satellite::vdisplay::BrokerResponse probe{};
            sw.probeDriver(probe);
            std::printf("%s\n", satellite::vdisplay::serializeBrokerResponse(probe).c_str());
            return 0;
        }
    }

    static wchar_t svcName[] = L"SatelliteVDisplayBroker";
    SERVICE_TABLE_ENTRYW table[2] = {
        {svcName, &serviceMain},
        {nullptr, nullptr},
    };
    if (StartServiceCtrlDispatcherW(table) == FALSE) {
        if (GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            satellite::vdisplay::BrokerPipeServer server;
            return server.run(/*idleTimeoutEnabled=*/false);
        }
        return 1;
    }
    return 0;
}

#else

int main() { return 0; }

#endif
