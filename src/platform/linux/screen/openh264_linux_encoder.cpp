// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/openh264_linux_encoder.h"

#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/linux_bitstream.h"
#include "platform/linux/screen/linux_pixel_convert.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

// ---- Official Cisco OpenH264 2.x C ABI (BSD-2-Clause, wels/codec_api.h) -----
constexpr std::array<const char*, 4> OPENH264_SONAMES = {
    "libopenh264.so.7",
    "libopenh264.so.6",
    "libopenh264.so.5",
    "libopenh264.so",
};

constexpr int VIDEO_FORMAT_I420 = 23;
constexpr int SCREEN_CONTENT_REAL_TIME = 1;
constexpr int RC_BITRATE_MODE = 1;
constexpr int WELS_LOG_QUIET = 0;
constexpr int SPATIAL_LAYER_ALL = 4;

// ENCODER_OPTION values verified against Cisco OpenH264 wels/codec_app_def.h.
constexpr int ENCODER_OPTION_IDR_INTERVAL = 1;
constexpr int ENCODER_OPTION_BITRATE = 5;
constexpr int ENCODER_OPTION_MAX_BITRATE = 6;
constexpr int ENCODER_OPTION_RC_FRAME_SKIP = 9;
constexpr int ENCODER_OPTION_ENABLE_PREFIX_NAL_ADDING = 21;
constexpr int ENCODER_OPTION_TRACE_LEVEL = 25;

constexpr int VIDEO_FRAME_TYPE_SKIP = 4;

struct SEncParamBase {
    int iUsageType;
    int iPicWidth;
    int iPicHeight;
    int iTargetBitrate;
    int iRCMode;
    float fMaxFrameRate;
};

struct SBitrateInfo {
    int iLayer;
    int iBitrate;
};

struct SSourcePicture {
    int iColorFormat;
    int iStride[4];
    unsigned char* pData[4];
    int iPicWidth;
    int iPicHeight;
    long long uiTimeStamp;
};

struct SLayerBSInfo {
    unsigned char uiTemporalId;
    unsigned char uiSpatialId;
    unsigned char uiQualityId;
    int eFrameType;
    unsigned char uiLayerType;
    int iSubSeqId;
    int iNalCount;
    int* pNalLengthInByte;
    unsigned char* pBsBuf;
};

struct SFrameBSInfo {
    int iLayerNum;
    SLayerBSInfo sLayerInfo[128];
    int eFrameType;
    int iFrameSizeInBytes;
    long long uiTimeStamp;
};

// Matches the C++ ISVCEncoder vtable layout in Cisco's wels/codec_api.h.
struct ISVCEncoder;
struct ISVCEncoderVtbl {
    int (*initialize)(ISVCEncoder*, const SEncParamBase*);
    int (*initializeExt)(ISVCEncoder*, void*);
    int (*getDefaultParams)(ISVCEncoder*, void*);
    int (*uninitialize)(ISVCEncoder*);
    int (*encodeFrame)(ISVCEncoder*, const SSourcePicture*, SFrameBSInfo*);
    int (*encodeParameterSets)(ISVCEncoder*, SFrameBSInfo*);
    int (*forceIntraFrame)(ISVCEncoder*, bool, int);
    int (*setOption)(ISVCEncoder*, int, void*);
    int (*getOption)(ISVCEncoder*, int, void*);
};

struct ISVCEncoder {
    const ISVCEncoderVtbl* vtbl;
};

struct OpenH264Api {
    using CreateFn = int (*)(ISVCEncoder**);
    using DestroyFn = void (*)(ISVCEncoder*);

    CreateFn create = nullptr;
    DestroyFn destroy = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        if (!lib.openFirst(OPENH264_SONAMES)) return false;
        if (!lib.load("WelsCreateSVCEncoder", create) ||
            !lib.load("WelsDestroySVCEncoder", destroy)) {
            lib.close();
            return false;
        }
        return true;
    }
};

} // namespace

bool probeOpenH264Linux() noexcept {
    OpenH264Api api;
    return api.load();
}

struct OpenH264LinuxEncoder::Impl {
    OpenH264Api api;
    ISVCEncoder* enc = nullptr;
    PictureStart params;
    int currentBps = 0;
    long long timestampMs = 0;
    bool hasPrevFrame = false;

    std::vector<uint8_t> planeY;
    std::vector<uint8_t> planeU;
    std::vector<uint8_t> planeV;
    std::vector<uint8_t> rawBuf;
    std::vector<uint8_t> outputBuf;

    void cleanup() noexcept {
        if (enc != nullptr && api.lib.isOpen()) {
            if (enc->vtbl != nullptr && enc->vtbl->uninitialize != nullptr) {
                enc->vtbl->uninitialize(enc);
            }
            api.destroy(enc);
        }
        enc = nullptr;
    }
};

OpenH264LinuxEncoder::OpenH264LinuxEncoder() = default;
OpenH264LinuxEncoder::~OpenH264LinuxEncoder() { OpenH264LinuxEncoder::stop(); }

PictureStartResult OpenH264LinuxEncoder::start(const PictureStart& what, uint32_t /*srcWidth*/,
                                               uint32_t /*srcHeight*/) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Encode;

    if (what.video.codec != VideoCodec::H264) {
        res.reason = PictureReason::NoEncoder;
        res.detail = "OpenH264 supports H.264 only.";
        return res;
    }

    auto st = std::make_unique<Impl>();
    if (!st->api.load()) {
        res.reason = PictureReason::NoEncoder;
        res.detail = "libopenh264.so could not be loaded.";
        return res;
    }
    const int createRc = st->api.create(&st->enc);
    if (createRc != 0 || st->enc == nullptr || st->enc->vtbl == nullptr) {
        st->cleanup();
        res.detail = "WelsCreateSVCEncoder failed.";
        res.code = createRc;
        return res;
    }

    int logLevel = WELS_LOG_QUIET;
    st->enc->vtbl->setOption(st->enc, ENCODER_OPTION_TRACE_LEVEL, &logLevel);

    const uint32_t w = what.video.width;
    const uint32_t h = what.video.height;
    const uint32_t fps = std::max(what.video.fps, 1U);
    const auto bps =
        static_cast<int>(std::clamp<uint64_t>(what.bitsPerSecond, 500'000ULL, 50'000'000ULL));

    SEncParamBase base{};
    base.iUsageType = SCREEN_CONTENT_REAL_TIME;
    base.iPicWidth = static_cast<int>(w);
    base.iPicHeight = static_cast<int>(h);
    base.iTargetBitrate = bps;
    base.iRCMode = RC_BITRATE_MODE;
    base.fMaxFrameRate = static_cast<float>(fps);

    const int initRc = st->enc->vtbl->initialize(st->enc, &base);
    if (initRc != 0) {
        st->cleanup();
        res.detail = "OpenH264 Initialize failed.";
        res.code = initRc;
        return res;
    }

    bool frameSkip = false;
    st->enc->vtbl->setOption(st->enc, ENCODER_OPTION_RC_FRAME_SKIP, &frameSkip);
    uint32_t idrInterval = 0; // infinite GOP; keyframes only when ordered
    st->enc->vtbl->setOption(st->enc, ENCODER_OPTION_IDR_INTERVAL, &idrInterval);
    bool prefixNal = false;
    st->enc->vtbl->setOption(st->enc, ENCODER_OPTION_ENABLE_PREFIX_NAL_ADDING, &prefixNal);
    SBitrateInfo maxBr{SPATIAL_LAYER_ALL, bps};
    st->enc->vtbl->setOption(st->enc, ENCODER_OPTION_MAX_BITRATE, &maxBr);

    st->params = what;
    st->currentBps = bps;
    st->planeY.resize(size_t{w} * h, 16U);
    st->planeU.resize(size_t{w / 2U} * (h / 2U), 128U);
    st->planeV.resize(size_t{w / 2U} * (h / 2U), 128U);
    st->rawBuf.reserve(std::min<uint32_t>(what.maxFrameBytes, 1024U * 1024U));
    st->outputBuf.reserve(std::min<uint32_t>(what.maxFrameBytes, 1024U * 1024U));

    impl_ = std::move(st);
    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

LinuxEncodeResult OpenH264LinuxEncoder::encode(const LinuxEncodeRequest& req) {
    LinuxEncodeResult out;
    if (!impl_ || impl_->enc == nullptr) return out;

    if (req.order.bitsPerSecond > 0) reconfigureBitrate(req.order.bitsPerSecond);

    const uint32_t w = impl_->params.video.width;
    const uint32_t h = impl_->params.video.height;

    // On `Again`, keep the previous planar I420 frame untouched so pixel diff is
    // zero and OpenH264 emits a tiny all-skip P-frame (a few dozen bytes).
    if (!req.stillAgain || !impl_->hasPrevFrame) {
        if (req.frame.data == nullptr) {
            out.status = LinuxEncodeStatus::Failed;
            return out;
        }
        const PixelSource ps{req.frame.data,   req.frame.dataSize, req.frame.width,
                             req.frame.height, req.frame.stride,   req.frame.drmFormat};
        const I420Dest dst{impl_->planeY.data(),
                           w,
                           impl_->planeU.data(),
                           w / 2U,
                           impl_->planeV.data(),
                           w / 2U,
                           w,
                           h};
        if (!convertToI420Bt709(ps, dst)) {
            out.status = LinuxEncodeStatus::Failed;
            return out;
        }
        impl_->hasPrevFrame = true;
    }

    if (req.keyframe) { impl_->enc->vtbl->forceIntraFrame(impl_->enc, true, -1); }

    SSourcePicture src{};
    src.iColorFormat = VIDEO_FORMAT_I420;
    src.iPicWidth = static_cast<int>(w);
    src.iPicHeight = static_cast<int>(h);
    src.iStride[0] = static_cast<int>(w);
    src.iStride[1] = static_cast<int>(w / 2U);
    src.iStride[2] = static_cast<int>(w / 2U);
    src.pData[0] = impl_->planeY.data();
    src.pData[1] = impl_->planeU.data();
    src.pData[2] = impl_->planeV.data();
    src.uiTimeStamp = impl_->timestampMs;
    impl_->timestampMs += static_cast<long long>(1000U / std::max(impl_->params.video.fps, 1U));

    SFrameBSInfo bs{};
    const int rc = impl_->enc->vtbl->encodeFrame(impl_->enc, &src, &bs);
    if (rc != 0) {
        out.status = LinuxEncodeStatus::Failed;
        out.code = rc;
        return out;
    }
    if (bs.eFrameType == VIDEO_FRAME_TYPE_SKIP || bs.iFrameSizeInBytes <= 0) {
        out.status = LinuxEncodeStatus::LeftOut;
        return out;
    }

    impl_->rawBuf.clear();
    for (int layer = 0; layer < bs.iLayerNum; layer++) {
        const SLayerBSInfo& info = bs.sLayerInfo[layer];
        if (info.pBsBuf == nullptr || info.pNalLengthInByte == nullptr) continue;
        size_t layerBytes = 0;
        for (int n = 0; n < info.iNalCount; n++) {
            if (info.pNalLengthInByte[n] > 0) {
                layerBytes += static_cast<size_t>(info.pNalLengthInByte[n]);
            }
        }
        impl_->rawBuf.insert(impl_->rawBuf.end(), info.pBsBuf, info.pBsBuf + layerBytes);
    }
    if (impl_->rawBuf.empty()) {
        out.status = LinuxEncodeStatus::LeftOut;
        return out;
    }

    sanitizeAnnexB(VideoCodec::H264, impl_->rawBuf, impl_->outputBuf);
    out.status = LinuxEncodeStatus::Ok;
    out.annexB = impl_->outputBuf;
    return out;
}

bool OpenH264LinuxEncoder::reconfigureBitrate(uint64_t bitsPerSecond) {
    if (!impl_ || impl_->enc == nullptr) return false;
    const auto bps =
        static_cast<int>(std::clamp<uint64_t>(bitsPerSecond, 500'000ULL, 50'000'000ULL));
    if (bps == impl_->currentBps) return true;
    impl_->currentBps = bps;
    SBitrateInfo target{SPATIAL_LAYER_ALL, bps};
    SBitrateInfo maxBr{SPATIAL_LAYER_ALL, bps};
    const int r1 = impl_->enc->vtbl->setOption(impl_->enc, ENCODER_OPTION_BITRATE, &target);
    const int r2 = impl_->enc->vtbl->setOption(impl_->enc, ENCODER_OPTION_MAX_BITRATE, &maxBr);
    return r1 == 0 && r2 == 0;
}

void OpenH264LinuxEncoder::stop() {
    if (!impl_) return;
    impl_->cleanup();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
