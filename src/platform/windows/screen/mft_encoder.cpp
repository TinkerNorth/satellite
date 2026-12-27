// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/mft_encoder.h"

#include "platform/windows/screen/win_bitstream.h"

#include <mferror.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <string>

namespace satellite::screen::win {

namespace {

constexpr int64_t HUNDRED_NS_PER_SEC = 10'000'000LL;
constexpr ULONG K_MF_API_VERSION = (0x0002UL << 16U) | 0x0070UL;

// Built-in Windows H.264 Software Encoder MFT (present on all Windows 10/11 editions with MF).
constexpr CLSID K_CLSID_CMSH264_ENCODER_MFT = {
    0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};

// Local explicit GUIDs so neither MSVC nor MinGW needs extra codec/MF header versions.
constexpr IID K_IID_ICODEC_API = {
    0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
constexpr IID K_IID_IMF_ASYNC_CALLBACK = {
    0xa27003cf, 0x2354, 0x4f2a, {0x8d, 0x6a, 0xab, 0x7c, 0xff, 0x15, 0x43, 0x7e}};
constexpr GUID K_MF_VIDEO_FORMAT_HEVC = {
    0x43564548, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID K_MF_VIDEO_FORMAT_P010 = {
    0x30313050, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID K_MFT_ENUM_ADAPTER_LUID = {
    0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};

// Explicit Media Foundation BT.2020 PQ attribute enum values so neither MSVC
// nor MinGW depends on a specific Windows SDK header revision.
constexpr UINT32 K_MF_VIDEO_PRIMARIES_BT2020 = 9U;
constexpr UINT32 K_MF_VIDEO_TRANSFUNC_2084 = 15U;
constexpr UINT32 K_MF_VIDEO_TRANSFER_MATRIX_BT2020_10 = 4U;

constexpr DWORD K_MFASYNC_CALLBACK_QUEUE_MULTITHREADED = 0x00000005UL;
constexpr auto ASYNC_MFT_FRAME_TIMEOUT = std::chrono::milliseconds(500);

constexpr GUID K_CODECAPI_LOW_LATENCY = {
    0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};
constexpr GUID K_CODECAPI_RATE_CONTROL_MODE = {
    0x1c0608e9, 0x370c, 0x4710, {0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23}};
constexpr GUID K_CODECAPI_MEAN_BITRATE = {
    0xf7222374, 0x2144, 0x4815, {0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52}};
constexpr GUID K_CODECAPI_BUFFER_SIZE = {
    0x0db96574, 0xb6a4, 0x4c8b, {0x81, 0x06, 0x37, 0x73, 0xde, 0x03, 0x10, 0xcd}};
constexpr GUID K_CODECAPI_QUALITY_VS_SPEED = {
    0x98332df8, 0x03cd, 0x476b, {0x89, 0xfa, 0x3f, 0x9e, 0x44, 0x2d, 0xec, 0x9f}};
constexpr GUID K_CODECAPI_MPV_GOP_SIZE = {
    0x95f31b26, 0x95a4, 0x41aa, {0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1}};
constexpr GUID K_CODECAPI_MPV_B_PICTURE_COUNT = {
    0x8d390aac, 0xdc5c, 0x4200, {0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2}};
constexpr GUID K_CODECAPI_FORCE_KEY_FRAME = {
    0x398c1b98, 0x8353, 0x475a, {0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45}};

using MfStartupFn = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
using MfShutdownFn = HRESULT(STDAPICALLTYPE*)();
using MftEnumExFn = HRESULT(STDAPICALLTYPE*)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*,
                                             const MFT_REGISTER_TYPE_INFO*, IMFActivate***,
                                             UINT32*);
using MftEnum2Fn = HRESULT(STDAPICALLTYPE*)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*,
                                            const MFT_REGISTER_TYPE_INFO*, IMFAttributes*,
                                            IMFActivate***, UINT32*);
using MfCreateAttributesFn = HRESULT(STDAPICALLTYPE*)(IMFAttributes**, UINT32);
using MfCreateMediaTypeFn = HRESULT(STDAPICALLTYPE*)(IMFMediaType**);
using MfCreateSampleFn = HRESULT(STDAPICALLTYPE*)(IMFSample**);
using MfCreateMemoryBufferFn = HRESULT(STDAPICALLTYPE*)(DWORD, IMFMediaBuffer**);
using MfCreateDxgiSurfaceBufferFn = HRESULT(STDAPICALLTYPE*)(REFIID, IUnknown*, UINT, BOOL,
                                                             IMFMediaBuffer**);
using MfCreateDxgiDeviceManagerFn = HRESULT(STDAPICALLTYPE*)(UINT*, IMFDXGIDeviceManager**);

uint32_t clampMftBitrate(uint64_t bps) noexcept {
    constexpr uint64_t MIN_BPS = 100'000ULL;
    constexpr uint64_t MAX_BPS = 100'000'000ULL;
    return static_cast<uint32_t>(std::clamp(bps, MIN_BPS, MAX_BPS));
}

HRESULT setAttrSize(IMFAttributes* attrs, REFGUID key, uint32_t w, uint32_t h) noexcept {
    const UINT64 packed = (static_cast<UINT64>(w) << 32U) | static_cast<UINT64>(h);
    return attrs->SetUINT64(key, packed);
}

void setUi4CodecProp(ICodecAPI* api, const GUID& prop, UINT32 value) noexcept {
    VARIANT var{};
    var.vt = VT_UI4;
    var.ulVal = value;
    const HRESULT hr = api->SetValue(&prop, &var);
    if (FAILED(hr)) {
        // Optional codec API property unsupported by this MFT; non-fatal.
    }
}

void setBoolCodecProp(ICodecAPI* api, const GUID& prop, bool value) noexcept {
    VARIANT var{};
    var.vt = VT_BOOL;
    var.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    const HRESULT hr = api->SetValue(&prop, &var);
    if (FAILED(hr)) {
        // Optional codec API property unsupported by this MFT; non-fatal.
    }
}

} // namespace

struct MftEncoder::MfApi {
    MfStartupFn startup = nullptr;
    MfShutdownFn shutdown = nullptr;
    MftEnumExFn enumEx = nullptr;
    MftEnum2Fn enum2 = nullptr;
    MfCreateAttributesFn createAttributes = nullptr;
    MfCreateMediaTypeFn createMediaType = nullptr;
    MfCreateSampleFn createSample = nullptr;
    MfCreateMemoryBufferFn createMemoryBuffer = nullptr;
    MfCreateDxgiSurfaceBufferFn createDxgiSurfaceBuffer = nullptr;
    MfCreateDxgiDeviceManagerFn createDxgiDeviceManager = nullptr;

    bool resolve(HMODULE mod) noexcept {
        startup = procAddress<MfStartupFn>(mod, "MFStartup");
        shutdown = procAddress<MfShutdownFn>(mod, "MFShutdown");
        enumEx = procAddress<MftEnumExFn>(mod, "MFTEnumEx");
        enum2 = procAddress<MftEnum2Fn>(mod, "MFTEnum2");
        createAttributes = procAddress<MfCreateAttributesFn>(mod, "MFCreateAttributes");
        createMediaType = procAddress<MfCreateMediaTypeFn>(mod, "MFCreateMediaType");
        createSample = procAddress<MfCreateSampleFn>(mod, "MFCreateSample");
        createMemoryBuffer = procAddress<MfCreateMemoryBufferFn>(mod, "MFCreateMemoryBuffer");
        createDxgiSurfaceBuffer =
            procAddress<MfCreateDxgiSurfaceBufferFn>(mod, "MFCreateDXGISurfaceBuffer");
        createDxgiDeviceManager =
            procAddress<MfCreateDxgiDeviceManagerFn>(mod, "MFCreateDXGIDeviceManager");
        return startup != nullptr && shutdown != nullptr && enumEx != nullptr &&
               createMediaType != nullptr && createSample != nullptr &&
               createMemoryBuffer != nullptr;
    }
};

// Non-blocking IMFAsyncCallback pump for async hardware MFTs. Tracks pipelined
// METransformNeedInput / METransformHaveOutput token counts across frames and
// supports bounded waits and clean shutdown without ever blocking GetEvent(0).
class MftEncoder::AsyncEventPump final : public IMFAsyncCallback {
  public:
    AsyncEventPump() {
        wakeEvent_ = CreateEventW(nullptr, FALSE /* auto-reset */, FALSE, nullptr);
        drainedEvent_ = CreateEventW(nullptr, TRUE /* manual-reset */, FALSE, nullptr);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, K_IID_IMF_ASYNC_CALLBACK)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1UL, std::memory_order_relaxed) + 1UL;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1UL, std::memory_order_acq_rel) - 1UL;
        if (next == 0UL) delete this;
        return next;
    }

    HRESULT STDMETHODCALLTYPE GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
        if (pdwFlags == nullptr || pdwQueue == nullptr) return E_POINTER;
        *pdwFlags = 0;
        *pdwQueue = K_MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* pAsyncResult) override {
        if (stopped_.load(std::memory_order_acquire)) return S_OK;
        inFlight_.fetch_add(1, std::memory_order_seq_cst);
        if (stopped_.load(std::memory_order_seq_cst)) {
            if (inFlight_.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                drainedEvent_ != nullptr) {
                SetEvent(drainedEvent_);
            }
            return S_OK;
        }
        IMFMediaEventGenerator* const localGen = gen_.get();
        if (localGen == nullptr) {
            if (inFlight_.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                stopped_.load(std::memory_order_seq_cst) && drainedEvent_ != nullptr) {
                SetEvent(drainedEvent_);
            }
            return S_OK;
        }

        ComPtr<IMFMediaEvent> ev;
        const HRESULT endHr = localGen->EndGetEvent(pAsyncResult, ev.put());

        bool keepPumping = false;
        if (!stopped_.load(std::memory_order_acquire)) {
            if (FAILED(endHr) || !ev) {
                recordError(FAILED(endHr) ? endHr : E_FAIL);
            } else {
                MediaEventType type = MEUnknown;
                const HRESULT typeHr = ev->GetType(&type);
                if (FAILED(typeHr)) {
                    recordError(typeHr);
                } else if (type == METransformNeedInput) {
                    needInputTokens_.fetch_add(1U, std::memory_order_release);
                    keepPumping = true;
                } else if (type == METransformHaveOutput) {
                    haveOutputTokens_.fetch_add(1U, std::memory_order_release);
                    keepPumping = true;
                } else if (type == MEError) {
                    HRESULT status = E_FAIL;
                    recordError((SUCCEEDED(ev->GetStatus(&status)) && FAILED(status)) ? status
                                                                                      : E_FAIL);
                } else {
                    keepPumping = true;
                }
            }
        }
        if (wakeEvent_ != nullptr) SetEvent(wakeEvent_);

        if (keepPumping && !stopped_.load(std::memory_order_acquire)) {
            const HRESULT nextHr = localGen->BeginGetEvent(this, nullptr);
            if (FAILED(nextHr) && !stopped_.load(std::memory_order_acquire)) {
                recordError(nextHr);
                if (wakeEvent_ != nullptr) SetEvent(wakeEvent_);
            }
        }

        if (inFlight_.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            stopped_.load(std::memory_order_seq_cst) && drainedEvent_ != nullptr) {
            SetEvent(drainedEvent_);
        }
        return S_OK;
    }

    HRESULT start(IMFMediaEventGenerator* gen) {
        if (gen == nullptr) return E_POINTER;
        gen_.reset(gen);
        gen_->AddRef();
        needInputTokens_.store(0U, std::memory_order_relaxed);
        haveOutputTokens_.store(0U, std::memory_order_relaxed);
        errorHr_.store(S_OK, std::memory_order_relaxed);
        if (drainedEvent_ != nullptr) ResetEvent(drainedEvent_);
        stopped_.store(false, std::memory_order_release);
        return gen->BeginGetEvent(this, nullptr);
    }

    void stop() noexcept {
        stopped_.store(true, std::memory_order_seq_cst);
        if (wakeEvent_ != nullptr) SetEvent(wakeEvent_);
        if (inFlight_.load(std::memory_order_seq_cst) > 0 && drainedEvent_ != nullptr) {
            WaitForSingleObject(drainedEvent_, 500U);
        }
        if (inFlight_.load(std::memory_order_seq_cst) == 0) { gen_.reset(); }
    }

    enum class TokenKind : uint8_t {
        NeedInput,
        HaveOutput,
        Timeout,
        Error,
    };

    TokenKind waitForNext(bool allowInput, std::chrono::steady_clock::time_point deadline,
                          HRESULT& outHr) {
        for (;;) {
            const HRESULT err = errorHr_.load(std::memory_order_acquire);
            if (FAILED(err)) {
                outHr = err;
                return TokenKind::Error;
            }
            if (stopped_.load(std::memory_order_acquire)) {
                outHr = E_ABORT;
                return TokenKind::Error;
            }
            if (allowInput && tryConsumeToken(needInputTokens_)) return TokenKind::NeedInput;
            if (tryConsumeToken(haveOutputTokens_)) return TokenKind::HaveOutput;

            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return TokenKind::Timeout;
            const auto remainMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const auto waitMs =
                static_cast<DWORD>(std::clamp<int64_t>(remainMs > 0 ? remainMs : 1, 1, 500));
            if (wakeEvent_ != nullptr) {
                WaitForSingleObject(wakeEvent_, waitMs);
            } else {
                Sleep(1);
            }
        }
    }

  private:
    ~AsyncEventPump() {
        if (wakeEvent_ != nullptr) CloseHandle(wakeEvent_);
        if (drainedEvent_ != nullptr) CloseHandle(drainedEvent_);
    }

    static bool tryConsumeToken(std::atomic<uint32_t>& tokens) noexcept {
        uint32_t cur = tokens.load(std::memory_order_acquire);
        while (cur > 0U) {
            if (tokens.compare_exchange_weak(cur, cur - 1U, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void recordError(HRESULT hr) noexcept {
        HRESULT expected = S_OK;
        errorHr_.compare_exchange_strong(expected, hr, std::memory_order_acq_rel,
                                         std::memory_order_acquire);
    }

    std::atomic<ULONG> refCount_{1UL};
    HANDLE wakeEvent_ = nullptr;
    HANDLE drainedEvent_ = nullptr;
    ComPtr<IMFMediaEventGenerator> gen_;
    std::atomic<uint32_t> needInputTokens_{0U};
    std::atomic<uint32_t> haveOutputTokens_{0U};
    std::atomic<int> inFlight_{0};
    std::atomic<HRESULT> errorHr_{S_OK};
    std::atomic<bool> stopped_{false};
};

namespace {

bool loadMfPlat(UniqueModule& mod, MftEncoder::MfApi& api, std::string& errorDetail,
                int64_t& errorCode) {
    mod = loadSystem32Dll(L"mfplat.dll");
    if (!mod) {
        errorCode = static_cast<int64_t>(GetLastError());
        errorDetail = "mfplat.dll not available (Windows Media Feature Pack missing)";
        return false;
    }
    if (!api.resolve(mod.get())) {
        errorCode = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        errorDetail = "mfplat.dll is missing required Media Foundation exports";
        return false;
    }
    return true;
}

HRESULT enumHardwareMftsForAdapter(const MftEncoder::MfApi& api, VideoCodec codec, uint32_t luidLow,
                                   int32_t luidHigh, IMFActivate*** outActivates,
                                   UINT32& outCount) {
    *outActivates = nullptr;
    outCount = 0;
    MFT_REGISTER_TYPE_INFO outType{};
    outType.guidMajorType = MFMediaType_Video;
    outType.guidSubtype = (codec == VideoCodec::Hevc) ? K_MF_VIDEO_FORMAT_HEVC : MFVideoFormat_H264;
    const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;

    if (api.enum2 != nullptr && api.createAttributes != nullptr &&
        (luidLow != 0U || luidHigh != 0)) {
        ComPtr<IMFAttributes> filterAttrs;
        if (SUCCEEDED(api.createAttributes(filterAttrs.put(), 1U)) && filterAttrs) {
            LUID targetLuid{};
            targetLuid.LowPart = luidLow;
            targetLuid.HighPart = luidHigh;
            if (SUCCEEDED(filterAttrs->SetBlob(K_MFT_ENUM_ADAPTER_LUID,
                                               reinterpret_cast<const UINT8*>(&targetLuid),
                                               sizeof(targetLuid)))) {
                const HRESULT hr2 = api.enum2(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &outType,
                                              filterAttrs.get(), outActivates, &outCount);
                if (SUCCEEDED(hr2) && outCount > 0U && *outActivates != nullptr) return hr2;
                if (*outActivates != nullptr) {
                    for (UINT32 i = 0; i < outCount; ++i) {
                        if ((*outActivates)[i] != nullptr) (*outActivates)[i]->Release();
                    }
                    CoTaskMemFree(static_cast<void*>(*outActivates));
                    *outActivates = nullptr;
                    outCount = 0;
                }
            }
        }
    }
    return api.enumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &outType, outActivates,
                      &outCount);
}

// Activates a hardware MFT that genuinely binds to `device` via IMFDXGIDeviceManager.
// On multi-GPU systems this prevents probing Ready on or activating another GPU's MFT.
bool activateHardwareMftForDevice(const MftEncoder::MfApi& api, VideoCodec codec, uint32_t luidLow,
                                  int32_t luidHigh, ID3D11Device* device,
                                  ComPtr<IMFTransform>& outTransform,
                                  ComPtr<IMFDXGIDeviceManager>& outManager, HRESULT& outLastHr) {
    outTransform.reset();
    outManager.reset();
    outLastHr = E_NOINTERFACE;

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const HRESULT enumHr =
        enumHardwareMftsForAdapter(api, codec, luidLow, luidHigh, &activates, count);
    if (FAILED(enumHr) || activates == nullptr || count == 0U) {
        if (FAILED(enumHr)) outLastHr = enumHr;
        return false;
    }

    ComPtr<IMFDXGIDeviceManager> sharedMgr;
    if (device != nullptr && api.createDxgiDeviceManager != nullptr) {
        UINT resetToken = 0;
        if (SUCCEEDED(api.createDxgiDeviceManager(&resetToken, sharedMgr.put())) && sharedMgr) {
            if (FAILED(sharedMgr->ResetDevice(device, resetToken))) { sharedMgr.reset(); }
        }
    }

    bool matched = false;
    for (UINT32 i = 0; i < count; ++i) {
        if (!matched && activates[i] != nullptr) {
            ComPtr<IMFTransform> cand;
            const HRESULT actHr = activates[i]->ActivateObject(__uuidof(IMFTransform), cand.vput());
            outLastHr = actHr;
            if (SUCCEEDED(actHr) && cand) {
                ComPtr<IMFAttributes> attrs;
                bool d3dAware = false;
                if (SUCCEEDED(cand->GetAttributes(attrs.put())) && attrs) {
                    UINT32 asyncFlag = 0;
                    if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncFlag)) &&
                        asyncFlag != 0U) {
                        attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    }
                    UINT32 awareFlag = 0;
                    if (SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &awareFlag)) &&
                        awareFlag != 0U) {
                        d3dAware = true;
                    }
                }
                if (sharedMgr && d3dAware) {
                    const HRESULT setHr = cand->ProcessMessage(
                        MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(sharedMgr.get()));
                    outLastHr = setHr;
                    if (SUCCEEDED(setHr)) {
                        outTransform = std::move(cand);
                        outManager = sharedMgr;
                        matched = true;
                    } else {
                        cand.reset();
                        activates[i]->ShutdownObject();
                    }
                } else {
                    cand.reset();
                    activates[i]->ShutdownObject();
                }
            }
        }
        if (activates[i] != nullptr) activates[i]->Release();
    }
    CoTaskMemFree(static_cast<void*>(activates));
    return matched;
}

bool probeHevcMftP010Input(const MftEncoder::MfApi& api, IMFTransform* mft) {
    if (mft == nullptr) return false;
    DWORD inIds[4]{};
    DWORD outIds[4]{};
    DWORD inId = 0;
    DWORD outId = 0;
    if (SUCCEEDED(mft->GetStreamIDs(4, inIds, 4, outIds))) {
        inId = inIds[0];
        outId = outIds[0];
    }

    ComPtr<IMFMediaType> outType;
    if (SUCCEEDED(api.createMediaType(outType.put())) && outType) {
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, K_MF_VIDEO_FORMAT_HEVC);
        outType->SetUINT32(MF_MT_AVG_BITRATE, 10'000'000U);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        setAttrSize(outType.get(), MF_MT_FRAME_SIZE, 1920U, 1080U);
        setAttrSize(outType.get(), MF_MT_FRAME_RATE, 60U, 1U);
        setAttrSize(outType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1U, 1U);
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, 2U); // Main10
        const HRESULT setOutHr = mft->SetOutputType(outId, outType.get(), 0);
        if (FAILED(setOutHr)) return false;
    }

    for (DWORD idx = 0; idx < 32U; ++idx) {
        ComPtr<IMFMediaType> inType;
        const HRESULT hr = mft->GetInputAvailableType(inId, idx, inType.put());
        if (FAILED(hr) || !inType) break;
        GUID subtype{};
        if (SUCCEEDED(inType->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
            IsEqualGUID(subtype, K_MF_VIDEO_FORMAT_P010) != 0) {
            return true;
        }
    }
    return false;
}

bool hasHardwareMftForAdapter(const MftEncoder::MfApi& api, VideoCodec codec,
                              const WinAdapterInfo& adapter, ID3D11Device* device,
                              bool* outSupportsP010 = nullptr) {
    if (outSupportsP010 != nullptr) *outSupportsP010 = false;
    ComPtr<IMFTransform> mft;
    ComPtr<IMFDXGIDeviceManager> mgr;
    HRESULT hr = S_OK;
    if (!activateHardwareMftForDevice(api, codec, adapter.luidLow, adapter.luidHigh, device, mft,
                                      mgr, hr)) {
        return false;
    }
    if (codec == VideoCodec::Hevc && outSupportsP010 != nullptr) {
        *outSupportsP010 = probeHevcMftP010Input(api, mft.get());
    }
    mft.reset();
    mgr.reset();
    return true;
}

} // namespace

WinEncoderProbeResult probeMftHardwareEncoder(const WinAdapterInfo& adapter, ID3D11Device* device) {
    WinEncoderProbeResult out;
    out.backend = WinEncoderBackend::MftHardware;
    out.adapterLuidLow = adapter.luidLow;
    out.adapterLuidHigh = adapter.luidHigh;
    out.adapterName = adapter.name;

    if (device == nullptr || adapter.isSoftwareAdapter) {
        out.status = WinProbeStatus::NotPresent;
        out.detail = "No hardware D3D11 adapter for Media Foundation hardware MFT";
        return out;
    }

    UniqueModule mod;
    MftEncoder::MfApi api;
    std::string detail;
    int64_t code = 0;
    if (!loadMfPlat(mod, api, detail, code)) {
        out.status = WinProbeStatus::NotPresent;
        out.detail = std::move(detail);
        out.code = code;
        return out;
    }

    pinWindowsComMta();
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comHr);
    pinWindowsMediaFoundation(api.startup, K_MF_API_VERSION, MFSTARTUP_LITE);
    const HRESULT mfHr = api.startup(K_MF_API_VERSION, MFSTARTUP_LITE);
    if (FAILED(mfHr)) {
        if (comOwned) CoUninitialize();
        out.status = WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(mfHr);
        out.detail = "MFStartup failed (" + hrHex(mfHr) + ")";
        return out;
    }

    if (hasHardwareMftForAdapter(api, VideoCodec::H264, adapter, device)) {
        out.codecs[out.codecCount++] = {VideoCodec::H264, 4096U, 4096U, false};
    }
    bool hevcP010 = false;
    if (out.codecCount < HostScreen::MAX_ENCODERS &&
        hasHardwareMftForAdapter(api, VideoCodec::Hevc, adapter, device, &hevcP010)) {
        out.codecs[out.codecCount++] = {VideoCodec::Hevc, 4096U, 4096U, hevcP010};
    }
    pinLoadedSystemDll(L"rtworkq.dll");
    pinLoadedSystemDll(L"mfcore.dll");
    pinLoadedSystemDll(L"msmpeg2venc.dll");
    pinLoadedSystemDll(L"mfh264enc.dll");

    api.shutdown();
    if (comOwned) CoUninitialize();

    if (out.codecCount == 0U) {
        out.status = WinProbeStatus::NotPresent;
        out.detail = "No Media Foundation hardware H.264/HEVC MFT registered";
        return out;
    }

    out.status = WinProbeStatus::Ready;
    return out;
}

WinEncoderProbeResult probeMftSoftwareEncoder() {
    WinEncoderProbeResult out;
    out.backend = WinEncoderBackend::MftSoftware;
    out.adapterName = "Windows H.264";

    UniqueModule mod;
    MftEncoder::MfApi api;
    std::string detail;
    int64_t code = 0;
    if (!loadMfPlat(mod, api, detail, code)) {
        out.status = WinProbeStatus::NotPresent;
        out.detail = std::move(detail);
        out.code = code;
        return out;
    }

    pinWindowsComMta();
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comHr);
    pinWindowsMediaFoundation(api.startup, K_MF_API_VERSION, MFSTARTUP_LITE);
    const HRESULT mfHr = api.startup(K_MF_API_VERSION, MFSTARTUP_LITE);
    if (FAILED(mfHr)) {
        if (comOwned) CoUninitialize();
        out.status = WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(mfHr);
        out.detail = "MFStartup failed (" + hrHex(mfHr) + ")";
        return out;
    }

    ComPtr<IMFTransform> mft;
    const HRESULT createHr =
        CoCreateInstance(K_CLSID_CMSH264_ENCODER_MFT, nullptr, CLSCTX_INPROC_SERVER,
                         __uuidof(IMFTransform), mft.vput());
    pinLoadedSystemDll(L"rtworkq.dll");
    pinLoadedSystemDll(L"mfcore.dll");
    pinLoadedSystemDll(L"msmpeg2venc.dll");
    pinLoadedSystemDll(L"mfh264enc.dll");
    const bool created = SUCCEEDED(createHr) && static_cast<bool>(mft);
    // Release the COM object before tearing down Media Foundation and COM.
    mft.reset();
    api.shutdown();
    if (comOwned) CoUninitialize();

    if (!created) {
        out.status = WinProbeStatus::NotPresent;
        out.code = static_cast<int64_t>(createHr);
        out.detail = "Built-in Windows H.264 encoder unavailable (" + hrHex(createHr) + ")";
        return out;
    }

    out.codecs[out.codecCount++] = {VideoCodec::H264, 4096U, 2304U, false};
    out.status = WinProbeStatus::Ready;
    return out;
}

bool MftEncoder::initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                            int64_t& errorCode) {
    shutdown();
    if (cfg.width == 0U || cfg.height == 0U) {
        errorDetail = "Invalid Media Foundation encoder configuration";
        errorCode = E_INVALIDARG;
        return false;
    }
    if (!hardwareMode_ && cfg.codec != VideoCodec::H264) {
        errorDetail = "Built-in Windows software MFT supports H.264 only";
        errorCode = E_NOTIMPL;
        return false;
    }
    if (cfg.hdr10 && (!hardwareMode_ || cfg.codec != VideoCodec::Hevc)) {
        errorDetail = "Media Foundation HDR10 requires hardware HEVC Main10 MFT";
        errorCode = E_NOTIMPL;
        return false;
    }

    // Ensure any local ComPtr (such as attrs below) releases strictly before
    // shutdown() calls MFShutdown() and CoUninitialize().
    struct RollbackGuard {
        MftEncoder* self = nullptr;
        ~RollbackGuard() {
            if (self != nullptr) self->shutdown();
        }
        void dismiss() noexcept { self = nullptr; }
    } rollback{this};

    api_ = new MfApi();
    if (!loadMfPlat(mfplatMod_, *api_, errorDetail, errorCode)) { return false; }

    pinWindowsComMta();
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    comInitialized_ = SUCCEEDED(comHr);

    pinWindowsMediaFoundation(api_->startup, K_MF_API_VERSION, MFSTARTUP_LITE);
    const HRESULT mfHr = api_->startup(K_MF_API_VERSION, MFSTARTUP_LITE);
    if (FAILED(mfHr)) {
        errorCode = static_cast<int64_t>(mfHr);
        errorDetail = "MFStartup failed (" + hrHex(mfHr) + ")";
        return false;
    }
    mfStarted_ = true;

    codec_ = cfg.codec;
    hdr10_ = cfg.hdr10;
    hdr10Metadata_ = cfg.hdr10Metadata;
    width_ = cfg.width;
    height_ = cfg.height;
    fps_ = std::max<uint32_t>(cfg.fps, 1U);
    currentBitrate_ = clampMftBitrate(cfg.bitsPerSecond);
    frameIndex_ = 0;
    needFirstKeyframe_ = true;

    if (cfg.device != nullptr) {
        device_.reset(cfg.device);
        device_->AddRef();
    }
    if (cfg.context != nullptr) {
        context_.reset(cfg.context);
        context_->AddRef();
    }

    if (hardwareMode_) {
        HRESULT actHr = E_NOINTERFACE;
        if (!activateHardwareMftForDevice(*api_, codec_, cfg.adapterLuidLow, cfg.adapterLuidHigh,
                                          device_.get(), transform_, dxgiManager_, actHr) ||
            !transform_) {
            errorCode = static_cast<int64_t>(actHr);
            errorDetail = "No Media Foundation hardware encoder accepted target D3D11 adapter (" +
                          hrHex(actHr) + ")";
            return false;
        }
    } else {
        const HRESULT createHr =
            CoCreateInstance(K_CLSID_CMSH264_ENCODER_MFT, nullptr, CLSCTX_INPROC_SERVER,
                             __uuidof(IMFTransform), transform_.vput());
        pinLoadedSystemDll(L"rtworkq.dll");
        pinLoadedSystemDll(L"mfcore.dll");
        pinLoadedSystemDll(L"msmpeg2venc.dll");
        pinLoadedSystemDll(L"mfh264enc.dll");
        if (FAILED(createHr) || !transform_) {
            errorCode = static_cast<int64_t>(createHr);
            errorDetail = "Failed to create built-in Windows H.264 MFT (" + hrHex(createHr) + ")";
            return false;
        }
    }

    {
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(transform_->GetAttributes(attrs.put())) && attrs) {
            UINT32 asyncFlag = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncFlag)) && asyncFlag != 0U) {
                isAsync_ = true;
                const HRESULT unlockHr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                if (FAILED(unlockHr)) {
                    errorCode = static_cast<int64_t>(unlockHr);
                    errorDetail = "Failed to unlock async MFT (" + hrHex(unlockHr) + ")";
                    return false;
                }
                const HRESULT egHr =
                    transform_->QueryInterface(__uuidof(IMFMediaEventGenerator), eventGen_.vput());
                if (FAILED(egHr) || !eventGen_) {
                    errorCode = static_cast<int64_t>(egHr);
                    errorDetail = "Async MFT missing IMFMediaEventGenerator (" + hrHex(egHr) + ")";
                    return false;
                }
            }
        }
    }

    DWORD inIds[4]{};
    DWORD outIds[4]{};
    if (SUCCEEDED(transform_->GetStreamIDs(4, inIds, 4, outIds))) {
        inputStreamId_ = inIds[0];
        outputStreamId_ = outIds[0];
    } else {
        inputStreamId_ = 0;
        outputStreamId_ = 0;
    }

    if (SUCCEEDED(transform_->QueryInterface(K_IID_ICODEC_API, codecApi_.vput())) && codecApi_) {
        configureCodecApi(currentBitrate_, fps_);
    }

    if (!configureTypes(errorDetail, errorCode)) { return false; }

    // Re-apply key ICodecAPI knobs after SetInputType (some MFTs reset defaults on type change).
    if (codecApi_) { configureCodecApi(currentBitrate_, fps_); }

    MFT_OUTPUT_STREAM_INFO outInfo{};
    if (SUCCEEDED(transform_->GetOutputStreamInfo(outputStreamId_, &outInfo))) {
        const DWORD provideFlags = static_cast<DWORD>(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) |
                                   static_cast<DWORD>(MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
        outputProvidedByMft_ = (outInfo.dwFlags & provideFlags) != 0U;
        if (!outputProvidedByMft_) {
            const DWORD bufSize = std::max<DWORD>(outInfo.cbSize, 2U * 1024U * 1024U);
            if (FAILED(api_->createSample(reusableOutputSample_.put())) ||
                FAILED(api_->createMemoryBuffer(bufSize, reusableOutputBuf_.put())) ||
                FAILED(reusableOutputSample_->AddBuffer(reusableOutputBuf_.get()))) {
                errorCode = E_OUTOFMEMORY;
                errorDetail = "Failed to allocate MFT output sample";
                return false;
            }
        }
    }

    if (!hardwareMode_ || !dxgiManager_) {
        const size_t bytesPerSample = hdr10_ ? 2U : 1U;
        const auto yuvBytes =
            static_cast<DWORD>((static_cast<size_t>(width_) * height_ * 3U * bytesPerSample) / 2U);
        const HRESULT bufHr = api_->createMemoryBuffer(yuvBytes, reusableCpuBuf_.put());
        if (FAILED(bufHr) || !reusableCpuBuf_) {
            errorCode = static_cast<int64_t>(bufHr);
            errorDetail = "Failed to allocate MFT input YUV buffer (" + hrHex(bufHr) + ")";
            return false;
        }
    }

    const HRESULT beginHr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(beginHr)) {
        errorCode = static_cast<int64_t>(beginHr);
        errorDetail = "MFT_MESSAGE_NOTIFY_BEGIN_STREAMING failed (" + hrHex(beginHr) + ")";
        return false;
    }
    const HRESULT startHr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(startHr)) {
        errorCode = static_cast<int64_t>(startHr);
        errorDetail = "MFT_MESSAGE_NOTIFY_START_OF_STREAM failed (" + hrHex(startHr) + ")";
        return false;
    }

    if (isAsync_ && eventGen_) {
        asyncPump_ = new AsyncEventPump();
        const HRESULT pumpHr = asyncPump_->start(eventGen_.get());
        if (FAILED(pumpHr)) {
            errorCode = static_cast<int64_t>(pumpHr);
            errorDetail = "Async MFT BeginGetEvent failed (" + hrHex(pumpHr) + ")";
            return false;
        }
    }

    const size_t reserveBytes =
        std::max<size_t>(static_cast<size_t>(width_) * height_ * 2U, size_t{2} * 1024U * 1024U);
    rawOutBuf_.reserve(reserveBytes);
    sanitizedBuf_.reserve(reserveBytes);
    hasUploadedCpuFrame_ = false;
    rollback.dismiss();
    return true;
}

bool MftEncoder::configureCodecApi(uint64_t bitsPerSecond, uint32_t fps) {
    if (!codecApi_) return false;
    const uint32_t clamped = clampMftBitrate(bitsPerSecond);
    const uint32_t clampedFps = std::max<uint32_t>(fps, 1U);
    const uint32_t oneFrameBytes = std::max<uint32_t>(clamped / (clampedFps * 8U), 2048U);

    setBoolCodecProp(codecApi_.get(), K_CODECAPI_LOW_LATENCY, true);
    setUi4CodecProp(codecApi_.get(), K_CODECAPI_RATE_CONTROL_MODE, 0U); // CBR
    setUi4CodecProp(codecApi_.get(), K_CODECAPI_MEAN_BITRATE, clamped);
    setUi4CodecProp(codecApi_.get(), K_CODECAPI_BUFFER_SIZE, oneFrameBytes);
    setUi4CodecProp(codecApi_.get(), K_CODECAPI_MPV_B_PICTURE_COUNT, 0U);
    setUi4CodecProp(codecApi_.get(), K_CODECAPI_MPV_GOP_SIZE, clampedFps * 3600U);
    setUi4CodecProp(codecApi_.get(), K_CODECAPI_QUALITY_VS_SPEED, 0U);
    return true;
}

bool MftEncoder::configureTypes(std::string& errorDetail, int64_t& errorCode) {
    ComPtr<IMFMediaType> outType;
    HRESULT hr = api_->createMediaType(outType.put());
    if (FAILED(hr) || !outType) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "MFCreateMediaType(output) failed (" + hrHex(hr) + ")";
        return false;
    }

    const GUID outSubtype =
        (codec_ == VideoCodec::Hevc) ? K_MF_VIDEO_FORMAT_HEVC : MFVideoFormat_H264;
    hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_SUBTYPE, outSubtype);
    if (SUCCEEDED(hr)) {
        hr = outType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(currentBitrate_));
    }
    if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = setAttrSize(outType.get(), MF_MT_FRAME_SIZE, width_, height_);
    if (SUCCEEDED(hr)) hr = setAttrSize(outType.get(), MF_MT_FRAME_RATE, fps_, 1U);
    if (SUCCEEDED(hr)) hr = setAttrSize(outType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1U, 1U);
    if (SUCCEEDED(hr)) {
        const UINT32 profile = (codec_ == VideoCodec::Hevc) ? (hdr10_ ? 2U : 1U) // Main10 / Main
                                                            : 100U;              // H.264 High
        const HRESULT profHr = outType->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
        if (FAILED(profHr)) {
            // Leave encoder default profile if High/Main attribute rejected.
        }
    }
    // BT.2020 PQ (HDR10) or BT.709 (SDR) limited-range colour metadata.
    const UINT32 primaries =
        hdr10_ ? K_MF_VIDEO_PRIMARIES_BT2020 : static_cast<UINT32>(MFVideoPrimaries_BT709);
    const UINT32 transfer =
        hdr10_ ? K_MF_VIDEO_TRANSFUNC_2084 : static_cast<UINT32>(MFVideoTransFunc_709);
    const UINT32 matrix = hdr10_ ? K_MF_VIDEO_TRANSFER_MATRIX_BT2020_10
                                 : static_cast<UINT32>(MFVideoTransferMatrix_BT709);
    const HRESULT c1 = outType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    const HRESULT c2 = outType->SetUINT32(MF_MT_VIDEO_PRIMARIES, primaries);
    const HRESULT c3 = outType->SetUINT32(MF_MT_TRANSFER_FUNCTION, transfer);
    const HRESULT c4 = outType->SetUINT32(MF_MT_YUV_MATRIX, matrix);
    const HRESULT c5 =
        outType->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2);
    if (FAILED(c1) || FAILED(c2) || FAILED(c3) || FAILED(c4) || FAILED(c5)) {
        // Non-fatal: win_bitstream also guarantees VUI in emitted parameter sets.
    }

    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "Failed to populate MFT output media type (" + hrHex(hr) + ")";
        return false;
    }

    hr = transform_->SetOutputType(outputStreamId_, outType.get(), 0);
    if (FAILED(hr) && codec_ == VideoCodec::H264) {
        // Retry with Baseline/Main fallback if High profile was rejected on a legacy driver.
        const HRESULT fbHr = outType->SetUINT32(MF_MT_MPEG2_PROFILE, 77U);
        if (SUCCEEDED(fbHr)) { hr = transform_->SetOutputType(outputStreamId_, outType.get(), 0); }
    }
    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "MFT SetOutputType failed (" + hrHex(hr) + ")";
        return false;
    }

    ComPtr<IMFMediaType> inType;
    hr = api_->createMediaType(inType.put());
    if (FAILED(hr) || !inType) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "MFCreateMediaType(input) failed (" + hrHex(hr) + ")";
        return false;
    }

    hr = inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) {
        hr = inType->SetGUID(MF_MT_SUBTYPE, hdr10_ ? K_MF_VIDEO_FORMAT_P010 : MFVideoFormat_NV12);
    }
    if (SUCCEEDED(hr)) hr = inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = setAttrSize(inType.get(), MF_MT_FRAME_SIZE, width_, height_);
    if (SUCCEEDED(hr)) hr = setAttrSize(inType.get(), MF_MT_FRAME_RATE, fps_, 1U);
    if (SUCCEEDED(hr)) hr = setAttrSize(inType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1U, 1U);
    const HRESULT ic1 = inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    const HRESULT ic2 = inType->SetUINT32(MF_MT_VIDEO_PRIMARIES, primaries);
    const HRESULT ic3 = inType->SetUINT32(MF_MT_TRANSFER_FUNCTION, transfer);
    const HRESULT ic4 = inType->SetUINT32(MF_MT_YUV_MATRIX, matrix);
    const HRESULT ic5 =
        inType->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2);
    if (FAILED(ic1) || FAILED(ic2) || FAILED(ic3) || FAILED(ic4) || FAILED(ic5)) {
        // Non-fatal.
    }

    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "Failed to populate MFT input media type (" + hrHex(hr) + ")";
        return false;
    }

    hr = transform_->SetInputType(inputStreamId_, inType.get(), 0);
    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = std::string("MFT SetInputType(") + (hdr10_ ? "P010" : "NV12") + ") failed (" +
                      hrHex(hr) + ")";
        return false;
    }
    return true;
}

bool MftEncoder::ensureStagingTextures(ID3D11Texture2D* nv12Tex, ID3D11Texture2D* splitYTex,
                                       ID3D11Texture2D* splitUvTex) {
    if (!device_) return false;
    if (stagingW_ == width_ && stagingH_ == height_) {
        if (nv12Tex != nullptr && stagingNv12_) return true;
        if (nv12Tex == nullptr && splitYTex != nullptr && splitUvTex != nullptr && stagingY_ &&
            stagingUv_) {
            return true;
        }
    }

    stagingNv12_.reset();
    stagingY_.reset();
    stagingUv_.reset();

    if (nv12Tex != nullptr) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width_;
        desc.Height = height_;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = hdr10_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, stagingNv12_.put()))) return false;
    } else if (splitYTex != nullptr && splitUvTex != nullptr) {
        D3D11_TEXTURE2D_DESC yDesc{};
        yDesc.Width = width_;
        yDesc.Height = height_;
        yDesc.MipLevels = 1;
        yDesc.ArraySize = 1;
        yDesc.Format = hdr10_ ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        yDesc.SampleDesc.Count = 1;
        yDesc.Usage = D3D11_USAGE_STAGING;
        yDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&yDesc, nullptr, stagingY_.put()))) return false;

        D3D11_TEXTURE2D_DESC uvDesc = yDesc;
        uvDesc.Width = width_ / 2U;
        uvDesc.Height = height_ / 2U;
        uvDesc.Format = hdr10_ ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(device_->CreateTexture2D(&uvDesc, nullptr, stagingUv_.put()))) return false;
    } else {
        return false;
    }

    stagingW_ = width_;
    stagingH_ = height_;
    return true;
}

bool MftEncoder::copyNv12ToCpuBuffer(ID3D11Texture2D* nv12Tex, ID3D11Texture2D* splitYTex,
                                     ID3D11Texture2D* splitUvTex, IMFMediaBuffer* buffer) {
    if (!context_ || buffer == nullptr || !ensureStagingTextures(nv12Tex, splitYTex, splitUvTex)) {
        return false;
    }

    BYTE* dst = nullptr;
    DWORD maxLen = 0;
    if (FAILED(buffer->Lock(&dst, &maxLen, nullptr)) || dst == nullptr) return false;

    const size_t rowBytes = static_cast<size_t>(width_) * (hdr10_ ? 2U : 1U);
    const size_t ySize = rowBytes * height_;
    const size_t uvSize = ySize / 2U;
    if (maxLen < ySize + uvSize) {
        buffer->Unlock();
        return false;
    }

    bool ok = false;
    if (nv12Tex != nullptr && stagingNv12_) {
        context_->CopyResource(stagingNv12_.get(), nv12Tex);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(stagingNv12_.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            const auto* src = static_cast<const uint8_t*>(mapped.pData);
            for (uint32_t row = 0; row < height_; ++row) {
                std::memcpy(dst + static_cast<size_t>(row) * rowBytes,
                            src + static_cast<size_t>(row) * mapped.RowPitch, rowBytes);
            }
            const uint8_t* srcUv = src + static_cast<size_t>(height_) * mapped.RowPitch;
            uint8_t* dstUv = dst + ySize;
            for (uint32_t row = 0; row < height_ / 2U; ++row) {
                std::memcpy(dstUv + static_cast<size_t>(row) * rowBytes,
                            srcUv + static_cast<size_t>(row) * mapped.RowPitch, rowBytes);
            }
            context_->Unmap(stagingNv12_.get(), 0);
            ok = true;
        }
    } else if (splitYTex != nullptr && splitUvTex != nullptr && stagingY_ && stagingUv_) {
        context_->CopyResource(stagingY_.get(), splitYTex);
        context_->CopyResource(stagingUv_.get(), splitUvTex);
        D3D11_MAPPED_SUBRESOURCE mapY{};
        D3D11_MAPPED_SUBRESOURCE mapUv{};
        if (SUCCEEDED(context_->Map(stagingY_.get(), 0, D3D11_MAP_READ, 0, &mapY))) {
            const auto* srcY = static_cast<const uint8_t*>(mapY.pData);
            for (uint32_t row = 0; row < height_; ++row) {
                std::memcpy(dst + static_cast<size_t>(row) * rowBytes,
                            srcY + static_cast<size_t>(row) * mapY.RowPitch, rowBytes);
            }
            context_->Unmap(stagingY_.get(), 0);
            if (SUCCEEDED(context_->Map(stagingUv_.get(), 0, D3D11_MAP_READ, 0, &mapUv))) {
                const auto* srcUv = static_cast<const uint8_t*>(mapUv.pData);
                uint8_t* dstUv = dst + ySize;
                for (uint32_t row = 0; row < height_ / 2U; ++row) {
                    std::memcpy(dstUv + static_cast<size_t>(row) * rowBytes,
                                srcUv + static_cast<size_t>(row) * mapUv.RowPitch, rowBytes);
                }
                context_->Unmap(stagingUv_.get(), 0);
                ok = true;
            }
        }
    }

    buffer->Unlock();
    if (!ok) return false;
    return SUCCEEDED(buffer->SetCurrentLength(static_cast<DWORD>(ySize + uvSize)));
}

WinEncodeOutput MftEncoder::encode(const WinEncodeInput& in) {
    WinEncodeOutput out;
    if (!transform_ || api_ == nullptr) {
        out.status = WinEncodeStatus::Failed;
        out.errorDetail = "Media Foundation encoder not initialized";
        out.errorCode = E_UNEXPECTED;
        return out;
    }

    const bool keyframe = in.forceKeyframe || needFirstKeyframe_;
    if (!in.isAgain && in.bitsPerSecond > 0ULL && codecApi_) {
        const uint32_t clamped = clampMftBitrate(in.bitsPerSecond);
        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
        if (bitrateGate_.shouldReconfigure(currentBitrate_, clamped, nowUs)) {
            setUi4CodecProp(codecApi_.get(), K_CODECAPI_MEAN_BITRATE, clamped);
            const uint32_t oneFrameBytes = std::max<uint32_t>(clamped / (fps_ * 8U), 2048U);
            setUi4CodecProp(codecApi_.get(), K_CODECAPI_BUFFER_SIZE, oneFrameBytes);
            currentBitrate_ = clamped;
            bitrateGate_.record(nowUs);
        }
    }

    if (keyframe && codecApi_) { setUi4CodecProp(codecApi_.get(), K_CODECAPI_FORCE_KEY_FRAME, 1U); }

    HRESULT hr = S_OK;
    if (!reusableInputSample_) {
        hr = api_->createSample(reusableInputSample_.put());
        if (FAILED(hr) || !reusableInputSample_) {
            out.status = WinEncodeStatus::Failed;
            out.errorCode = static_cast<int64_t>(hr);
            out.errorDetail = "MFCreateSample failed (" + hrHex(hr) + ")";
            return out;
        }
    }
    IMFSample* sample = reusableInputSample_.get();

    if (hardwareMode_ && dxgiManager_ && in.nv12Texture != nullptr &&
        api_->createDxgiSurfaceBuffer != nullptr) {
        if (!cachedDxgiBuf_ || cachedDxgiTex_ != in.nv12Texture) {
            cachedDxgiBuf_.reset();
            hr = api_->createDxgiSurfaceBuffer(__uuidof(ID3D11Texture2D), in.nv12Texture, 0, FALSE,
                                               cachedDxgiBuf_.put());
            if (FAILED(hr) || !cachedDxgiBuf_) {
                out.status = WinEncodeStatus::Failed;
                out.errorCode = static_cast<int64_t>(hr);
                out.errorDetail = "MFCreateDXGISurfaceBuffer failed (" + hrHex(hr) + ")";
                return out;
            }
            ComPtr<IMF2DBuffer> buf2d;
            if (SUCCEEDED(cachedDxgiBuf_->QueryInterface(__uuidof(IMF2DBuffer), buf2d.vput())) &&
                buf2d) {
                DWORD len = 0;
                if (SUCCEEDED(buf2d->GetContiguousLength(&len))) {
                    const HRESULT setLenHr = cachedDxgiBuf_->SetCurrentLength(len);
                    if (FAILED(setLenHr)) {
                        // Non-fatal on DXGI surface buffers that ignore SetCurrentLength.
                    }
                }
            }
            cachedDxgiTex_ = in.nv12Texture;
            sample->RemoveAllBuffers();
            hr = sample->AddBuffer(cachedDxgiBuf_.get());
        }
    } else {
        // On `Again`, skip redundant GPU->CPU staging readback and reuse the
        // already-uploaded NV12 CPU buffer.
        if (!reusableCpuBuf_) {
            out.status = WinEncodeStatus::Failed;
            out.errorCode = E_FAIL;
            out.errorDetail = "Media Foundation CPU input buffer missing";
            return out;
        }
        if (!in.isAgain || !hasUploadedCpuFrame_) {
            if (!copyNv12ToCpuBuffer(in.nv12Texture, in.splitYTexture, in.splitUvTexture,
                                     reusableCpuBuf_.get())) {
                out.status = WinEncodeStatus::Failed;
                out.errorCode = E_FAIL;
                out.errorDetail = "Failed to stage NV12 frame into Media Foundation CPU buffer";
                return out;
            }
            hasUploadedCpuFrame_ = true;
        }
        DWORD bufCount = 0;
        if (FAILED(sample->GetBufferCount(&bufCount)) || bufCount == 0U ||
            cachedDxgiTex_ != nullptr) {
            cachedDxgiTex_ = nullptr;
            cachedDxgiBuf_.reset();
            sample->RemoveAllBuffers();
            hr = sample->AddBuffer(reusableCpuBuf_.get());
        }
    }

    if (FAILED(hr)) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(hr);
        out.errorDetail = "IMFSample::AddBuffer failed (" + hrHex(hr) + ")";
        return out;
    }

    const LONGLONG frameDur = HUNDRED_NS_PER_SEC / static_cast<LONGLONG>(fps_);
    const LONGLONG pts = static_cast<LONGLONG>(frameIndex_) * frameDur;
    ++frameIndex_;
    const HRESULT t1 = sample->SetSampleTime(pts);
    const HRESULT t2 = sample->SetSampleDuration(frameDur);
    if (FAILED(t1) || FAILED(t2)) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(FAILED(t1) ? t1 : t2);
        out.errorDetail = "Failed to set MFT sample timestamps";
        return out;
    }

    return isAsync_ ? encodeAsync(sample) : encodeSync(sample);
}

WinEncodeOutput MftEncoder::encodeSync(IMFSample* inputSample) {
    WinEncodeOutput out;
    HRESULT hr = transform_->ProcessInput(inputStreamId_, inputSample, 0);
    if (FAILED(hr)) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(hr);
        out.errorDetail = "MFT ProcessInput failed (" + hrHex(hr) + ")";
        return out;
    }

    rawOutBuf_.clear();
    constexpr int MAX_PULLS = 4;
    for (int pull = 0; pull < MAX_PULLS; ++pull) {
        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = outputStreamId_;
        if (!outputProvidedByMft_) {
            if (reusableOutputBuf_) {
                const HRESULT resetHr = reusableOutputBuf_->SetCurrentLength(0);
                if (FAILED(resetHr)) {
                    out.status = WinEncodeStatus::Failed;
                    out.errorCode = static_cast<int64_t>(resetHr);
                    out.errorDetail = "Failed to reset MFT output buffer";
                    return out;
                }
            }
            output.pSample = reusableOutputSample_.get();
        }

        DWORD status = 0;
        hr = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents != nullptr) output.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { break; }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> availType;
            if (SUCCEEDED(
                    transform_->GetOutputAvailableType(outputStreamId_, 0, availType.put())) &&
                availType) {
                const HRESULT setHr =
                    transform_->SetOutputType(outputStreamId_, availType.get(), 0);
                if (FAILED(setHr)) {
                    out.status = WinEncodeStatus::Failed;
                    out.errorCode = static_cast<int64_t>(setHr);
                    out.errorDetail = "MFT SetOutputType on stream change failed";
                    return out;
                }
            }
            continue;
        }
        if (FAILED(hr)) {
            if (outputProvidedByMft_ && output.pSample != nullptr) output.pSample->Release();
            out.status = WinEncodeStatus::Failed;
            out.errorCode = static_cast<int64_t>(hr);
            out.errorDetail = "MFT ProcessOutput failed (" + hrHex(hr) + ")";
            return out;
        }

        IMFSample* outSample = output.pSample;
        if (outSample != nullptr) {
            ComPtr<IMFMediaBuffer> contiguous;
            if (SUCCEEDED(outSample->ConvertToContiguousBuffer(contiguous.put())) && contiguous) {
                BYTE* ptr = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(contiguous->Lock(&ptr, nullptr, &curLen)) && ptr != nullptr &&
                    curLen > 0U) {
                    rawOutBuf_.insert(rawOutBuf_.end(), ptr, ptr + curLen);
                    contiguous->Unlock();
                }
            }
            if (outputProvidedByMft_) outSample->Release();
        }
        if (!rawOutBuf_.empty()) break;
    }

    if (rawOutBuf_.empty()) {
        out.status = WinEncodeStatus::Empty;
        return out;
    }

    const ColorProfile profile =
        hdr10_ ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> meta =
        hdr10_ ? std::optional<Hdr10MasteringMetadata>(hdr10Metadata_) : std::nullopt;
    out.annexB = sanitizeWindowsAnnexB(codec_, rawOutBuf_, sanitizedBuf_, profile, meta);
    if (out.annexB.empty()) {
        out.status = WinEncodeStatus::Empty;
    } else {
        out.status = WinEncodeStatus::Ok;
        needFirstKeyframe_ = false;
    }
    return out;
}

WinEncodeOutput MftEncoder::encodeAsync(IMFSample* inputSample) {
    WinEncodeOutput out;
    if (asyncPump_ == nullptr) {
        out.status = WinEncodeStatus::Failed;
        out.errorDetail = "Async MFT event pump missing";
        out.errorCode = E_UNEXPECTED;
        return out;
    }

    bool submitted = false;
    rawOutBuf_.clear();
    const auto deadline = std::chrono::steady_clock::now() + ASYNC_MFT_FRAME_TIMEOUT;
    constexpr int MAX_EVENTS = 32;
    for (int step = 0; step < MAX_EVENTS; ++step) {
        HRESULT pumpHr = S_OK;
        const AsyncEventPump::TokenKind kind =
            asyncPump_->waitForNext(!submitted, deadline, pumpHr);

        if (kind == AsyncEventPump::TokenKind::Error) {
            out.status = WinEncodeStatus::Failed;
            out.errorCode = static_cast<int64_t>(pumpHr);
            out.errorDetail = "Async MFT event error (" + hrHex(pumpHr) + ")";
            return out;
        }
        if (kind == AsyncEventPump::TokenKind::Timeout) {
            if (!submitted) {
                out.status = WinEncodeStatus::Failed;
                out.errorCode = static_cast<int64_t>(WAIT_TIMEOUT);
                out.errorDetail = "Async MFT timed out waiting for input token";
                return out;
            }
            out.status = WinEncodeStatus::Empty;
            return out;
        }

        if (kind == AsyncEventPump::TokenKind::NeedInput) {
            const HRESULT inHr = transform_->ProcessInput(inputStreamId_, inputSample, 0);
            if (FAILED(inHr)) {
                out.status = WinEncodeStatus::Failed;
                out.errorCode = static_cast<int64_t>(inHr);
                out.errorDetail = "Async MFT ProcessInput failed (" + hrHex(inHr) + ")";
                return out;
            }
            submitted = true;
            if (!rawOutBuf_.empty()) break;
            continue;
        }

        // TokenKind::HaveOutput: drain output. If this arrived before we submitted
        // `inputSample` (pipelined output from a previous frame), retain its NAL
        // bytes so reference frames are never lost, and continue looping until
        // `inputSample` is submitted.
        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = outputStreamId_;
        if (!outputProvidedByMft_) {
            if (reusableOutputBuf_) {
                const HRESULT resetHr = reusableOutputBuf_->SetCurrentLength(0);
                if (FAILED(resetHr)) {
                    out.status = WinEncodeStatus::Failed;
                    out.errorCode = static_cast<int64_t>(resetHr);
                    out.errorDetail = "Failed to reset async MFT output buffer";
                    return out;
                }
            }
            output.pSample = reusableOutputSample_.get();
        }
        DWORD status = 0;
        const HRESULT outHr = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents != nullptr) output.pEvents->Release();
        if (outHr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> availType;
            if (SUCCEEDED(
                    transform_->GetOutputAvailableType(outputStreamId_, 0, availType.put())) &&
                availType) {
                const HRESULT setHr =
                    transform_->SetOutputType(outputStreamId_, availType.get(), 0);
                if (FAILED(setHr)) {
                    out.status = WinEncodeStatus::Failed;
                    out.errorCode = static_cast<int64_t>(setHr);
                    out.errorDetail = "Async MFT SetOutputType failed";
                    return out;
                }
            }
            continue;
        }
        if (FAILED(outHr)) {
            if (outputProvidedByMft_ && output.pSample != nullptr) output.pSample->Release();
            out.status = WinEncodeStatus::Failed;
            out.errorCode = static_cast<int64_t>(outHr);
            out.errorDetail = "Async MFT ProcessOutput failed (" + hrHex(outHr) + ")";
            return out;
        }
        if (output.pSample != nullptr) {
            ComPtr<IMFMediaBuffer> contiguous;
            if (SUCCEEDED(output.pSample->ConvertToContiguousBuffer(contiguous.put())) &&
                contiguous) {
                BYTE* ptr = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(contiguous->Lock(&ptr, nullptr, &curLen)) && ptr != nullptr &&
                    curLen > 0U) {
                    rawOutBuf_.insert(rawOutBuf_.end(), ptr, ptr + curLen);
                    contiguous->Unlock();
                }
            }
            if (outputProvidedByMft_) output.pSample->Release();
        }
        if (submitted && !rawOutBuf_.empty()) break;
    }

    if (rawOutBuf_.empty()) {
        out.status = WinEncodeStatus::Empty;
        return out;
    }

    const ColorProfile profile =
        hdr10_ ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> meta =
        hdr10_ ? std::optional<Hdr10MasteringMetadata>(hdr10Metadata_) : std::nullopt;
    out.annexB = sanitizeWindowsAnnexB(codec_, rawOutBuf_, sanitizedBuf_, profile, meta);
    if (out.annexB.empty()) {
        out.status = WinEncodeStatus::Empty;
    } else {
        out.status = WinEncodeStatus::Ok;
        needFirstKeyframe_ = false;
    }
    return out;
}

void MftEncoder::shutdown() noexcept {
    if (transform_) {
        const HRESULT hr1 = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        const HRESULT hr2 = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        if (FAILED(hr1) || FAILED(hr2)) {
            // Shutdown proceeds regardless.
        }
    }
    if (asyncPump_ != nullptr) {
        asyncPump_->stop();
        asyncPump_->Release();
        asyncPump_ = nullptr;
    }
    codecApi_.reset();
    eventGen_.reset();
    transform_.reset();
    dxgiManager_.reset();
    reusableCpuBuf_.reset();
    reusableInputSample_.reset();
    cachedDxgiBuf_.reset();
    cachedDxgiTex_ = nullptr;
    reusableOutputSample_.reset();
    reusableOutputBuf_.reset();
    bitrateGate_.reset();
    stagingNv12_.reset();
    stagingY_.reset();
    stagingUv_.reset();
    stagingW_ = 0;
    stagingH_ = 0;
    context_.reset();
    device_.reset();
    isAsync_ = false;
    outputProvidedByMft_ = false;
    hasUploadedCpuFrame_ = false;
    hdr10_ = false;
    hdr10Metadata_ = {};

    if (mfStarted_ && api_ != nullptr && api_->shutdown != nullptr) {
        const HRESULT hr = api_->shutdown();
        if (FAILED(hr)) { mfStarted_ = false; }
    }
    mfStarted_ = false;
    delete api_;
    api_ = nullptr;
    mfplatMod_.reset();
    if (comInitialized_) {
        CoUninitialize();
        comInitialized_ = false;
    }
}

} // namespace satellite::screen::win

#endif
