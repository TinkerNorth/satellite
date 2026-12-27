// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "swdevice_owner.h"

#include "core/screen/vdisplay_mode_policy.h"
#include "core/screen/vdisplay_wire.h"

#include <cfgmgr32.h>
#include <sddl.h>
#include <setupapi.h>

#include <cstring>
#include <vector>

namespace satellite::vdisplay {

namespace {

// Dynamically resolved SwDeviceCreate / SwDeviceClose ABI (cfgmgr32.dll on Win10+)
// so both MSVC and MinGW-w64 compile cleanly without swdevice.h SDK differences.
struct SwDeviceCreateInfoAbi {
    ULONG cbSize;
    PCWSTR pszInstanceId;
    PCWSTR pszzHardwareIds;
    PCWSTR pszzCompatibleIds;
    const GUID* pContainerId;
    ULONG CapabilityFlags;
    PCWSTR pszDeviceDescription;
    PCWSTR pszDeviceLocation;
    const SECURITY_DESCRIPTOR* pSecurityDescriptor;
};

using SwDeviceCreateCallbackAbi = VOID(WINAPI*)(void* hSwDevice, HRESULT createResult,
                                                void* pContext, PCWSTR pszDeviceInstanceId);
using SwDeviceCreateFn = HRESULT(WINAPI*)(PCWSTR pszEnumeratorName, PCWSTR pszParentDeviceInstance,
                                          const SwDeviceCreateInfoAbi* pCreateInfo,
                                          ULONG cPropertyCount, const void* pProperties,
                                          SwDeviceCreateCallbackAbi pCallback, void* pContext,
                                          void** phSwDevice);
using SwDeviceCloseFn = VOID(WINAPI*)(void* hSwDevice);

constexpr ULONG K_SW_DEVICE_CAP_REMOVABLE = 0x00000001UL;
constexpr ULONG K_SW_DEVICE_CAP_SILENT_INSTALL = 0x00000002UL;
constexpr ULONG K_SW_DEVICE_CAP_DRIVER_REQUIRED = 0x00000008UL;

struct SwCreateWaitCtx {
    HANDLE event = nullptr;
    HRESULT hr = E_FAIL;
};

VOID WINAPI swDeviceCreatedCallback(void* /*hSwDevice*/, HRESULT createResult, void* pContext,
                                    PCWSTR /*pszDeviceInstanceId*/) {
    auto* ctx = static_cast<SwCreateWaitCtx*>(pContext);
    if (ctx != nullptr) {
        ctx->hr = createResult;
        if (ctx->event != nullptr) SetEvent(ctx->event);
    }
}

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n =
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

bool findDriverInterfacePath(std::wstring& outPath) {
    outPath.clear();
    HDEVINFO infoSet = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_SATELLITE_VDISPLAY, nullptr, nullptr,
                                            static_cast<DWORD>(DIGCF_PRESENT) |
                                                static_cast<DWORD>(DIGCF_DEVICEINTERFACE));
    if (infoSet == INVALID_HANDLE_VALUE) return false;

    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(ifData);
    bool found = false;
    if (SetupDiEnumDeviceInterfaces(infoSet, nullptr, &GUID_DEVINTERFACE_SATELLITE_VDISPLAY, 0U,
                                    &ifData) != FALSE) {
        DWORD needed = 0U;
        SetupDiGetDeviceInterfaceDetailW(infoSet, &ifData, nullptr, 0U, &needed, nullptr);
        if (needed > sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) && needed <= 65536U) {
            std::vector<uint8_t> buf(needed, 0U);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (SetupDiGetDeviceInterfaceDetailW(infoSet, &ifData, detail, needed, nullptr,
                                                 nullptr) != FALSE) {
                outPath = detail->DevicePath;
                found = !outPath.empty();
            }
        }
    }
    SetupDiDestroyDeviceInfoList(infoSet);
    return found;
}

bool driverPackagePresentInDriverStore() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0U || n >= MAX_PATH) return false;
    const std::wstring pattern =
        std::wstring(sysDir, n) + L"\\DriverStore\\FileRepository\\satellitevdisplay.inf_*";
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return false;
    FindClose(find);
    return true;
}

template <typename Fn> Fn resolveProc(HMODULE mod, const char* symbol) noexcept {
    if (mod == nullptr || symbol == nullptr) return nullptr;
    using Anything = void (*)();
    return reinterpret_cast<Fn>(reinterpret_cast<Anything>(GetProcAddress(mod, symbol)));
}

uint32_t queryOsBuildNumber() noexcept {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return 0U;
    auto* fn = resolveProc<RtlGetVersionFn>(ntdll, "RtlGetVersion");
    if (fn == nullptr) return 0U;
    OSVERSIONINFOEXW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (fn(&info) != 0) return 0U;
    return static_cast<uint32_t>(info.dwBuildNumber);
}

bool duplicateToProcess(HANDLE srcHandle, HANDLE targetProcess, DWORD desiredAccess,
                        uint64_t& outHandleVal) noexcept {
    outHandleVal = 0ULL;
    if (srcHandle == nullptr || targetProcess == nullptr) return false;
    HANDLE dup = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), srcHandle, targetProcess, &dup, desiredAccess, FALSE,
                        0U) == FALSE) {
        return false;
    }
    outHandleVal = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dup));
    return true;
}

} // namespace

SwDeviceOwner::~SwDeviceOwner() {
    destroySession();
    if (cfgMgrMod_ != nullptr) {
        FreeLibrary(cfgMgrMod_);
        cfgMgrMod_ = nullptr;
    }
}

bool SwDeviceOwner::probeDriver(BrokerResponse& outResp) {
    outResp.driverInstalled = driverPackagePresentInDriverStore();
    outResp.driverHealthy = false;
    outResp.inDriverEncode = false;
    outResp.hdr10Supported = false;
    outResp.maxRefreshHz = 0U;

    const uint32_t build = queryOsBuildNumber();
    if (build < satellite::screen::WIN11_22H2_BUILD) {
        outResp.ok = true;
        outResp.error = "vdisplayOsTooOld";
        return true;
    }

    if (!outResp.driverInstalled) {
        outResp.ok = true;
        outResp.error = "vdisplayNotInstalled";
        return true;
    }

    VDisplayDriverStatusReply st{};
    if (deviceHandle_ != INVALID_HANDLE_VALUE && queryStatusLocked(st)) {
        outResp.driverHealthy = true;
        outResp.driverVersion =
            std::to_string(st.driverVersion[0]) + "." + std::to_string(st.driverVersion[1]) + "." +
            std::to_string(st.driverVersion[2]) + "." + std::to_string(st.driverVersion[3]);
        outResp.capabilitiesMask = st.capabilitiesMask;
        outResp.inDriverEncode =
            (st.capabilitiesMask & satellite::screen::VDISPLAY_CAP_IN_DRIVER_ENCODE) != 0U;
        outResp.hdr10Supported =
            (st.capabilitiesMask & satellite::screen::VDISPLAY_CAP_HDR10) != 0U;
        outResp.maxRefreshHz =
            (st.capabilitiesMask & satellite::screen::VDISPLAY_CAP_REFRESH_1000HZ) != 0U
                ? satellite::screen::VDISPLAY_WIN24H2_MAX_HZ
                : satellite::screen::VDISPLAY_WIN22H2_MAX_HZ;
        outResp.ok = true;
        return true;
    }

    // Driver package is staged in DriverStore and OS build meets Win11 22H2+.
    outResp.driverHealthy = true;
    outResp.driverVersion = std::to_string(SATELLITE_VDISPLAY_DRIVER_VERSION[0]) + "." +
                            std::to_string(SATELLITE_VDISPLAY_DRIVER_VERSION[1]) + "." +
                            std::to_string(SATELLITE_VDISPLAY_DRIVER_VERSION[2]) + "." +
                            std::to_string(SATELLITE_VDISPLAY_DRIVER_VERSION[3]);
    outResp.inDriverEncode = true;
    outResp.hdr10Supported = (build >= 22631U); // Win11 23H2+ IddCx 1.10
    outResp.maxRefreshHz = (build >= satellite::screen::WIN11_24H2_BUILD)
                               ? satellite::screen::VDISPLAY_WIN24H2_MAX_HZ
                               : satellite::screen::VDISPLAY_WIN22H2_MAX_HZ;
    outResp.capabilitiesMask =
        satellite::screen::VDISPLAY_CAP_IN_DRIVER_ENCODE |
        satellite::screen::VDISPLAY_CAP_REALTIME_GPU_PRIO |
        satellite::screen::VDISPLAY_CAP_HW_CURSOR |
        (outResp.hdr10Supported ? satellite::screen::VDISPLAY_CAP_HDR10 : 0U) |
        (build >= satellite::screen::WIN11_24H2_BUILD
             ? satellite::screen::VDISPLAY_CAP_REFRESH_1000HZ
             : 0U);
    outResp.ok = true;
    return true;
}

bool SwDeviceOwner::ensureSwDeviceCreated(std::string& outError, int64_t& outCode) {
    if (swDevice_ != nullptr) return true;
    if (cfgMgrMod_ == nullptr) {
        cfgMgrMod_ = LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (cfgMgrMod_ == nullptr) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "cfgmgr32.dll could not be loaded from System32";
        return false;
    }

    auto* swCreate = resolveProc<SwDeviceCreateFn>(cfgMgrMod_, "SwDeviceCreate");
    if (swCreate == nullptr) {
        outCode = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        outError = "SwDeviceCreate entry point unavailable";
        return false;
    }

    SwCreateWaitCtx waitCtx{};
    waitCtx.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (waitCtx.event == nullptr) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "CreateEventW failed for SwDeviceCreate";
        return false;
    }

    static constexpr wchar_t HW_IDS[] = L"SWD\\SatelliteVDisplay\0";
    static constexpr wchar_t COMPAT_IDS[] = L"SWD\\SatelliteVDisplay\0";

    SwDeviceCreateInfoAbi info{};
    info.cbSize = sizeof(info);
    info.pszInstanceId = L"SatelliteVDisplay0";
    info.pszzHardwareIds = HW_IDS;
    info.pszzCompatibleIds = COMPAT_IDS;
    info.CapabilityFlags = K_SW_DEVICE_CAP_REMOVABLE | K_SW_DEVICE_CAP_SILENT_INSTALL |
                           K_SW_DEVICE_CAP_DRIVER_REQUIRED;
    info.pszDeviceDescription = L"Satellite Virtual Display Adapter";

    void* handle = nullptr;
    const HRESULT hr = swCreate(L"SatelliteVDisplay", L"HTREE\\ROOT\\0", &info, 0U, nullptr,
                                &swDeviceCreatedCallback, &waitCtx, &handle);
    if (FAILED(hr) || handle == nullptr) {
        CloseHandle(waitCtx.event);
        outCode = static_cast<int64_t>(hr);
        outError = "SwDeviceCreate failed";
        return false;
    }

    const DWORD waited = WaitForSingleObject(waitCtx.event, 10'000U);
    CloseHandle(waitCtx.event);
    if (waited != WAIT_OBJECT_0 || FAILED(waitCtx.hr)) {
        auto* swClose = resolveProc<SwDeviceCloseFn>(cfgMgrMod_, "SwDeviceClose");
        if (swClose != nullptr) swClose(handle);
        outCode = static_cast<int64_t>(waited == WAIT_OBJECT_0 ? waitCtx.hr : ERROR_TIMEOUT);
        outError = "SwDeviceCreate callback timed out or failed";
        return false;
    }

    swDevice_ = handle;
    return true;
}

bool SwDeviceOwner::openDriverDevice(std::string& outError, int64_t& outCode) {
    if (deviceHandle_ != INVALID_HANDLE_VALUE) return true;

    std::wstring path;
    for (int attempt = 0; attempt < 25; ++attempt) {
        if (findDriverInterfacePath(path)) break;
        Sleep(100U);
    }
    if (path.empty()) {
        outCode = static_cast<int64_t>(ERROR_DEV_NOT_EXIST);
        outError = "SatelliteVDisplay device interface did not appear";
        return false;
    }

    deviceHandle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0U, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (deviceHandle_ == INVALID_HANDLE_VALUE) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "CreateFileW on SatelliteVDisplay device interface failed";
        return false;
    }
    return true;
}

bool SwDeviceOwner::createUnnamedSections(const std::string& clientUserSid, std::string& outError,
                                          int64_t& outCode) {
    closeSections();

    const std::wstring sddlW = utf8ToWide(buildRestrictedSidSddl(clientUserSid));
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddlW.c_str(), SDDL_REVISION_1, &sd,
                                                             nullptr) == FALSE ||
        sd == nullptr) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "Failed to build restricted DACL for virtual display sections";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    auRingBytes_ = static_cast<uint32_t>(satellite::screen::vdisplayAuRingBytes());

    controlSection_ = CreateFileMappingW(
        INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0U,
        static_cast<DWORD>(satellite::screen::VDISPLAY_CONTROL_SECTION_BYTES), nullptr);
    auRingSection_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0U,
                                        static_cast<DWORD>(auRingBytes_), nullptr);
    cursorSection_ = CreateFileMappingW(
        INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0U,
        static_cast<DWORD>(satellite::screen::VDISPLAY_CURSOR_SECTION_BYTES), nullptr);
    orderEvent_ = CreateEventW(&sa, FALSE, FALSE, nullptr);
    auReadyEvent_ = CreateEventW(&sa, FALSE, FALSE, nullptr);
    cursorEvent_ = CreateEventW(&sa, FALSE, FALSE, nullptr);
    LocalFree(sd);

    if (controlSection_ == nullptr || auRingSection_ == nullptr || cursorSection_ == nullptr ||
        orderEvent_ == nullptr || auReadyEvent_ == nullptr || cursorEvent_ == nullptr) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "Failed to allocate unnamed virtual display shared-memory sections";
        closeSections();
        return false;
    }

    // Initialize shared sections with canonical magic headers before handing out.
    auto* ctrl = static_cast<satellite::screen::VDisplayControlBlock*>(
        MapViewOfFile(controlSection_, FILE_MAP_WRITE, 0U, 0U,
                      satellite::screen::VDISPLAY_CONTROL_SECTION_BYTES));
    if (ctrl != nullptr) {
        satellite::screen::initControlBlock(*ctrl, SATELLITE_VDISPLAY_DRIVER_VERSION, 0U);
        UnmapViewOfFile(ctrl);
    }
    auto* ring =
        static_cast<uint8_t*>(MapViewOfFile(auRingSection_, FILE_MAP_WRITE, 0U, 0U, auRingBytes_));
    if (ring != nullptr) {
        (void)satellite::screen::initAuRing(std::span<uint8_t>(ring, auRingBytes_));
        UnmapViewOfFile(ring);
    }
    return true;
}

bool SwDeviceOwner::queryStatusLocked(VDisplayDriverStatusReply& outStatus) noexcept {
    if (deviceHandle_ == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0U;
    return DeviceIoControl(deviceHandle_, IOCTL_SATELLITE_VDISPLAY_GET_STATUS, nullptr, 0U,
                           &outStatus, sizeof(outStatus), &returned, nullptr) != FALSE &&
           returned >= sizeof(outStatus);
}

bool SwDeviceOwner::createSession(HANDLE clientProcess, const std::string& clientUserSid,
                                  const BrokerRequest& req, DuplicatedClientHandles& outHandles,
                                  VDisplayDriverStatusReply& outStatus, std::string& outError,
                                  int64_t& outCode) {
    destroySession();
    if (clientProcess == nullptr) {
        outCode = static_cast<int64_t>(ERROR_INVALID_HANDLE);
        outError = "Missing client process handle";
        return false;
    }

    if (!ensureSwDeviceCreated(outError, outCode)) return false;
    if (!openDriverDevice(outError, outCode)) return false;
    if (!createUnnamedSections(clientUserSid, outError, outCode)) return false;

    // Attach IPC handles into SatelliteVDisplay driver (WUDFHost receives handles
    // duplicated by the UMDF reflector or via broker's handle table).
    VDisplayAttachIpcRequest attachReq{};
    attachReq.structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    attachReq.flags = (req.inDriverEncode ? VDISPLAY_ATTACH_FLAG_IN_DRIVER_ENCODE : 0U) |
                      (req.realtimeGpuPrio ? VDISPLAY_ATTACH_FLAG_REALTIME_GPU_PRIO : 0U);
    attachReq.controlSectionHandle =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(controlSection_));
    attachReq.auRingSectionHandle =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(auRingSection_));
    attachReq.cursorSectionHandle =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cursorSection_));
    attachReq.orderEventHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(orderEvent_));
    attachReq.auReadyEventHandle =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(auReadyEvent_));
    attachReq.cursorEventHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cursorEvent_));
    attachReq.auRingBytes = auRingBytes_;

    DWORD returned = 0U;
    if (DeviceIoControl(deviceHandle_, IOCTL_SATELLITE_VDISPLAY_ATTACH_IPC, &attachReq,
                        sizeof(attachReq), nullptr, 0U, &returned, nullptr) == FALSE) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "IOCTL_SATELLITE_VDISPLAY_ATTACH_IPC failed";
        destroySession();
        return false;
    }

    VDisplayMonitorSpecRequest monSpec{};
    monSpec.structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    monSpec.width = req.width;
    monSpec.height = req.height;
    monSpec.refreshHz = req.refreshHz;
    monSpec.renderAdapterLuidLow = req.renderAdapterLuidLow;
    monSpec.renderAdapterLuidHigh = req.renderAdapterLuidHigh;
    monSpec.clientIdentitySlot = req.clientIdentitySlot;
    monSpec.clientSerial = req.clientSerial != 0U
                               ? req.clientSerial
                               : satellite::screen::vdisplayEdidSerial(req.clientIdentitySlot);
    monSpec.clientProductId = satellite::screen::vdisplayEdidProductId(req.clientIdentitySlot);
    monSpec.hdr10 = req.hdr10 ? 1U : 0U;
    monSpec.inDriverEncode = req.inDriverEncode ? 1U : 0U;
    monSpec.cursorSeparate = req.cursorSeparate ? 1U : 0U;

    if (DeviceIoControl(deviceHandle_, IOCTL_SATELLITE_VDISPLAY_CREATE_MONITOR, &monSpec,
                        sizeof(monSpec), nullptr, 0U, &returned, nullptr) == FALSE) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "IOCTL_SATELLITE_VDISPLAY_CREATE_MONITOR failed";
        destroySession();
        return false;
    }

    // Duplicate exact minimal rights into satellite.exe:
    //  - controlSection: READ|WRITE (writes orders, reads driver status)
    //  - auRingSection:  READ|WRITE (reads slots, updates atomic readPos)
    //  - cursorSection:  READ only (consumer only!)
    //  - orderEvent:     EVENT_MODIFY_STATE
    //  - auReadyEvent:   SYNCHRONIZE
    //  - cursorEvent:    SYNCHRONIZE
    if (!duplicateToProcess(controlSection_, clientProcess, FILE_MAP_READ | FILE_MAP_WRITE,
                            outHandles.controlSection) ||
        !duplicateToProcess(auRingSection_, clientProcess, FILE_MAP_READ | FILE_MAP_WRITE,
                            outHandles.auRingSection) ||
        !duplicateToProcess(cursorSection_, clientProcess, FILE_MAP_READ,
                            outHandles.cursorSection) ||
        !duplicateToProcess(orderEvent_, clientProcess, EVENT_MODIFY_STATE | SYNCHRONIZE,
                            outHandles.orderEvent) ||
        !duplicateToProcess(auReadyEvent_, clientProcess, SYNCHRONIZE, outHandles.auReadyEvent) ||
        !duplicateToProcess(cursorEvent_, clientProcess, SYNCHRONIZE, outHandles.cursorEvent)) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "DuplicateHandle into satellite.exe failed";
        destroySession();
        return false;
    }
    outHandles.auRingBytes = auRingBytes_;

    (void)queryStatusLocked(outStatus);
    sessionActive_ = true;
    return true;
}

bool SwDeviceOwner::updateMode(const BrokerRequest& req, std::string& outError, int64_t& outCode) {
    if (!sessionActive_ || deviceHandle_ == INVALID_HANDLE_VALUE) {
        outCode = static_cast<int64_t>(ERROR_NOT_READY);
        outError = "No active virtual display session";
        return false;
    }

    VDisplayMonitorSpecRequest monSpec{};
    monSpec.structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    monSpec.width = req.width;
    monSpec.height = req.height;
    monSpec.refreshHz = req.refreshHz;
    monSpec.renderAdapterLuidLow = req.renderAdapterLuidLow;
    monSpec.renderAdapterLuidHigh = req.renderAdapterLuidHigh;
    monSpec.clientIdentitySlot = req.clientIdentitySlot;
    monSpec.clientSerial = req.clientSerial;
    monSpec.clientProductId = satellite::screen::vdisplayEdidProductId(req.clientIdentitySlot);
    monSpec.hdr10 = req.hdr10 ? 1U : 0U;
    monSpec.inDriverEncode = req.inDriverEncode ? 1U : 0U;
    monSpec.cursorSeparate = req.cursorSeparate ? 1U : 0U;

    DWORD returned = 0U;
    if (DeviceIoControl(deviceHandle_, IOCTL_SATELLITE_VDISPLAY_UPDATE_MODE, &monSpec,
                        sizeof(monSpec), nullptr, 0U, &returned, nullptr) == FALSE) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "IOCTL_SATELLITE_VDISPLAY_UPDATE_MODE failed";
        return false;
    }
    return true;
}

bool SwDeviceOwner::resetPipeline(VDisplayResetKind kind, std::string& outError, int64_t& outCode) {
    if (!sessionActive_ || deviceHandle_ == INVALID_HANDLE_VALUE) {
        outCode = static_cast<int64_t>(ERROR_NOT_READY);
        outError = "No active virtual display session";
        return false;
    }
    VDisplayResetRequest req{};
    req.structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    req.resetKind = static_cast<uint32_t>(kind);
    DWORD returned = 0U;
    if (DeviceIoControl(deviceHandle_, IOCTL_SATELLITE_VDISPLAY_RESET_PIPELINE, &req, sizeof(req),
                        nullptr, 0U, &returned, nullptr) == FALSE) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "IOCTL_SATELLITE_VDISPLAY_RESET_PIPELINE failed";
        return false;
    }
    return true;
}

void SwDeviceOwner::closeSections() noexcept {
    auto closeOne = [](HANDLE& h) noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    };
    closeOne(controlSection_);
    closeOne(auRingSection_);
    closeOne(cursorSection_);
    closeOne(orderEvent_);
    closeOne(auReadyEvent_);
    closeOne(cursorEvent_);
    auRingBytes_ = 0U;
}

void SwDeviceOwner::destroySession() noexcept {
    if (deviceHandle_ != INVALID_HANDLE_VALUE) {
        DWORD returned = 0U;
        (void)DeviceIoControl(deviceHandle_, IOCTL_SATELLITE_VDISPLAY_DESTROY_MONITOR, nullptr, 0U,
                              nullptr, 0U, &returned, nullptr);
        CloseHandle(deviceHandle_);
        deviceHandle_ = INVALID_HANDLE_VALUE;
    }
    closeSections();
    if (swDevice_ != nullptr && cfgMgrMod_ != nullptr) {
        auto* swClose = resolveProc<SwDeviceCloseFn>(cfgMgrMod_, "SwDeviceClose");
        if (swClose != nullptr) swClose(swDevice_);
        swDevice_ = nullptr;
    }
    sessionActive_ = false;
}

} // namespace satellite::vdisplay

#endif
