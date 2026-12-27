// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/gamepad_backend.h"
#include "core/backend_probe_cache.h"
#include "core/checked_io.h"
#include "driver_pins.h"
#include "hidmaestro_helper_client.h"
#include "vigem.h"

#include <cfgmgr32.h>

static std::string vigemBusDriverFilePath() {
    wchar_t sysDir[MAX_PATH];
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "";
    std::wstring w(sysDir, n);
    w += L"\\drivers\\ViGEmBus.sys";
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return "";
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
}

static std::string installedVigemBusVersion() {
    const std::string path = vigemBusDriverFilePath();
    if (path.empty()) return "";
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeA(path.c_str(), &handle);
    if (size == 0) return "";
    std::vector<unsigned char> buf(size);
    if (GetFileVersionInfoA(path.c_str(), 0, size, buf.data()) == 0) return "";
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    if ((VerQueryValueA(buf.data(), "\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) == 0) ||
        ffi == nullptr || ffiLen < sizeof(VS_FIXEDFILEINFO)) {
        return "";
    }
    char v[48];
    const int written = std::snprintf(v, sizeof(v), "%u.%u.%u.%u",
                                      static_cast<unsigned>(HIWORD(ffi->dwFileVersionMS)),
                                      static_cast<unsigned>(LOWORD(ffi->dwFileVersionMS)),
                                      static_cast<unsigned>(HIWORD(ffi->dwFileVersionLS)),
                                      static_cast<unsigned>(LOWORD(ffi->dwFileVersionLS)));
    return satellite::io::formatted(written, v) ? std::string(v) : std::string();
}

static bool containsCaseInsensitiveW(const wchar_t* hay, const wchar_t* needle) {
    if (hay == nullptr || needle == nullptr || *needle == L'\0') return false;
    auto fold = [](wchar_t c) -> wchar_t {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    };
    for (const wchar_t* p = hay; *p != L'\0'; ++p) {
        const wchar_t* a = p;
        const wchar_t* b = needle;
        while (*a != L'\0' && *b != L'\0' && fold(*a) == fold(*b)) {
            ++a;
            ++b;
        }
        if (*b == L'\0') return true;
    }
    return false;
}

static bool devnodeMatchesHidMaestro(HDEVINFO devInfo, SP_DEVINFO_DATA& dev) {
    wchar_t idBuf[MAX_DEVICE_ID_LEN + 1] = {};
    if (CM_Get_Device_IDW(dev.DevInst, idBuf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
        idBuf[MAX_DEVICE_ID_LEN] = L'\0';
        if (containsCaseInsensitiveW(idBuf, L"HIDMAESTRO")) return true;
    }
    DWORD regType = 0;
    DWORD neededBytes = 0;
    SetupDiGetDeviceRegistryPropertyW(devInfo, &dev, SPDRP_HARDWAREID, &regType, nullptr, 0,
                                      &neededBytes);
    if (neededBytes == 0 || neededBytes > 65536) return false;
    std::vector<wchar_t> hwBuf(neededBytes / sizeof(wchar_t) + 2, L'\0');
    if (SetupDiGetDeviceRegistryPropertyW(devInfo, &dev, SPDRP_HARDWAREID, &regType,
                                          reinterpret_cast<PBYTE>(hwBuf.data()), neededBytes,
                                          nullptr) == 0) {
        return false;
    }
    const size_t limit = hwBuf.size();
    for (size_t pos = 0; pos < limit && hwBuf[pos] != L'\0';) {
        if (containsCaseInsensitiveW(&hwBuf[pos], L"HIDMAESTRO")) return true;
        while (pos < limit && hwBuf[pos] != L'\0') ++pos;
        ++pos;
    }
    return false;
}

static bool hidmaestroRestartPending() {
    HDEVINFO devInfo = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (devInfo == INVALID_HANDLE_VALUE) return false;
    bool pending = false;
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &dev) != 0; ++i) {
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS) continue;
        if ((status & DN_NEED_RESTART) == 0 && problem != CM_PROB_NEED_RESTART) continue;
        if (devnodeMatchesHidMaestro(devInfo, dev)) {
            pending = true;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return pending;
}

static bool vigemBusRestartPending() {
    HDEVINFO devInfo = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_BUSENUM_VIGEM, nullptr, nullptr,
                                            DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) return false;
    bool pending = false;
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &dev) != 0; ++i) {
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS) continue;
        if ((status & DN_NEED_RESTART) != 0 || problem == CM_PROB_NEED_RESTART) {
            pending = true;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return pending;
}

static bool isViGEmDeviceInterfacePresent() {
    HDEVINFO devInfo = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_BUSENUM_VIGEM, nullptr, nullptr,
                                            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) return false;
    SP_DEVICE_INTERFACE_DATA did{};
    did.cbSize = sizeof(did);
    bool found = SetupDiEnumDeviceInterfaces(devInfo, nullptr, &GUID_DEVINTERFACE_BUSENUM_VIGEM, 0,
                                             &did) != 0;
    SetupDiDestroyDeviceInfoList(devInfo);
    return found;
}

static BackendStatus probeViGEm() {
    BackendStatus status;
    status.id = BACKEND_ID_VIGEM;
    status.supported = true;

    if (!isViGEmDeviceInterfacePresent()) {
        status.available = false;
        status.errorCode = "DRIVER_MISSING";
        return status;
    }

    HANDLE h = openVigemBus();
    if (h == INVALID_HANDLE_VALUE) {
        status.available = false;
        status.errorCode = "BUS_OPEN_FAILED"; // installed but in a bad state
        return status;
    }
    CloseHandle(h);

    status.available = true;
    status.errorCode = nullptr;
    return status;
}

// Passive footprint checks only — the elevated helper (and its UAC prompt)
// must never launch from a status probe.
static BackendStatus probeHidMaestro() {
    BackendStatus status;
    status.id = BACKEND_ID_HIDMAESTRO;
    status.supported = true;

    if (!satellite::hidmaestro::helperBinaryPresent()) {
        status.available = false;
        status.errorCode = "HELPER_MISSING";
        return status;
    }
    if (!satellite::hidmaestro::driverInstalled()) {
        status.available = false;
        status.errorCode = "DRIVER_MISSING";
        return status;
    }

    status.available = true;
    status.errorCode = nullptr;
    return status;
}

namespace {

struct WindowsBackendSnapshot {
    BackendStatus primary;
    std::vector<satellite::BackendRuntimeStatus> all;
};

satellite::TimedProbeCache<WindowsBackendSnapshot>& backendProbeCache() {
    static satellite::TimedProbeCache<WindowsBackendSnapshot> cache;
    return cache;
}

WindowsBackendSnapshot scanWindowsBackends() {
    WindowsBackendSnapshot snap;
    const BackendStatus vigem = probeViGEm();
    const BackendStatus hm = probeHidMaestro();

    snap.primary = (!vigem.available && hm.available) ? hm : vigem;

    satellite::BackendRuntimeStatus vigemStatus{
        BACKEND_ID_VIGEM,
        vigem.available,
        (vigem.errorCode != nullptr) ? std::string(vigem.errorCode) : std::string(),
        installedVigemBusVersion(),
        SATELLITE_VIGEMBUS_BUNDLED_DRIVER_VERSION,
        vigemBusRestartPending()};
    const std::string hmDriverVer = satellite::hidmaestro::installedDriverVersion();
    satellite::BackendRuntimeStatus hmStatus{
        BACKEND_ID_HIDMAESTRO,
        hm.available,
        (hm.errorCode != nullptr) ? std::string(hm.errorCode) : std::string(),
        hmDriverVer,
        SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION,
        hidmaestroRestartPending(),
        satellite::hidmaestro::lowestActiveDriverVersion(),
        hm.available && !satellite::isHidMaestroProtocolCompatible(hmDriverVer)};
    // List available backends first so an unavailable ViGEmBus never precedes
    // or shadows an available HIDMaestro backend.
    if (!vigemStatus.available && hmStatus.available) {
        snap.all.push_back(std::move(hmStatus));
        snap.all.push_back(std::move(vigemStatus));
    } else {
        snap.all.push_back(std::move(vigemStatus));
        snap.all.push_back(std::move(hmStatus));
    }
    return snap;
}

} // namespace

// The singular legacy status: the preferred backend that is live right now,
// else the most-preferred backend's error so the panel shows the remediation
// for the backend the user is most likely to want fixed.
BackendStatus probeBackend() { return backendProbeCache().get(scanWindowsBackends).primary; }

std::vector<satellite::BackendRuntimeStatus> enumerateBackends() {
    std::vector<satellite::BackendRuntimeStatus> all =
        backendProbeCache().get(scanWindowsBackends).all;
    const std::string running = satellite::hidmaestro::lowestActiveDriverVersion();
    for (auto& st : all) {
        if (st.id == BACKEND_ID_HIDMAESTRO) st.runningDriverVersion = running;
    }
    return all;
}

void invalidateBackendStatusCache() { backendProbeCache().invalidate(); }

satellite::DriverInstallResult installBundledDriverDetailed(const std::string& backendId) {
    satellite::DriverInstallResult result;
    if (backendId == BACKEND_ID_HIDMAESTRO) {
        satellite::hidmaestro::installDriverDetailed(result);
        invalidateBackendStatusCache();
        return result;
    }
    if (backendId == BACKEND_ID_VIGEM) {
        result.ok = false;
        result.code = "UNSUPPORTED_BACKEND";
        result.error = "ViGEmBus is installed by the Satellite installer, not from here";
        return result;
    }
    result.ok = false;
    result.code = "UNSUPPORTED_BACKEND";
    result.error = "Unknown backend";
    return result;
}

bool isDriverInstallInFlight() { return satellite::hidmaestro::isDriverInstallInFlight(); }

bool installBundledDriver(const std::string& backendId, std::string& outError) {
    const satellite::DriverInstallResult result = installBundledDriverDetailed(backendId);
    outError = result.ok ? std::string() : result.error;
    return result.ok;
}
