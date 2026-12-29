// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_virtual_audio.h"

#include "core/json.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <string>

#ifdef _WIN32
#include "platform/windows/audio_default_guard.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <cfgmgr32.h>
#include <propsys.h>

#include <cwchar>
#endif

namespace satellite::screen::win {

namespace {

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0U; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0U; j < needle.size(); ++j) {
            const auto a = static_cast<unsigned char>(haystack[i + j]);
            const auto b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool containsAnyInsensitive(std::string_view text,
                            const std::initializer_list<std::string_view>& needles) noexcept {
    for (std::string_view needle : needles) {
        if (containsCaseInsensitive(text, needle)) return true;
    }
    return false;
}

} // namespace

bool isKnownVirtualRenderEndpoint(std::string_view friendlyName, std::string_view deviceDesc,
                                  const std::vector<std::string>& hardwareIds) noexcept {
    // Never match game controllers (e.g. DualSense / DualShock wireless controller audio).
    static constexpr std::initializer_list<std::string_view> kExcludedControllers = {
        "dualsense",
        "dualshock",
        "wireless controller",
        "xbox",
    };
    if (containsAnyInsensitive(friendlyName, kExcludedControllers) ||
        containsAnyInsensitive(deviceDesc, kExcludedControllers)) {
        return false;
    }

    static constexpr std::initializer_list<std::string_view> kKnownNames = {
        "satellitevaudio",
        "satellite virtual audio",
        "vb-audio virtual cable",
        "cable input",
        "vb-audio",
        "steam streaming speakers",
        "voicemeeter",
        "virtual audio cable",
    };

    if (containsAnyInsensitive(friendlyName, kKnownNames) ||
        containsAnyInsensitive(deviceDesc, kKnownNames)) {
        return true;
    }

    static constexpr std::initializer_list<std::string_view> kKnownHardware = {
        "satellitevaudio", "vbaudiovac",           "steamstreamingspeakers",
        "voicemeeter",     "root\\media\\vbaudio",
    };
    for (const std::string& hwId : hardwareIds) {
        if (containsAnyInsensitive(hwId, kKnownHardware)) return true;
    }
    return false;
}

void LoopbackContinuityProbe::reset() noexcept {
    state_ = MuteGuardState::Idle;
    sawPreMuteSignal_ = false;
    muteArmedUs_ = 0ULL;
}

void LoopbackContinuityProbe::beginObserving() noexcept {
    state_ = MuteGuardState::ObservingPreMute;
    sawPreMuteSignal_ = false;
    muteArmedUs_ = 0ULL;
}

bool LoopbackContinuityProbe::hasAudioSignal(std::span<const float> interleavedStereo,
                                             bool wasapiSilentFlag) noexcept {
    if (wasapiSilentFlag || interleavedStereo.empty()) return false;
    for (float sample : interleavedStereo) {
        if (std::fabs(sample) >= LOOPBACK_SIGNAL_THRESHOLD) return true;
    }
    return false;
}

bool LoopbackContinuityProbe::onPreMuteBlock(std::span<const float> interleavedStereo,
                                             bool wasapiSilentFlag) noexcept {
    if (state_ != MuteGuardState::ObservingPreMute) return false;
    if (hasAudioSignal(interleavedStereo, wasapiSilentFlag)) { sawPreMuteSignal_ = true; }
    return sawPreMuteSignal_;
}

void LoopbackContinuityProbe::armMuteVerification(uint64_t nowUs) noexcept {
    state_ = MuteGuardState::WaitingPostMute;
    muteArmedUs_ = nowUs;
}

MuteGuardState LoopbackContinuityProbe::onPostMuteBlock(std::span<const float> interleavedStereo,
                                                        bool wasapiSilentFlag,
                                                        uint64_t nowUs) noexcept {
    if (state_ != MuteGuardState::WaitingPostMute) return state_;
    if (hasAudioSignal(interleavedStereo, wasapiSilentFlag)) {
        state_ = MuteGuardState::VerifiedSilentSpeakersOk;
        return state_;
    }
    if (nowUs >= muteArmedUs_ && (nowUs - muteArmedUs_) >= MUTE_VERIFY_WINDOW_US) {
        state_ = MuteGuardState::MuteBreaksLoopback;
    }
    return state_;
}

std::string serializeAudioStateJournal(const AudioStateJournal& journal) {
    satellite::JsonOut j = {
        {"version", journal.version},
        {"active", journal.active},
        {"ownerPid", journal.ownerPid},
        {"priorConsoleId", journal.priorConsoleId},
        {"priorMultimediaId", journal.priorMultimediaId},
        {"priorCommunicationsId", journal.priorCommunicationsId},
        {"mutedEndpointId", journal.mutedEndpointId},
        {"mutedBySatellite", journal.mutedBySatellite},
    };
    return satellite::jsonDumpPretty(j, 2);
}

bool parseAudioStateJournal(std::string_view jsonText, AudioStateJournal& out) {
    out = {};
    satellite::Json j;
    if (!satellite::jsonParse(std::string(jsonText), j) || !j.is_object()) return false;
    out.version = j.value("version", 1U);
    out.active = j.value("active", false);
    out.ownerPid = j.value("ownerPid", 0ULL);
    out.priorConsoleId = j.value("priorConsoleId", std::string{});
    out.priorMultimediaId = j.value("priorMultimediaId", std::string{});
    out.priorCommunicationsId = j.value("priorCommunicationsId", std::string{});
    out.mutedEndpointId = j.value("mutedEndpointId", std::string{});
    out.mutedBySatellite = j.value("mutedBySatellite", false);
    return true;
}

#ifdef _WIN32

namespace {

const CLSID kMMDeviceEnumeratorClsid = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kMMDeviceEnumeratorIid = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const CLSID kPolicyConfigClientClsid = {
    0x870AF99C, 0x171D, 0x4F9E, {0xAF, 0x0D, 0xE6, 0x3D, 0xF4, 0x0C, 0x2B, 0xC9}};
const IID kPolicyConfigIid = {
    0xF8679F50, 0x850A, 0x41CF, {0x9C, 0x72, 0x43, 0x0F, 0x29, 0x02, 0x90, 0xC8}};
const IID kAudioEndpointVolumeIid = {
    0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};

const PROPERTYKEY kPkeyFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
const PROPERTYKEY kPkeyDeviceDesc = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 2};
const PROPERTYKEY kPkeyKsFilterPath = {
    {0xB3F8FA53, 0x0004, 0x438E, {0x90, 0x03, 0x51, 0xA4, 0x6E, 0x13, 0x9B, 0xFC}}, 2};

const DEVPROPKEY kDevpkeyParent = {
    {0x4340A6C5, 0x93FA, 0x4706, {0x97, 0x2C, 0x7B, 0x64, 0x80, 0x08, 0xA5, 0xA7}}, 8};
const DEVPROPKEY kDevpkeyService = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 6};
const DEVPROPKEY kDevpkeyHardwareIds = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 3};

using GetProcessingPeriodProc = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, INT, INT64*, INT64*);
using SetDefaultEndpointProc = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, INT);
// Immutable Windows Vista+ COM vtable slots on IAudioEndpointVolume
// ({5CDF2C82-841E-4546-9722-0CF74078229A}); avoids MinGW endpointvolume.h macro issues.
constexpr size_t ENDPOINT_VOLUME_SLOT_SET_MUTE = 14U;
constexpr size_t ENDPOINT_VOLUME_SLOT_GET_MUTE = 15U;
using EndpointVolumeSetMuteProc = HRESULT(STDMETHODCALLTYPE*)(void*, BOOL, const GUID*);
using EndpointVolumeGetMuteProc = HRESULT(STDMETHODCALLTYPE*)(void*, BOOL*);

std::string readEndpointProp(IMMDevice* device, const PROPERTYKEY& key) {
    if (device == nullptr) return {};
    IPropertyStore* store = nullptr;
    // Same numeric value as STGM_READ (0x00000000), spelled without MinGW's
    // __MSABI_LONG lowercase-l token paste inside FAILED().
    constexpr DWORD STGM_READ_ACCESS = 0x00000000UL;
    const HRESULT openHr = device->OpenPropertyStore(STGM_READ_ACCESS, &store);
    if (FAILED(openHr) || store == nullptr) return {};
    std::string out;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(key, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
        out = wideToUtf8(pv.pwszVal);
    }
    PropVariantClear(&pv);
    store->Release();
    return out;
}

std::string readEndpointId(IMMDevice* device) {
    if (device == nullptr) return {};
    LPWSTR raw = nullptr;
    if (FAILED(device->GetId(&raw)) || raw == nullptr) return {};
    std::string out = wideToUtf8(raw);
    CoTaskMemFree(raw);
    return out;
}

bool readDevNodeProp(DEVINST devinst, const DEVPROPKEY& key, DEVPROPTYPE expected,
                     std::vector<BYTE>& buffer) {
    buffer.clear();
    DEVPROPTYPE type = 0;
    ULONG size = 0;
    CONFIGRET cr = CM_Get_DevNode_PropertyW(devinst, &key, &type, nullptr, &size, 0);
    if (cr != CR_BUFFER_SMALL || size == 0U || type != expected) return false;
    buffer.resize(size);
    cr = CM_Get_DevNode_PropertyW(devinst, &key, &type, buffer.data(), &size, 0);
    if (cr != CR_SUCCESS || type != expected) {
        buffer.clear();
        return false;
    }
    return true;
}

std::wstring readDevNodeStr(DEVINST devinst, const DEVPROPKEY& key) {
    std::vector<BYTE> buf;
    if (!readDevNodeProp(devinst, key, DEVPROP_TYPE_STRING, buf)) return {};
    const size_t chars = buf.size() / sizeof(wchar_t);
    if (chars == 0U) return {};
    const auto* raw = reinterpret_cast<const wchar_t*>(buf.data());
    return {raw, wcsnlen(raw, chars)};
}

std::vector<std::string> readDevNodeStrList(DEVINST devinst, const DEVPROPKEY& key) {
    std::vector<std::string> out;
    std::vector<BYTE> buf;
    if (!readDevNodeProp(devinst, key, DEVPROP_TYPE_STRING_LIST, buf)) return out;
    const size_t chars = buf.size() / sizeof(wchar_t);
    const auto* raw = reinterpret_cast<const wchar_t*>(buf.data());
    size_t i = 0;
    while (i < chars && raw[i] != L'\0') {
        const size_t len = wcsnlen(raw + i, chars - i);
        out.push_back(wideToUtf8(std::wstring_view(raw + i, len)));
        i += len;
        if (i < chars) ++i;
    }
    return out;
}

bool isOurGamepadEndpoint(IMMDevice* device, std::vector<std::string>& outHardwareIds) {
    outHardwareIds.clear();
    const std::string ksPath = readEndpointProp(device, kPkeyKsFilterPath);
    if (ksPath.empty()) return false;
    const std::string instanceId = satellite::audioguard::stripKsFilterPrefix(ksPath);
    if (instanceId.empty()) return false;

    satellite::audioguard::ChainScanner scanner(satellite::audioguard::MAX_PARENT_HOPS);
    std::wstring current = utf8ToWide(instanceId);
    for (size_t hop = 0; hop <= satellite::audioguard::MAX_PARENT_HOPS; ++hop) {
        if (current.empty()) break;
        DEVINST devinst = 0;
        if (CM_Locate_DevNodeW(&devinst, const_cast<DEVINSTID_W>(current.c_str()),
                               CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
            break;
        }
        satellite::audioguard::DevNode node;
        node.instanceId = wideToUtf8(current);
        node.service = wideToUtf8(readDevNodeStr(devinst, kDevpkeyService));
        node.hardwareIds = readDevNodeStrList(devinst, kDevpkeyHardwareIds);
        if (hop == 0U) outHardwareIds = node.hardwareIds;
        if (!scanner.accept(node)) break;
        current = readDevNodeStr(devinst, kDevpkeyParent);
    }
    return scanner.result().isOurs();
}

class ScopedAudioJournalLock {
  public:
    ScopedAudioJournalLock() noexcept {
        mtx_ = CreateMutexW(nullptr, FALSE, L"Local\\SatelliteAudioStateJournal");
        if (mtx_ != nullptr) { (void)WaitForSingleObject(mtx_, 2000U); }
    }
    ~ScopedAudioJournalLock() {
        if (mtx_ != nullptr) {
            (void)ReleaseMutex(mtx_);
            CloseHandle(mtx_);
        }
    }
    ScopedAudioJournalLock(const ScopedAudioJournalLock&) = delete;
    ScopedAudioJournalLock& operator=(const ScopedAudioJournalLock&) = delete;

  private:
    HANDLE mtx_ = nullptr;
};

} // namespace

std::wstring WinVirtualAudioManager::effectiveJournalPath() const {
    return journalPathOverride_.empty() ? journalPath() : journalPathOverride_;
}

std::wstring WinVirtualAudioManager::journalPath() {
    wchar_t base[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (len > 0U && len < MAX_PATH) {
        std::wstring dir(base, len);
        dir += L"\\TinkerNorth";
        CreateDirectoryW(dir.c_str(), nullptr);
        dir += L"\\Satellite";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\audio_state_journal.json";
    }
    wchar_t temp[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, temp);
    return std::wstring(temp, n) + L"satellite_audio_state_journal.json";
}

bool WinVirtualAudioManager::isPidAlive(uint64_t pid) noexcept {
    if (pid == 0ULL) return false;
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (proc == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;
    const DWORD wait = WaitForSingleObject(proc, 0U);
    CloseHandle(proc);
    return wait == WAIT_TIMEOUT;
}

bool WinVirtualAudioManager::writeJournalAtomic(const AudioStateJournal& journal,
                                                const std::wstring& pathOverride) {
    const ScopedAudioJournalLock lock;
    const std::wstring path = pathOverride.empty() ? journalPath() : pathOverride;
    const std::wstring tmp = path + L".tmp";
    const std::string data = serializeAudioStateJournal(journal);

    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok =
        WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    const BOOL flushed = (ok != FALSE) ? FlushFileBuffers(file) : FALSE;
    CloseHandle(file);
    if (ok == FALSE || flushed == FALSE || written != static_cast<DWORD>(data.size())) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool WinVirtualAudioManager::readJournal(AudioStateJournal& out, const std::wstring& pathOverride) {
    const ScopedAudioJournalLock lock;
    out = {};
    const std::wstring path = pathOverride.empty() ? journalPath() : pathOverride;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    constexpr LONGLONG MAX_AUDIO_JOURNAL_BYTES = 64LL * 1024LL;
    if (GetFileSizeEx(file, &sz) == FALSE || sz.QuadPart <= 0 ||
        sz.QuadPart > MAX_AUDIO_JOURNAL_BYTES) {
        CloseHandle(file);
        return false;
    }
    std::string raw(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD readBytes = 0;
    const BOOL ok = ReadFile(file, raw.data(), static_cast<DWORD>(raw.size()), &readBytes, nullptr);
    CloseHandle(file);
    if (ok == FALSE || readBytes != static_cast<DWORD>(raw.size())) return false;
    return parseAudioStateJournal(raw, out);
}

bool WinVirtualAudioManager::isEndpointKnownVirtual(IMMDeviceEnumerator* enumerator,
                                                    const std::string& endpointId) {
    if (enumerator == nullptr || endpointId.empty()) return false;
    IMMDevice* dev = nullptr;
    if (FAILED(enumerator->GetDevice(utf8ToWide(endpointId).c_str(), &dev)) || dev == nullptr) {
        return false;
    }
    std::vector<std::string> hwIds;
    const bool isPad = isOurGamepadEndpoint(dev, hwIds);
    const std::string friendly = readEndpointProp(dev, kPkeyFriendlyName);
    const std::string desc = readEndpointProp(dev, kPkeyDeviceDesc);
    dev->Release();
    return isPad || isKnownVirtualRenderEndpoint(friendly, desc, hwIds);
}

std::string
WinVirtualAudioManager::findFirstPhysicalRenderEndpoint(IMMDeviceEnumerator* enumerator) {
    if (enumerator == nullptr) return {};
    IMMDeviceCollection* col = nullptr;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) ||
        col == nullptr) {
        return {};
    }
    std::string found;
    UINT count = 0;
    if (SUCCEEDED(col->GetCount(&count))) {
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)) || dev == nullptr) continue;
            std::vector<std::string> hwIds;
            const bool isPad = isOurGamepadEndpoint(dev, hwIds);
            const std::string friendly = readEndpointProp(dev, kPkeyFriendlyName);
            const std::string desc = readEndpointProp(dev, kPkeyDeviceDesc);
            if (!isPad && !isKnownVirtualRenderEndpoint(friendly, desc, hwIds)) {
                found = readEndpointId(dev);
                dev->Release();
                break;
            }
            dev->Release();
        }
    }
    col->Release();
    return found;
}

bool WinVirtualAudioManager::readDefaultEndpointId(IMMDeviceEnumerator* enumerator, int role,
                                                   std::string& outId) {
    outId.clear();
    if (enumerator == nullptr) return false;
    IMMDevice* dev = nullptr;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, static_cast<ERole>(role), &dev)) ||
        dev == nullptr) {
        return false;
    }
    outId = readEndpointId(dev);
    dev->Release();
    return !outId.empty();
}

bool WinVirtualAudioManager::setDefaultEndpointValidated(const std::string& targetId, int role,
                                                         const std::string& probeId) {
    if (targetId.empty() || probeId.empty()) return false;
    IUnknown* policy = nullptr;
    satellite::audioguard::PolicyConfigProbe probe{};
    const HRESULT hr = CoCreateInstance(kPolicyConfigClientClsid, nullptr, CLSCTX_INPROC_SERVER,
                                        kPolicyConfigIid, reinterpret_cast<void**>(&policy));
    if (FAILED(hr) || policy == nullptr) return false;
    probe.coCreateOk = true;

    void** vtable = *reinterpret_cast<void***>(policy);
    auto getPeriod = reinterpret_cast<GetProcessingPeriodProc>(
        vtable[satellite::audioguard::POLICY_CONFIG_SLOT_GET_PROCESSING_PERIOD]);
    const std::wstring probeW = utf8ToWide(probeId);
    INT64 defPeriod = 0;
    INT64 minPeriod = 0;
    probe.probeHr =
        static_cast<int32_t>(getPeriod(policy, probeW.c_str(), TRUE, &defPeriod, &minPeriod));
    probe.defaultPeriod = defPeriod;
    probe.minPeriod = minPeriod;
    if (!satellite::audioguard::policyConfigSlotIsSafe(probe)) {
        policy->Release();
        return false;
    }

    auto setDef = reinterpret_cast<SetDefaultEndpointProc>(
        vtable[satellite::audioguard::POLICY_CONFIG_SLOT_SET_DEFAULT_ENDPOINT]);
    const std::wstring targetW = utf8ToWide(targetId);
    const HRESULT setHr = setDef(policy, targetW.c_str(), role);
    policy->Release();
    return SUCCEEDED(setHr);
}

bool WinVirtualAudioManager::setEndpointMuteState(IMMDevice* endpoint, bool mute,
                                                  bool* wasAlreadyMuted) {
    if (wasAlreadyMuted != nullptr) *wasAlreadyMuted = false;
    if (endpoint == nullptr) return false;
    IUnknown* vol = nullptr;
    const HRESULT hr = endpoint->Activate(kAudioEndpointVolumeIid, CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(&vol));
    if (FAILED(hr) || vol == nullptr) return false;

    void** vtable = *reinterpret_cast<void***>(vol);
    auto getMute =
        reinterpret_cast<EndpointVolumeGetMuteProc>(vtable[ENDPOINT_VOLUME_SLOT_GET_MUTE]);
    auto setMute =
        reinterpret_cast<EndpointVolumeSetMuteProc>(vtable[ENDPOINT_VOLUME_SLOT_SET_MUTE]);

    BOOL prior = FALSE;
    if (SUCCEEDED(getMute(vol, &prior)) && wasAlreadyMuted != nullptr) {
        *wasAlreadyMuted = (prior != FALSE);
    }
    const HRESULT setHr = setMute(vol, mute ? TRUE : FALSE, nullptr);
    vol->Release();
    return SUCCEEDED(setHr);
}

VirtualAudioEndpointInfo
WinVirtualAudioManager::findVirtualRenderEndpoint(IMMDeviceEnumerator* enumerator) {
    VirtualAudioEndpointInfo out;
    if (enumerator == nullptr) return out;

    IMMDeviceCollection* col = nullptr;
    const HRESULT enumHr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(enumHr) || col == nullptr) { return out; }
    UINT count = 0;
    if (SUCCEEDED(col->GetCount(&count))) {
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)) || dev == nullptr) continue;
            std::vector<std::string> hwIds;
            const bool isPad = isOurGamepadEndpoint(dev, hwIds);
            if (!isPad) {
                const std::string friendly = readEndpointProp(dev, kPkeyFriendlyName);
                const std::string desc = readEndpointProp(dev, kPkeyDeviceDesc);
                if (isKnownVirtualRenderEndpoint(friendly, desc, hwIds)) {
                    out.present = true;
                    out.endpointId = readEndpointId(dev);
                    out.friendlyName = friendly;
                    dev->Release();
                    break;
                }
            }
            dev->Release();
        }
    }
    col->Release();
    return out;
}

void WinVirtualAudioManager::recoverDirtyJournalOnStartup(std::wstring_view journalPathOverride) {
    const std::wstring overrideStr(journalPathOverride);
    AudioStateJournal dirty;
    if (!readJournal(dirty, overrideStr) || !dirty.active) return;
    if (dirty.ownerPid != 0ULL && dirty.ownerPid != static_cast<uint64_t>(GetCurrentProcessId()) &&
        isPidAlive(dirty.ownerPid)) {
        return;
    }

    pinWindowsComMta();
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comHr);
    IMMDeviceEnumerator* enumerator = nullptr;
    const HRESULT enumCreateHr =
        CoCreateInstance(kMMDeviceEnumeratorClsid, nullptr, CLSCTX_INPROC_SERVER,
                         kMMDeviceEnumeratorIid, reinterpret_cast<void**>(&enumerator));
    pinLoadedSystemDll(L"MMDevApi.dll");
    pinLoadedSystemDll(L"AudioSes.dll");
    if (SUCCEEDED(enumCreateHr) && enumerator != nullptr) {
        std::string probeId;
        readDefaultEndpointId(enumerator, static_cast<int>(eConsole), probeId);
        if (!probeId.empty()) {
            if (!dirty.priorConsoleId.empty()) {
                setDefaultEndpointValidated(dirty.priorConsoleId, static_cast<int>(eConsole),
                                            probeId);
            }
            if (!dirty.priorMultimediaId.empty()) {
                setDefaultEndpointValidated(dirty.priorMultimediaId, static_cast<int>(eMultimedia),
                                            probeId);
            }
            if (!dirty.priorCommunicationsId.empty()) {
                setDefaultEndpointValidated(dirty.priorCommunicationsId,
                                            static_cast<int>(eCommunications), probeId);
            }
        }
        if (dirty.mutedBySatellite && !dirty.mutedEndpointId.empty()) {
            IMMDevice* dev = nullptr;
            if (SUCCEEDED(enumerator->GetDevice(utf8ToWide(dirty.mutedEndpointId).c_str(), &dev)) &&
                dev != nullptr) {
                setEndpointMuteState(dev, false, nullptr);
                dev->Release();
            }
        }
        enumerator->Release();
    }
    if (comOwned) CoUninitialize();

    dirty.active = false;
    dirty.mutedBySatellite = false;
    writeJournalAtomic(dirty, overrideStr);
}

bool WinVirtualAudioManager::activateVirtualSink(IMMDeviceEnumerator* enumerator,
                                                 const VirtualAudioEndpointInfo& sink,
                                                 std::string& errorDetail) {
    if (enumerator == nullptr || !sink.present || sink.endpointId.empty()) {
        errorDetail = "no virtual audio sink endpoint available";
        return false;
    }

    const std::wstring jPath = effectiveJournalPath();
    AudioStateJournal existing;
    const bool hasExisting = readJournal(existing, jPath);
    const auto selfPid = static_cast<uint64_t>(GetCurrentProcessId());
    if (hasExisting && existing.active && existing.ownerPid != 0ULL &&
        existing.ownerPid != selfPid && isPidAlive(existing.ownerPid)) {
        errorDetail = "audio_state_journal.json is actively owned by another live Satellite PID";
        return false;
    }

    std::string fallbackPhysical = findFirstPhysicalRenderEndpoint(enumerator);
    const auto resolvePrior = [&](int role, const std::string& prevPrior) -> std::string {
        std::string cur;
        if (readDefaultEndpointId(enumerator, role, cur) && !cur.empty() &&
            cur != sink.endpointId && !isEndpointKnownVirtual(enumerator, cur)) {
            return cur;
        }
        // LIVE-SAT-4: NEVER record a virtual sink (e.g. Steam Streaming Speakers) as prior*Id!
        if (!prevPrior.empty() && prevPrior != sink.endpointId &&
            !isEndpointKnownVirtual(enumerator, prevPrior)) {
            return prevPrior;
        }
        return fallbackPhysical;
    };

    journal_ = {};
    journal_.version = 1U;
    journal_.active = true;
    journal_.ownerPid = selfPid;
    journal_.priorConsoleId = resolvePrior(static_cast<int>(eConsole), existing.priorConsoleId);
    journal_.priorMultimediaId =
        resolvePrior(static_cast<int>(eMultimedia), existing.priorMultimediaId);
    journal_.priorCommunicationsId =
        resolvePrior(static_cast<int>(eCommunications), existing.priorCommunicationsId);

    const std::string probeId =
        !journal_.priorConsoleId.empty() ? journal_.priorConsoleId : sink.endpointId;
    if (!writeJournalAtomic(journal_, jPath)) {
        errorDetail = "failed to persist audio_state_journal.json";
        return false;
    }

    const bool okConsole =
        setDefaultEndpointValidated(sink.endpointId, static_cast<int>(eConsole), probeId);
    const bool okMulti =
        setDefaultEndpointValidated(sink.endpointId, static_cast<int>(eMultimedia), probeId);
    const bool okComm =
        setDefaultEndpointValidated(sink.endpointId, static_cast<int>(eCommunications), probeId);
    if (!okConsole && !okMulti) {
        // Restore anything partially switched and clear journal.
        restoreAll(enumerator);
        errorDetail = "validated IPolicyConfig failed to route default render to virtual sink";
        return false;
    }
    (void)okComm;
    virtualSinkActive_ = true;
    activeVirtualSinkId_ = sink.endpointId;
    return true;
}

bool WinVirtualAudioManager::muteEndpointWithJournal(IMMDevice* endpoint,
                                                     const std::string& endpointId,
                                                     std::string& errorDetail) {
    if (endpoint == nullptr || endpointId.empty()) {
        errorDetail = "invalid render endpoint for mute";
        return false;
    }
    bool alreadyMuted = false;
    IUnknown* vol = nullptr;
    const HRESULT hr = endpoint->Activate(kAudioEndpointVolumeIid, CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(&vol));
    if (FAILED(hr) || vol == nullptr) {
        errorDetail = "IAudioEndpointVolume activation failed";
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(vol);
    auto getMute =
        reinterpret_cast<EndpointVolumeGetMuteProc>(vtable[ENDPOINT_VOLUME_SLOT_GET_MUTE]);
    auto setMute =
        reinterpret_cast<EndpointVolumeSetMuteProc>(vtable[ENDPOINT_VOLUME_SLOT_SET_MUTE]);

    BOOL prior = FALSE;
    if (SUCCEEDED(getMute(vol, &prior))) alreadyMuted = (prior != FALSE);
    if (alreadyMuted) {
        vol->Release();
        return true;
    }

    journal_.version = 1U;
    journal_.active = true;
    journal_.ownerPid = static_cast<uint64_t>(GetCurrentProcessId());
    journal_.mutedEndpointId = endpointId;
    journal_.mutedBySatellite = true;
    const std::wstring jPath = effectiveJournalPath();
    writeJournalAtomic(journal_, jPath);

    const HRESULT setHr = setMute(vol, TRUE, nullptr);
    vol->Release();
    if (FAILED(setHr)) {
        journal_.mutedBySatellite = false;
        journal_.active = virtualSinkActive_;
        writeJournalAtomic(journal_, jPath);
        errorDetail = "IAudioEndpointVolume::SetMute(TRUE) failed";
        return false;
    }
    mutedBySatellite_ = true;
    return true;
}

void WinVirtualAudioManager::unmuteEndpoint(IMMDeviceEnumerator* enumerator) {
    if (!mutedBySatellite_) return;
    if (enumerator != nullptr && !journal_.mutedEndpointId.empty()) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(enumerator->GetDevice(utf8ToWide(journal_.mutedEndpointId).c_str(), &dev)) &&
            dev != nullptr) {
            setEndpointMuteState(dev, false, nullptr);
            dev->Release();
        }
    }
    mutedBySatellite_ = false;
    journal_.mutedBySatellite = false;
    journal_.mutedEndpointId.clear();
    journal_.active = virtualSinkActive_;
    writeJournalAtomic(journal_, effectiveJournalPath());
}

void WinVirtualAudioManager::restoreAll(IMMDeviceEnumerator* enumerator) {
    unmuteEndpoint(enumerator);
    if (virtualSinkActive_ && enumerator != nullptr) {
        std::string probeId;
        readDefaultEndpointId(enumerator, static_cast<int>(eConsole), probeId);
        if (probeId.empty()) probeId = activeVirtualSinkId_;
        if (!probeId.empty()) {
            if (!journal_.priorConsoleId.empty()) {
                setDefaultEndpointValidated(journal_.priorConsoleId, static_cast<int>(eConsole),
                                            probeId);
            }
            if (!journal_.priorMultimediaId.empty()) {
                setDefaultEndpointValidated(journal_.priorMultimediaId,
                                            static_cast<int>(eMultimedia), probeId);
            }
            if (!journal_.priorCommunicationsId.empty()) {
                setDefaultEndpointValidated(journal_.priorCommunicationsId,
                                            static_cast<int>(eCommunications), probeId);
            }
        }
    }
    virtualSinkActive_ = false;
    activeVirtualSinkId_.clear();
    if (journal_.active) {
        journal_.active = false;
        journal_.mutedBySatellite = false;
        writeJournalAtomic(journal_, effectiveJournalPath());
    }
}

#endif

} // namespace satellite::screen::win
