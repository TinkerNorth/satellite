// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/nvenc_encoder.h"

#include "platform/windows/screen/win_bitstream.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

namespace satellite::screen::win {

namespace {

using NvEncodeAPIGetMaxSupportedVersionFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);
using NvEncodeAPICreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

std::string nvencStatusText(NVENCSTATUS st) {
    return "NVENC status " + std::to_string(static_cast<int>(st));
}

uint32_t clampBitrate32(uint64_t bps) noexcept {
    constexpr uint64_t MIN_BPS = 100'000ULL;
    constexpr uint64_t MAX_BPS = 250'000'000ULL;
    return static_cast<uint32_t>(std::clamp(bps, MIN_BPS, MAX_BPS));
}

uint32_t computeVbvBits(uint64_t bps, uint32_t fps, uint32_t maxFrameBytes) noexcept {
    const uint64_t clampedFps = std::max<uint64_t>(fps, 1ULL);
    const uint64_t oneFrameBits = std::max<uint64_t>(bps / clampedFps, 16'000ULL);
    const uint64_t maxFrameBits = static_cast<uint64_t>(maxFrameBytes) * 8ULL;
    const uint64_t chosen =
        maxFrameBits > 0ULL ? std::min(oneFrameBits, maxFrameBits) : oneFrameBits;
    return static_cast<uint32_t>(
        std::min<uint64_t>(chosen, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
}

bool guidEquals(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

bool queryEncodeCap(const NV_ENCODE_API_FUNCTION_LIST& api, void* encoder, const GUID& codecGuid,
                    NV_ENC_CAPS cap, int& outVal) noexcept {
    NV_ENC_CAPS_PARAM param{};
    param.version = NV_ENC_CAPS_PARAM_VER;
    param.capsToQuery = cap;
    outVal = 0;
    return api.nvEncGetEncodeCaps(encoder, codecGuid, &param, &outVal) == NV_ENC_SUCCESS;
}

bool loadNvencApi(UniqueModule& mod, NV_ENCODE_API_FUNCTION_LIST& api, uint32_t& outMaxVer,
                  std::string& errorDetail, int64_t& errorCode, bool& driverTooOld) {
    driverTooOld = false;
    mod = loadSystem32Dll(L"nvEncodeAPI64.dll");
    if (!mod) {
        errorCode = static_cast<int64_t>(GetLastError());
        errorDetail = "nvEncodeAPI64.dll not present in System32";
        return false;
    }

    auto* getMaxVer = procAddress<NvEncodeAPIGetMaxSupportedVersionFn>(
        mod.get(), "NvEncodeAPIGetMaxSupportedVersion");
    auto* createInst =
        procAddress<NvEncodeAPICreateInstanceFn>(mod.get(), "NvEncodeAPICreateInstance");
    if (getMaxVer == nullptr || createInst == nullptr) {
        errorCode = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        errorDetail = "nvEncodeAPI64.dll is missing NVENC entry points";
        return false;
    }

    outMaxVer = 0;
    const NVENCSTATUS verSt = getMaxVer(&outMaxVer);
    if (verSt != NV_ENC_SUCCESS) {
        errorCode = static_cast<int64_t>(verSt);
        errorDetail = "NvEncodeAPIGetMaxSupportedVersion failed (" + nvencStatusText(verSt) + ")";
        return false;
    }
    if (!isNvencApiNewEnough(outMaxVer)) {
        driverTooOld = true;
        errorCode = static_cast<int64_t>(outMaxVer);
        errorDetail = "NVIDIA driver is too old for NVENC API 11.1 (update to driver 471.41+)";
        return false;
    }

    std::memset(&api, 0, sizeof(api));
    api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    const NVENCSTATUS instSt = createInst(&api);
    if (instSt != NV_ENC_SUCCESS || api.nvEncOpenEncodeSessionEx == nullptr ||
        api.nvEncDestroyEncoder == nullptr) {
        errorCode = static_cast<int64_t>(instSt);
        errorDetail = "NvEncodeAPICreateInstance failed (" + nvencStatusText(instSt) + ")";
        return false;
    }
    return true;
}

} // namespace

WinEncoderProbeResult probeNvencEncoder(const WinAdapterInfo& adapter, ID3D11Device* device) {
    WinEncoderProbeResult out;
    out.backend = WinEncoderBackend::Nvenc;
    out.adapterLuidLow = adapter.luidLow;
    out.adapterLuidHigh = adapter.luidHigh;
    out.adapterName = adapter.name;

    if (device == nullptr) {
        out.status = WinProbeStatus::Failed;
        out.detail = "D3D11 device unavailable for NVENC probe";
        return out;
    }

    UniqueModule mod;
    NV_ENCODE_API_FUNCTION_LIST api{};
    uint32_t maxVer = 0;
    std::string detail;
    int64_t code = 0;
    bool driverTooOld = false;
    if (!loadNvencApi(mod, api, maxVer, detail, code, driverTooOld)) {
        out.status = driverTooOld ? WinProbeStatus::DriverTooOld
                                  : (mod ? WinProbeStatus::Failed : WinProbeStatus::NotPresent);
        out.detail = std::move(detail);
        out.code = code;
        return out;
    }

    const uint32_t major = maxVer >> 4U;
    const uint32_t minor = maxVer & 0xFU;
    out.runtimeVersion = std::to_string(major) + "." + std::to_string(minor);

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.device = device;
    openParams.apiVersion = NVENCAPI_VERSION;

    void* encoder = nullptr;
    const NVENCSTATUS openSt = api.nvEncOpenEncodeSessionEx(&openParams, &encoder);
    if (openSt != NV_ENC_SUCCESS || encoder == nullptr) {
        out.status = (openSt == NV_ENC_ERR_UNSUPPORTED_DEVICE ||
                      openSt == NV_ENC_ERR_INVALID_DEVICE || openSt == NV_ENC_ERR_NO_ENCODE_DEVICE)
                         ? WinProbeStatus::NoSupportedCodecs
                         : WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(openSt);
        out.detail = "NVENC session open failed (" + nvencStatusText(openSt) + ")";
        return out;
    }

    uint32_t guidCount = 0;
    const NVENCSTATUS countSt = api.nvEncGetEncodeGUIDCount(encoder, &guidCount);
    if (countSt == NV_ENC_SUCCESS && guidCount > 0U && guidCount <= 64U) {
        std::vector<GUID> guids(guidCount);
        uint32_t returned = 0;
        if (api.nvEncGetEncodeGUIDs(encoder, guids.data(), guidCount, &returned) ==
            NV_ENC_SUCCESS) {
            auto addCodec = [&](VideoCodec codec, const GUID& guid) {
                if (out.codecCount >= HostScreen::MAX_ENCODERS) return;
                bool present = false;
                for (uint32_t i = 0; i < returned; ++i) {
                    if (guidEquals(guids[i], guid)) {
                        present = true;
                        break;
                    }
                }
                if (!present) return;
                int maxW = 4096;
                int maxH = 4096;
                if (!queryEncodeCap(api, encoder, guid, NV_ENC_CAPS_WIDTH_MAX, maxW) || maxW <= 0) {
                    maxW = 4096;
                }
                if (!queryEncodeCap(api, encoder, guid, NV_ENC_CAPS_HEIGHT_MAX, maxH) ||
                    maxH <= 0) {
                    maxH = 4096;
                }
                HostEncoder enc;
                enc.codec = codec;
                enc.maxWidth = static_cast<uint32_t>(maxW);
                enc.maxHeight = static_cast<uint32_t>(maxH);
                if (codec == VideoCodec::Hevc) {
                    int cap10 = 0;
                    enc.hdr10 = queryEncodeCap(api, encoder, guid, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE,
                                               cap10) &&
                                cap10 != 0;
                }
                out.codecs[out.codecCount++] = enc;
            };
            addCodec(VideoCodec::H264, NV_ENC_CODEC_H264_GUID);
            addCodec(VideoCodec::Hevc, NV_ENC_CODEC_HEVC_GUID);
        }
    }

    const NVENCSTATUS destroySt = api.nvEncDestroyEncoder(encoder);
    if (destroySt != NV_ENC_SUCCESS && out.code == 0) {
        out.code = static_cast<int64_t>(destroySt);
    }

    if (out.codecCount == 0U) {
        out.status = WinProbeStatus::NoSupportedCodecs;
        out.detail = "NVIDIA GPU exposes no H.264 or HEVC NVENC engine";
        return out;
    }

    out.status = WinProbeStatus::Ready;
    return out;
}

bool NvencEncoder::initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                              int64_t& errorCode) {
    shutdown();
    if (cfg.device == nullptr || cfg.width == 0U || cfg.height == 0U) {
        errorDetail = "Invalid NVENC configuration";
        errorCode = E_INVALIDARG;
        return false;
    }

    uint32_t maxVer = 0;
    bool driverTooOld = false;
    if (!loadNvencApi(nvencMod_, api_, maxVer, errorDetail, errorCode, driverTooOld)) {
        return false;
    }

    device_.reset(cfg.device);
    device_->AddRef();
    codec_ = cfg.codec;
    hdr10_ = cfg.hdr10 && (codec_ == VideoCodec::Hevc);
    hdr10Metadata_ = cfg.hdr10Metadata;
    encodeGuid_ = (codec_ == VideoCodec::Hevc) ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    width_ = cfg.width;
    height_ = cfg.height;
    fps_ = std::max<uint32_t>(cfg.fps, 1U);
    currentBitrate_ = clampBitrate32(cfg.bitsPerSecond);
    currentMaxBytes_ = cfg.maxFrameBytes;
    frameIndex_ = 0;
    ltrEnabled_ = false;
    ltrSlotCount_ = 0U;
    nextLtrSlot_ = 0U;
    framesSinceLtrMark_ = 0U;
    ltrSlots_ = {};
    needFirstKeyframe_ = true;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.device = device_.get();
    openParams.apiVersion = NVENCAPI_VERSION;

    NVENCSTATUS st = api_.nvEncOpenEncodeSessionEx(&openParams, &encoder_);
    if (st != NV_ENC_SUCCESS || encoder_ == nullptr) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "NvEncOpenEncodeSessionEx failed (" + nvencStatusText(st) + ")";
        shutdown();
        return false;
    }

    if (hdr10_) {
        int cap10 = 0;
        if (!queryEncodeCap(api_, encoder_, encodeGuid_, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE, cap10) ||
            cap10 == 0) {
            errorCode = static_cast<int64_t>(NV_ENC_ERR_UNSUPPORTED_PARAM);
            errorDetail = "NVIDIA GPU does not support 10-bit HEVC Main10 encoding";
            shutdown();
            return false;
        }
    }

    int dynBitrateCap = 0;
    supportsDynBitrate_ = queryEncodeCap(api_, encoder_, encodeGuid_,
                                         NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE, dynBitrateCap) &&
                          dynBitrateCap != 0;

    if (cfg.enableLtr) {
        int maxLtr = 0;
        if (queryEncodeCap(api_, encoder_, encodeGuid_, NV_ENC_CAPS_NUM_MAX_LTR_FRAMES, maxLtr) &&
            maxLtr >= 2) {
            ltrEnabled_ = true;
            ltrSlotCount_ =
                static_cast<uint32_t>(std::min<int>(maxLtr, static_cast<int>(MAX_LTR_SLOTS)));
        }
    }

    // High-throughput dual-strip encoding on NVENC 12.2+ multi-NVENC GPUs (Ada/Blackwell)
    // at >= 950 Mpixel/s (e.g. 4K@120Hz) to halve frame encode time while keeping API 11.1 ABI
    // clean.
    const uint64_t pixelsPerSec = static_cast<uint64_t>(width_) * static_cast<uint64_t>(height_) *
                                  static_cast<uint64_t>(fps_);
    const bool dualStripEncode = (maxVer >= ((12U << 4U) | 2U)) && (pixelsPerSec >= 950'000'000ULL);

    NV_ENC_PRESET_CONFIG presetCfg;
    std::memset(&presetCfg, 0, sizeof(presetCfg));
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    st = api_.nvEncGetEncodePresetConfigEx(encoder_, encodeGuid_, NV_ENC_PRESET_P1_GUID,
                                           NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &presetCfg);
    if (st != NV_ENC_SUCCESS) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "NvEncGetEncodePresetConfigEx failed (" + nvencStatusText(st) + ")";
        shutdown();
        return false;
    }

    encodeConfig_ = presetCfg.presetCfg;
    encodeConfig_.version = NV_ENC_CONFIG_VER;
    encodeConfig_.gopLength = NVENC_INFINITE_GOPLENGTH;
    encodeConfig_.frameIntervalP = 1; // 0 B-frames
    encodeConfig_.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

    const uint32_t vbvBits = computeVbvBits(currentBitrate_, fps_, currentMaxBytes_);
    encodeConfig_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    encodeConfig_.rcParams.averageBitRate = static_cast<uint32_t>(currentBitrate_);
    encodeConfig_.rcParams.maxBitRate = static_cast<uint32_t>(currentBitrate_);
    encodeConfig_.rcParams.vbvBufferSize = vbvBits;
    encodeConfig_.rcParams.vbvInitialDelay = vbvBits;
    encodeConfig_.rcParams.lowDelayKeyFrameScale = 1;
    encodeConfig_.rcParams.zeroReorderDelay = 1;
    encodeConfig_.rcParams.enableLookahead = 0;
    encodeConfig_.rcParams.enableAQ = 0;
    encodeConfig_.rcParams.enableTemporalAQ = 0;
    encodeConfig_.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;

    if (codec_ == VideoCodec::H264) {
        encodeConfig_.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        auto& h = encodeConfig_.encodeCodecConfig.h264Config;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.maxNumRefFrames = ltrEnabled_ ? 5U : 1U;
        if (ltrEnabled_) {
            h.enableLTR = 1U;
            h.ltrTrustMode = 0U;
            h.ltrNumFrames = ltrSlotCount_;
        }
        h.repeatSPSPPS = 1;
        h.disableSPSPPS = 0;
        h.enableFillerDataInsertion = 0;
        h.outputPictureTimingSEI = 0;
        h.outputBufferingPeriodSEI = 0;
        h.outputAUD = 0;
        h.sliceMode = dualStripEncode ? 3U : 0U;
        h.sliceModeData = dualStripEncode ? 2U : 0U;
        h.chromaFormatIDC = 1;
        h.h264VUIParameters.videoSignalTypePresentFlag = 1;
        h.h264VUIParameters.videoFormat = 5;        // unspecified
        h.h264VUIParameters.videoFullRangeFlag = 0; // limited range
        h.h264VUIParameters.colourDescriptionPresentFlag = 1;
        h.h264VUIParameters.colourPrimaries = 1; // BT.709
        h.h264VUIParameters.transferCharacteristics = 1;
        h.h264VUIParameters.colourMatrix = 1;
        h.h264VUIParameters.chromaSampleLocationFlag = 1;
        h.h264VUIParameters.chromaSampleLocationTop = 0;
        h.h264VUIParameters.chromaSampleLocationBot = 0;
        h.h264VUIParameters.bitstreamRestrictionFlag = 1;
    } else {
        encodeConfig_.profileGUID =
            hdr10_ ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
        auto& h = encodeConfig_.encodeCodecConfig.hevcConfig;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.maxNumRefFramesInDPB = ltrEnabled_ ? 5U : 1U;
        if (ltrEnabled_) {
            h.enableLTR = 1U;
            h.ltrTrustMode = 0U;
            h.ltrNumFrames = ltrSlotCount_;
        }
        h.repeatSPSPPS = 1;
        h.disableSPSPPS = 0;
        h.enableFillerDataInsertion = 0;
        h.outputPictureTimingSEI = 0;
        h.outputBufferingPeriodSEI = 0;
        h.outputAUD = 0;
        h.sliceMode = dualStripEncode ? 3U : 0U;
        h.sliceModeData = dualStripEncode ? 2U : 0U;
        h.chromaFormatIDC = 1;
        h.pixelBitDepthMinus8 = hdr10_ ? 2U : 0U;
        h.hevcVUIParameters.videoSignalTypePresentFlag = 1;
        h.hevcVUIParameters.videoFormat = 5;
        h.hevcVUIParameters.videoFullRangeFlag = 0;
        h.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        h.hevcVUIParameters.colourPrimaries =
            hdr10_ ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709;
        h.hevcVUIParameters.transferCharacteristics =
            hdr10_ ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709;
        h.hevcVUIParameters.colourMatrix = hdr10_ ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709;
        h.hevcVUIParameters.chromaSampleLocationFlag = 1;
        h.hevcVUIParameters.chromaSampleLocationTop = 0;
        h.hevcVUIParameters.chromaSampleLocationBot = 0;
        h.hevcVUIParameters.bitstreamRestrictionFlag = 1;
    }

    std::memset(&initParams_, 0, sizeof(initParams_));
    initParams_.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams_.encodeGUID = encodeGuid_;
    initParams_.presetGUID = NV_ENC_PRESET_P1_GUID;
    initParams_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    initParams_.encodeWidth = width_;
    initParams_.encodeHeight = height_;
    initParams_.darWidth = width_;
    initParams_.darHeight = height_;
    initParams_.maxEncodeWidth = width_;
    initParams_.maxEncodeHeight = height_;
    initParams_.frameRateNum = fps_;
    initParams_.frameRateDen = 1;
    initParams_.enablePTD = 1;
    initParams_.enableEncodeAsync = 0;
    initParams_.encodeConfig = &encodeConfig_;

    st = api_.nvEncInitializeEncoder(encoder_, &initParams_);
    if (st != NV_ENC_SUCCESS) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "NvEncInitializeEncoder failed (" + nvencStatusText(st) + ")";
        shutdown();
        return false;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bsBuf{};
    bsBuf.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = api_.nvEncCreateBitstreamBuffer(encoder_, &bsBuf);
    if (st != NV_ENC_SUCCESS || bsBuf.bitstreamBuffer == nullptr) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "NvEncCreateBitstreamBuffer failed (" + nvencStatusText(st) + ")";
        shutdown();
        return false;
    }
    bitstreamBuf_ = bsBuf.bitstreamBuffer;

    if (cfg.nv12Texture != nullptr &&
        !ensureRegisteredSurface(cfg.nv12Texture, errorDetail, errorCode)) {
        shutdown();
        return false;
    }

    const size_t reserveBytes =
        std::max<size_t>(static_cast<size_t>(width_) * height_ * 2U, size_t{2} * 1024U * 1024U);
    sanitizedBuf_.reserve(reserveBytes);
    return true;
}

bool NvencEncoder::ensureRegisteredSurface(ID3D11Texture2D* texture, std::string& errorDetail,
                                           int64_t& errorCode) {
    if (texture == nullptr) {
        errorDetail = "NVENC requires a DXGI_FORMAT_NV12 D3D11 surface";
        errorCode = E_INVALIDARG;
        return false;
    }
    if (registeredHandle_ != nullptr && registeredTex_ == texture) return true;
    unregisterSurface();

    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.width = width_;
    reg.height = height_;
    reg.pitch = 0;
    reg.resourceToRegister = texture;
    reg.bufferFormat = hdr10_ ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;

    const NVENCSTATUS st = api_.nvEncRegisterResource(encoder_, &reg);
    if (st != NV_ENC_SUCCESS || reg.registeredResource == nullptr) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "NvEncRegisterResource failed (" + nvencStatusText(st) + ")";
        return false;
    }
    registeredTex_ = texture;
    registeredHandle_ = reg.registeredResource;
    return true;
}

void NvencEncoder::unregisterSurface() noexcept {
    if (encoder_ != nullptr && registeredHandle_ != nullptr &&
        api_.nvEncUnregisterResource != nullptr) {
        const NVENCSTATUS st = api_.nvEncUnregisterResource(encoder_, registeredHandle_);
        if (st != NV_ENC_SUCCESS) { registeredHandle_ = nullptr; }
    }
    registeredHandle_ = nullptr;
    registeredTex_ = nullptr;
}

bool NvencEncoder::reconfigureBitrate(uint64_t bitsPerSecond, uint32_t maxFrameBytes) {
    if (!supportsDynBitrate_ || encoder_ == nullptr || api_.nvEncReconfigureEncoder == nullptr) {
        return false;
    }
    const uint32_t clamped = clampBitrate32(bitsPerSecond);
    const uint32_t vbvBits = computeVbvBits(clamped, fps_, maxFrameBytes);
    if (clamped == currentBitrate_ && maxFrameBytes == currentMaxBytes_) return true;

    encodeConfig_.rcParams.averageBitRate = clamped;
    encodeConfig_.rcParams.maxBitRate = clamped;
    encodeConfig_.rcParams.vbvBufferSize = vbvBits;
    encodeConfig_.rcParams.vbvInitialDelay = vbvBits;

    NV_ENC_RECONFIGURE_PARAMS reconf{};
    reconf.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    reconf.reInitEncodeParams = initParams_;
    reconf.reInitEncodeParams.encodeConfig = &encodeConfig_;
    reconf.resetEncoder = 0;
    reconf.forceIDR = 0;

    if (api_.nvEncReconfigureEncoder(encoder_, &reconf) == NV_ENC_SUCCESS) {
        currentBitrate_ = clamped;
        currentMaxBytes_ = maxFrameBytes;
        return true;
    }
    return false;
}

int NvencEncoder::findLtrSlotForFrame(uint32_t refFrame) const noexcept {
    if (!ltrEnabled_ || refFrame == 0U) return -1;
    for (uint32_t i = 0U; i < ltrSlotCount_; ++i) {
        if (ltrSlots_[i].valid && ltrSlots_[i].frame == refFrame) { return static_cast<int>(i); }
    }
    return -1;
}

WinEncodeOutput NvencEncoder::encode(const WinEncodeInput& in) {
    WinEncodeOutput out;
    if (encoder_ == nullptr || bitstreamBuf_ == nullptr) {
        out.status = WinEncodeStatus::Failed;
        out.errorDetail = "NVENC encoder not initialized";
        out.errorCode = E_UNEXPECTED;
        return out;
    }

    int repairLtrSlot = -1;
    if (in.isRepair && !in.forceKeyframe) {
        repairLtrSlot = findLtrSlotForFrame(in.refFrame);
        if (repairLtrSlot < 0) {
            out.status = WinEncodeStatus::CannotPredict;
            return out;
        }
    }

    if (!ensureRegisteredSurface(in.nv12Texture, out.errorDetail, out.errorCode)) {
        out.status = WinEncodeStatus::Failed;
        return out;
    }

    if (!in.isAgain && in.bitsPerSecond > 0ULL) {
        const uint64_t targetBps = clampBitrate32(in.bitsPerSecond);
        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
        if (bitrateGate_.shouldReconfigure(currentBitrate_, targetBps, nowUs)) {
            if (reconfigureBitrate(targetBps, in.maxBytes)) {
                bitrateGate_.record(nowUs);
            } else {
                currentMaxBytes_ = in.maxBytes;
            }
        }
    }

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = registeredHandle_;
    NVENCSTATUS st = api_.nvEncMapInputResource(encoder_, &map);
    if (st != NV_ENC_SUCCESS || map.mappedResource == nullptr) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(st);
        out.errorDetail = "NvEncMapInputResource failed (" + nvencStatusText(st) + ")";
        return out;
    }

    const bool keyframe = in.forceKeyframe || needFirstKeyframe_;
    const uint64_t picTimestamp = frameIndex_;
    NV_ENC_PIC_PARAMS pic;
    std::memset(&pic, 0, sizeof(pic));
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = width_;
    pic.inputHeight = height_;
    pic.inputPitch = width_;
    pic.encodePicFlags = keyframe ? (static_cast<uint32_t>(NV_ENC_PIC_FLAG_FORCEIDR) |
                                     static_cast<uint32_t>(NV_ENC_PIC_FLAG_OUTPUT_SPSPPS))
                                  : 0U;
    pic.frameIdx = static_cast<uint32_t>(frameIndex_);
    pic.inputTimeStamp = picTimestamp;
    pic.inputDuration = 1;
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = bitstreamBuf_;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.pictureType = keyframe ? NV_ENC_PIC_TYPE_IDR : NV_ENC_PIC_TYPE_P;

    bool markedLtrThisFrame = false;
    uint32_t markedSlotIdx = 0U;
    if (ltrEnabled_) {
        if (keyframe) {
            ltrSlots_ = {};
            nextLtrSlot_ = 0U;
            framesSinceLtrMark_ = 0U;
        }
        const bool shouldMarkLtr = !in.isAgain && in.frame != 0U &&
                                   (keyframe || repairLtrSlot >= 0 || framesSinceLtrMark_ >= 8U);
        if (repairLtrSlot >= 0) {
            // Invalidate any short-term frames newer than the client-acknowledged LTR anchor.
            if (api_.nvEncInvalidateRefFrames != nullptr) {
                (void)api_.nvEncInvalidateRefFrames(
                    encoder_, ltrSlots_[static_cast<size_t>(repairLtrSlot)].timestamp + 1ULL);
            }
            const uint32_t useMask = 1U << static_cast<uint32_t>(repairLtrSlot);
            if (codec_ == VideoCodec::H264) {
                pic.codecPicParams.h264PicParams.ltrUseFrames = 1U;
                pic.codecPicParams.h264PicParams.ltrUseFrameBitmap = useMask;
            } else {
                pic.codecPicParams.hevcPicParams.ltrUseFrames = 1U;
                pic.codecPicParams.hevcPicParams.ltrUseFrameBitmap = useMask;
            }
        }
        if (shouldMarkLtr && ltrSlotCount_ > 0U) {
            markedLtrThisFrame = true;
            markedSlotIdx = nextLtrSlot_ % ltrSlotCount_;
            if (codec_ == VideoCodec::H264) {
                pic.codecPicParams.h264PicParams.ltrMarkFrame = 1U;
                pic.codecPicParams.h264PicParams.ltrMarkFrameIdx = markedSlotIdx;
            } else {
                pic.codecPicParams.hevcPicParams.ltrMarkFrame = 1U;
                pic.codecPicParams.hevcPicParams.ltrMarkFrameIdx = markedSlotIdx;
            }
        }
    }
    ++frameIndex_;

    st = api_.nvEncEncodePicture(encoder_, &pic);
    const NVENCSTATUS unmapSt = api_.nvEncUnmapInputResource(encoder_, map.mappedResource);
    if (st != NV_ENC_SUCCESS) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(st);
        out.errorDetail = "NvEncEncodePicture failed (" + nvencStatusText(st) + ")";
        return out;
    }
    if (unmapSt != NV_ENC_SUCCESS) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(unmapSt);
        out.errorDetail = "NvEncUnmapInputResource failed (" + nvencStatusText(unmapSt) + ")";
        return out;
    }

    NV_ENC_LOCK_BITSTREAM lock;
    std::memset(&lock, 0, sizeof(lock));
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = bitstreamBuf_;
    st = api_.nvEncLockBitstream(encoder_, &lock);
    if (st != NV_ENC_SUCCESS) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(st);
        out.errorDetail = "NvEncLockBitstream failed (" + nvencStatusText(st) + ")";
        return out;
    }

    std::span<const uint8_t> raw;
    if (lock.bitstreamBufferPtr != nullptr && lock.bitstreamSizeInBytes > 0U) {
        raw = std::span<const uint8_t>(static_cast<const uint8_t*>(lock.bitstreamBufferPtr),
                                       lock.bitstreamSizeInBytes);
    }

    if (!raw.empty()) {
        const ColorProfile profile =
            hdr10_ ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
        const std::optional<Hdr10MasteringMetadata> meta =
            hdr10_ ? std::optional<Hdr10MasteringMetadata>(hdr10Metadata_) : std::nullopt;
        out.annexB = sanitizeWindowsAnnexB(codec_, raw, sanitizedBuf_, profile, meta);
        out.status = out.annexB.empty() ? WinEncodeStatus::Empty : WinEncodeStatus::Ok;
        needFirstKeyframe_ = false;
        if (markedLtrThisFrame && out.status == WinEncodeStatus::Ok) {
            ltrSlots_[markedSlotIdx] = {true, in.frame, picTimestamp};
            nextLtrSlot_ = (markedSlotIdx + 1U) % ltrSlotCount_;
            framesSinceLtrMark_ = 0U;
        } else if (ltrEnabled_) {
            ++framesSinceLtrMark_;
        }
    } else {
        out.status = WinEncodeStatus::Empty;
    }

    const NVENCSTATUS unlockSt = api_.nvEncUnlockBitstream(encoder_, bitstreamBuf_);
    if (unlockSt != NV_ENC_SUCCESS) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(unlockSt);
        out.errorDetail = "NvEncUnlockBitstream failed (" + nvencStatusText(unlockSt) + ")";
    }

    return out;
}

void NvencEncoder::shutdown() noexcept {
    unregisterSurface();
    if (encoder_ != nullptr) {
        if (bitstreamBuf_ != nullptr && api_.nvEncDestroyBitstreamBuffer != nullptr) {
            const NVENCSTATUS st = api_.nvEncDestroyBitstreamBuffer(encoder_, bitstreamBuf_);
            if (st != NV_ENC_SUCCESS) { bitstreamBuf_ = nullptr; }
        }
        bitstreamBuf_ = nullptr;
        if (api_.nvEncDestroyEncoder != nullptr) {
            const NVENCSTATUS st = api_.nvEncDestroyEncoder(encoder_);
            if (st != NV_ENC_SUCCESS) { encoder_ = nullptr; }
        }
        encoder_ = nullptr;
    }
    bitstreamBuf_ = nullptr;
    bitrateGate_.reset();
    device_.reset();
    nvencMod_.reset();
    std::memset(&api_, 0, sizeof(api_));
    supportsDynBitrate_ = false;
}

} // namespace satellite::screen::win

#endif
