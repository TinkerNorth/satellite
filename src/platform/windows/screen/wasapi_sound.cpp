// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/wasapi_sound.h"

#include "core/checked_io.h"
#include "core/tracked_mutex.h"
#include "platform/windows/audio_default_guard.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_virtual_audio.h"

#include <audioclient.h>
#if defined(_MSC_VER)
#include <audioclientactivationparams.h>
#elif defined(__has_include)
#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#endif
#endif
#include <avrt.h>
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>

// MinGW64 fallback ABI definitions when <audioclientactivationparams.h> is absent
// (exact Win10 20348+ / Win11 Process Loopback 4-byte DWORD layout per Microsoft SDK).
#ifndef VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
#define VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
constexpr DWORD PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0U;
constexpr DWORD PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1U;
struct AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
    DWORD TargetProcessId;
    DWORD ProcessLoopbackMode;
};
constexpr DWORD AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1U;
struct AUDIOCLIENT_ACTIVATION_PARAMS {
    DWORD ActivationType;
    union {
        AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams;
    };
};
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

namespace satellite::screen {

namespace {

using SteadyClock = std::chrono::steady_clock;

// 20 ms shared-mode loopback buffer in 100-ns REFERENCE_TIME units.
constexpr REFERENCE_TIME LOOPBACK_BUFFER_DURATION_100NS = 200'000;
// Wait bound after non-silent audio before flushing 4 silent tail blocks to Opus.
constexpr DWORD TAIL_FLUSH_WAIT_MS = 20;
constexpr size_t SILENCE_TAIL_BLOCKS = 4;
// Fallback poll period only if an audio driver refuses EVENTCALLBACK.
constexpr DWORD POLL_FALLBACK_WAIT_MS = 5;
// Settle window during default-device hot-switch before reporting loss.
constexpr DWORD HOT_SWITCH_SETTLE_MS = 250;
constexpr int MAX_HOT_SWITCH_RETRIES = 4;
constexpr auto START_HANDSHAKE_TIMEOUT = std::chrono::milliseconds(3000);
constexpr uint64_t MAX_QPC_AGE_100NS = 5'000'000ULL; // 500 ms sanity bound
// Same numeric value as E_NOTFOUND (HRESULT_FROM_WIN32(ERROR_NOT_FOUND) == 0x80070490),
// spelled without MinGW's __MSABI_LONG lowercase-l token paste.
constexpr HRESULT kHrNotFound = static_cast<HRESULT>(0x80070490UL);
// Same numeric value as HRESULT_FROM_WIN32(ERROR_TIMEOUT) == 0x800705B4.
constexpr HRESULT kHrTimeout = static_cast<HRESULT>(0x800705B4UL);

// Declared locally (same convention as audio_endpoint_com.cpp) so neither
// MinGW nor MSVC depends on initguid.h / uuid.lib ordering.
const CLSID kMMDeviceEnumeratorClsid = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kMMDeviceEnumeratorIid = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kMMNotificationClientIid = {
    0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};
const IID kAudioClientIid = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
#ifdef __IAudioClient3_INTERFACE_DEFINED__
const IID kAudioClient3Iid = {
    0x7ED4EE07, 0x8E67, 0x4CD4, {0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42}};
#endif
const IID kAudioCaptureClientIid = {
    0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
const IID kActivateAudioInterfaceCompletionHandlerIid = {
    0x41D949AB, 0x9862, 0x444A, {0x80, 0xF6, 0xC2, 0x61, 0x33, 0x4D, 0xA5, 0xEB}};

using ActivateAudioInterfaceAsyncFn = HRESULT(WINAPI*)(LPCWSTR, REFIID, PROPVARIANT*,
                                                       IActivateAudioInterfaceCompletionHandler*,
                                                       IActivateAudioInterfaceAsyncOperation**);

bool supportsWin11ProcessLoopback() noexcept {
    // Dynamically probe mmdevapi!ActivateAudioInterfaceAsync + Windows build >= 20348.
    const HMODULE mmdev = GetModuleHandleW(L"MMDevApi.dll");
    if (mmdev == nullptr) return false;
    if (GetProcAddress(mmdev, "ActivateAudioInterfaceAsync") == nullptr) return false;
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return false;
    const auto rtlGetVersion = win::procAddress<RtlGetVersionFn>(ntdll, "RtlGetVersion");
    if (rtlGetVersion == nullptr) return false;
    RTL_OSVERSIONINFOW osvi{};
    osvi.dwOSVersionInfoSize = sizeof(osvi);
    if (rtlGetVersion(&osvi) != 0) return false;
    return osvi.dwMajorVersion > 10U ||
           (osvi.dwMajorVersion == 10U && osvi.dwBuildNumber >= 20348U);
}

class ProcessLoopbackCompletionHandler final : public IActivateAudioInterfaceCompletionHandler {
  public:
    explicit ProcessLoopbackCompletionHandler(HANDLE doneEvent) noexcept : doneEvent_(doneEvent) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0U) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, kActivateAudioInterfaceCompletionHandlerIid)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE
    ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        if (operation != nullptr) {
            IUnknown* punk = nullptr;
            HRESULT activateHr = E_FAIL;
            if (SUCCEEDED(operation->GetActivateResult(&activateHr, &punk))) {
                resultHr_ = activateHr;
                if (SUCCEEDED(activateHr) && punk != nullptr) {
                    (void)punk->QueryInterface(kAudioClientIid, reinterpret_cast<void**>(&client_));
                }
                if (punk != nullptr) punk->Release();
            }
        }
        if (doneEvent_ != nullptr) SetEvent(doneEvent_);
        return S_OK;
    }

    IAudioClient* takeClient(HRESULT& outHr) noexcept {
        outHr = resultHr_;
        IAudioClient* c = client_;
        client_ = nullptr;
        return c;
    }

  private:
    ~ProcessLoopbackCompletionHandler() {
        if (client_ != nullptr) client_->Release();
    }

    std::atomic<long> refCount_{1};
    HANDLE doneEvent_ = nullptr;
    HRESULT resultHr_ = E_FAIL;
    IAudioClient* client_ = nullptr;
};

IAudioClient* activateProcessLoopbackClient(uint32_t targetPid, bool excludeTree,
                                            HRESULT& outHr) noexcept {
    outHr = E_NOTIMPL;
    if (targetPid == 0U || !supportsWin11ProcessLoopback()) return nullptr;
    const HMODULE mmdev = GetModuleHandleW(L"MMDevApi.dll");
    if (mmdev == nullptr) return nullptr;
    const auto activateFn =
        win::procAddress<ActivateAudioInterfaceAsyncFn>(mmdev, "ActivateAudioInterfaceAsync");
    if (activateFn == nullptr) return nullptr;

    HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (doneEvent == nullptr) return nullptr;

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = targetPid;
    params.ProcessLoopbackParams.ProcessLoopbackMode =
        excludeTree ? PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE
                    : PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT activateParams;
    PropVariantInit(&activateParams);
    activateParams.vt = VT_BLOB;
    activateParams.blob.cbSize = sizeof(params);
    activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    auto* handler = new (std::nothrow) ProcessLoopbackCompletionHandler(doneEvent);
    if (handler == nullptr) {
        CloseHandle(doneEvent);
        outHr = E_OUTOFMEMORY;
        return nullptr;
    }
    IActivateAudioInterfaceAsyncOperation* asyncOp = nullptr;
    outHr = activateFn(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, kAudioClientIid, &activateParams,
                       handler, &asyncOp);
    IAudioClient* client = nullptr;
    if (SUCCEEDED(outHr) && asyncOp != nullptr) {
        if (WaitForSingleObject(doneEvent, 2000U) == WAIT_OBJECT_0) {
            client = handler->takeClient(outHr);
        } else {
            outHr = kHrTimeout;
        }
        asyncOp->Release();
    }
    handler->Release();
    CloseHandle(doneEvent);
    return client;
}
const GUID kSubTypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubTypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

const PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
const PROPERTYKEY kPkeyAudioEngineDeviceFormat = {
    {0xF19F064D, 0x082C, 0x4E27, {0xBC, 0x73, 0x68, 0x82, 0xA1, 0xBB, 0x8E, 0x4C}}, 0};
const PROPERTYKEY kPkeyDeviceKsFilterPath = {
    {0xB3F8FA53, 0x0004, 0x438E, {0x90, 0x03, 0x51, 0xA4, 0x6E, 0x13, 0x9B, 0xFC}}, 2};

const DEVPROPKEY kDevpkeyDeviceParent = {
    {0x4340A6C5, 0x93FA, 0x4706, {0x97, 0x2C, 0x7B, 0x64, 0x80, 0x08, 0xA5, 0xA7}}, 8};
const DEVPROPKEY kDevpkeyDeviceService = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 6};
const DEVPROPKEY kDevpkeyDeviceHardwareIds = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 3};

bool samePropertyKey(const PROPERTYKEY& a, const PROPERTYKEY& b) noexcept {
    return a.pid == b.pid && IsEqualGUID(a.fmtid, b.fmtid) != 0;
}

std::string hrHex(HRESULT hr) {
    char buf[16] = {};
    const int written = std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return satellite::io::formatted(written, buf) ? std::string(buf) : std::string();
}

std::string wideToUtf8(const wchar_t* s, size_t len) {
    if (s == nullptr || len == 0) return {};
    const int n =
        WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n, nullptr, nullptr);
    return out;
}

std::string wideToUtf8(const wchar_t* s) {
    return s != nullptr ? wideToUtf8(s, wcslen(s)) : std::string();
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

class ComScope {
  public:
    ComScope() noexcept {
        win::pinWindowsComMta();
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == RPC_E_CHANGED_MODE) {
            usable_ = true;
            owned_ = false;
        } else if (SUCCEEDED(hr)) {
            usable_ = true;
            owned_ = true;
        }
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

IMMDeviceEnumerator* createDeviceEnumerator(HRESULT& outHr) noexcept {
    IMMDeviceEnumerator* enumerator = nullptr;
    outHr = CoCreateInstance(kMMDeviceEnumeratorClsid, nullptr, CLSCTX_INPROC_SERVER,
                             kMMDeviceEnumeratorIid, reinterpret_cast<void**>(&enumerator));
    win::pinLoadedSystemDll(L"MMDevApi.dll");
    win::pinLoadedSystemDll(L"AudioSes.dll");
    return SUCCEEDED(outHr) ? enumerator : nullptr;
}

std::string readEndpointStringProperty(IMMDevice* device, const PROPERTYKEY& key) {
    if (device == nullptr) return {};
    IPropertyStore* store = nullptr;
    const HRESULT hr = device->OpenPropertyStore(STGM_READ, &store);
    if (FAILED(hr) || store == nullptr) return {};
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

bool readDevNodeProperty(DEVINST devinst, const DEVPROPKEY& key, DEVPROPTYPE expected,
                         std::vector<BYTE>& buffer) {
    buffer.clear();
    DEVPROPTYPE type = 0;
    ULONG size = 0;
    CONFIGRET cr = CM_Get_DevNode_PropertyW(devinst, &key, &type, nullptr, &size, 0);
    if (cr != CR_BUFFER_SMALL || size == 0 || type != expected) return false;
    buffer.resize(size);
    cr = CM_Get_DevNode_PropertyW(devinst, &key, &type, buffer.data(), &size, 0);
    if (cr != CR_SUCCESS || type != expected) {
        buffer.clear();
        return false;
    }
    buffer.resize(size);
    return true;
}

std::wstring readDevNodeString(DEVINST devinst, const DEVPROPKEY& key) {
    std::vector<BYTE> buffer;
    if (!readDevNodeProperty(devinst, key, DEVPROP_TYPE_STRING, buffer)) return {};
    const size_t chars = buffer.size() / sizeof(wchar_t);
    if (chars == 0) return {};
    const auto* raw = reinterpret_cast<const wchar_t*>(buffer.data());
    return {raw, wcsnlen(raw, chars)};
}

std::vector<std::string> readDevNodeStringList(DEVINST devinst, const DEVPROPKEY& key) {
    std::vector<std::string> out;
    std::vector<BYTE> buffer;
    if (!readDevNodeProperty(devinst, key, DEVPROP_TYPE_STRING_LIST, buffer)) return out;
    const size_t chars = buffer.size() / sizeof(wchar_t);
    const auto* raw = reinterpret_cast<const wchar_t*>(buffer.data());
    size_t i = 0;
    while (i < chars && raw[i] != L'\0') {
        const size_t len = wcsnlen(raw + i, chars - i);
        out.push_back(wideToUtf8(raw + i, len));
        i += len;
        if (i < chars) ++i;
    }
    return out;
}

// Reuses Satellite's pure PnP parent-chain classifier (audio_default_guard.h)
// so loopback capture never mirrors one of Satellite's own virtual pad endpoints.
bool isOurVirtualEndpoint(IMMDevice* device) {
    const std::string ksPath = readEndpointStringProperty(device, kPkeyDeviceKsFilterPath);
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
        node.instanceId = wideToUtf8(current.c_str(), current.size());
        node.service = wideToUtf8(readDevNodeString(devinst, kDevpkeyDeviceService).c_str());
        node.hardwareIds = readDevNodeStringList(devinst, kDevpkeyDeviceHardwareIds);
        if (!scanner.accept(node)) break;
        current = readDevNodeString(devinst, kDevpkeyDeviceParent);
    }
    return scanner.result().isOurs();
}

bool parseWaveFormat(const WAVEFORMATEX* wfx, WinPcmFormat& out) noexcept {
    if (wfx == nullptr) return false;
    out = {};
    out.sampleRateHz = wfx->nSamplesPerSec;
    out.channels = wfx->nChannels;
    out.validBitsPerSample = wfx->wBitsPerSample;

    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        if (wfx->wBitsPerSample != 32) return false;
        out.encoding = WinSampleEncoding::Float32;
        return isValidWinPcmFormat(out);
    }
    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16) {
            out.encoding = WinSampleEncoding::Int16;
        } else if (wfx->wBitsPerSample == 24) {
            out.encoding = WinSampleEncoding::Int24Packed;
        } else if (wfx->wBitsPerSample == 32) {
            out.encoding = WinSampleEncoding::Int32;
        } else {
            return false;
        }
        return isValidWinPcmFormat(out);
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        out.channelMask = ext->dwChannelMask;
        out.validBitsPerSample = ext->Samples.wValidBitsPerSample;
        if (IsEqualGUID(ext->SubFormat, kSubTypeIeeeFloat) != 0) {
            if (wfx->wBitsPerSample != 32) return false;
            out.encoding = WinSampleEncoding::Float32;
            return isValidWinPcmFormat(out);
        }
        if (IsEqualGUID(ext->SubFormat, kSubTypePcm) != 0) {
            if (wfx->wBitsPerSample == 16) {
                out.encoding = WinSampleEncoding::Int16;
            } else if (wfx->wBitsPerSample == 24) {
                out.encoding = WinSampleEncoding::Int24Packed;
            } else if (wfx->wBitsPerSample == 32) {
                out.encoding = (out.validBitsPerSample == 24) ? WinSampleEncoding::Int24In32
                                                              : WinSampleEncoding::Int32;
            } else {
                return false;
            }
            return isValidWinPcmFormat(out);
        }
    }
    return false;
}

bool selectRenderEndpoint(IMMDeviceEnumerator* enumerator, IMMDevice** outDevice,
                          std::string& outId, bool& outSkippedVirtual, HRESULT& outHr) {
    *outDevice = nullptr;
    outId.clear();
    outSkippedVirtual = false;
    outHr = kHrNotFound;
    if (enumerator == nullptr) return false;

    IMMDevice* defaultDev = nullptr;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defaultDev);
    if (SUCCEEDED(hr) && defaultDev != nullptr) {
        if (!isOurVirtualEndpoint(defaultDev)) {
            outId = readEndpointId(defaultDev);
            *outDevice = defaultDev;
            outHr = S_OK;
            return true;
        }
        outSkippedVirtual = true;
        defaultDev->Release();
    } else if (hr != kHrNotFound) {
        outHr = hr;
    }

    // Default endpoint was either absent or one of Satellite's own virtual pads:
    // scan active render endpoints for the first non-Satellite output.
    IMMDeviceCollection* collection = nullptr;
    hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || collection == nullptr) {
        if (outHr == kHrNotFound) outHr = hr;
        return false;
    }
    UINT count = 0;
    hr = collection->GetCount(&count);
    if (SUCCEEDED(hr)) {
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* candidate = nullptr;
            if (FAILED(collection->Item(i, &candidate)) || candidate == nullptr) continue;
            if (isOurVirtualEndpoint(candidate)) {
                outSkippedVirtual = true;
                candidate->Release();
                continue;
            }
            outId = readEndpointId(candidate);
            *outDevice = candidate;
            outHr = S_OK;
            collection->Release();
            return true;
        }
    }
    collection->Release();
    outHr = kHrNotFound;
    return false;
}

SoundReason reasonForHr(HRESULT hr) noexcept {
    if (hr == kHrNotFound || hr == AUDCLNT_E_DEVICE_INVALIDATED) return SoundReason::NoOutput;
    return SoundReason::CaptureFailed;
}

uint64_t qpcTicksTo100ns(uint64_t ticks, uint64_t freq) noexcept {
    if (freq == 0) return 0;
    const uint64_t wholeSeconds = ticks / freq;
    const uint64_t remainder = ticks % freq;
    return wholeSeconds * 10'000'000ULL + (remainder * 10'000'000ULL) / freq;
}

SteadyClock::time_point captureTimeFromQpc(UINT64 qpcPos100ns, DWORD flags, uint64_t qpcFreq,
                                           size_t numFrames, uint32_t sampleRateHz) noexcept {
    const SteadyClock::time_point now = SteadyClock::now();
    const bool timestampValid =
        (flags & static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) == 0U &&
        qpcPos100ns > 0 && qpcFreq > 0;
    if (timestampValid) {
        LARGE_INTEGER qpcNow{};
        if (QueryPerformanceCounter(&qpcNow) != 0 && qpcNow.QuadPart > 0) {
            const uint64_t now100ns =
                qpcTicksTo100ns(static_cast<uint64_t>(qpcNow.QuadPart), qpcFreq);
            if (now100ns >= qpcPos100ns) {
                const uint64_t age100ns = std::min(now100ns - qpcPos100ns, MAX_QPC_AGE_100NS);
                return now - std::chrono::nanoseconds(age100ns * 100ULL);
            }
        }
    }
    const uint64_t packetUs =
        sampleRateHz > 0 ? (static_cast<uint64_t>(numFrames) * 1'000'000ULL) / sampleRateHz : 0ULL;
    return now - std::chrono::microseconds(static_cast<int64_t>(packetUs));
}

class EndpointNotificationClient final : public IMMNotificationClient {
  public:
    explicit EndpointNotificationClient(WasapiSoundPort& owner) noexcept : owner_(&owner) {}

    void detach() noexcept {
        std::lock_guard<std::mutex> lock(ownerMtx_);
        owner_ = nullptr;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (ppvObject == nullptr) return E_POINTER;
        if (IsEqualGUID(riid, IID_IUnknown) != 0 ||
            IsEqualGUID(riid, kMMNotificationClientIid) != 0) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId,
                                                   DWORD /*dwNewState*/) override {
        notify(true, pwstrDeviceId, false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) override {
        notify(false, pwstrDeviceId, false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override {
        notify(true, pwstrDeviceId, false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                                     LPCWSTR pwstrDefaultDeviceId) override {
        if (flow == eRender && role == eConsole) { notify(true, pwstrDefaultDeviceId, true); }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR pwstrDeviceId,
                                                     const PROPERTYKEY key) override {
        if (samePropertyKey(key, kPkeyDeviceFriendlyName)) {
            notify(false, pwstrDeviceId, false);
        } else if (samePropertyKey(key, kPkeyAudioEngineDeviceFormat)) {
            notify(true, pwstrDeviceId, false);
        }
        return S_OK;
    }

  private:
    void notify(bool defaultOrFormatChanged, LPCWSTR deviceId, bool isDefaultDeviceEvent) {
        std::lock_guard<std::mutex> lock(ownerMtx_);
        if (owner_ != nullptr) {
            owner_->onEndpointNotification(defaultOrFormatChanged, deviceId, isDefaultDeviceEvent);
        }
    }

    std::mutex ownerMtx_;
    WasapiSoundPort* owner_ = nullptr;
    std::atomic<ULONG> refCount_{1};
};

struct ActiveLoopback {
    IMMDevice* device = nullptr;
    IAudioClient* audioClient = nullptr;
    IAudioCaptureClient* captureClient = nullptr;
    // Companion silent render IAudioClient3 stream that pulls the Windows shared
    // audio engine down to minPeriod (2.67-5 ms) when LOOPBACK rejects Client3.
    IAudioClient* companionRenderClient = nullptr;
    std::string endpointId;
    WinPcmFormat format{};
    bool eventDriven = false;
    double periodMs = 5.0;

    void close() noexcept {
        if (audioClient != nullptr) audioClient->Stop();
        if (companionRenderClient != nullptr) {
            companionRenderClient->Stop();
            companionRenderClient->Release();
            companionRenderClient = nullptr;
        }
        if (captureClient != nullptr) {
            captureClient->Release();
            captureClient = nullptr;
        }
        if (audioClient != nullptr) {
            audioClient->Release();
            audioClient = nullptr;
        }
        if (device != nullptr) {
            device->Release();
            device = nullptr;
        }
        endpointId.clear();
        eventDriven = false;
        periodMs = 5.0;
    }

    ~ActiveLoopback() { close(); }
};

double queryPeriodMsForDevice(IMMDevice* device, IAudioClient* fallbackClient,
                              const WAVEFORMATEX* wfx) noexcept {
#ifdef __IAudioClient3_INTERFACE_DEFINED__
    if (device != nullptr && wfx != nullptr && wfx->nSamplesPerSec > 0U) {
        IAudioClient3* client3 = nullptr;
        if (SUCCEEDED(device->Activate(kAudioClient3Iid, CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(&client3))) &&
            client3 != nullptr) {
            UINT32 defaultPeriod = 0U;
            UINT32 fundamentalPeriod = 0U;
            UINT32 minPeriod = 0U;
            UINT32 maxPeriod = 0U;
            const HRESULT pHr = client3->GetSharedModeEnginePeriod(
                wfx, &defaultPeriod, &fundamentalPeriod, &minPeriod, &maxPeriod);
            client3->Release();
            if (SUCCEEDED(pHr) && minPeriod > 0U) {
                return (static_cast<double>(minPeriod) * 1000.0) /
                       static_cast<double>(wfx->nSamplesPerSec);
            }
        }
    }
#else
    (void)device;
    (void)wfx;
#endif
    if (fallbackClient != nullptr) {
        REFERENCE_TIME defPeriod = 0;
        REFERENCE_TIME minPeriod = 0;
        if (SUCCEEDED(fallbackClient->GetDevicePeriod(&defPeriod, &minPeriod)) && defPeriod > 0) {
            return static_cast<double>(defPeriod) / 10'000.0;
        }
    }
    return 5.0;
}

// Stack-allocated zero-allocation wrapper around ISoundSink that drives the
// 100 ms verified-loopback mute guard on the AudioWorker thread.
class MuteGuardSink final : public ISoundSink {
  public:
    MuteGuardSink(ISoundSink& downstream, win::LoopbackContinuityProbe& probe,
                  bool observe) noexcept
        : downstream_(downstream), probe_(probe), observe_(observe) {}

    void onSound(PcSoundBlock block, SteadyClock::time_point capturedAt) noexcept override {
        if (observe_) {
            const auto nowUs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(capturedAt.time_since_epoch())
                    .count());
            const win::MuteGuardState st = probe_.state();
            if (st == win::MuteGuardState::ObservingPreMute) {
                if (probe_.onPreMuteBlock(block, false)) { shouldArmMute_ = true; }
            } else if (st == win::MuteGuardState::WaitingPostMute) {
                const win::MuteGuardState next = probe_.onPostMuteBlock(block, false, nowUs);
                if (next == win::MuteGuardState::MuteBreaksLoopback) { shouldRollbackMute_ = true; }
            }
        }
        downstream_.onSound(block, capturedAt);
    }

    void onAudio(const PcAudioBlock& block, SteadyClock::time_point capturedAt) noexcept override {
        if (observe_ && block.interleaved != nullptr && block.frames == PC_SOUND_BLOCK_FRAMES &&
            block.channels >= 2U) {
            const auto nowUs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(capturedAt.time_since_epoch())
                    .count());
            // Check non-silence energy via front L/R channels for continuity probe.
            std::array<float, PC_SOUND_BLOCK_SAMPLES> probeStereo{};
            for (size_t i = 0U; i < PC_SOUND_BLOCK_FRAMES; ++i) {
                probeStereo[i * 2U] = block.interleaved[i * block.channels];
                probeStereo[i * 2U + 1U] =
                    block.interleaved[i * block.channels + (block.channels >= 6U ? 2U : 1U)];
            }
            const PcSoundBlock probeBlock(probeStereo);
            const win::MuteGuardState st = probe_.state();
            if (st == win::MuteGuardState::ObservingPreMute) {
                if (probe_.onPreMuteBlock(probeBlock, false)) { shouldArmMute_ = true; }
            } else if (st == win::MuteGuardState::WaitingPostMute) {
                const win::MuteGuardState next = probe_.onPostMuteBlock(probeBlock, false, nowUs);
                if (next == win::MuteGuardState::MuteBreaksLoopback) { shouldRollbackMute_ = true; }
            }
        }
        downstream_.onAudio(block, capturedAt);
    }

    void onSoundFailed(int64_t code) noexcept override { downstream_.onSoundFailed(code); }

    bool takeShouldArmMute() noexcept {
        const bool v = shouldArmMute_;
        shouldArmMute_ = false;
        return v;
    }
    bool takeShouldRollbackMute() noexcept {
        const bool v = shouldRollbackMute_;
        shouldRollbackMute_ = false;
        return v;
    }

  private:
    ISoundSink& downstream_;
    win::LoopbackContinuityProbe& probe_;
    bool observe_ = false;
    bool shouldArmMute_ = false;
    bool shouldRollbackMute_ = false;
};

} // namespace

WasapiSoundPort::WasapiSoundPort(ILogPort* log) noexcept : log_(log) {}

WasapiSoundPort::~WasapiSoundPort() {
    stopCapture();
    stopNotifyWatcher();
}

void WasapiSoundPort::noteOnce(bool& logged, LogLevel level, const std::string& message) {
    if (logged || log_ == nullptr) return;
    logged = true;
    log_->logMsg(level, "screen", message);
}

WinSoundProbeInfo WasapiSoundPort::probeInfo() const {
    std::lock_guard<std::mutex> lock(probeMtx_);
    return lastProbe_;
}

void WasapiSoundPort::onEndpointNotification(bool defaultOrFormatChanged, LPCWSTR deviceId,
                                             bool isDefaultDeviceEvent) {
    bool shouldWakeReopen = defaultOrFormatChanged;
    if (shouldWakeReopen && !isDefaultDeviceEvent && deviceId != nullptr) {
        // Filter unrelated endpoint state/format notifications so AudioWorker
        // only wakes when the active capture endpoint is affected.
        std::string activeId;
        {
            std::lock_guard<std::mutex> lock(probeMtx_);
            activeId = activeEndpointId_;
        }
        if (!activeId.empty() &&
            !satellite::audioguard::deviceIdsEqual(wideToUtf8(deviceId), activeId)) {
            shouldWakeReopen = false;
        }
    }
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(callbackMtx_);
        if (shouldWakeReopen && reopenEvent_ != nullptr) SetEvent(reopenEvent_);
        cb = onChanged_;
    }
    if (cb) cb();
}

void WasapiSoundPort::setChangeCallback(std::function<void()> changed) {
    {
        std::lock_guard<std::mutex> lock(callbackMtx_);
        onChanged_ = std::move(changed);
    }
    if (onChanged_) {
        startNotifyWatcher();
    } else if (!captureThread_.joinable()) {
        stopNotifyWatcher();
    }
}

void WasapiSoundPort::startNotifyWatcher() {
    if (notifyThread_.joinable()) return;
    notifyStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bgTaskEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (notifyStopEvent_ == nullptr || bgTaskEvent_ == nullptr) {
        if (notifyStopEvent_ != nullptr) {
            CloseHandle(notifyStopEvent_);
            notifyStopEvent_ = nullptr;
        }
        if (bgTaskEvent_ != nullptr) {
            CloseHandle(bgTaskEvent_);
            bgTaskEvent_ = nullptr;
        }
        return;
    }
    notifyThread_ = std::thread([this] { notifyWatcherLoop(); });
}

void WasapiSoundPort::stopNotifyWatcher() {
    if (notifyStopEvent_ != nullptr) SetEvent(notifyStopEvent_);
    if (bgTaskEvent_ != nullptr) SetEvent(bgTaskEvent_);
    if (notifyThread_.joinable()) notifyThread_.join();
    if (notifyStopEvent_ != nullptr) {
        CloseHandle(notifyStopEvent_);
        notifyStopEvent_ = nullptr;
    }
    if (bgTaskEvent_ != nullptr) {
        CloseHandle(bgTaskEvent_);
        bgTaskEvent_ = nullptr;
    }
}

void WasapiSoundPort::notifyWatcherLoop() {
    const ScopedThreadRole role(ThreadRole::Background);
    const ComScope com;
    if (!com.usable()) return;

    HRESULT hr = S_OK;
    IMMDeviceEnumerator* enumerator = createDeviceEnumerator(hr);
    if (enumerator == nullptr) return;

    win::WinVirtualAudioManager bgVirtualAudio;
    auto* client = new EndpointNotificationClient(*this);
    const HRESULT regHr = enumerator->RegisterEndpointNotificationCallback(client);
    const HANDLE waits[2] = {notifyStopEvent_, bgTaskEvent_};
    while (true) {
        const DWORD waitRes = WaitForMultipleObjects(2U, waits, FALSE, INFINITE);
        if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_FAILED) break;

        if (bgArmMute_.exchange(false, std::memory_order_acq_rel)) {
            std::string epId;
            {
                std::lock_guard<std::mutex> lock(probeMtx_);
                epId = activeEndpointId_;
            }
            bool armed = false;
            if (!epId.empty()) {
                IMMDevice* epDev = nullptr;
                if (SUCCEEDED(enumerator->GetDevice(utf8ToWide(epId).c_str(), &epDev)) &&
                    epDev != nullptr) {
                    std::string muteErr;
                    armed = bgVirtualAudio.muteEndpointWithJournal(epDev, epId, muteErr);
                    epDev->Release();
                }
            }
            if (armed) {
                const auto nowUs =
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                              SteadyClock::now().time_since_epoch())
                                              .count());
                muteArmedUs_.store(nowUs > 0ULL ? nowUs : 1ULL, std::memory_order_release);
            } else {
                muteArmFailed_.store(true, std::memory_order_release);
            }
        }

        if (bgUnmute_.exchange(false, std::memory_order_acq_rel)) {
            bgVirtualAudio.unmuteEndpoint(enumerator);
        }

        if (bgNotifyChanged_.exchange(false, std::memory_order_acq_rel)) {
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(callbackMtx_);
                cb = onChanged_;
            }
            if (cb) cb();
        }
    }
    bgVirtualAudio.unmuteEndpoint(enumerator);
    client->detach();
    if (SUCCEEDED(regHr)) { enumerator->UnregisterEndpointNotificationCallback(client); }
    client->Release();
    enumerator->Release();
}

SoundSupport WasapiSoundPort::support() {
    if (!recoveredJournalOnStartup_.exchange(true, std::memory_order_acq_rel)) {
        win::WinVirtualAudioManager::recoverDirtyJournalOnStartup();
    }

    WinSoundProbeInfo info;
    const ComScope com;
    if (!com.usable()) {
        info.reason = SoundReason::CaptureFailed;
        info.code = static_cast<int64_t>(CO_E_NOTINITIALIZED);
        info.detail = "COM initialization failed";
    } else {
        HRESULT hr = S_OK;
        IMMDeviceEnumerator* enumerator = createDeviceEnumerator(hr);
        if (enumerator == nullptr) {
            info.reason = SoundReason::CaptureFailed;
            info.code = static_cast<int64_t>(hr);
            info.detail = "MMDeviceEnumerator unavailable (" + hrHex(hr) + ")";
        } else {
            const win::VirtualAudioEndpointInfo vSink =
                win::WinVirtualAudioManager::findVirtualRenderEndpoint(enumerator);
            info.dedicatedVirtualSinkPresent = vSink.present;

            IMMDevice* device = nullptr;
            std::string endpointId;
            if (!selectRenderEndpoint(enumerator, &device, endpointId, info.skippedVirtualEndpoint,
                                      hr)) {
                info.reason = reasonForHr(hr);
                info.code = static_cast<int64_t>(hr);
                info.detail = (info.reason == SoundReason::NoOutput)
                                  ? "no active render audio output"
                                  : ("render endpoint query failed (" + hrHex(hr) + ")");
            } else {
                info.outputName = readEndpointStringProperty(device, kPkeyDeviceFriendlyName);
                IAudioClient* audioClient = nullptr;
                hr = device->Activate(kAudioClientIid, CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(&audioClient));
                if (FAILED(hr) || audioClient == nullptr) {
                    info.reason = reasonForHr(hr);
                    info.code = static_cast<int64_t>(hr);
                    info.detail = "IAudioClient activation failed (" + hrHex(hr) + ")";
                } else {
                    WAVEFORMATEX* wfx = nullptr;
                    hr = audioClient->GetMixFormat(&wfx);
                    if (FAILED(hr) || wfx == nullptr) {
                        info.reason = reasonForHr(hr);
                        info.code = static_cast<int64_t>(hr);
                        info.detail = "IAudioClient::GetMixFormat failed (" + hrHex(hr) + ")";
                    } else {
                        if (parseWaveFormat(wfx, info.format)) {
                            info.reason = SoundReason::None;
                            info.code = 0;
                            info.detail.clear();
                            info.formatValid = true;
                            info.periodMs = queryPeriodMsForDevice(device, audioClient, wfx);
                            activePeriodMs_.store(info.periodMs, std::memory_order_release);
                        } else {
                            info.reason = SoundReason::CaptureFailed;
                            info.code = static_cast<int64_t>(AUDCLNT_E_UNSUPPORTED_FORMAT);
                            info.detail = "unsupported audio mix format";
                        }
                        CoTaskMemFree(wfx);
                    }
                    audioClient->Release();
                }
                device->Release();
            }
            enumerator->Release();
        }
    }

    {
        std::lock_guard<std::mutex> lock(probeMtx_);
        lastProbe_ = info;
    }

    const bool muteBroken = muteBreaksLoopback_.load(std::memory_order_acquire);
    SoundSupport out;
    out.reason = info.reason;
    out.detail = info.detail;
    out.code = info.code;
    out.outputName = info.outputName;
    out.virtualSinkSupported = true;
    out.virtualSinkAvailable =
        (info.reason == SoundReason::None) && (info.dedicatedVirtualSinkPresent || !muteBroken);
    out.muteBreaksLoopback = !info.dedicatedVirtualSinkPresent && muteBroken;
    out.strategyActive = activeStrategy_.load(std::memory_order_acquire);
    out.periodMs = info.periodMs;
    out.capturedChannels = info.formatValid ? capturedVorbisChannels(info.format) : 2U;
    // WASAPI + AudioCaptureHub BS.775 matrix supports up to 7.1 (8ch) negotiation even when
    // the currently idle physical endpoint is 2.0 stereo (e.g. virtual surround sink / downmix).
    out.maxChannels = static_cast<uint8_t>(PC_SOUND_MAX_CHANNELS);
    out.perAppIsolationSupported = supportsWin11ProcessLoopback();
    return out;
}

SoundStartResult WasapiSoundPort::start(ISoundSink& sink) { return start(SoundStart{}, sink); }

SoundStartResult WasapiSoundPort::start(const SoundStart& what, ISoundSink& sink) {
    if (!recoveredJournalOnStartup_.exchange(true, std::memory_order_acq_rel)) {
        win::WinVirtualAudioManager::recoverDirtyJournalOnStartup();
    }
    stop();
    startNotifyWatcher();
    bgArmMute_.store(false, std::memory_order_release);
    bgUnmute_.store(false, std::memory_order_release);
    bgNotifyChanged_.store(false, std::memory_order_release);
    muteArmedUs_.store(0ULL, std::memory_order_release);
    muteArmFailed_.store(false, std::memory_order_release);
    stopping_.store(false, std::memory_order_seq_cst);
    captureStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE createdReopen = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        std::lock_guard<std::mutex> lock(callbackMtx_);
        reopenEvent_ = createdReopen;
    }
    if (captureStopEvent_ == nullptr || createdReopen == nullptr) {
        stop();
        return {false, SoundReason::CaptureFailed, "could not create capture events",
                static_cast<int64_t>(GetLastError())};
    }

    auto handshake = std::make_shared<StartHandshake>();
    captureThread_ =
        std::thread([this, what, &sink, handshake] { captureLoop(what, sink, handshake); });

    std::unique_lock<std::mutex> lock(handshake->mtx);
    const bool answered = handshake->cv.wait_for(lock, START_HANDSHAKE_TIMEOUT,
                                                 [&handshake] { return handshake->ready; });
    if (!answered) {
        lock.unlock();
        stop();
        return {false, SoundReason::CaptureFailed, "WASAPI loopback start timed out", 0};
    }
    const SoundStartResult result = handshake->result;
    lock.unlock();
    if (!result.started) stop();
    return result;
}

void WasapiSoundPort::stop() { stopCapture(); }

void WasapiSoundPort::stopCapture() {
    stopping_.store(true, std::memory_order_seq_cst);
    if (captureStopEvent_ != nullptr) SetEvent(captureStopEvent_);
    if (captureThread_.joinable()) captureThread_.join();
    // Ensure any Tier-B mute applied by the Background watcher is cleanly unmuted.
    bgUnmute_.store(true, std::memory_order_release);
    if (bgTaskEvent_ != nullptr) SetEvent(bgTaskEvent_);
    {
        std::lock_guard<std::mutex> lock(probeMtx_);
        activeEndpointId_.clear();
    }
    if (captureStopEvent_ != nullptr) {
        CloseHandle(captureStopEvent_);
        captureStopEvent_ = nullptr;
    }
    HANDLE toClose = nullptr;
    {
        std::lock_guard<std::mutex> lock(callbackMtx_);
        toClose = reopenEvent_;
        reopenEvent_ = nullptr;
    }
    if (toClose != nullptr) CloseHandle(toClose);
}

void WasapiSoundPort::captureLoop(const SoundStart& what, ISoundSink& sink,
                                  const std::shared_ptr<StartHandshake>& handshake) {
    const ScopedThreadRole role(ThreadRole::AudioWorker);
    const ComScope com;

    bool handshakeDelivered = false;
    const auto finishHandshake = [&](const SoundStartResult& res) {
        if (handshakeDelivered || !handshake) return;
        handshakeDelivered = true;
        {
            std::lock_guard<std::mutex> lock(handshake->mtx);
            handshake->result = res;
            handshake->ready = true;
            handshake->cv.notify_one();
        }
    };

    if (!com.usable()) {
        finishHandshake({false, SoundReason::CaptureFailed, "COM initialization failed",
                         static_cast<int64_t>(CO_E_NOTINITIALIZED)});
        return;
    }

    DWORD mmcssIndex = 0;
    HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssIndex);
    if (mmcssHandle == nullptr) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }

    HANDLE audioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    LARGE_INTEGER qpcFreqLi{};
    QueryPerformanceFrequency(&qpcFreqLi);
    const uint64_t qpcFreq = qpcFreqLi.QuadPart > 0 ? static_cast<uint64_t>(qpcFreqLi.QuadPart) : 0;

    HRESULT enumeratorHr = S_OK;
    IMMDeviceEnumerator* enumerator = createDeviceEnumerator(enumeratorHr);
    struct LoopResourcesGuard {
        IMMDeviceEnumerator* enumerator = nullptr;
        HANDLE audioEvent = nullptr;
        HANDLE mmcssHandle = nullptr;
        ~LoopResourcesGuard() {
            if (enumerator != nullptr) enumerator->Release();
            if (audioEvent != nullptr) CloseHandle(audioEvent);
            if (mmcssHandle != nullptr) AvRevertMmThreadCharacteristics(mmcssHandle);
        }
    } resourcesGuard{enumerator, audioEvent, mmcssHandle};

    if (audioEvent == nullptr || enumerator == nullptr) {
        finishHandshake({false, SoundReason::CaptureFailed, "MMDeviceEnumerator unavailable",
                         static_cast<int64_t>(enumeratorHr)});
        return;
    }

    win::WinVirtualAudioManager virtualAudio;
    struct AudioRestoreGuard {
        win::WinVirtualAudioManager* mgr = nullptr;
        IMMDeviceEnumerator* enumerator = nullptr;
        ~AudioRestoreGuard() {
            if (mgr != nullptr) mgr->restoreAll(enumerator);
        }
    } restoreGuard{&virtualAudio, enumerator};

    const bool wantSilentSpeakers =
        (what.strategy == SoundStrategy::Auto || what.strategy == SoundStrategy::VirtualSink);
    bool usingDedicatedVirtualSink = false;
    if (wantSilentSpeakers) {
        const win::VirtualAudioEndpointInfo vSink =
            win::WinVirtualAudioManager::findVirtualRenderEndpoint(enumerator);
        std::string vErr;
        if (vSink.present && virtualAudio.activateVirtualSink(enumerator, vSink, vErr)) {
            usingDedicatedVirtualSink = true;
            activeStrategy_.store(SoundStrategy::VirtualSink, std::memory_order_release);
        }
    }

    WinPcmPipeline pipeline;
    win::LoopbackContinuityProbe continuityProbe;
    int consecutiveOpenFailures = 0;

    while (!stopping_.load(std::memory_order_acquire)) {
        ActiveLoopback active;
        HRESULT hr = S_OK;
        bool skippedVirtual = false;
        bool selected = false;
        if (usingDedicatedVirtualSink && !virtualAudio.activeVirtualSinkId().empty()) {
            const std::wstring vIdW = utf8ToWide(virtualAudio.activeVirtualSinkId());
            hr = enumerator->GetDevice(vIdW.c_str(), &active.device);
            if (SUCCEEDED(hr) && active.device != nullptr) {
                active.endpointId = virtualAudio.activeVirtualSinkId();
                selected = true;
            } else {
                // Dedicated virtual sink disappeared: restore defaults and fall back.
                virtualAudio.restoreAll(enumerator);
                usingDedicatedVirtualSink = false;
            }
        }
        if (!selected) {
            selected = selectRenderEndpoint(enumerator, &active.device, active.endpointId,
                                            skippedVirtual, hr);
        }

        if (!selected) {
            if (!handshakeDelivered) {
                finishHandshake({false, reasonForHr(hr), "no active render audio output",
                                 static_cast<int64_t>(hr)});
                break;
            }
            if (++consecutiveOpenFailures > MAX_HOT_SWITCH_RETRIES) {
                sink.onSoundFailed(static_cast<int64_t>(hr));
                break;
            }
            const HANDLE waitHandles[2] = {captureStopEvent_, reopenEvent_};
            if (WaitForMultipleObjects(2, waitHandles, FALSE, HOT_SWITCH_SETTLE_MS) ==
                WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        // Attempt Win11 Process Loopback first when caller requested per-app audio
        // isolation (INCLUDE or EXCLUDE target process tree); fall back smoothly
        // to standard endpoint loopback if unavailable or refused.
        bool usingProcessLoopback = false;
        if (what.sourceKind != AudioSourceKind::SystemDefault && what.targetPid != 0U) {
            HRESULT plHr = E_FAIL;
            IAudioClient* plClient = activateProcessLoopbackClient(
                what.targetPid, what.sourceKind == AudioSourceKind::SystemExclude, plHr);
            if (plClient != nullptr) {
                active.audioClient = plClient;
                usingProcessLoopback = true;
                hr = S_OK;
            }
        }

        if (!usingProcessLoopback) {
            hr = active.device->Activate(kAudioClientIid, CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(&active.audioClient));
        }
        if (FAILED(hr) || active.audioClient == nullptr) {
            if (!handshakeDelivered) {
                finishHandshake({false, reasonForHr(hr),
                                 "IAudioClient activation failed (" + hrHex(hr) + ")",
                                 static_cast<int64_t>(hr)});
                break;
            }
            if (++consecutiveOpenFailures > MAX_HOT_SWITCH_RETRIES) {
                sink.onSoundFailed(static_cast<int64_t>(hr));
                break;
            }
            WaitForSingleObject(captureStopEvent_, HOT_SWITCH_SETTLE_MS);
            continue;
        }

        WAVEFORMATEX* wfx = nullptr;
        WAVEFORMATEX processLoopbackWfx{};
        if (usingProcessLoopback) {
            processLoopbackWfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            processLoopbackWfx.nChannels = 2U;
            processLoopbackWfx.nSamplesPerSec = AUDIO_SAMPLE_RATE;
            processLoopbackWfx.wBitsPerSample = 32U;
            processLoopbackWfx.nBlockAlign = static_cast<WORD>(
                processLoopbackWfx.nChannels * (processLoopbackWfx.wBitsPerSample / 8U));
            processLoopbackWfx.nAvgBytesPerSec =
                processLoopbackWfx.nSamplesPerSec * processLoopbackWfx.nBlockAlign;
            wfx = &processLoopbackWfx;
            hr = S_OK;
        } else {
            hr = active.audioClient->GetMixFormat(&wfx);
        }
        const bool wantMultichannel = !usingProcessLoopback && what.requestedChannels > 2U;
        if (FAILED(hr) || wfx == nullptr || !parseWaveFormat(wfx, active.format) ||
            !pipeline.configure(active.format, wantMultichannel)) {
            if (wfx != nullptr && !usingProcessLoopback) CoTaskMemFree(wfx);
            const HRESULT failHr = FAILED(hr) ? hr : AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (!handshakeDelivered) {
                finishHandshake({false, reasonForHr(failHr),
                                 "audio mix format unavailable (" + hrHex(failHr) + ")",
                                 static_cast<int64_t>(failHr)});
                break;
            }
            if (++consecutiveOpenFailures > MAX_HOT_SWITCH_RETRIES) {
                sink.onSoundFailed(static_cast<int64_t>(failHr));
                break;
            }
            WaitForSingleObject(captureStopEvent_, HOT_SWITCH_SETTLE_MS);
            continue;
        }

        const DWORD eventFlags = static_cast<DWORD>(AUDCLNT_STREAMFLAGS_LOOPBACK) |
                                 static_cast<DWORD>(AUDCLNT_STREAMFLAGS_EVENTCALLBACK);
        bool initializedWithClient3 = false;
#ifdef __IAudioClient3_INTERFACE_DEFINED__
        if (!usingProcessLoopback) {
            IAudioClient3* client3 = nullptr;
            if (SUCCEEDED(active.device->Activate(kAudioClient3Iid, CLSCTX_ALL, nullptr,
                                                  reinterpret_cast<void**>(&client3))) &&
                client3 != nullptr) {
                UINT32 defPeriod = 0U;
                UINT32 fundPeriod = 0U;
                UINT32 minPeriod = 0U;
                UINT32 maxPeriod = 0U;
                if (SUCCEEDED(client3->GetSharedModeEnginePeriod(wfx, &defPeriod, &fundPeriod,
                                                                 &minPeriod, &maxPeriod)) &&
                    minPeriod > 0U) {
                    const HRESULT c3Hr =
                        client3->InitializeSharedAudioStream(eventFlags, minPeriod, wfx, nullptr);
                    if (SUCCEEDED(c3Hr)) {
                        const HRESULT evHr = client3->SetEventHandle(audioEvent);
                        if (SUCCEEDED(evHr)) {
                            active.audioClient->Release();
                            active.audioClient = client3;
                            client3 = nullptr;
                            active.eventDriven = true;
                            active.periodMs =
                                (static_cast<double>(minPeriod) * 1000.0) /
                                static_cast<double>(std::max<uint32_t>(wfx->nSamplesPerSec, 1U));
                            initializedWithClient3 = true;
                            hr = S_OK;
                        }
                    }
                }
                if (client3 != nullptr) client3->Release();
            }
        }
#endif

        if (!initializedWithClient3) {
            double activePeriodMs = 10.0;
#ifdef __IAudioClient3_INTERFACE_DEFINED__
            // Windows rejects AUDCLNT_STREAMFLAGS_LOOPBACK in IAudioClient3::
            // InitializeSharedAudioStream. Opening a silent companion render stream
            // with minPeriod on the same endpoint pulls the shared audio engine period
            // down from 10 ms to minPeriod (typically 2.67-5 ms) cleanly.
            if (!usingProcessLoopback) {
                IAudioClient3* renderClient3 = nullptr;
                if (SUCCEEDED(active.device->Activate(kAudioClient3Iid, CLSCTX_ALL, nullptr,
                                                      reinterpret_cast<void**>(&renderClient3))) &&
                    renderClient3 != nullptr) {
                    UINT32 defPeriod = 0U;
                    UINT32 fundPeriod = 0U;
                    UINT32 minPeriod = 0U;
                    UINT32 maxPeriod = 0U;
                    if (SUCCEEDED(renderClient3->GetSharedModeEnginePeriod(
                            wfx, &defPeriod, &fundPeriod, &minPeriod, &maxPeriod)) &&
                        minPeriod > 0U &&
                        SUCCEEDED(renderClient3->InitializeSharedAudioStream(0U, minPeriod, wfx,
                                                                             nullptr)) &&
                        SUCCEEDED(renderClient3->Start())) {
                        active.companionRenderClient = renderClient3;
                        renderClient3 = nullptr;
                        activePeriodMs =
                            (static_cast<double>(minPeriod) * 1000.0) /
                            static_cast<double>(std::max<uint32_t>(wfx->nSamplesPerSec, 1U));
                    }
                    if (renderClient3 != nullptr) renderClient3->Release();
                }
            }
#endif
            if (active.companionRenderClient == nullptr) {
                REFERENCE_TIME defPeriod = 0;
                REFERENCE_TIME minPeriod = 0;
                if (SUCCEEDED(active.audioClient->GetDevicePeriod(&defPeriod, &minPeriod)) &&
                    defPeriod > 0) {
                    activePeriodMs = static_cast<double>(defPeriod) / 10'000.0;
                }
            }
            active.periodMs = activePeriodMs;
            hr = active.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, eventFlags,
                                                LOOPBACK_BUFFER_DURATION_100NS, 0, wfx, nullptr);
            if (SUCCEEDED(hr)) {
                hr = active.audioClient->SetEventHandle(audioEvent);
                active.eventDriven = SUCCEEDED(hr);
            } else if (hr == E_INVALIDARG) {
                // Rare fallback for drivers refusing EVENTCALLBACK with LOOPBACK.
                hr = active.audioClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                    LOOPBACK_BUFFER_DURATION_100NS, 0, wfx, nullptr);
                active.eventDriven = false;
                if (SUCCEEDED(hr)) {
                    noteOnce(eventFallbackLogged_, LogLevel::INFO,
                             "WASAPI loopback fell back to timer-paced capture on this driver");
                }
            }
        }
        if (!usingProcessLoopback && wfx != nullptr) CoTaskMemFree(wfx);

        if (SUCCEEDED(hr)) {
            hr = active.audioClient->GetService(kAudioCaptureClientIid,
                                                reinterpret_cast<void**>(&active.captureClient));
        }
        if (SUCCEEDED(hr)) hr = active.audioClient->Start();

        if (FAILED(hr) || active.captureClient == nullptr) {
            if (!handshakeDelivered) {
                finishHandshake({false, reasonForHr(hr),
                                 "WASAPI loopback initialize/start failed (" + hrHex(hr) + ")",
                                 static_cast<int64_t>(hr)});
                break;
            }
            if (++consecutiveOpenFailures > MAX_HOT_SWITCH_RETRIES) {
                sink.onSoundFailed(static_cast<int64_t>(hr));
                break;
            }
            WaitForSingleObject(captureStopEvent_, HOT_SWITCH_SETTLE_MS);
            continue;
        }

        consecutiveOpenFailures = 0;
        {
            std::lock_guard<std::mutex> lock(probeMtx_);
            activeEndpointId_ = active.endpointId;
        }
        activePeriodMs_.store(active.periodMs, std::memory_order_release);
        const bool tierBMuteGuard = wantSilentSpeakers && !usingDedicatedVirtualSink &&
                                    !muteBreaksLoopback_.load(std::memory_order_acquire);
        continuityProbe.reset();
        muteArmedUs_.store(0ULL, std::memory_order_release);
        muteArmFailed_.store(false, std::memory_order_release);
        if (tierBMuteGuard) {
            continuityProbe.beginObserving();
            activeStrategy_.store(SoundStrategy::VirtualSink, std::memory_order_release);
        } else if (!usingDedicatedVirtualSink) {
            activeStrategy_.store(SoundStrategy::LoopbackShared, std::memory_order_release);
        }

        MuteGuardSink guardedSink(sink, continuityProbe, tierBMuteGuard);
        ResetEvent(audioEvent);
        finishHandshake({true, SoundReason::None, {}, 0, pipeline.outputChannels()});

        // Hot capture loop: zero locks, zero COM mute/journal disk I/O, zero allocations.
        bool needReopen = false;
        while (!stopping_.load(std::memory_order_acquire) && !needReopen) {
            DWORD waitRes = WAIT_TIMEOUT;
            if (active.eventDriven) {
                const HANDLE handles[3] = {captureStopEvent_, reopenEvent_, audioEvent};
                const DWORD timeout = pipeline.hasPendingAudio() ? TAIL_FLUSH_WAIT_MS : INFINITE;
                waitRes = WaitForMultipleObjects(3, handles, FALSE, timeout);
            } else {
                const HANDLE handles[2] = {captureStopEvent_, reopenEvent_};
                waitRes = WaitForMultipleObjects(2, handles, FALSE, POLL_FALLBACK_WAIT_MS);
            }

            if (waitRes == WAIT_OBJECT_0) break;

            if (waitRes == WAIT_OBJECT_0 + 1) {
                bool changed = false;
                if (usingDedicatedVirtualSink) {
                    IMMDevice* vDev = nullptr;
                    DWORD state = 0;
                    if (FAILED(enumerator->GetDevice(
                            utf8ToWide(virtualAudio.activeVirtualSinkId()).c_str(), &vDev)) ||
                        vDev == nullptr || FAILED(vDev->GetState(&state)) ||
                        state != DEVICE_STATE_ACTIVE) {
                        changed = true;
                    }
                    if (vDev != nullptr) vDev->Release();
                } else {
                    // Verify whether the target device or its mix format actually changed.
                    IMMDevice* probeDev = nullptr;
                    std::string nextId;
                    bool probeSkipped = false;
                    HRESULT probeHr = S_OK;
                    changed = !selectRenderEndpoint(enumerator, &probeDev, nextId, probeSkipped,
                                                    probeHr) ||
                              !satellite::audioguard::deviceIdsEqual(nextId, active.endpointId);
                    if (!changed && probeDev != nullptr) {
                        IAudioClient* probeClient = nullptr;
                        if (SUCCEEDED(probeDev->Activate(kAudioClientIid, CLSCTX_ALL, nullptr,
                                                         reinterpret_cast<void**>(&probeClient))) &&
                            probeClient != nullptr) {
                            WAVEFORMATEX* probeWfx = nullptr;
                            if (SUCCEEDED(probeClient->GetMixFormat(&probeWfx)) &&
                                probeWfx != nullptr) {
                                WinPcmFormat nextFmt{};
                                changed =
                                    !parseWaveFormat(probeWfx, nextFmt) || nextFmt != active.format;
                                CoTaskMemFree(probeWfx);
                            }
                            probeClient->Release();
                        }
                    }
                    if (probeDev != nullptr) probeDev->Release();
                }
                if (changed) {
                    needReopen = true;
                    break;
                }
            }

            if (active.eventDriven && waitRes == WAIT_TIMEOUT) {
                if (pipeline.hasPendingAudio()) {
                    pipeline.flushSilenceTail(SILENCE_TAIL_BLOCKS, SteadyClock::now(), guardedSink);
                }
                continue;
            }

            while (!stopping_.load(std::memory_order_acquire)) {
                UINT32 packetFrames = 0;
                const HRESULT nextHr = active.captureClient->GetNextPacketSize(&packetFrames);
                if (nextHr == AUDCLNT_E_DEVICE_INVALIDATED ||
                    nextHr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                    needReopen = true;
                    break;
                }
                if (FAILED(nextHr) || packetFrames == 0) break;

                BYTE* data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                UINT64 qpcPos = 0;
                const HRESULT bufHr =
                    active.captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, &qpcPos);
                if (bufHr == AUDCLNT_E_DEVICE_INVALIDATED ||
                    bufHr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                    needReopen = true;
                    break;
                }
                if (FAILED(bufHr)) break;

                if (numFrames > 0) {
                    const bool silent =
                        (flags & static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT)) != 0U;
                    const SteadyClock::time_point capturedAt = captureTimeFromQpc(
                        qpcPos, flags, qpcFreq, numFrames, active.format.sampleRateHz);
                    pipeline.push(data, numFrames, silent, capturedAt, guardedSink);
                }
                active.captureClient->ReleaseBuffer(numFrames);
            }

            // Offload Tier-B verified-loopback mute/unmute + disk journal I/O and
            // change notifications onto notifyWatcherLoop (ThreadRole::Background)
            // so AudioWorker acquires zero locks and never touches disk/COM mute.
            if (guardedSink.takeShouldArmMute()) {
                bgArmMute_.store(true, std::memory_order_release);
                if (bgTaskEvent_ != nullptr) SetEvent(bgTaskEvent_);
            }
            const uint64_t armedUs = muteArmedUs_.exchange(0ULL, std::memory_order_acq_rel);
            if (armedUs != 0ULL) { continuityProbe.armMuteVerification(armedUs); }
            if (muteArmFailed_.exchange(false, std::memory_order_acq_rel)) {
                continuityProbe.reset();
                activeStrategy_.store(SoundStrategy::LoopbackShared, std::memory_order_release);
            }
            if (guardedSink.takeShouldRollbackMute()) {
                muteBreaksLoopback_.store(true, std::memory_order_release);
                activeStrategy_.store(SoundStrategy::LoopbackShared, std::memory_order_release);
                bgUnmute_.store(true, std::memory_order_release);
                bgNotifyChanged_.store(true, std::memory_order_release);
                if (bgTaskEvent_ != nullptr) SetEvent(bgTaskEvent_);
            }
        }
        bgUnmute_.store(true, std::memory_order_release);
        if (bgTaskEvent_ != nullptr) SetEvent(bgTaskEvent_);
        active.close();
        pipeline.reset();
    }
}

} // namespace satellite::screen
