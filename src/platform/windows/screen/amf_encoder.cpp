// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/amf_encoder.h"

#include "platform/windows/screen/win_bitstream.h"

#include <amf/components/ColorSpace.h>
#include <amf/components/ComponentCaps.h>
#include <amf/components/VideoEncoderHEVC.h>
#include <amf/components/VideoEncoderVCE.h>

#include <algorithm>
#include <cstring>

namespace satellite::screen::win {

namespace {

constexpr int64_t HUNDRED_NS_PER_SEC = 10'000'000LL;

std::string amfResultText(AMF_RESULT res) {
    return "AMF result " + std::to_string(static_cast<int>(res));
}

int64_t clampAmfBitrate(uint64_t bps) noexcept {
    constexpr uint64_t MIN_BPS = 100'000ULL;
    constexpr uint64_t MAX_BPS = 250'000'000ULL;
    return static_cast<int64_t>(std::clamp(bps, MIN_BPS, MAX_BPS));
}

int64_t computeAmfVbvBits(uint64_t bps, uint32_t fps, uint32_t maxFrameBytes) noexcept {
    const uint64_t clampedFps = std::max<uint64_t>(fps, 1ULL);
    const uint64_t oneFrameBits = std::max<uint64_t>(bps / clampedFps, 16'000ULL);
    const uint64_t maxFrameBits = static_cast<uint64_t>(maxFrameBytes) * 8ULL;
    const uint64_t chosen =
        maxFrameBits > 0ULL ? std::min(oneFrameBits, maxFrameBits) : oneFrameBits;
    return static_cast<int64_t>(std::min<uint64_t>(chosen, 250'000'000ULL));
}

bool loadAmfRuntime(UniqueModule& mod, amf::AMFFactory*& outFactory, amf_uint64& outVersion,
                    std::string& errorDetail, int64_t& errorCode, bool& driverTooOld) {
    driverTooOld = false;
    // Explicit 64-bit name: AMF's Factory.h checks _M_AMD64 which MinGW does not define.
    mod = loadSystem32Dll(L"amfrt64.dll");
    if (!mod) {
        errorCode = static_cast<int64_t>(GetLastError());
        errorDetail = "amfrt64.dll not present in System32";
        return false;
    }

    auto* queryVer = procAddress<AMFQueryVersion_Fn>(mod.get(), AMF_QUERY_VERSION_FUNCTION_NAME);
    auto* initFn = procAddress<AMFInit_Fn>(mod.get(), AMF_INIT_FUNCTION_NAME);
    if (queryVer == nullptr || initFn == nullptr) {
        errorCode = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        errorDetail = "amfrt64.dll is missing AMF entry points";
        return false;
    }

    outVersion = 0;
    const AMF_RESULT verRes = queryVer(&outVersion);
    if (verRes != AMF_OK) {
        errorCode = static_cast<int64_t>(verRes);
        errorDetail = "AMFQueryVersion failed (" + amfResultText(verRes) + ")";
        return false;
    }
    if (!isAmfVersionNewEnough(outVersion)) {
        driverTooOld = true;
        errorCode = static_cast<int64_t>(outVersion);
        errorDetail = "AMD graphics driver AMF runtime " + formatAmfVersion(outVersion) +
                      " is older than 1.4.24.0; update AMD Software";
        return false;
    }

    const amf_uint64 negotiateVer =
        std::min<amf_uint64>(outVersion, static_cast<amf_uint64>(AMF_FULL_VERSION));
    outFactory = nullptr;
    const AMF_RESULT initRes = initFn(negotiateVer, &outFactory);
    if (initRes != AMF_OK || outFactory == nullptr) {
        errorCode = static_cast<int64_t>(initRes);
        errorDetail = "AMFInit failed (" + amfResultText(initRes) + ")";
        return false;
    }
    return true;
}

bool probeAmfCodec(amf::AMFFactory* factory, amf::AMFContext* context, const wchar_t* compId,
                   VideoCodec codec, HostEncoder& outEnc) {
    amf::AMFComponentPtr comp;
    if (factory->CreateComponent(context, compId, &comp) != AMF_OK || comp == nullptr) {
        return false;
    }

    amf::AMFCapsPtr caps;
    if (comp->GetCaps(&caps) != AMF_OK || caps == nullptr) return false;
    const amf::AMF_ACCELERATION_TYPE accel = caps->GetAccelerationType();
    if (accel != amf::AMF_ACCEL_HARDWARE && accel != amf::AMF_ACCEL_GPU) return false;

    amf::AMFIOCapsPtr inCaps;
    amf_int32 minW = 0;
    amf_int32 maxW = 4096;
    amf_int32 minH = 0;
    amf_int32 maxH = 4096;
    bool supportsP010 = false;
    if (caps->GetInputCaps(&inCaps) == AMF_OK && inCaps != nullptr) {
        inCaps->GetWidthRange(&minW, &maxW);
        inCaps->GetHeightRange(&minH, &maxH);
        if (maxW <= 0) maxW = 4096;
        if (maxH <= 0) maxH = 4096;
        const amf_int32 numFormats = inCaps->GetNumOfFormats();
        for (amf_int32 fi = 0; fi < numFormats; ++fi) {
            amf::AMF_SURFACE_FORMAT fmt = amf::AMF_SURFACE_UNKNOWN;
            amf_bool native = false;
            if (inCaps->GetFormatAt(fi, &fmt, &native) == AMF_OK && fmt == amf::AMF_SURFACE_P010) {
                supportsP010 = true;
                break;
            }
        }
    }

    outEnc.codec = codec;
    outEnc.maxWidth = static_cast<uint32_t>(maxW);
    outEnc.maxHeight = static_cast<uint32_t>(maxH);
    outEnc.hdr10 = (codec == VideoCodec::Hevc) && supportsP010;
    return true;
}

} // namespace

WinEncoderProbeResult probeAmfEncoder(const WinAdapterInfo& adapter, ID3D11Device* device) {
    WinEncoderProbeResult out;
    out.backend = WinEncoderBackend::Amf;
    out.adapterLuidLow = adapter.luidLow;
    out.adapterLuidHigh = adapter.luidHigh;
    out.adapterName = adapter.name;

    if (device == nullptr) {
        out.status = WinProbeStatus::Failed;
        out.detail = "D3D11 device unavailable for AMF probe";
        return out;
    }

    UniqueModule mod;
    amf::AMFFactory* factory = nullptr;
    amf_uint64 version = 0;
    std::string detail;
    int64_t code = 0;
    bool driverTooOld = false;
    if (!loadAmfRuntime(mod, factory, version, detail, code, driverTooOld)) {
        out.status = driverTooOld ? WinProbeStatus::DriverTooOld
                                  : (mod ? WinProbeStatus::Failed : WinProbeStatus::NotPresent);
        out.detail = std::move(detail);
        out.code = code;
        return out;
    }
    out.runtimeVersion = formatAmfVersion(version);

    amf::AMFContextPtr ctx;
    const AMF_RESULT ctxRes = factory->CreateContext(&ctx);
    if (ctxRes != AMF_OK || ctx == nullptr) {
        out.status = WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(ctxRes);
        out.detail = "AMF CreateContext failed (" + amfResultText(ctxRes) + ")";
        return out;
    }

    const AMF_RESULT dxRes = ctx->InitDX11(device);
    if (dxRes != AMF_OK) {
        ctx->Terminate();
        out.status = WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(dxRes);
        out.detail = "AMF InitDX11 failed (" + amfResultText(dxRes) + ")";
        return out;
    }

    HostEncoder enc;
    if (probeAmfCodec(factory, ctx, AMFVideoEncoderVCE_AVC, VideoCodec::H264, enc)) {
        out.codecs[out.codecCount++] = enc;
    }
    if (out.codecCount < HostScreen::MAX_ENCODERS &&
        probeAmfCodec(factory, ctx, AMFVideoEncoder_HEVC, VideoCodec::Hevc, enc)) {
        out.codecs[out.codecCount++] = enc;
    }

    ctx->Terminate();
    if (out.codecCount == 0U) {
        out.status = WinProbeStatus::NoSupportedCodecs;
        out.detail = "AMD GPU exposes no H.264 or HEVC AMF hardware encoder";
        return out;
    }

    out.status = WinProbeStatus::Ready;
    return out;
}

bool AmfEncoder::initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                            int64_t& errorCode) {
    shutdown();
    if (cfg.device == nullptr || cfg.width == 0U || cfg.height == 0U) {
        errorDetail = "Invalid AMF configuration";
        errorCode = E_INVALIDARG;
        return false;
    }

    amf_uint64 version = 0;
    bool driverTooOld = false;
    if (!loadAmfRuntime(amfMod_, factory_, version, errorDetail, errorCode, driverTooOld)) {
        return false;
    }

    device_.reset(cfg.device);
    device_->AddRef();
    codec_ = cfg.codec;
    hdr10_ = cfg.hdr10 && (codec_ == VideoCodec::Hevc);
    hdr10Metadata_ = cfg.hdr10Metadata;
    width_ = cfg.width;
    height_ = cfg.height;
    fps_ = std::max<uint32_t>(cfg.fps, 1U);
    currentBitrate_ = static_cast<uint64_t>(clampAmfBitrate(cfg.bitsPerSecond));
    currentMaxBytes_ = cfg.maxFrameBytes;
    frameIndex_ = 0;
    ltrEnabled_ = false;
    nextLtrSlot_ = 0U;
    framesSinceLtrMark_ = 0U;
    ltrSlots_ = {};
    needFirstKeyframe_ = true;

    AMF_RESULT res = factory_->CreateContext(&context_);
    if (res != AMF_OK || context_ == nullptr) {
        errorCode = static_cast<int64_t>(res);
        errorDetail = "AMF CreateContext failed (" + amfResultText(res) + ")";
        shutdown();
        return false;
    }

    res = context_->InitDX11(device_.get());
    if (res != AMF_OK) {
        errorCode = static_cast<int64_t>(res);
        errorDetail = "AMF InitDX11 failed (" + amfResultText(res) + ")";
        shutdown();
        return false;
    }

    const wchar_t* compId =
        (codec_ == VideoCodec::Hevc) ? AMFVideoEncoder_HEVC : AMFVideoEncoderVCE_AVC;
    res = factory_->CreateComponent(context_, compId, &component_);
    if (res != AMF_OK || component_ == nullptr) {
        errorCode = static_cast<int64_t>(res);
        errorDetail = "AMF CreateComponent failed (" + amfResultText(res) + ")";
        shutdown();
        return false;
    }

    const int64_t bps = clampAmfBitrate(currentBitrate_);
    const int64_t vbvBits = computeAmfVbvBits(currentBitrate_, fps_, currentMaxBytes_);
    const AMFSize frameSize =
        AMFConstructSize(static_cast<amf_int32>(width_), static_cast<amf_int32>(height_));
    const AMFRate frameRate = AMFConstructRate(fps_, 1U);

    // Non-fatal optional properties are checked silently; core setup properties must hold.
    auto setProp = [this](const wchar_t* name, const auto& value) {
        const AMF_RESULT propRes = component_->SetProperty(name, value);
        return propRes == AMF_OK;
    };

    if (codec_ == VideoCodec::H264) {
        if (!setProp(AMF_VIDEO_ENCODER_USAGE,
                     static_cast<amf_int64>(AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY))) {
            setProp(AMF_VIDEO_ENCODER_USAGE,
                    static_cast<amf_int64>(AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY));
        }
        setProp(AMF_VIDEO_ENCODER_QUALITY_PRESET,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED));
        setProp(AMF_VIDEO_ENCODER_PROFILE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_PROFILE_HIGH));
        setProp(AMF_VIDEO_ENCODER_FRAMESIZE, frameSize);
        setProp(AMF_VIDEO_ENCODER_FRAMERATE, frameRate);
        setProp(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR));
        setProp(AMF_VIDEO_ENCODER_TARGET_BITRATE, bps);
        setProp(AMF_VIDEO_ENCODER_PEAK_BITRATE, bps);
        setProp(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbvBits);
        setProp(AMF_VIDEO_ENCODER_INITIAL_VBV_BUFFER_FULLNESS, static_cast<amf_int64>(64));
        setProp(AMF_VIDEO_ENCODER_ENFORCE_HRD, false);
        setProp(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
        setProp(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        setProp(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
        setProp(AMF_VIDEO_ENCODER_PRE_ANALYSIS_ENABLE, false);
        setProp(AMF_VIDEO_ENCODER_PREENCODE_ENABLE,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_PREENCODE_DISABLED));
        setProp(AMF_VIDEO_ENCODER_B_PIC_PATTERN, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_ADAPTIVE_MINIGOP, false);
        setProp(AMF_VIDEO_ENCODER_B_REFERENCE_ENABLE, false);
        if (cfg.enableLtr &&
            setProp(AMF_VIDEO_ENCODER_MAX_LTR_FRAMES, static_cast<amf_int64>(MAX_AMF_LTR_SLOTS))) {
            ltrEnabled_ = true;
            setProp(AMF_VIDEO_ENCODER_MAX_NUM_REFRAMES, static_cast<amf_int64>(4));
        } else {
            setProp(AMF_VIDEO_ENCODER_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
        }
        setProp(AMF_VIDEO_ENCODER_IDR_PERIOD, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_INTRA_PERIOD, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_SLICES_PER_FRAME, static_cast<amf_int64>(1));
        setProp(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, static_cast<amf_int64>(50));
        setProp(AMF_VIDEO_ENCODER_INPUT_FULL_RANGE_COLOR, false);
        setProp(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, false);
        setProp(AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE,
                static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        setProp(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE,
                static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        setProp(AMF_VIDEO_ENCODER_INPUT_COLOR_PRIMARIES,
                static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        setProp(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES,
                static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        setProp(AMF_VIDEO_ENCODER_INPUT_TRANSFER_CHARACTERISTIC,
                static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        setProp(AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC,
                static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        setProp(AMF_VIDEO_ENCODER_INPUT_MATRIX_COEFF,
                static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
        setProp(AMF_VIDEO_ENCODER_OUTPUT_MATRIX_COEFF,
                static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
    } else {
        if (!setProp(AMF_VIDEO_ENCODER_HEVC_USAGE,
                     static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY))) {
            setProp(AMF_VIDEO_ENCODER_HEVC_USAGE,
                    static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY));
        }
        setProp(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED));
        setProp(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                static_cast<amf_int64>(hdr10_ ? AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10
                                              : AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
        setProp(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH,
                static_cast<amf_int64>(hdr10_ ? AMF_COLOR_BIT_DEPTH_10 : AMF_COLOR_BIT_DEPTH_8));
        setProp(AMF_VIDEO_ENCODER_HEVC_TIER,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_TIER_MAIN));
        setProp(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, frameSize);
        setProp(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, frameRate);
        setProp(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR));
        setProp(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, bps);
        setProp(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, bps);
        setProp(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbvBits);
        setProp(AMF_VIDEO_ENCODER_HEVC_INITIAL_VBV_BUFFER_FULLNESS, static_cast<amf_int64>(64));
        setProp(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, false);
        setProp(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
        setProp(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        setProp(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
        setProp(AMF_VIDEO_ENCODER_HEVC_PRE_ANALYSIS_ENABLE, false);
        setProp(AMF_VIDEO_ENCODER_HEVC_PREENCODE_ENABLE, false);
        if (cfg.enableLtr && setProp(AMF_VIDEO_ENCODER_HEVC_MAX_LTR_FRAMES,
                                     static_cast<amf_int64>(MAX_AMF_LTR_SLOTS))) {
            ltrEnabled_ = true;
            setProp(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, static_cast<amf_int64>(4));
        } else {
            setProp(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
        }
        // Opportunistically enable SmartAccess Video dual-engine on RDNA4 APUs/GPUs (non-fatal).
        setProp(AMF_VIDEO_ENCODER_HEVC_ENABLE_SMART_ACCESS_VIDEO, true);
        setProp(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<amf_int64>(0));
        setProp(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED));
        setProp(AMF_VIDEO_ENCODER_HEVC_SLICES_PER_FRAME, static_cast<amf_int64>(1));
        setProp(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, static_cast<amf_int64>(50));
        setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_FULL_RANGE_COLOR, false);
        setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO));
        if (hdr10_) {
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE,
                    static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
                    static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020));
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES,
                    static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT2020));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
                    static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT2020));
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC,
                    static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                    static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084));
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_MATRIX_COEFF,
                    static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_2020_NCL));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_MATRIX_COEFF,
                    static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_2020_NCL));

            amf::AMFBufferPtr hdrBuf;
            if (context_->AllocBuffer(amf::AMF_MEMORY_HOST, sizeof(AMFHDRMetadata), &hdrBuf) ==
                    AMF_OK &&
                hdrBuf != nullptr) {
                auto* dst = static_cast<AMFHDRMetadata*>(hdrBuf->GetNative());
                if (dst != nullptr) {
                    dst->greenPrimary[0] = hdr10Metadata_.displayPrimariesX[0];
                    dst->greenPrimary[1] = hdr10Metadata_.displayPrimariesY[0];
                    dst->bluePrimary[0] = hdr10Metadata_.displayPrimariesX[1];
                    dst->bluePrimary[1] = hdr10Metadata_.displayPrimariesY[1];
                    dst->redPrimary[0] = hdr10Metadata_.displayPrimariesX[2];
                    dst->redPrimary[1] = hdr10Metadata_.displayPrimariesY[2];
                    dst->whitePoint[0] = hdr10Metadata_.whitePointX;
                    dst->whitePoint[1] = hdr10Metadata_.whitePointY;
                    dst->maxMasteringLuminance = hdr10Metadata_.maxMasteringLuminance;
                    dst->minMasteringLuminance = hdr10Metadata_.minMasteringLuminance;
                    dst->maxContentLightLevel = hdr10Metadata_.maxContentLightLevel;
                    dst->maxFrameAverageLightLevel = hdr10Metadata_.maxFrameAverageLightLevel;
                    setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_HDR_METADATA, hdrBuf);
                }
            }
        } else {
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE,
                    static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
                    static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES,
                    static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
                    static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC,
                    static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                    static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
            setProp(AMF_VIDEO_ENCODER_HEVC_INPUT_MATRIX_COEFF,
                    static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
            setProp(AMF_VIDEO_ENCODER_HEVC_OUTPUT_MATRIX_COEFF,
                    static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
        }
    }

    const amf::AMF_SURFACE_FORMAT surfFmt = hdr10_ ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
    res =
        component_->Init(surfFmt, static_cast<amf_int32>(width_), static_cast<amf_int32>(height_));
    if (res != AMF_OK) {
        errorCode = static_cast<int64_t>(res);
        errorDetail = "AMF encoder Init failed (" + amfResultText(res) + ")";
        shutdown();
        return false;
    }

    const size_t reserveBytes =
        std::max<size_t>(static_cast<size_t>(width_) * height_ * 2U, size_t{2} * 1024U * 1024U);
    sanitizedBuf_.reserve(reserveBytes);
    return true;
}

bool AmfEncoder::applyDynamicBitrate(uint64_t bitsPerSecond, uint32_t maxFrameBytes) {
    if (component_ == nullptr) return false;
    const int64_t clamped = clampAmfBitrate(bitsPerSecond);
    if (static_cast<uint64_t>(clamped) == currentBitrate_ && maxFrameBytes == currentMaxBytes_) {
        return true;
    }
    const int64_t vbvBits = computeAmfVbvBits(static_cast<uint64_t>(clamped), fps_, maxFrameBytes);
    AMF_RESULT r1 = AMF_OK;
    AMF_RESULT r2 = AMF_OK;
    AMF_RESULT r3 = AMF_OK;
    if (codec_ == VideoCodec::H264) {
        r1 = component_->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, clamped);
        r2 = component_->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, clamped);
        r3 = component_->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbvBits);
    } else {
        r1 = component_->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, clamped);
        r2 = component_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, clamped);
        r3 = component_->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbvBits);
    }
    if (r1 == AMF_OK && r2 == AMF_OK && r3 == AMF_OK) {
        currentBitrate_ = static_cast<uint64_t>(clamped);
        currentMaxBytes_ = maxFrameBytes;
        return true;
    }
    return false;
}

int AmfEncoder::findLtrSlotForFrame(uint32_t refFrame) const noexcept {
    if (!ltrEnabled_ || refFrame == 0U) return -1;
    for (size_t i = 0U; i < MAX_AMF_LTR_SLOTS; ++i) {
        if (ltrSlots_[i].valid && ltrSlots_[i].frame == refFrame) return static_cast<int>(i);
    }
    return -1;
}

WinEncodeOutput AmfEncoder::encode(const WinEncodeInput& in) {
    WinEncodeOutput out;
    if (component_ == nullptr || context_ == nullptr || in.nv12Texture == nullptr) {
        out.status = WinEncodeStatus::Failed;
        out.errorDetail = "AMF encoder not ready or missing GPU texture";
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

    if (!in.isAgain && in.bitsPerSecond > 0ULL) {
        const auto targetBps = static_cast<uint64_t>(clampAmfBitrate(in.bitsPerSecond));
        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
        if (bitrateGate_.shouldReconfigure(currentBitrate_, targetBps, nowUs)) {
            if (applyDynamicBitrate(targetBps, in.maxBytes)) {
                bitrateGate_.record(nowUs);
            } else {
                currentMaxBytes_ = in.maxBytes;
            }
        }
    }

    amf::AMFSurfacePtr surface;
    AMF_RESULT res = AMF_OK;
    if (lastSurface_ != nullptr && lastSurfaceTex_ == in.nv12Texture) {
        surface = lastSurface_;
    } else {
        res = context_->CreateSurfaceFromDX11Native(in.nv12Texture, &surface, nullptr);
        if (res != AMF_OK || surface == nullptr) {
            out.status = WinEncodeStatus::Failed;
            out.errorCode = static_cast<int64_t>(res);
            out.errorDetail = "AMF CreateSurfaceFromDX11Native failed (" + amfResultText(res) + ")";
            return out;
        }
        lastSurface_ = surface;
        lastSurfaceTex_ = in.nv12Texture;
    }

    const int64_t frameDur = HUNDRED_NS_PER_SEC / static_cast<int64_t>(fps_);
    surface->SetPts(static_cast<amf_pts>(frameIndex_) * frameDur);
    surface->SetDuration(frameDur);
    ++frameIndex_;

    const bool keyframe = in.forceKeyframe || needFirstKeyframe_;
    bool markedLtrThisFrame = false;
    uint32_t markedSlotIdx = 0U;

    if (keyframe) {
        ltrSlots_ = {};
        nextLtrSlot_ = 0U;
        framesSinceLtrMark_ = 0U;
        if (codec_ == VideoCodec::H264) {
            const AMF_RESULT p1 =
                surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                     static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR));
            const AMF_RESULT p2 = surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true);
            const AMF_RESULT p3 = surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true);
            if (p1 != AMF_OK || p2 != AMF_OK || p3 != AMF_OK) { needFirstKeyframe_ = true; }
        } else {
            const AMF_RESULT p1 = surface->SetProperty(
                AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR));
            const AMF_RESULT p2 = surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
            if (p1 != AMF_OK || p2 != AMF_OK) { needFirstKeyframe_ = true; }
        }
    } else {
        // Clear any IDR / header-insert properties carried over from a previous
        // keyframe that reused this cached AMFSurface wrapper.
        if (codec_ == VideoCodec::H264) {
            surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                 static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE));
            surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, false);
            surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, false);
        } else {
            surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                 static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_NONE));
            surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, false);
        }
    }

    if (ltrEnabled_) {
        const wchar_t* forceRefProp = (codec_ == VideoCodec::Hevc)
                                          ? AMF_VIDEO_ENCODER_HEVC_FORCE_LTR_REFERENCE_BITFIELD
                                          : AMF_VIDEO_ENCODER_FORCE_LTR_REFERENCE_BITFIELD;
        const wchar_t* markIdxProp = (codec_ == VideoCodec::Hevc)
                                         ? AMF_VIDEO_ENCODER_HEVC_MARK_CURRENT_WITH_LTR_INDEX
                                         : AMF_VIDEO_ENCODER_MARK_CURRENT_WITH_LTR_INDEX;
        if (repairLtrSlot >= 0) {
            surface->SetProperty(
                forceRefProp, static_cast<amf_int64>(1ULL << static_cast<uint32_t>(repairLtrSlot)));
        } else {
            surface->SetProperty(forceRefProp, static_cast<amf_int64>(0));
        }

        const bool shouldMark = !in.isAgain && in.frame != 0U &&
                                (keyframe || repairLtrSlot >= 0 || framesSinceLtrMark_ >= 8U);
        if (shouldMark) {
            markedLtrThisFrame = true;
            markedSlotIdx = nextLtrSlot_ % static_cast<uint32_t>(MAX_AMF_LTR_SLOTS);
            surface->SetProperty(markIdxProp, static_cast<amf_int64>(markedSlotIdx));
        } else {
            surface->SetProperty(markIdxProp, static_cast<amf_int64>(-1));
        }
    }

    constexpr int MAX_SUBMIT_RETRIES = 4;
    for (int attempt = 0; attempt < MAX_SUBMIT_RETRIES; ++attempt) {
        res = component_->SubmitInput(surface);
        if (res != AMF_INPUT_FULL) break;
        amf::AMFDataPtr stale;
        const AMF_RESULT drainRes = component_->QueryOutput(&stale);
        if (drainRes != AMF_OK && drainRes != AMF_REPEAT) break;
    }
    if (res != AMF_OK) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(res);
        out.errorDetail = "AMF SubmitInput failed (" + amfResultText(res) + ")";
        return out;
    }

    amf::AMFDataPtr data;
    constexpr int MAX_QUERY_POLLS = 10; // up to 10 * 50ms = 500ms bounded
    for (int poll = 0; poll < MAX_QUERY_POLLS; ++poll) {
        res = component_->QueryOutput(&data);
        if (res == AMF_OK && data != nullptr) break;
        if (res != AMF_REPEAT) break;
    }

    if (res != AMF_OK || data == nullptr) {
        if (res == AMF_REPEAT) {
            out.status = WinEncodeStatus::Empty;
            return out;
        }
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(res);
        out.errorDetail = "AMF QueryOutput failed (" + amfResultText(res) + ")";
        return out;
    }

    amf::AMFBufferPtr buffer(data);
    if (buffer == nullptr || buffer->GetNative() == nullptr || buffer->GetSize() == 0U) {
        out.status = WinEncodeStatus::Empty;
        return out;
    }

    const std::span<const uint8_t> raw(static_cast<const uint8_t*>(buffer->GetNative()),
                                       buffer->GetSize());
    const ColorProfile profile =
        hdr10_ ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> meta =
        hdr10_ ? std::optional<Hdr10MasteringMetadata>(hdr10Metadata_) : std::nullopt;
    out.annexB = sanitizeWindowsAnnexB(codec_, raw, sanitizedBuf_, profile, meta);
    if (out.annexB.empty()) {
        out.status = WinEncodeStatus::Empty;
    } else {
        out.status = WinEncodeStatus::Ok;
        needFirstKeyframe_ = false;
        if (markedLtrThisFrame) {
            ltrSlots_[markedSlotIdx] = {true, in.frame};
            nextLtrSlot_ = (markedSlotIdx + 1U) % static_cast<uint32_t>(MAX_AMF_LTR_SLOTS);
            framesSinceLtrMark_ = 0U;
        } else if (ltrEnabled_) {
            ++framesSinceLtrMark_;
        }
    }
    return out;
}

void AmfEncoder::shutdown() noexcept {
    lastSurface_ = nullptr;
    lastSurfaceTex_ = nullptr;
    bitrateGate_.reset();
    if (component_ != nullptr) {
        const AMF_RESULT st = component_->Terminate();
        if (st != AMF_OK) { component_ = nullptr; }
        component_ = nullptr;
    }
    if (context_ != nullptr) {
        const AMF_RESULT st = context_->Terminate();
        if (st != AMF_OK) { context_ = nullptr; }
        context_ = nullptr;
    }
    factory_ = nullptr;
    device_.reset();
    amfMod_.reset();
}

} // namespace satellite::screen::win

#endif
