// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/bitrate_reconfig.h"
#include "platform/linux/screen/nvenc_linux_encoder.h"

#include "core/screen/bitstream_vui.h"
#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/dmabuf_fence.h"
#include "platform/linux/screen/linux_bitstream.h"
#include "platform/linux/screen/linux_pixel_convert.h"

#include <nvenc/nvEncodeAPI.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

// Compile-time ABI verification against the vendored MIT nvEncodeAPI.h header.
static_assert((NV_ENC_CONFIG_VER & (1U << 31U)) != 0U, "NV_ENC_CONFIG_VER must set bit 31");
static_assert((NV_ENC_PRESET_CONFIG_VER & (1U << 31U)) != 0U,
              "NV_ENC_PRESET_CONFIG_VER must set bit 31");
static_assert((NV_ENC_INITIALIZE_PARAMS_VER & (1U << 31U)) != 0U,
              "NV_ENC_INITIALIZE_PARAMS_VER must set bit 31");
static_assert((NV_ENC_PIC_PARAMS_VER & (1U << 31U)) != 0U, "NV_ENC_PIC_PARAMS_VER must set bit 31");
static_assert((NV_ENC_RECONFIGURE_PARAMS_VER & (1U << 31U)) != 0U,
              "NV_ENC_RECONFIGURE_PARAMS_VER must set bit 31");
static_assert(NV_ENC_PIC_FLAG_FORCEIDR == 0x2U, "NV_ENC_PIC_FLAG_FORCEIDR must be 0x2");
static_assert(sizeof(NV_ENC_CONFIG) >= 3584U, "NV_ENC_CONFIG layout mismatch");
static_assert(sizeof(NV_ENC_PRESET_CONFIG) >= 5128U, "NV_ENC_PRESET_CONFIG layout mismatch");
static_assert(sizeof(NV_ENC_LOCK_BITSTREAM) >= 1544U, "NV_ENC_LOCK_BITSTREAM layout mismatch");
static_assert(sizeof(NV_ENC_PIC_PARAMS) >= 3344U, "NV_ENC_PIC_PARAMS layout mismatch");
#if defined(__LP64__)
static_assert(offsetof(NV_ENC_INITIALIZE_PARAMS, tuningInfo) == 136U,
              "NV_ENC_INITIALIZE_PARAMS::tuningInfo offset mismatch on LP64");
#endif

// ---- Minimal CUDA Driver API ABI --------------------------------------------
using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUdeviceptr = uint64_t;
using CUexternalMemory = void*;

constexpr CUresult CUDA_SUCCESS = 0;
constexpr int CU_MEMORYTYPE_HOST = 1;
constexpr int CU_MEMORYTYPE_DEVICE = 2;
constexpr int CU_EXT_MEM_HANDLE_OPAQUE_FD = 1;

struct CUDA_MEMCPY2D {
    size_t srcXInBytes;
    size_t srcY;
    int srcMemoryType;
    const void* srcHost;
    CUdeviceptr srcDevice;
    void* srcArray;
    size_t srcPitch;
    size_t dstXInBytes;
    size_t dstY;
    int dstMemoryType;
    void* dstHost;
    CUdeviceptr dstDevice;
    void* dstArray;
    size_t dstPitch;
    size_t widthInBytes;
    size_t height;
};

struct CUDA_EXTERNAL_MEMORY_HANDLE_DESC {
    int type;
    union {
        int fd;
        uint64_t pad[2];
    } handle;
    uint64_t size;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CUDA_EXTERNAL_MEMORY_BUFFER_DESC {
    uint64_t offset;
    uint64_t size;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CudaApi {
    using InitFn = CUresult (*)(unsigned int);
    using DeviceGetCountFn = CUresult (*)(int*);
    using DeviceGetFn = CUresult (*)(CUdevice*, int);
    using DeviceGetNameFn = CUresult (*)(char*, int, CUdevice);
    using CtxCreateFn = CUresult (*)(CUcontext*, unsigned int, CUdevice);
    using CtxDestroyFn = CUresult (*)(CUcontext);
    using CtxPushCurrentFn = CUresult (*)(CUcontext);
    using CtxPopCurrentFn = CUresult (*)(CUcontext*);
    using MemAllocPitchFn = CUresult (*)(CUdeviceptr*, size_t*, size_t, size_t, unsigned int);
    using MemFreeFn = CUresult (*)(CUdeviceptr);
    using Memcpy2DFn = CUresult (*)(const CUDA_MEMCPY2D*);
    using ImportExtMemFn = CUresult (*)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*);
    using ExtMemGetBufFn = CUresult (*)(CUdeviceptr*, CUexternalMemory,
                                        const CUDA_EXTERNAL_MEMORY_BUFFER_DESC*);
    using DestroyExtMemFn = CUresult (*)(CUexternalMemory);

    InitFn init = nullptr;
    DeviceGetCountFn deviceGetCount = nullptr;
    DeviceGetFn deviceGet = nullptr;
    DeviceGetNameFn deviceGetName = nullptr;
    CtxCreateFn ctxCreate = nullptr;
    CtxDestroyFn ctxDestroy = nullptr;
    CtxPushCurrentFn ctxPushCurrent = nullptr;
    CtxPopCurrentFn ctxPopCurrent = nullptr;
    MemAllocPitchFn memAllocPitch = nullptr;
    MemFreeFn memFree = nullptr;
    Memcpy2DFn memcpy2D = nullptr;
    ImportExtMemFn importExtMem = nullptr;
    ExtMemGetBufFn extMemGetBuf = nullptr;
    DestroyExtMemFn destroyExtMem = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libcuda.so.1", "libcuda.so"};
        // Keep libcuda.so pinned (RTLD_NODELETE) because cuInit(0) spawns
        // persistent NVIDIA driver threads and global teardown hooks.
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        const bool ok =
            lib.load("cuInit", init) && lib.load("cuDeviceGetCount", deviceGetCount) &&
            lib.load("cuDeviceGet", deviceGet) && lib.load("cuDeviceGetName", deviceGetName) &&
            lib.load("cuCtxCreate_v2", ctxCreate) && lib.load("cuCtxDestroy_v2", ctxDestroy) &&
            lib.load("cuCtxPushCurrent_v2", ctxPushCurrent) &&
            lib.load("cuCtxPopCurrent_v2", ctxPopCurrent) &&
            lib.load("cuMemAllocPitch_v2", memAllocPitch) && lib.load("cuMemFree_v2", memFree) &&
            lib.load("cuMemcpy2D_v2", memcpy2D);
        if (!ok) {
            lib.close();
            return false;
        }
        importExtMem = lib.loadOptional<ImportExtMemFn>("cuImportExternalMemory");
        extMemGetBuf = lib.loadOptional<ExtMemGetBufFn>("cuExternalMemoryGetMappedBuffer");
        destroyExtMem = lib.loadOptional<DestroyExtMemFn>("cuDestroyExternalMemory");
        return true;
    }
};

bool guidEquals(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

uint32_t clampBitrate32(uint64_t bps) noexcept {
    constexpr uint64_t MIN_BPS = 500'000ULL;
    constexpr uint64_t MAX_BPS = 100'000'000ULL;
    return static_cast<uint32_t>(std::clamp(bps, MIN_BPS, MAX_BPS));
}

uint32_t computeVbvBits(uint64_t bps, uint32_t fps, uint32_t maxFrameBytes) noexcept {
    const uint64_t safeFps = std::max<uint64_t>(fps, 1ULL);
    const uint64_t oneFrameBits = std::max<uint64_t>(bps / safeFps, 32768ULL);
    const uint64_t maxFrameBits = uint64_t{maxFrameBytes} * 8ULL;
    const uint64_t chosen =
        maxFrameBits > 0ULL ? std::min(oneFrameBits, maxFrameBits) : oneFrameBits;
    return static_cast<uint32_t>(
        std::min<uint64_t>(chosen, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
}

// NVENC AV1 codec GUID (NVENC 12.0+ Ada/Blackwell) for capability probing.
constexpr GUID NV_ENC_CODEC_AV1_GUID_LOCAL = {
    0x0a352289U, 0x0aa7U, 0x4759U, {0x86U, 0x2dU, 0x5dU, 0x15U, 0xcdU, 0x16U, 0xd2U, 0x54U}};
constexpr uint32_t NVENC_LINUX_MAX_LTR_SLOTS = 3U;
constexpr uint32_t NVENC_LINUX_LTR_MARK_INTERVAL = 10U;
constexpr uint32_t NVENC_LINUX_LTR_MAX_REF_DISTANCE = 32U;

struct NvencApi {
    using GetMaxVerFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);
    using CreateInstFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

    GetMaxVerFn getMaxVer = nullptr;
    CreateInstFn createInstance = nullptr;
    uint32_t maxDriverVer = 0U;
    NV_ENCODE_API_FUNCTION_LIST fns{};
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libnvidia-encode.so.1",
                                                      "libnvidia-encode.so"};
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        if (!lib.load("NvEncodeAPIGetMaxSupportedVersion", getMaxVer) ||
            !lib.load("NvEncodeAPICreateInstance", createInstance)) {
            lib.close();
            return false;
        }
        uint32_t driverVer = 0;
        if (getMaxVer(&driverVer) != NV_ENC_SUCCESS) {
            lib.close();
            return false;
        }
        maxDriverVer = driverVer;
        const uint32_t major = driverVer >> 4U;
        const uint32_t minor = driverVer & 0xFU;
        if (major < NVENCAPI_MAJOR_VERSION ||
            (major == NVENCAPI_MAJOR_VERSION && minor < NVENCAPI_MINOR_VERSION)) {
            lib.close();
            return false;
        }
        std::memset(&fns, 0, sizeof(fns));
        fns.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        if (createInstance(&fns) != NV_ENC_SUCCESS || fns.nvEncOpenEncodeSessionEx == nullptr ||
            fns.nvEncDestroyEncoder == nullptr) {
            lib.close();
            return false;
        }
        return true;
    }
};

} // namespace

NvencProbeInfo probeNvencLinux() {
    NvencProbeInfo info;
    CudaApi cuda;
    NvencApi nv;
    if (!cuda.load() || !nv.load()) return info;
    if (cuda.init(0) != CUDA_SUCCESS) return info;

    int count = 0;
    if (cuda.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0) return info;
    CUdevice dev = 0;
    if (cuda.deviceGet(&dev, 0) != CUDA_SUCCESS) return info;
    char nameBuf[128]{};
    if (cuda.deviceGetName(nameBuf, static_cast<int>(sizeof(nameBuf)), dev) == CUDA_SUCCESS) {
        info.gpuName = nameBuf;
    }

    CUcontext ctx = nullptr;
    if (cuda.ctxCreate(&ctx, 0, dev) != CUDA_SUCCESS || ctx == nullptr) return info;

    void* enc = nullptr;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    openParams.device = ctx;
    openParams.apiVersion = NVENCAPI_VERSION;
    if (nv.fns.nvEncOpenEncodeSessionEx(&openParams, &enc) == NV_ENC_SUCCESS && enc != nullptr) {
        uint32_t guidCount = 0;
        bool hasAv1 = false;
        if (nv.fns.nvEncGetEncodeGUIDCount(enc, &guidCount) == NV_ENC_SUCCESS && guidCount > 0U &&
            guidCount <= 64U) {
            std::vector<GUID> guids(guidCount);
            uint32_t got = 0;
            if (nv.fns.nvEncGetEncodeGUIDs(enc, guids.data(), guidCount, &got) == NV_ENC_SUCCESS) {
                for (uint32_t i = 0; i < got; i++) {
                    if (guidEquals(guids[i], NV_ENC_CODEC_H264_GUID)) info.supportsH264 = true;
                    if (guidEquals(guids[i], NV_ENC_CODEC_HEVC_GUID)) info.supportsHevc = true;
                    if (guidEquals(guids[i], NV_ENC_CODEC_AV1_GUID_LOCAL)) hasAv1 = true;
                }
            }
        }
        if (info.supportsH264 || info.supportsHevc) {
            const GUID queryGuid =
                info.supportsHevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
            NV_ENC_CAPS_PARAM cap{};
            cap.version = NV_ENC_CAPS_PARAM_VER;
            int val = 0;
            cap.capsToQuery = NV_ENC_CAPS_WIDTH_MAX;
            if (nv.fns.nvEncGetEncodeCaps(enc, queryGuid, &cap, &val) == NV_ENC_SUCCESS &&
                val > 0) {
                info.maxWidth = static_cast<uint32_t>(val);
            }
            cap.capsToQuery = NV_ENC_CAPS_HEIGHT_MAX;
            if (nv.fns.nvEncGetEncodeCaps(enc, queryGuid, &cap, &val) == NV_ENC_SUCCESS &&
                val > 0) {
                info.maxHeight = static_cast<uint32_t>(val);
            }
            if (info.supportsHevc) {
                val = 0;
                cap.capsToQuery = NV_ENC_CAPS_SUPPORT_10BIT_ENCODE;
                if (nv.fns.nvEncGetEncodeCaps(enc, NV_ENC_CODEC_HEVC_GUID, &cap, &val) ==
                        NV_ENC_SUCCESS &&
                    val != 0) {
                    info.supportsHevcMain10 = true;
                }
            }
            if (hasAv1) {
                val = 0;
                cap.capsToQuery = NV_ENC_CAPS_SUPPORT_10BIT_ENCODE;
                if (nv.fns.nvEncGetEncodeCaps(enc, NV_ENC_CODEC_AV1_GUID_LOCAL, &cap, &val) ==
                        NV_ENC_SUCCESS &&
                    val != 0) {
                    info.supportsAv1_10Bit = true;
                }
            }
            val = 0;
            cap.capsToQuery = NV_ENC_CAPS_NUM_MAX_LTR_FRAMES;
            if (nv.fns.nvEncGetEncodeCaps(enc, queryGuid, &cap, &val) == NV_ENC_SUCCESS &&
                val > 0) {
                info.maxLtrFrames = static_cast<uint32_t>(val);
            }
            info.available = true;
        }
        nv.fns.nvEncDestroyEncoder(enc);
    }
    cuda.ctxDestroy(ctx);
    return info;
}

struct NvencLinuxEncoder::Impl {
    CudaApi cuda;
    NvencApi nv;
    CUcontext ctx = nullptr;
    void* encoder = nullptr;
    CUdeviceptr devNv12 = 0;
    size_t devPitch = 0;
    NV_ENC_REGISTERED_PTR regResource = nullptr;
    NV_ENC_OUTPUT_PTR bitstreamBuf = nullptr;

    struct LtrSlot {
        bool valid = false;
        uint32_t streamFrame = 0U;
        uint64_t timestamp = 0ULL;
    };

    PictureStart params;
    NV_ENC_INITIALIZE_PARAMS initParams;
    NV_ENC_CONFIG encConfig;
    bool hdr10 = false;
    bool ltrEnabled = false;
    uint32_t ltrSlotCount = 0U;
    uint32_t nextLtrSlot = 0U;
    uint32_t framesSinceLtrMark = 0U;
    std::array<LtrSlot, NVENC_LINUX_MAX_LTR_SLOTS> ltrSlots{};
    uint32_t frameIdx = 0;
    bool hasUploadedFrame = false;
    BitrateReconfigGate bitrateGate;

    std::vector<uint8_t> stagingNv12;
    std::vector<uint16_t> stagingP010;
    std::vector<uint8_t> outputBuf;

    Impl() noexcept {
        std::memset(&initParams, 0, sizeof(initParams));
        std::memset(&encConfig, 0, sizeof(encConfig));
    }

    bool reconfigureBitrateCurrentCtx(uint64_t bitsPerSecond) {
        if (encoder == nullptr || nv.fns.nvEncReconfigureEncoder == nullptr) return false;
        const uint32_t bps = clampBitrate32(bitsPerSecond);
        const uint32_t fps = std::max(params.video.fps, 1U);
        const uint32_t vbvBits = computeVbvBits(bps, fps, params.maxFrameBytes);
        encConfig.rcParams.averageBitRate = bps;
        encConfig.rcParams.maxBitRate = bps;
        encConfig.rcParams.vbvBufferSize = vbvBits;
        encConfig.rcParams.vbvInitialDelay = vbvBits;

        NV_ENC_RECONFIGURE_PARAMS rec{};
        rec.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        rec.reInitEncodeParams = initParams;
        rec.reInitEncodeParams.encodeConfig = &encConfig;
        rec.resetEncoder = 0;
        rec.forceIDR = 0;
        return nv.fns.nvEncReconfigureEncoder(encoder, &rec) == NV_ENC_SUCCESS;
    }

    void cleanup() noexcept {
        if (ctx != nullptr && cuda.lib.isOpen()) {
            cuda.ctxPushCurrent(ctx);
            if (encoder != nullptr && nv.lib.isOpen()) {
                if (regResource != nullptr) nv.fns.nvEncUnregisterResource(encoder, regResource);
                if (bitstreamBuf != nullptr) {
                    nv.fns.nvEncDestroyBitstreamBuffer(encoder, bitstreamBuf);
                }
                nv.fns.nvEncDestroyEncoder(encoder);
            }
            if (devNv12 != 0) cuda.memFree(devNv12);
            CUcontext popped = nullptr;
            cuda.ctxPopCurrent(&popped);
            cuda.ctxDestroy(ctx);
        }
        ctx = nullptr;
        encoder = nullptr;
        devNv12 = 0;
        regResource = nullptr;
        bitstreamBuf = nullptr;
    }
};

NvencLinuxEncoder::NvencLinuxEncoder() = default;
NvencLinuxEncoder::~NvencLinuxEncoder() { NvencLinuxEncoder::stop(); }

PictureStartResult NvencLinuxEncoder::start(const PictureStart& what, uint32_t /*srcWidth*/,
                                            uint32_t /*srcHeight*/) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Encode;

    auto st = std::make_unique<Impl>();
    if (!st->cuda.load() || !st->nv.load()) {
        res.detail = "libcuda.so.1 / libnvidia-encode.so.1 unavailable.";
        return res;
    }
    if (st->cuda.init(0) != CUDA_SUCCESS) {
        res.detail = "cuInit failed.";
        return res;
    }
    CUdevice dev = 0;
    if (st->cuda.deviceGet(&dev, 0) != CUDA_SUCCESS ||
        st->cuda.ctxCreate(&st->ctx, 0, dev) != CUDA_SUCCESS) {
        res.detail = "Failed to create CUDA context.";
        return res;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    openParams.device = st->ctx;
    openParams.apiVersion = NVENCAPI_VERSION;
    const NVENCSTATUS openSt = st->nv.fns.nvEncOpenEncodeSessionEx(&openParams, &st->encoder);
    if (openSt != NV_ENC_SUCCESS || st->encoder == nullptr) {
        st->cleanup();
        res.detail = "nvEncOpenEncodeSessionEx failed.";
        res.code = static_cast<int64_t>(openSt);
        return res;
    }

    const GUID codecGuid =
        what.video.codec == VideoCodec::Hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    st->hdr10 = (what.video.codec == VideoCodec::Hevc) && what.video.hdr10 &&
                (what.hdrMode != HdrMode::Sdr);
    if (st->hdr10) {
        NV_ENC_CAPS_PARAM cap{};
        cap.version = NV_ENC_CAPS_PARAM_VER;
        cap.capsToQuery = NV_ENC_CAPS_SUPPORT_10BIT_ENCODE;
        int cap10 = 0;
        if (st->nv.fns.nvEncGetEncodeCaps(st->encoder, codecGuid, &cap, &cap10) != NV_ENC_SUCCESS ||
            cap10 == 0) {
            st->cleanup();
            res.detail = "NVIDIA GPU does not support 10-bit HEVC Main10 encoding.";
            return res;
        }
    }

    {
        NV_ENC_CAPS_PARAM ltrCap{};
        ltrCap.version = NV_ENC_CAPS_PARAM_VER;
        ltrCap.capsToQuery = NV_ENC_CAPS_NUM_MAX_LTR_FRAMES;
        int maxLtr = 0;
        if (st->nv.fns.nvEncGetEncodeCaps(st->encoder, codecGuid, &ltrCap, &maxLtr) ==
                NV_ENC_SUCCESS &&
            maxLtr >= 2 && st->nv.fns.nvEncInvalidateRefFrames != nullptr) {
            st->ltrEnabled = true;
            st->ltrSlotCount =
                std::min<uint32_t>(static_cast<uint32_t>(maxLtr), NVENC_LINUX_MAX_LTR_SLOTS);
        }
    }

    const uint32_t fps = std::max(what.video.fps, 1U);
    const uint64_t pixelsPerSec = static_cast<uint64_t>(what.video.width) *
                                  static_cast<uint64_t>(what.video.height) *
                                  static_cast<uint64_t>(fps);
    const bool dualStripEncode =
        (st->nv.maxDriverVer >= ((12U << 4U) | 2U)) && (pixelsPerSec >= 950'000'000ULL);

    NV_ENC_PRESET_CONFIG presetCfg;
    std::memset(&presetCfg, 0, sizeof(presetCfg));
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    NVENCSTATUS presetSt = NV_ENC_ERR_GENERIC;
    if (st->nv.fns.nvEncGetEncodePresetConfigEx != nullptr) {
        presetSt = st->nv.fns.nvEncGetEncodePresetConfigEx(
            st->encoder, codecGuid, NV_ENC_PRESET_P1_GUID, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
            &presetCfg);
    }
    if (presetSt != NV_ENC_SUCCESS && st->nv.fns.nvEncGetEncodePresetConfig != nullptr) {
        presetSt = st->nv.fns.nvEncGetEncodePresetConfig(st->encoder, codecGuid,
                                                         NV_ENC_PRESET_P1_GUID, &presetCfg);
    }
    if (presetSt != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncGetEncodePresetConfig failed.";
        res.code = static_cast<int64_t>(presetSt);
        return res;
    }

    st->encConfig = presetCfg.presetCfg;
    st->encConfig.version = NV_ENC_CONFIG_VER;
    st->encConfig.gopLength = NVENC_INFINITE_GOPLENGTH;
    st->encConfig.frameIntervalP = 1; // 0 B-frames
    st->encConfig.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

    const uint32_t bps = clampBitrate32(what.bitsPerSecond);
    const uint32_t vbvBits = computeVbvBits(bps, fps, what.maxFrameBytes);
    st->encConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    st->encConfig.rcParams.averageBitRate = bps;
    st->encConfig.rcParams.maxBitRate = bps;
    st->encConfig.rcParams.vbvBufferSize = vbvBits;
    st->encConfig.rcParams.vbvInitialDelay = vbvBits;
    st->encConfig.rcParams.lowDelayKeyFrameScale = 1;
    st->encConfig.rcParams.zeroReorderDelay = 1;
    st->encConfig.rcParams.enableLookahead = 0;
    st->encConfig.rcParams.enableAQ = 0;
    st->encConfig.rcParams.enableTemporalAQ = 0;
    st->encConfig.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;

    if (what.video.codec == VideoCodec::H264) {
        st->encConfig.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        auto& h = st->encConfig.encodeCodecConfig.h264Config;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.maxNumRefFrames = st->ltrEnabled ? 5U : 1U;
        if (st->ltrEnabled) {
            h.enableLTR = 1U;
            h.ltrTrustMode = 0U;
            h.ltrNumFrames = st->ltrSlotCount;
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
        h.h264VUIParameters.videoFormat = 5;
        h.h264VUIParameters.videoFullRangeFlag = 0;
        h.h264VUIParameters.colourDescriptionPresentFlag = 1;
        h.h264VUIParameters.colourPrimaries = 1;
        h.h264VUIParameters.transferCharacteristics = 1;
        h.h264VUIParameters.colourMatrix = 1;
        h.h264VUIParameters.chromaSampleLocationFlag = 1;
        h.h264VUIParameters.chromaSampleLocationTop = 0;
        h.h264VUIParameters.chromaSampleLocationBot = 0;
        h.h264VUIParameters.bitstreamRestrictionFlag = 1;
    } else {
        st->encConfig.profileGUID =
            st->hdr10 ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
        auto& h = st->encConfig.encodeCodecConfig.hevcConfig;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.maxNumRefFramesInDPB = st->ltrEnabled ? 5U : 1U;
        if (st->ltrEnabled) {
            h.enableLTR = 1U;
            h.ltrTrustMode = 0U;
            h.ltrNumFrames = st->ltrSlotCount;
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
        h.pixelBitDepthMinus8 = st->hdr10 ? 2U : 0U;
        h.hevcVUIParameters.videoSignalTypePresentFlag = 1;
        h.hevcVUIParameters.videoFormat = 5;
        h.hevcVUIParameters.videoFullRangeFlag = 0;
        h.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        h.hevcVUIParameters.colourPrimaries =
            st->hdr10 ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709;
        h.hevcVUIParameters.transferCharacteristics =
            st->hdr10 ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709;
        h.hevcVUIParameters.colourMatrix = st->hdr10 ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709;
        h.hevcVUIParameters.chromaSampleLocationFlag = 1;
        h.hevcVUIParameters.chromaSampleLocationTop = 0;
        h.hevcVUIParameters.chromaSampleLocationBot = 0;
        h.hevcVUIParameters.bitstreamRestrictionFlag = 1;
    }

    st->initParams = {};
    st->initParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    st->initParams.encodeGUID = codecGuid;
    st->initParams.presetGUID = NV_ENC_PRESET_P1_GUID;
    st->initParams.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    st->initParams.encodeWidth = what.video.width;
    st->initParams.encodeHeight = what.video.height;
    st->initParams.darWidth = what.video.width;
    st->initParams.darHeight = what.video.height;
    st->initParams.frameRateNum = fps;
    st->initParams.frameRateDen = 1;
    st->initParams.enableEncodeAsync = 0;
    st->initParams.enablePTD = 1;
    st->initParams.encodeConfig = &st->encConfig;
    st->initParams.maxEncodeWidth = what.video.width;
    st->initParams.maxEncodeHeight = what.video.height;

    const NVENCSTATUS initSt = st->nv.fns.nvEncInitializeEncoder(st->encoder, &st->initParams);
    if (initSt != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncInitializeEncoder failed.";
        res.code = static_cast<int64_t>(initSt);
        return res;
    }

    const size_t rowBytes = static_cast<size_t>(what.video.width) * (st->hdr10 ? 2U : 1U);
    const size_t heightYuv = static_cast<size_t>(what.video.height) * 3U / 2U;
    if (st->cuda.memAllocPitch(&st->devNv12, &st->devPitch, rowBytes, heightYuv, 16U) !=
        CUDA_SUCCESS) {
        st->cleanup();
        res.detail = "cuMemAllocPitch for YUV surface failed.";
        return res;
    }

    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    reg.width = what.video.width;
    reg.height = what.video.height;
    reg.pitch = static_cast<uint32_t>(st->devPitch);
    reg.resourceToRegister = reinterpret_cast<void*>(st->devNv12);
    reg.bufferFormat = st->hdr10 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (st->nv.fns.nvEncRegisterResource(st->encoder, &reg) != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncRegisterResource failed.";
        return res;
    }
    st->regResource = reg.registeredResource;

    NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    if (st->nv.fns.nvEncCreateBitstreamBuffer(st->encoder, &bs) != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncCreateBitstreamBuffer failed.";
        return res;
    }
    st->bitstreamBuf = bs.bitstreamBuffer;
    st->params = what;
    if (st->hdr10) {
        st->stagingP010.resize(size_t{what.video.width} * what.video.height * 3U / 2U);
    } else {
        st->stagingNv12.resize(size_t{what.video.width} * what.video.height * 3U / 2U);
    }
    st->outputBuf.reserve(std::min<uint32_t>(what.maxFrameBytes, 2U * 1024U * 1024U));

    CUcontext popped = nullptr;
    st->cuda.ctxPopCurrent(&popped);

    impl_ = std::move(st);
    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

LinuxEncodeResult NvencLinuxEncoder::encode(const LinuxEncodeRequest& req) {
    LinuxEncodeResult out;
    if (!impl_) return out;

    impl_->cuda.ctxPushCurrent(impl_->ctx);
    const auto popCtx = [&] {
        CUcontext popped = nullptr;
        impl_->cuda.ctxPopCurrent(&popped);
    };

    if (!req.stillAgain && req.order.bitsPerSecond > 0ULL) {
        const uint64_t targetBps = clampBitrate32(req.order.bitsPerSecond);
        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
        if (impl_->bitrateGate.shouldReconfigure(impl_->encConfig.rcParams.averageBitRate,
                                                 targetBps, nowUs)) {
            if (impl_->reconfigureBitrateCurrentCtx(targetBps)) {
                impl_->bitrateGate.record(nowUs);
            }
        }
    }

    const uint32_t w = impl_->params.video.width;
    const uint32_t h = impl_->params.video.height;
    const uint32_t expectedDmaFourCc = impl_->hdr10 ? FOURCC_P010 : FOURCC_NV12;
    const size_t rowBytes = static_cast<size_t>(w) * (impl_->hdr10 ? 2U : 1U);

    // Handle LTR repair orders by re-anchoring on the confirmed reference frame.
    uint32_t repairLtrBitmap = 0U;
    if (req.order.kind == PictureOrderKind::Repair) {
        if (!impl_->ltrEnabled || req.order.refFrame == 0U) {
            popCtx();
            out.status = LinuxEncodeStatus::Cannot;
            return out;
        }
        bool foundRef = false;
        uint64_t refTs = 0ULL;
        for (uint32_t slotIdx = 0U; slotIdx < impl_->ltrSlotCount; ++slotIdx) {
            const auto& slot = impl_->ltrSlots[slotIdx];
            if (slot.valid && slot.streamFrame == req.order.refFrame) {
                foundRef = true;
                refTs = slot.timestamp;
                repairLtrBitmap = (1U << slotIdx);
                break;
            }
        }
        if (!foundRef) {
            popCtx();
            out.status = LinuxEncodeStatus::Cannot;
            return out;
        }
        for (uint64_t ts = refTs + 1ULL; ts < impl_->frameIdx; ++ts) {
            static_cast<void>(impl_->nv.fns.nvEncInvalidateRefFrames(impl_->encoder, ts));
        }
    }

    // Upload only when frame changed; `Again` or static-screen Keyframe/Repair when
    // the previous frame's DMA-BUF fd was already released reuses the GPU surface.
    const bool reuseStaticGpuSurface =
        impl_->hasUploadedFrame &&
        (req.stillAgain ||
         (req.frame.isDmaBuf && req.frame.dmaBufFd[0] < 0 && req.frame.data == nullptr));
    if (!reuseStaticGpuSurface) {
        bool uploaded = false;
        if (req.frame.isDmaBuf && req.frame.drmFormat == expectedDmaFourCc &&
            req.frame.drmModifier == DRM_MODIFIER_LINEAR && req.frame.width == w &&
            req.frame.height == h && impl_->cuda.importExtMem != nullptr &&
            impl_->cuda.extMemGetBuf != nullptr && impl_->cuda.destroyExtMem != nullptr &&
            req.frame.dmaBufFd[0] >= 0) {
            static_cast<void>(synchronizeDmaBufForRead(req.frame.dmaBufFd[0]));
            const int dupFd = ::fcntl(req.frame.dmaBufFd[0], F_DUPFD_CLOEXEC, 0);
            if (dupFd >= 0) {
                CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
                hd.type = CU_EXT_MEM_HANDLE_OPAQUE_FD;
                hd.handle.fd = dupFd;
                hd.size = size_t{req.frame.planeStride[0]} * h * 3U / 2U;
                CUexternalMemory extMem = nullptr;
                if (impl_->cuda.importExtMem(&extMem, &hd) == CUDA_SUCCESS) {
                    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
                    bd.offset = req.frame.planeOffset[0];
                    bd.size = hd.size;
                    CUdeviceptr extPtr = 0;
                    if (impl_->cuda.extMemGetBuf(&extPtr, extMem, &bd) == CUDA_SUCCESS) {
                        CUDA_MEMCPY2D cp{};
                        cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                        cp.srcDevice = extPtr;
                        cp.srcPitch = req.frame.planeStride[0];
                        cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
                        cp.dstDevice = impl_->devNv12;
                        cp.dstPitch = impl_->devPitch;
                        cp.widthInBytes = rowBytes;
                        cp.height = size_t{h} * 3U / 2U;
                        uploaded = impl_->cuda.memcpy2D(&cp) == CUDA_SUCCESS;
                    }
                    impl_->cuda.destroyExtMem(extMem);
                } else {
                    static_cast<void>(::close(dupFd));
                }
            }
        }
        if (!uploaded) {
            if (req.frame.data == nullptr) {
                popCtx();
                out.status = LinuxEncodeStatus::Failed;
                return out;
            }
            const size_t yCount = size_t{w} * h;
            const PixelSource ps{req.frame.data,   req.frame.dataSize, req.frame.width,
                                 req.frame.height, req.frame.stride,   req.frame.drmFormat};
            const void* hostPtr = nullptr;
            if (impl_->hdr10) {
                const P010Dest dst{impl_->stagingP010.data(),
                                   w * 2U,
                                   impl_->stagingP010.data() + yCount,
                                   w * 2U,
                                   w,
                                   h};
                if (!convertToP010Bt2020Pq(ps, dst)) {
                    popCtx();
                    out.status = LinuxEncodeStatus::Failed;
                    return out;
                }
                hostPtr = impl_->stagingP010.data();
            } else {
                const Nv12Dest dst{
                    impl_->stagingNv12.data(), w, impl_->stagingNv12.data() + yCount, w, w, h};
                if (!convertToNv12Bt709(ps, dst)) {
                    popCtx();
                    out.status = LinuxEncodeStatus::Failed;
                    return out;
                }
                hostPtr = impl_->stagingNv12.data();
            }
            CUDA_MEMCPY2D cp{};
            cp.srcMemoryType = CU_MEMORYTYPE_HOST;
            cp.srcHost = hostPtr;
            cp.srcPitch = rowBytes;
            cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            cp.dstDevice = impl_->devNv12;
            cp.dstPitch = impl_->devPitch;
            cp.widthInBytes = rowBytes;
            cp.height = size_t{h} * 3U / 2U;
            if (impl_->cuda.memcpy2D(&cp) != CUDA_SUCCESS) {
                popCtx();
                out.status = LinuxEncodeStatus::Failed;
                return out;
            }
        }
        impl_->hasUploadedFrame = true;
    }

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = impl_->regResource;
    const NVENCSTATUS mapSt = impl_->nv.fns.nvEncMapInputResource(impl_->encoder, &map);
    if (mapSt != NV_ENC_SUCCESS) {
        popCtx();
        out.status = LinuxEncodeStatus::Failed;
        out.code = static_cast<int64_t>(mapSt);
        return out;
    }

    NV_ENC_PIC_PARAMS pic;
    std::memset(&pic, 0, sizeof(pic));
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = w;
    pic.inputHeight = h;
    pic.inputPitch = static_cast<uint32_t>(impl_->devPitch);
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = impl_->bitstreamBuf;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    const uint32_t thisTs = impl_->frameIdx;
    pic.frameIdx = thisTs;
    pic.inputTimeStamp = thisTs;
    pic.inputDuration = 1;
    ++impl_->frameIdx;
    pic.pictureType = req.keyframe ? NV_ENC_PIC_TYPE_IDR : NV_ENC_PIC_TYPE_P;
    if (req.keyframe) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        impl_->ltrSlots = {};
        impl_->nextLtrSlot = 0U;
        impl_->framesSinceLtrMark = 0U;
    }

    bool markThisLtr = false;
    uint32_t markSlot = 0U;
    if (impl_->ltrEnabled && !req.stillAgain) {
        if (req.keyframe || impl_->framesSinceLtrMark >= NVENC_LINUX_LTR_MARK_INTERVAL) {
            markThisLtr = true;
            markSlot = impl_->nextLtrSlot % impl_->ltrSlotCount;
            impl_->nextLtrSlot = (markSlot + 1U) % impl_->ltrSlotCount;
            impl_->framesSinceLtrMark = 0U;
        } else {
            ++impl_->framesSinceLtrMark;
        }
        if (impl_->params.video.codec == VideoCodec::H264) {
            auto& h264Pic = pic.codecPicParams.h264PicParams;
            if (markThisLtr) {
                h264Pic.ltrMarkFrame = 1U;
                h264Pic.ltrMarkFrameIdx = markSlot;
            }
            if (repairLtrBitmap != 0U) {
                h264Pic.ltrUseFrames = 1U;
                h264Pic.ltrUseFrameBitmap = repairLtrBitmap;
            }
        } else {
            auto& hevcPic = pic.codecPicParams.hevcPicParams;
            if (markThisLtr) {
                hevcPic.ltrMarkFrame = 1U;
                hevcPic.ltrMarkFrameIdx = markSlot;
            }
            if (repairLtrBitmap != 0U) {
                hevcPic.ltrUseFrames = 1U;
                hevcPic.ltrUseFrameBitmap = repairLtrBitmap;
            }
        }
    }

    const NVENCSTATUS encSt = impl_->nv.fns.nvEncEncodePicture(impl_->encoder, &pic);
    impl_->nv.fns.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
    if (encSt != NV_ENC_SUCCESS) {
        popCtx();
        out.status = LinuxEncodeStatus::Failed;
        out.code = static_cast<int64_t>(encSt);
        return out;
    }
    if (markThisLtr) { impl_->ltrSlots[markSlot] = {true, req.order.frame, thisTs}; }

    NV_ENC_LOCK_BITSTREAM lock;
    std::memset(&lock, 0, sizeof(lock));
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = impl_->bitstreamBuf;
    const NVENCSTATUS lockSt = impl_->nv.fns.nvEncLockBitstream(impl_->encoder, &lock);
    if (lockSt != NV_ENC_SUCCESS) {
        popCtx();
        out.status = LinuxEncodeStatus::Failed;
        out.code = static_cast<int64_t>(lockSt);
        return out;
    }

    const std::span<const uint8_t> raw(static_cast<const uint8_t*>(lock.bitstreamBufferPtr),
                                       lock.bitstreamSizeInBytes);
    const ColorProfile profile =
        impl_->hdr10 ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> seiMeta =
        impl_->hdr10 ? std::optional<Hdr10MasteringMetadata>{Hdr10MasteringMetadata{}}
                     : std::nullopt;
    const bool sanitized = !raw.empty() && sanitizeAnnexB(impl_->params.video.codec, raw,
                                                          impl_->outputBuf, profile, seiMeta);
    impl_->nv.fns.nvEncUnlockBitstream(impl_->encoder, impl_->bitstreamBuf);
    popCtx();

    if (!sanitized) {
        out.status = LinuxEncodeStatus::LeftOut;
        return out;
    }
    out.status = LinuxEncodeStatus::Ok;
    out.annexB = impl_->outputBuf;
    return out;
}

bool NvencLinuxEncoder::supportsDmaBuf() const noexcept {
    return impl_ && impl_->cuda.importExtMem != nullptr && impl_->cuda.extMemGetBuf != nullptr &&
           impl_->cuda.destroyExtMem != nullptr;
}

bool NvencLinuxEncoder::isHdr10Active() const noexcept { return impl_ && impl_->hdr10; }

uint32_t NvencLinuxEncoder::maxReferenceDistance() const noexcept {
    return (impl_ && impl_->ltrEnabled) ? NVENC_LINUX_LTR_MAX_REF_DISTANCE : 1U;
}

bool NvencLinuxEncoder::reconfigureBitrate(uint64_t bitsPerSecond) {
    if (!impl_ || impl_->encoder == nullptr || impl_->ctx == nullptr) return false;
    impl_->cuda.ctxPushCurrent(impl_->ctx);
    const bool ok = impl_->reconfigureBitrateCurrentCtx(bitsPerSecond);
    CUcontext popped = nullptr;
    impl_->cuda.ctxPopCurrent(&popped);
    return ok;
}

void NvencLinuxEncoder::stop() {
    if (!impl_) return;
    impl_->cleanup();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
