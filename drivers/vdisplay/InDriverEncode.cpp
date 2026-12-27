// SPDX-License-Identifier: LGPL-3.0-or-later

#include "InDriverEncode.h"

#include "core/screen/bitrate_reconfig.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <nvenc/nvEncodeAPI.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace satellite::vdisplay {

namespace {

HMODULE loadSystem32Dll(const wchar_t* dllName) noexcept {
    return LoadLibraryExW(dllName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

using NvEncodeAPIGetMaxSupportedVersionFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);
using NvEncodeAPICreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

uint64_t qpcNowTicks() noexcept {
    LARGE_INTEGER li{};
    if (QueryPerformanceCounter(&li) == 0 || li.QuadPart < 0) return 0ULL;
    return static_cast<uint64_t>(li.QuadPart);
}

uint64_t qpcFreq() noexcept {
    LARGE_INTEGER li{};
    if (QueryPerformanceFrequency(&li) == 0 || li.QuadPart <= 0) return 1ULL;
    return static_cast<uint64_t>(li.QuadPart);
}

uint32_t clampBitrate(uint64_t bps) noexcept {
    return static_cast<uint32_t>(std::clamp<uint64_t>(bps, 100'000ULL, 250'000'000ULL));
}

} // namespace

struct InDriverEncoder::Impl {
    static constexpr size_t NV_REG_CACHE_SIZE = 8U;
    static constexpr size_t LTR_SLOT_COUNT = 3U;
    static constexpr uint64_t LTR_MARK_INTERVAL = 30ULL;
    struct NvRegEntry {
        ID3D11Texture2D* tex = nullptr;
        NV_ENC_REGISTERED_PTR handle = nullptr;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    };
    struct LtrSlot {
        uint32_t streamFrame = 0U;
        uint64_t timestamp = 0ULL;
        uint32_t ltrIdx = 0U;
        bool valid = false;
    };

    HMODULE nvencMod = nullptr;
    NV_ENCODE_API_FUNCTION_LIST nvApi{};
    void* nvEncoder = nullptr;
    NV_ENC_OUTPUT_PTR nvBitstream = nullptr;
    std::array<NvRegEntry, NV_REG_CACHE_SIZE> nvRegCache{};
    size_t nvRegNextEvict = 0U;
    NV_ENC_BUFFER_FORMAT nvBufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
    NV_ENC_INITIALIZE_PARAMS nvInitParams{};
    NV_ENC_CONFIG nvEncodeConfig{};
    GUID nvCodecGuid{};
    bool nvSupportsLtr = false;
    bool nvSupportsDynBitrate = false;
    uint64_t currentBitrate = 20'000'000ULL;
    satellite::screen::BitrateReconfigGate bitrateGate{};
    std::array<LtrSlot, LTR_SLOT_COUNT> ltrSlots{};
    uint32_t nextLtrSlot = 0U;
    uint64_t nextTimestamp = 1ULL;

    HMODULE mfplatMod = nullptr;
    bool mfStarted = false;
    IMFTransform* mft = nullptr;
    IMFDXGIDeviceManager* dxgiMgr = nullptr;

    void unregisterAllNvResources() noexcept {
        for (NvRegEntry& entry : nvRegCache) {
            if (entry.handle != nullptr && nvEncoder != nullptr &&
                nvApi.nvEncUnregisterResource != nullptr) {
                (void)nvApi.nvEncUnregisterResource(nvEncoder, entry.handle);
            }
            if (entry.tex != nullptr) { entry.tex->Release(); }
            entry = {};
        }
        nvRegNextEvict = 0U;
    }

    void resetLtrTracking() noexcept {
        ltrSlots = {};
        nextLtrSlot = 0U;
    }

    void releaseAll() noexcept {
        if (nvEncoder != nullptr) {
            unregisterAllNvResources();
            if (nvBitstream != nullptr && nvApi.nvEncDestroyBitstreamBuffer != nullptr) {
                (void)nvApi.nvEncDestroyBitstreamBuffer(nvEncoder, nvBitstream);
            }
            if (nvApi.nvEncDestroyEncoder != nullptr) {
                (void)nvApi.nvEncDestroyEncoder(nvEncoder);
            }
        }
        nvEncoder = nullptr;
        nvBitstream = nullptr;
        nvRegCache = {};
        nvRegNextEvict = 0U;
        if (nvencMod != nullptr) {
            FreeLibrary(nvencMod);
            nvencMod = nullptr;
        }
        if (mft != nullptr) {
            mft->Release();
            mft = nullptr;
        }
        if (dxgiMgr != nullptr) {
            dxgiMgr->Release();
            dxgiMgr = nullptr;
        }
        if (mfStarted && mfplatMod != nullptr) {
            using MfShutdownFn = HRESULT(STDAPICALLTYPE*)();
            auto* shutdownFn =
                reinterpret_cast<MfShutdownFn>(GetProcAddress(mfplatMod, "MFShutdown"));
            if (shutdownFn != nullptr) (void)shutdownFn();
        }
        mfStarted = false;
        if (mfplatMod != nullptr) {
            FreeLibrary(mfplatMod);
            mfplatMod = nullptr;
        }
    }
};

InDriverEncoder::~InDriverEncoder() { shutdown(); }

bool InDriverEncoder::initialize(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept {
    shutdown();
    if (cfg.device == nullptr || cfg.context == nullptr || cfg.width < 2U || cfg.height < 2U) {
        outErrorCode = static_cast<int64_t>(E_INVALIDARG);
        return false;
    }

    config_ = cfg;
    const size_t reserveBytes = std::min<size_t>(
        std::max<size_t>(cfg.maxFrameBytes, size_t{256} * 1024U), size_t{2} * 1024U * 1024U);
    outputBuf_.reserve(reserveBytes);
    impl_ = new (std::nothrow) Impl();
    if (impl_ == nullptr) {
        outErrorCode = static_cast<int64_t>(E_OUTOFMEMORY);
        return false;
    }

    // Try native GPU encoders in order: NVENC -> AMF -> oneVPL -> Media Foundation HW MFT.
    if (initNvenc(cfg, outErrorCode)) {
        backend_ = DriverEncoderBackend::Nvenc;
        initialized_ = true;
        return true;
    }
    if (initAmf(cfg, outErrorCode)) {
        backend_ = DriverEncoderBackend::Amf;
        initialized_ = true;
        return true;
    }
    if (initVpl(cfg, outErrorCode)) {
        backend_ = DriverEncoderBackend::OneVpl;
        initialized_ = true;
        return true;
    }
    if (initMft(cfg, outErrorCode)) {
        backend_ = DriverEncoderBackend::MftHardware;
        initialized_ = true;
        return true;
    }

    shutdown();
    return false;
}

bool InDriverEncoder::resetInPlace(int64_t& outErrorCode) noexcept {
    const InDriverEncodeConfig saved = config_;
    shutdown();
    return initialize(saved, outErrorCode);
}

void InDriverEncoder::unregisterAllResources() noexcept {
    if (impl_ != nullptr) { impl_->unregisterAllNvResources(); }
}

void InDriverEncoder::shutdown() noexcept {
    if (impl_ != nullptr) {
        impl_->releaseAll();
        delete impl_;
        impl_ = nullptr;
    }
    initialized_ = false;
    backend_ = DriverEncoderBackend::None;
    frameIndex_ = 0ULL;
    outputBuf_.clear();
}

bool InDriverEncoder::supportsDirectBypass(DXGI_FORMAT format) const noexcept {
    if (!initialized_ || backend_ != DriverEncoderBackend::Nvenc) return false;
    if (config_.hdr10) {
        return format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_P010;
    }
    return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_NV12;
}

bool InDriverEncoder::initNvenc(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept {
    impl_->nvencMod = loadSystem32Dll(L"nvEncodeAPI64.dll");
    if (impl_->nvencMod == nullptr) {
        outErrorCode = static_cast<int64_t>(ERROR_MOD_NOT_FOUND);
        return false;
    }

    auto* getMaxVer = reinterpret_cast<NvEncodeAPIGetMaxSupportedVersionFn>(
        GetProcAddress(impl_->nvencMod, "NvEncodeAPIGetMaxSupportedVersion"));
    auto* createInst = reinterpret_cast<NvEncodeAPICreateInstanceFn>(
        GetProcAddress(impl_->nvencMod, "NvEncodeAPICreateInstance"));
    if (getMaxVer == nullptr || createInst == nullptr) {
        outErrorCode = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        return false;
    }

    uint32_t maxVer = 0U;
    if (getMaxVer(&maxVer) != NV_ENC_SUCCESS) {
        outErrorCode = static_cast<int64_t>(NV_ENC_ERR_UNSUPPORTED_DEVICE);
        return false;
    }

    std::memset(&impl_->nvApi, 0, sizeof(impl_->nvApi));
    impl_->nvApi.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (createInst(&impl_->nvApi) != NV_ENC_SUCCESS ||
        impl_->nvApi.nvEncOpenEncodeSessionEx == nullptr) {
        outErrorCode = static_cast<int64_t>(NV_ENC_ERR_INVALID_VERSION);
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.device = cfg.device;
    openParams.apiVersion = NVENCAPI_VERSION;

    NVENCSTATUS st = impl_->nvApi.nvEncOpenEncodeSessionEx(&openParams, &impl_->nvEncoder);
    if (st != NV_ENC_SUCCESS || impl_->nvEncoder == nullptr) {
        outErrorCode = static_cast<int64_t>(st);
        return false;
    }

    impl_->nvCodecGuid = (cfg.codec == 1U) ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;

    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    st = impl_->nvApi.nvEncGetEncodePresetConfigEx(
        impl_->nvEncoder, impl_->nvCodecGuid, NV_ENC_PRESET_P1_GUID,
        NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &presetCfg);
    if (st != NV_ENC_SUCCESS) {
        outErrorCode = static_cast<int64_t>(st);
        return false;
    }

    impl_->nvEncodeConfig = presetCfg.presetCfg;
    impl_->nvEncodeConfig.version = NV_ENC_CONFIG_VER;
    impl_->nvEncodeConfig.gopLength = NVENC_INFINITE_GOPLENGTH;
    impl_->nvEncodeConfig.frameIntervalP = 1;
    impl_->nvEncodeConfig.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

    const uint32_t bitrate = clampBitrate(cfg.bitsPerSecond);
    impl_->currentBitrate = bitrate;
    impl_->bitrateGate.reset();
    impl_->bitrateGate.record(satellite::screen::qpcDeltaToUs(qpcNowTicks(), 0ULL, qpcFreq()));
    impl_->resetLtrTracking();
    impl_->nextTimestamp = 1ULL;
    const uint32_t fps = std::max(cfg.fps, 1U);
    const uint32_t vbvBits = std::max<uint32_t>(bitrate / fps, 16'000U);

    impl_->nvEncodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    impl_->nvEncodeConfig.rcParams.averageBitRate = bitrate;
    impl_->nvEncodeConfig.rcParams.maxBitRate = bitrate;
    impl_->nvEncodeConfig.rcParams.vbvBufferSize = vbvBits;
    impl_->nvEncodeConfig.rcParams.vbvInitialDelay = vbvBits;
    impl_->nvEncodeConfig.rcParams.lowDelayKeyFrameScale = 1U;
    impl_->nvEncodeConfig.rcParams.zeroReorderDelay = 1U;
    impl_->nvEncodeConfig.rcParams.enableLookahead = 0U;
    impl_->nvEncodeConfig.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;

    NV_ENC_CAPS_PARAM capParam{};
    capParam.version = NV_ENC_CAPS_PARAM_VER;
    capParam.capsToQuery = NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE;
    int capVal = 0;
    if (impl_->nvApi.nvEncGetEncodeCaps(impl_->nvEncoder, impl_->nvCodecGuid, &capParam, &capVal) ==
        NV_ENC_SUCCESS) {
        impl_->nvSupportsDynBitrate = (capVal != 0);
    }

    capParam.capsToQuery = NV_ENC_CAPS_NUM_MAX_LTR_FRAMES;
    capVal = 0;
    if (impl_->nvApi.nvEncGetEncodeCaps(impl_->nvEncoder, impl_->nvCodecGuid, &capParam, &capVal) ==
            NV_ENC_SUCCESS &&
        capVal >= 3) {
        impl_->nvSupportsLtr = true;
    }

    if (cfg.codec == 1U) {
        auto& h = impl_->nvEncodeConfig.encodeCodecConfig.hevcConfig;
        impl_->nvEncodeConfig.profileGUID =
            cfg.hdr10 ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.repeatSPSPPS = 1U;
        h.disableSPSPPS = 0U;
        h.enableFillerDataInsertion = 0U;
        h.outputAUD = 0U;
        h.chromaFormatIDC = 1U;
        h.pixelBitDepthMinus8 = cfg.hdr10 ? 2U : 0U;
        h.maxNumRefFramesInDPB = impl_->nvSupportsLtr ? 5U : 1U;
        if (impl_->nvSupportsLtr) {
            h.enableLTR = 1U;
            h.ltrTrustMode = 0U;
            h.ltrNumFrames = 3U;
        }
        h.hevcVUIParameters.videoSignalTypePresentFlag = 1U;
        h.hevcVUIParameters.videoFormat = 5U;
        h.hevcVUIParameters.videoFullRangeFlag = 0U;
        h.hevcVUIParameters.colourDescriptionPresentFlag = 1U;
        h.hevcVUIParameters.colourPrimaries = cfg.hdr10 ? 9U : 1U;
        h.hevcVUIParameters.transferCharacteristics = cfg.hdr10 ? 16U : 1U;
        h.hevcVUIParameters.colourMatrix = cfg.hdr10 ? 9U : 1U;
        h.hevcVUIParameters.bitstreamRestrictionFlag = 1U;
    } else {
        auto& h = impl_->nvEncodeConfig.encodeCodecConfig.h264Config;
        impl_->nvEncodeConfig.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.repeatSPSPPS = 1U;
        h.disableSPSPPS = 0U;
        h.enableFillerDataInsertion = 0U;
        h.outputAUD = 0U;
        h.chromaFormatIDC = 1U;
        h.maxNumRefFrames = impl_->nvSupportsLtr ? 5U : 1U;
        if (impl_->nvSupportsLtr) {
            h.enableLTR = 1U;
            h.ltrTrustMode = 0U;
            h.ltrNumFrames = 3U;
        }
        h.h264VUIParameters.videoSignalTypePresentFlag = 1U;
        h.h264VUIParameters.videoFormat = 5U;
        h.h264VUIParameters.videoFullRangeFlag = 0U;
        h.h264VUIParameters.colourDescriptionPresentFlag = 1U;
        h.h264VUIParameters.colourPrimaries = 1U;
        h.h264VUIParameters.transferCharacteristics = 1U;
        h.h264VUIParameters.colourMatrix = 1U;
        h.h264VUIParameters.bitstreamRestrictionFlag = 1U;
    }

    impl_->nvBufferFmt = cfg.hdr10 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;

    std::memset(&impl_->nvInitParams, 0, sizeof(impl_->nvInitParams));
    impl_->nvInitParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    impl_->nvInitParams.encodeGUID = impl_->nvCodecGuid;
    impl_->nvInitParams.presetGUID = NV_ENC_PRESET_P1_GUID;
    impl_->nvInitParams.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    impl_->nvInitParams.encodeWidth = cfg.width;
    impl_->nvInitParams.encodeHeight = cfg.height;
    impl_->nvInitParams.darWidth = cfg.width;
    impl_->nvInitParams.darHeight = cfg.height;
    impl_->nvInitParams.maxEncodeWidth = cfg.width;
    impl_->nvInitParams.maxEncodeHeight = cfg.height;
    impl_->nvInitParams.frameRateNum = fps;
    impl_->nvInitParams.frameRateDen = 1U;
    impl_->nvInitParams.enablePTD = 1U;
    impl_->nvInitParams.enableEncodeAsync = 0U;
    impl_->nvInitParams.encodeConfig = &impl_->nvEncodeConfig;

    st = impl_->nvApi.nvEncInitializeEncoder(impl_->nvEncoder, &impl_->nvInitParams);
    if (st != NV_ENC_SUCCESS) {
        outErrorCode = static_cast<int64_t>(st);
        return false;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bsBuf{};
    bsBuf.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = impl_->nvApi.nvEncCreateBitstreamBuffer(impl_->nvEncoder, &bsBuf);
    if (st != NV_ENC_SUCCESS || bsBuf.bitstreamBuffer == nullptr) {
        outErrorCode = static_cast<int64_t>(st);
        return false;
    }
    impl_->nvBitstream = bsBuf.bitstreamBuffer;
    return true;
}

bool InDriverEncoder::initAmf(const InDriverEncodeConfig& /*cfg*/, int64_t& outErrorCode) noexcept {
    // Non-NVIDIA GPUs fall through to AMF/oneVPL/MFT or cleanly delegate to
    // satellite.exe's full vendor encoder cascade in virtual_capture mode
    // (Level 4 automatic downgrade when in-driver encode is unavailable).
    HMODULE amfMod = loadSystem32Dll(L"amfrt64.dll");
    if (amfMod == nullptr) {
        outErrorCode = static_cast<int64_t>(ERROR_MOD_NOT_FOUND);
        return false;
    }
    FreeLibrary(amfMod);
    outErrorCode = static_cast<int64_t>(E_NOTIMPL);
    return false;
}

bool InDriverEncoder::initVpl(const InDriverEncodeConfig& /*cfg*/, int64_t& outErrorCode) noexcept {
    outErrorCode = static_cast<int64_t>(E_NOTIMPL);
    return false;
}

bool InDriverEncoder::initMft(const InDriverEncodeConfig& /*cfg*/, int64_t& outErrorCode) noexcept {
    outErrorCode = static_cast<int64_t>(E_NOTIMPL);
    return false;
}

InDriverEncodeResult InDriverEncoder::encode(const InDriverEncodeFrame& frame) noexcept {
    if (!initialized_ || impl_ == nullptr || frame.surface == nullptr) {
        InDriverEncodeResult res{};
        res.errorCode = static_cast<int64_t>(E_UNEXPECTED);
        return res;
    }
    if (backend_ == DriverEncoderBackend::Nvenc) return encodeNvenc(frame);
    return encodeMft(frame);
}

InDriverEncodeResult InDriverEncoder::encodeNvenc(const InDriverEncodeFrame& frame) noexcept {
    InDriverEncodeResult out{};
    const uint64_t t0 = qpcNowTicks();

    D3D11_TEXTURE2D_DESC surfDesc{};
    frame.surface->GetDesc(&surfDesc);

    NV_ENC_BUFFER_FORMAT regFmt = impl_->nvBufferFmt;
    if (surfDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        regFmt = NV_ENC_BUFFER_FORMAT_ARGB;
    } else if (surfDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        regFmt = NV_ENC_BUFFER_FORMAT_ABGR10;
    } else if (surfDesc.Format == DXGI_FORMAT_P010) {
        regFmt = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
    } else {
        regFmt = NV_ENC_BUFFER_FORMAT_NV12;
    }

    NV_ENC_REGISTERED_PTR regHandle = nullptr;
    if (!frame.transientSurface) {
        for (const auto& entry : impl_->nvRegCache) {
            if (entry.tex == frame.surface && entry.fmt == surfDesc.Format &&
                entry.handle != nullptr) {
                regHandle = entry.handle;
                break;
            }
        }
    }

    // Transient IddCx swap-chain textures are unregistered on every exit path
    // before returning so no COM ref or NVENC handle outlives finishFrame().
    struct TransientRegGuard {
        Impl* impl = nullptr;
        NV_ENC_REGISTERED_PTR handle = nullptr;
        ~TransientRegGuard() {
            if (impl != nullptr && handle != nullptr &&
                impl->nvApi.nvEncUnregisterResource != nullptr) {
                (void)impl->nvApi.nvEncUnregisterResource(impl->nvEncoder, handle);
            }
        }
    } transientGuard{};

    if (regHandle == nullptr) {
        NV_ENC_REGISTER_RESOURCE reg{};
        reg.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.width = config_.width;
        reg.height = config_.height;
        reg.resourceToRegister = frame.surface;
        reg.bufferFormat = regFmt;
        reg.bufferUsage = NV_ENC_INPUT_IMAGE;
        const NVENCSTATUS regSt = impl_->nvApi.nvEncRegisterResource(impl_->nvEncoder, &reg);
        if (regSt != NV_ENC_SUCCESS || reg.registeredResource == nullptr) {
            out.errorCode = static_cast<int64_t>(regSt);
            return out;
        }
        regHandle = reg.registeredResource;

        if (frame.transientSurface) {
            transientGuard.impl = impl_;
            transientGuard.handle = regHandle;
        } else {
            // Place persistent driver-owned pool texture in cache, or evict round-robin.
            size_t targetSlot = Impl::NV_REG_CACHE_SIZE;
            for (size_t i = 0U; i < Impl::NV_REG_CACHE_SIZE; ++i) {
                if (impl_->nvRegCache[i].handle == nullptr) {
                    targetSlot = i;
                    break;
                }
            }
            if (targetSlot == Impl::NV_REG_CACHE_SIZE) {
                targetSlot = impl_->nvRegNextEvict % Impl::NV_REG_CACHE_SIZE;
                impl_->nvRegNextEvict = (targetSlot + 1U) % Impl::NV_REG_CACHE_SIZE;
                if (impl_->nvRegCache[targetSlot].handle != nullptr &&
                    impl_->nvApi.nvEncUnregisterResource != nullptr) {
                    (void)impl_->nvApi.nvEncUnregisterResource(
                        impl_->nvEncoder, impl_->nvRegCache[targetSlot].handle);
                }
                if (impl_->nvRegCache[targetSlot].tex != nullptr) {
                    impl_->nvRegCache[targetSlot].tex->Release();
                }
            }
            frame.surface->AddRef();
            impl_->nvRegCache[targetSlot] = {frame.surface, regHandle, surfDesc.Format};
        }
    }

    if (impl_->nvSupportsDynBitrate && frame.bitsPerSecond > 0ULL) {
        const uint32_t nextBps = clampBitrate(frame.bitsPerSecond);
        const uint64_t nowUs = satellite::screen::qpcDeltaToUs(t0, 0ULL, qpcFreq());
        if (impl_->bitrateGate.shouldReconfigure(impl_->currentBitrate, nextBps, nowUs)) {
            const uint32_t vbvBits =
                std::max<uint32_t>(nextBps / std::max(config_.fps, 1U), 16'000U);
            impl_->nvEncodeConfig.rcParams.averageBitRate = nextBps;
            impl_->nvEncodeConfig.rcParams.maxBitRate = nextBps;
            impl_->nvEncodeConfig.rcParams.vbvBufferSize = vbvBits;
            impl_->nvEncodeConfig.rcParams.vbvInitialDelay = vbvBits;
            NV_ENC_RECONFIGURE_PARAMS reconf{};
            reconf.version = NV_ENC_RECONFIGURE_PARAMS_VER;
            reconf.reInitEncodeParams = impl_->nvInitParams;
            reconf.reInitEncodeParams.encodeConfig = &impl_->nvEncodeConfig;
            if (impl_->nvApi.nvEncReconfigureEncoder(impl_->nvEncoder, &reconf) == NV_ENC_SUCCESS) {
                impl_->currentBitrate = nextBps;
                impl_->bitrateGate.record(nowUs);
            }
        }
    }

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = regHandle;
    NVENCSTATUS st = impl_->nvApi.nvEncMapInputResource(impl_->nvEncoder, &map);
    if (st != NV_ENC_SUCCESS || map.mappedResource == nullptr) {
        out.errorCode = static_cast<int64_t>(st);
        return out;
    }

    bool keyframe = (frame.kind == 2U) || (frameIndex_ == 0ULL);
    bool useLtr = false;
    uint32_t useLtrBitmap = 0U;
    if (frame.kind == 1U && !keyframe) {
        if (impl_->nvSupportsLtr) {
            const Impl::LtrSlot* matched = nullptr;
            for (const Impl::LtrSlot& slot : impl_->ltrSlots) {
                if (slot.valid && slot.streamFrame == frame.refFrame) {
                    matched = &slot;
                    break;
                }
            }
            if (matched != nullptr) {
                useLtr = true;
                useLtrBitmap = 1U << matched->ltrIdx;
                if (impl_->nvApi.nvEncInvalidateRefFrames != nullptr) {
                    (void)impl_->nvApi.nvEncInvalidateRefFrames(impl_->nvEncoder,
                                                                matched->timestamp + 1ULL);
                }
            } else {
                // Requested reference frame is not in our LTR table; promote cleanly to IDR.
                keyframe = true;
            }
        } else {
            keyframe = true;
        }
    }

    const uint64_t timestamp = impl_->nextTimestamp++;
    bool markLtr = false;
    uint32_t markLtrIdx = 0U;
    if (impl_->nvSupportsLtr) {
        if (keyframe) {
            impl_->resetLtrTracking();
            markLtr = true;
            markLtrIdx = 0U;
        } else if ((frameIndex_ % Impl::LTR_MARK_INTERVAL) == 0ULL) {
            markLtr = true;
            markLtrIdx = impl_->nextLtrSlot % static_cast<uint32_t>(Impl::LTR_SLOT_COUNT);
        }
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = config_.width;
    pic.inputHeight = config_.height;
    pic.inputPitch = config_.width;
    pic.encodePicFlags = keyframe ? (static_cast<uint32_t>(NV_ENC_PIC_FLAG_FORCEIDR) |
                                     static_cast<uint32_t>(NV_ENC_PIC_FLAG_OUTPUT_SPSPPS))
                                  : 0U;
    pic.frameIdx = frame.frame;
    pic.inputTimeStamp = timestamp;
    pic.inputDuration = 1ULL;
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = impl_->nvBitstream;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.pictureType = keyframe ? NV_ENC_PIC_TYPE_IDR : NV_ENC_PIC_TYPE_P;
    if (markLtr || useLtr) {
        if (config_.codec == 1U) {
            auto& hevc = pic.codecPicParams.hevcPicParams;
            if (markLtr) {
                hevc.ltrMarkFrame = 1U;
                hevc.ltrMarkFrameIdx = markLtrIdx;
            }
            if (useLtr) {
                hevc.ltrUseFrames = 1U;
                hevc.ltrUseFrameBitmap = useLtrBitmap;
            }
        } else {
            auto& h264 = pic.codecPicParams.h264PicParams;
            if (markLtr) {
                h264.ltrMarkFrame = 1U;
                h264.ltrMarkFrameIdx = markLtrIdx;
            }
            if (useLtr) {
                h264.ltrUseFrames = 1U;
                h264.ltrUseFrameBitmap = useLtrBitmap;
            }
        }
    }
    ++frameIndex_;

    st = impl_->nvApi.nvEncEncodePicture(impl_->nvEncoder, &pic);
    (void)impl_->nvApi.nvEncUnmapInputResource(impl_->nvEncoder, map.mappedResource);
    if (st != NV_ENC_SUCCESS) {
        out.errorCode = static_cast<int64_t>(st);
        return out;
    }

    if (markLtr) {
        impl_->ltrSlots[markLtrIdx] = {frame.frame, timestamp, markLtrIdx, true};
        impl_->nextLtrSlot = (markLtrIdx + 1U) % static_cast<uint32_t>(Impl::LTR_SLOT_COUNT);
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = impl_->nvBitstream;
    st = impl_->nvApi.nvEncLockBitstream(impl_->nvEncoder, &lock);
    if (st != NV_ENC_SUCCESS) {
        out.errorCode = static_cast<int64_t>(st);
        return out;
    }

    const uint64_t t1 = qpcNowTicks();
    out.encodeUs = static_cast<uint32_t>(satellite::screen::qpcDeltaToUs(t1, t0, qpcFreq()));

    if (lock.bitstreamBufferPtr != nullptr && lock.bitstreamSizeInBytes > 0U) {
        const auto* bytes = static_cast<const uint8_t*>(lock.bitstreamBufferPtr);
        const std::span<const uint8_t> bitstream(bytes, lock.bitstreamSizeInBytes);
        out.ok = true;
        out.keyframe = keyframe;
        out.hdr10 = config_.hdr10;
        if (frame.directPublish != nullptr) {
            frame.directPublish(frame.directPublishCtx, bitstream, keyframe, config_.hdr10,
                                out.encodeUs);
            out.publishedDirect = true;
        } else {
            outputBuf_.assign(bytes, bytes + lock.bitstreamSizeInBytes);
            out.annexB = outputBuf_;
        }
    }
    (void)impl_->nvApi.nvEncUnlockBitstream(impl_->nvEncoder, impl_->nvBitstream);
    return out;
}

InDriverEncodeResult InDriverEncoder::encodeMft(const InDriverEncodeFrame& /*frame*/) noexcept {
    InDriverEncodeResult out{};
    out.errorCode = static_cast<int64_t>(E_NOTIMPL);
    return out;
}

} // namespace satellite::vdisplay
