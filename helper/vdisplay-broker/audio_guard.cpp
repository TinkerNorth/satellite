// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "audio_guard.h"

#include "platform/windows/audio_default_guard.h"

#include <mmdeviceapi.h>

#include <chrono>

namespace satellite::vdisplay {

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

using GetProcessingPeriodProc = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, INT, INT64*, INT64*);
using SetDefaultEndpointProc = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, INT);
// Immutable Windows Vista+ COM vtable slots on IAudioEndpointVolume
// ({5CDF2C82-841E-4546-9722-0CF74078229A}).
constexpr size_t ENDPOINT_VOLUME_SLOT_SET_MUTE = 14U;
constexpr size_t ENDPOINT_VOLUME_SLOT_GET_MUTE = 15U;
using EndpointVolumeSetMuteProc = HRESULT(STDMETHODCALLTYPE*)(void*, BOOL, const GUID*);
using EndpointVolumeGetMuteProc = HRESULT(STDMETHODCALLTYPE*)(void*, BOOL*);

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const wchar_t* s) {
    if (s == nullptr || s[0] == L'\0') return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n - 1, nullptr, nullptr);
    return out;
}

class ComScope {
  public:
    ComScope() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        usable_ = (hr == RPC_E_CHANGED_MODE) || SUCCEEDED(hr);
        owned_ = SUCCEEDED(hr);
    }
    ~ComScope() {
        if (owned_) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    bool usable() const noexcept { return usable_; }

  private:
    bool usable_ = false;
    bool owned_ = false;
};

bool getDefaultRenderEndpointId(std::string& outId) {
    outId.clear();
    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(kMMDeviceEnumeratorClsid, nullptr, CLSCTX_INPROC_SERVER,
                                kMMDeviceEnumeratorIid, reinterpret_cast<void**>(&enumerator))) ||
        enumerator == nullptr) {
        return false;
    }
    IMMDevice* dev = nullptr;
    const HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    enumerator->Release();
    if (FAILED(hr) || dev == nullptr) return false;
    LPWSTR id = nullptr;
    if (SUCCEEDED(dev->GetId(&id)) && id != nullptr) {
        outId = wideToUtf8(id);
        CoTaskMemFree(id);
    }
    dev->Release();
    return !outId.empty();
}

bool setValidatedDefaultRenderEndpoint(const std::string& targetId, const std::string& probeId,
                                       HRESULT& outHr) {
    outHr = E_FAIL;
    if (targetId.empty() || probeId.empty()) return false;
    IUnknown* policy = nullptr;
    outHr = CoCreateInstance(kPolicyConfigClientClsid, nullptr, CLSCTX_INPROC_SERVER,
                             kPolicyConfigIid, reinterpret_cast<void**>(&policy));
    if (FAILED(outHr) || policy == nullptr) return false;

    void** vtable = *reinterpret_cast<void***>(policy);
    auto* getPeriod = reinterpret_cast<GetProcessingPeriodProc>(
        vtable[satellite::audioguard::POLICY_CONFIG_SLOT_GET_PROCESSING_PERIOD]);
    const std::wstring probeW = utf8ToWide(probeId);
    satellite::audioguard::PolicyConfigProbe probe{};
    probe.coCreateOk = true;
    INT64 defP = 0;
    INT64 minP = 0;
    probe.probeHr = static_cast<int32_t>(getPeriod(policy, probeW.c_str(), TRUE, &defP, &minP));
    probe.defaultPeriod = defP;
    probe.minPeriod = minP;
    if (!satellite::audioguard::policyConfigSlotIsSafe(probe)) {
        policy->Release();
        outHr = E_NOINTERFACE;
        return false;
    }

    auto* setDefault = reinterpret_cast<SetDefaultEndpointProc>(
        vtable[satellite::audioguard::POLICY_CONFIG_SLOT_SET_DEFAULT_ENDPOINT]);
    const std::wstring targetW = utf8ToWide(targetId);
    bool allOk = true;
    for (int role = 0; role < 3; ++role) {
        const HRESULT hr = setDefault(policy, targetW.c_str(), role);
        if (FAILED(hr)) {
            outHr = hr;
            allOk = false;
        }
    }
    policy->Release();
    if (allOk) outHr = S_OK;
    return allOk;
}

bool setEndpointMuteState(const std::string& endpointId, bool mute, bool* outPreviousMute) {
    if (endpointId.empty()) return false;
    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(kMMDeviceEnumeratorClsid, nullptr, CLSCTX_INPROC_SERVER,
                                kMMDeviceEnumeratorIid, reinterpret_cast<void**>(&enumerator))) ||
        enumerator == nullptr) {
        return false;
    }
    IMMDevice* dev = nullptr;
    const std::wstring idW = utf8ToWide(endpointId);
    const HRESULT hr = enumerator->GetDevice(idW.c_str(), &dev);
    enumerator->Release();
    if (FAILED(hr) || dev == nullptr) return false;

    IUnknown* vol = nullptr;
    const HRESULT actHr =
        dev->Activate(kAudioEndpointVolumeIid, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&vol));
    dev->Release();
    if (FAILED(actHr) || vol == nullptr) return false;

    void** vtable = *reinterpret_cast<void***>(vol);
    auto getMute = reinterpret_cast<EndpointVolumeGetMuteProc>(vtable[ENDPOINT_VOLUME_SLOT_GET_MUTE]);
    auto setMute = reinterpret_cast<EndpointVolumeSetMuteProc>(vtable[ENDPOINT_VOLUME_SLOT_SET_MUTE]);

    if (outPreviousMute != nullptr) {
        BOOL prev = FALSE;
        if (SUCCEEDED(getMute(vol, &prev))) { *outPreviousMute = (prev != FALSE); }
    }
    const HRESULT setHr = setMute(vol, mute ? TRUE : FALSE, nullptr);
    vol->Release();
    return SUCCEEDED(setHr);
}

int64_t unixNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::wstring BrokerAudioGuard::journalFilePath() {
    wchar_t base[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    std::wstring dir = (len > 0U && len < MAX_PATH) ? std::wstring(base, len) : L"C:\\ProgramData";
    dir += L"\\TinkerNorth";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\Satellite";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\audio_state_journal.json";
}

std::string BrokerAudioGuard::currentBootId() {
    const int64_t nowSec = unixNowMs() / 1000LL;
    const int64_t upSec = static_cast<int64_t>(GetTickCount64() / 1000ULL);
    const int64_t bootEpoch = (nowSec > upSec) ? ((nowSec - upSec) / 60LL) : 0LL;
    return "win-boot-" + std::to_string(bootEpoch);
}

bool BrokerAudioGuard::isPidAlive(uint64_t pid) noexcept {
    if (pid == 0ULL) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;
    const DWORD wait = WaitForSingleObject(h, 0U);
    CloseHandle(h);
    return wait == WAIT_TIMEOUT;
}

bool BrokerAudioGuard::atomicWriteFile(const std::wstring& path, const std::string& data) {
    const std::wstring tmpPath = path + L".tmp";
    HANDLE f = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0U;
    const BOOL okW = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    const BOOL okF = okW != FALSE ? FlushFileBuffers(f) : FALSE;
    CloseHandle(f);
    if (okW == FALSE || written != data.size() || okF == FALSE) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool BrokerAudioGuard::readFileToString(const std::wstring& path, std::string& outData) {
    outData.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    constexpr LONGLONG MAX_BROKER_AUDIO_BYTES = 1024LL * 1024LL;
    if (GetFileSizeEx(f, &sz) == FALSE || sz.QuadPart <= 0 ||
        sz.QuadPart > MAX_BROKER_AUDIO_BYTES) {
        CloseHandle(f);
        return false;
    }
    outData.resize(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0U;
    const BOOL ok =
        ReadFile(f, outData.data(), static_cast<DWORD>(outData.size()), &readBytes, nullptr);
    CloseHandle(f);
    if (ok == FALSE) {
        outData.clear();
        return false;
    }
    outData.resize(readBytes);
    return true;
}

bool BrokerAudioGuard::replayAudioJournal(const satellite::screen::AudioStateJournal& journal,
                                          std::string& outError, int64_t& outCode) {
    const ComScope com;
    if (!com.usable()) {
        outCode = static_cast<int64_t>(CO_E_NOTINITIALIZED);
        outError = "COM initialization failed during audio recovery";
        return false;
    }

    bool ok = true;
    if (journal.muteAppliedBySatellite && !journal.previousDefaultDeviceId.empty()) {
        (void)setEndpointMuteState(journal.previousDefaultDeviceId, journal.wasMuted, nullptr);
    }
    if (!journal.previousDefaultDeviceId.empty() && !journal.virtualSinkName.empty()) {
        std::string currentId;
        if (getDefaultRenderEndpointId(currentId)) {
            HRESULT hr = S_OK;
            if (!setValidatedDefaultRenderEndpoint(journal.previousDefaultDeviceId, currentId,
                                                   hr)) {
                outCode = static_cast<int64_t>(hr);
                outError = "Failed to restore default playback audio endpoint";
                ok = false;
            }
        }
    }
    return ok;
}

bool BrokerAudioGuard::recoverDirtyJournalOnStartup(std::string& outError) {
    const std::wstring path = journalFilePath();
    std::string text;
    if (!readFileToString(path, text)) return true;

    const auto parsed = satellite::screen::parseAudioStateJournal(text);
    if (!parsed) return true;

    const bool alive = isPidAlive(parsed->ownerPid);
    if (!satellite::screen::shouldReplayAudioJournal(*parsed, GetCurrentProcessId(), alive,
                                                     currentBootId())) {
        return true;
    }

    int64_t code = 0;
    const bool ok = replayAudioJournal(*parsed, outError, code);
    satellite::screen::AudioStateJournal cleaned = *parsed;
    cleaned.dirty = false;
    (void)atomicWriteFile(path, satellite::screen::serializeAudioStateJournal(cleaned));
    active_ = false;
    return ok;
}

bool BrokerAudioGuard::switchToVirtualSink(uint64_t ownerPid, const std::string& targetDeviceId,
                                           bool mutePhysicalSpeakers, std::string& outError,
                                           int64_t& outCode) {
    const ComScope com;
    if (!com.usable()) {
        outCode = static_cast<int64_t>(CO_E_NOTINITIALIZED);
        outError = "COM initialization failed";
        return false;
    }

    std::string priorId;
    if (!getDefaultRenderEndpointId(priorId)) {
        outCode = static_cast<int64_t>(ERROR_NOT_FOUND);
        outError = "No active default playback endpoint found";
        return false;
    }

    satellite::screen::AudioStateJournal journal{};
    journal.version = satellite::screen::TOPOLOGY_JOURNAL_VERSION;
    journal.dirty = true;
    journal.ownerPid = ownerPid;
    journal.bootId = currentBootId();
    journal.startedAtMs = unixNowMs();
    journal.platform = "windows";
    journal.previousDefaultDeviceId = priorId;
    journal.virtualSinkName = targetDeviceId;
    journal.muteAppliedBySatellite = mutePhysicalSpeakers;

    const std::wstring path = journalFilePath();
    if (!atomicWriteFile(path, satellite::screen::serializeAudioStateJournal(journal))) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "Failed to flush atomic audio state journal";
        return false;
    }

    if (!targetDeviceId.empty()) {
        HRESULT hr = S_OK;
        if (!setValidatedDefaultRenderEndpoint(targetDeviceId, priorId, hr)) {
            journal.dirty = false;
            (void)atomicWriteFile(path, satellite::screen::serializeAudioStateJournal(journal));
            outCode = static_cast<int64_t>(hr);
            outError = "Failed to switch default audio endpoint to virtual sink";
            return false;
        }
    } else if (mutePhysicalSpeakers) {
        bool wasMuted = false;
        if (!setEndpointMuteState(priorId, true, &wasMuted)) {
            journal.dirty = false;
            (void)atomicWriteFile(path, satellite::screen::serializeAudioStateJournal(journal));
            outCode = static_cast<int64_t>(E_FAIL);
            outError = "Failed to mute physical audio endpoint";
            return false;
        }
        journal.wasMuted = wasMuted;
        (void)atomicWriteFile(path, satellite::screen::serializeAudioStateJournal(journal));
    }

    savedJournal_ = journal;
    active_ = true;
    return true;
}

bool BrokerAudioGuard::restoreAudio(std::string& outError, int64_t& outCode) {
    const std::wstring path = journalFilePath();
    satellite::screen::AudioStateJournal toReplay = savedJournal_;
    if (!toReplay.dirty) {
        std::string text;
        if (readFileToString(path, text)) {
            if (const auto parsed = satellite::screen::parseAudioStateJournal(text)) {
                toReplay = *parsed;
            }
        }
    }
    if (!active_ && !toReplay.dirty) return true;

    const bool ok = replayAudioJournal(toReplay, outError, outCode);
    active_ = false;
    toReplay.dirty = false;
    savedJournal_ = toReplay;
    (void)atomicWriteFile(path, satellite::screen::serializeAudioStateJournal(toReplay));
    return ok;
}

} // namespace satellite::vdisplay

#endif
