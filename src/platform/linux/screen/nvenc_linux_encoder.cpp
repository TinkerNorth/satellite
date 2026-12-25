// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/nvenc_linux_encoder.h"

#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/linux_bitstream.h"
#include "platform/linux/screen/linux_pixel_convert.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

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
        if (!lib.openFirst(NAMES)) return false;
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

// ---- Official MIT NVENC C ABI (nvEncodeAPI.h v12.x / v11.x compatible) -------
using NVENCSTATUS = int;
constexpr NVENCSTATUS NV_ENC_SUCCESS = 0;
constexpr uint32_t NV_ENC_DEVICE_TYPE_CUDA = 1U;
constexpr uint32_t NV_ENC_BUFFER_FORMAT_NV12 = 0x00000001U;
constexpr uint32_t NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR = 1U;
constexpr uint32_t NV_ENC_PARAMS_RC_CBR = 2U;
constexpr uint32_t NV_ENC_PIC_STRUCT_FRAME = 1U;
constexpr uint32_t NV_ENC_PIC_FLAG_FORCEINTRA = 0x1U;
constexpr uint32_t NV_ENC_PIC_FLAG_OUTPUT_SPSPPS = 0x4U;
constexpr uint32_t NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY = 3U;
constexpr uint32_t NV_ENC_CAPS_WIDTH_MAX = 15U;
constexpr uint32_t NV_ENC_CAPS_HEIGHT_MAX = 16U;
constexpr uint32_t NVENC_INFINITE_GOPLENGTH = 0xFFFFFFFFU;

struct NvGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
    bool operator==(const NvGuid& o) const noexcept {
        return std::memcmp(this, &o, sizeof(NvGuid)) == 0;
    }
};

constexpr NvGuid NV_ENC_CODEC_H264_GUID = {
    0x6bc82762U, 0x4e63U, 0x4ca4U, {0xaa, 0x85, 0x1e, 0x50, 0xf3, 0x21, 0xf6, 0xbf}};
constexpr NvGuid NV_ENC_CODEC_HEVC_GUID = {
    0x790cdc88U, 0x4522U, 0x4d7bU, {0x94, 0x25, 0xbd, 0xa9, 0x97, 0x5f, 0x76, 0x03}};
constexpr NvGuid NV_ENC_PRESET_P1_GUID = {
    0xfc0a8d3eU, 0x45f8U, 0x4cf8U, {0x80, 0xc7, 0x29, 0x88, 0x71, 0x59, 0x0e, 0xbf}};

constexpr uint32_t nvStructVer(uint32_t apiVer, uint32_t structRev) noexcept {
    return apiVer | (structRev << 16U) | (0x7U << 28U);
}

// ABI-matched parameter structures for NVENC v12.0+ (padded conservatively).
struct NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS {
    uint32_t version;
    uint32_t deviceType;
    void* device;
    void* reserved;
    uint32_t apiVersion;
    uint32_t reserved1[253];
    void* reserved2[64];
};

struct NV_ENC_CAPS_PARAM {
    uint32_t version;
    uint32_t capsToQuery;
    uint32_t reserved[62];
};

struct NV_ENC_RC_PARAMS {
    uint32_t version;
    uint32_t rateControlMode;
    uint32_t constQP[3];
    uint32_t averageBitRate;
    uint32_t maxBitRate;
    uint32_t vbvBufferSize;
    uint32_t vbvInitialDelay;
    uint32_t flags;
    uint32_t minQP[3];
    uint32_t maxQP[3];
    uint32_t initialRCQP[3];
    uint32_t temporallayerIdxMask;
    uint8_t temporalLayerQP[8];
    uint8_t targetQuality;
    uint8_t targetQualityLSB;
    uint16_t lookaheadDepth;
    uint8_t lowDelayKeyFrameScale;
    uint8_t yDcQPIndexOffset;
    uint8_t uDcQPIndexOffset;
    uint8_t vDcQPIndexOffset;
    uint32_t qpMapMode;
    uint32_t multiPass;
    uint32_t alphaLayerBitrateRatio;
    uint8_t cbQPIndexOffset;
    uint8_t crQPIndexOffset;
    uint16_t reserved2;
    uint32_t reserved[4];
};

struct NV_ENC_CONFIG {
    uint32_t version;
    NvGuid profileGUID;
    uint32_t gopLength;
    int32_t frameIntervalP;
    uint32_t monoChromeEncoding;
    uint32_t frameFieldMode;
    uint32_t mvPrecision;
    NV_ENC_RC_PARAMS rcParams;
    uint32_t encodeCodecConfig[320];
    uint32_t reserved[278];
    void* reserved2[64];
};

struct NV_ENC_PRESET_CONFIG {
    uint32_t version;
    NV_ENC_CONFIG presetCfg;
    uint32_t reserved1[255];
    void* reserved2[64];
};

struct NV_ENC_INITIALIZE_PARAMS {
    uint32_t version;
    NvGuid encodeGUID;
    NvGuid presetGUID;
    uint32_t encodeWidth;
    uint32_t encodeHeight;
    uint32_t darWidth;
    uint32_t darHeight;
    uint32_t frameRateNum;
    uint32_t frameRateDen;
    uint32_t enableEncodeAsync;
    uint32_t enablePTD;
    uint32_t flags;
    uint32_t privDataSize;
    uint32_t reserved;
    void* privData;
    NV_ENC_CONFIG* encodeConfig;
    uint32_t maxEncodeWidth;
    uint32_t maxEncodeHeight;
    uint32_t maxMEHintCountsPerBlock[2];
    uint32_t tuningInfo;
    uint32_t bufferFormat;
    uint32_t numStateBuffers;
    uint32_t outputStatsLevel;
    uint32_t reserved1[284];
    void* reserved2[64];
};

struct NV_ENC_RECONFIGURE_PARAMS {
    uint32_t version;
    NV_ENC_INITIALIZE_PARAMS reInitEncodeParams;
    uint32_t flags;
    uint32_t reserved[63];
};

struct NV_ENC_CREATE_BITSTREAM_BUFFER {
    uint32_t version;
    uint32_t size;
    uint32_t memoryHeap;
    uint32_t reserved;
    void* bitstreamBuffer;
    void* bitstreamBufferPtr;
    uint32_t reserved1[58];
    void* reserved2[64];
};

struct NV_ENC_LOCK_BITSTREAM {
    uint32_t version;
    uint32_t flags;
    void* outputBitstream;
    uint32_t* sliceOffsets;
    uint32_t frameIdx;
    uint32_t hwEncodeStatus;
    uint32_t numSlices;
    uint32_t bitstreamSizeInBytes;
    uint64_t outputTimeStamp;
    uint64_t outputDuration;
    void* bitstreamBufferPtr;
    uint32_t pictureType;
    uint32_t pictureStruct;
    uint32_t frameAvgQP;
    uint32_t frameSatd;
    uint32_t ltrFrameIdx;
    uint32_t ltrFrameBitmap;
    uint32_t temporalId;
    uint32_t reserved[12];
    void* reserved2[64];
};

struct NV_ENC_REGISTER_RESOURCE {
    uint32_t version;
    uint32_t resourceType;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t subResourceIndex;
    void* resourceToRegister;
    void* registeredResource;
    uint32_t bufferFormat;
    uint32_t bufferUsage;
    void* pInputFencePoint;
    uint32_t chromaOffset[2];
    uint32_t chromaOffsetIn[2];
    uint32_t reserved1[244];
    void* reserved2[61];
};

struct NV_ENC_MAP_INPUT_RESOURCE {
    uint32_t version;
    uint32_t subResourceIndex;
    void* inputResource;
    void* registeredResource;
    void* mappedResource;
    uint32_t mappedBufferFmt;
    uint32_t reserved1[251];
    void* reserved2[63];
};

struct NV_ENC_PIC_PARAMS {
    uint32_t version;
    uint32_t inputWidth;
    uint32_t inputHeight;
    uint32_t inputPitch;
    uint32_t encodePicFlags;
    uint32_t frameIdx;
    uint64_t inputTimeStamp;
    uint64_t inputDuration;
    void* inputBuffer;
    void* outputBitstream;
    void* completionEvent;
    uint32_t bufferFmt;
    uint32_t pictureStruct;
    uint32_t pictureType;
    uint32_t codecPicParams[256];
    uint32_t meHintCountsPerBlock[2];
    void* meExternalHints;
    uint32_t reserved1[6];
    void* reserved2[2];
    int8_t* qpDeltaMap;
    uint32_t qpDeltaMapSize;
    uint32_t reservedBitFields;
    uint16_t meHintRefPicDist[2];
    void* alphaBuffer;
    void* meExternalSbHints;
    uint32_t meSbHintsCount;
    uint32_t stateBufferIdx;
    uint32_t outputReconBufferIdx;
    uint32_t reserved3[284];
    void* reserved4[57];
};

struct NV_ENCODE_API_FUNCTION_LIST {
    uint32_t version;
    uint32_t reserved;
    NVENCSTATUS (*nvEncOpenEncodeSession)(void*, uint32_t, void**);
    NVENCSTATUS (*nvEncGetEncodeGUIDCount)(void*, uint32_t*);
    NVENCSTATUS (*nvEncGetEncodeProfileGUIDCount)(void*, NvGuid, uint32_t*);
    NVENCSTATUS (*nvEncGetEncodeProfileGUIDs)(void*, NvGuid, NvGuid*, uint32_t, uint32_t*);
    NVENCSTATUS (*nvEncGetEncodeGUIDs)(void*, NvGuid*, uint32_t, uint32_t*);
    NVENCSTATUS (*nvEncGetInputFormatCount)(void*, NvGuid, uint32_t*);
    NVENCSTATUS (*nvEncGetInputFormats)(void*, NvGuid, uint32_t*, uint32_t, uint32_t*);
    NVENCSTATUS (*nvEncGetEncodeCaps)(void*, NvGuid, NV_ENC_CAPS_PARAM*, int*);
    NVENCSTATUS (*nvEncGetEncodePresetCount)(void*, NvGuid, uint32_t*);
    NVENCSTATUS (*nvEncGetEncodePresetGUIDs)(void*, NvGuid, NvGuid*, uint32_t, uint32_t*);
    NVENCSTATUS (*nvEncGetEncodePresetConfig)(void*, NvGuid, NvGuid, NV_ENC_PRESET_CONFIG*);
    NVENCSTATUS (*nvEncInitializeEncoder)(void*, NV_ENC_INITIALIZE_PARAMS*);
    NVENCSTATUS (*nvEncCreateInputBuffer)(void*, void*);
    NVENCSTATUS (*nvEncDestroyInputBuffer)(void*, void*);
    NVENCSTATUS (*nvEncCreateBitstreamBuffer)(void*, NV_ENC_CREATE_BITSTREAM_BUFFER*);
    NVENCSTATUS (*nvEncDestroyBitstreamBuffer)(void*, void*);
    NVENCSTATUS (*nvEncEncodePicture)(void*, NV_ENC_PIC_PARAMS*);
    NVENCSTATUS (*nvEncLockBitstream)(void*, NV_ENC_LOCK_BITSTREAM*);
    NVENCSTATUS (*nvEncUnlockBitstream)(void*, void*);
    NVENCSTATUS (*nvEncLockInputBuffer)(void*, void*);
    NVENCSTATUS (*nvEncUnlockInputBuffer)(void*, void*);
    NVENCSTATUS (*nvEncGetEncodeStats)(void*, void*);
    NVENCSTATUS (*nvEncGetSequenceParams)(void*, void*);
    NVENCSTATUS (*nvEncRegisterAsyncEvent)(void*, void*);
    NVENCSTATUS (*nvEncUnregisterAsyncEvent)(void*, void*);
    NVENCSTATUS (*nvEncMapInputResource)(void*, NV_ENC_MAP_INPUT_RESOURCE*);
    NVENCSTATUS (*nvEncUnmapInputResource)(void*, void*);
    NVENCSTATUS (*nvEncDestroyEncoder)(void*);
    NVENCSTATUS (*nvEncInvalidateRefFrames)(void*, uint64_t);
    NVENCSTATUS (*nvEncOpenEncodeSessionEx)(NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS*, void**);
    NVENCSTATUS (*nvEncRegisterResource)(void*, NV_ENC_REGISTER_RESOURCE*);
    NVENCSTATUS (*nvEncUnregisterResource)(void*, void*);
    NVENCSTATUS (*nvEncReconfigureEncoder)(void*, NV_ENC_RECONFIGURE_PARAMS*);
    void* reserved1;
    NVENCSTATUS (*nvEncCreateMVBuffer)(void*, void*);
    NVENCSTATUS (*nvEncDestroyMVBuffer)(void*, void*);
    NVENCSTATUS (*nvEncRunMotionEstimationOnly)(void*, void*);
    const char* (*nvEncGetLastErrorString)(void*);
    NVENCSTATUS (*nvEncSetIOCudaStreams)(void*, void*, void*);
    NVENCSTATUS (*nvEncGetEncodePresetConfigEx)(void*, NvGuid, NvGuid, uint32_t,
                                                NV_ENC_PRESET_CONFIG*);
    NVENCSTATUS (*nvEncGetSequenceParamEx)(void*, void*, void*);
    void* reserved2[276];
};

struct NvencApi {
    using GetMaxVerFn = NVENCSTATUS (*)(uint32_t*);
    using CreateInstFn = NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST*);

    GetMaxVerFn getMaxVer = nullptr;
    CreateInstFn createInstance = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fns{};
    uint32_t apiVer = 0;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libnvidia-encode.so.1",
                                                      "libnvidia-encode.so"};
        if (!lib.openFirst(NAMES)) return false;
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
        const uint32_t major = driverVer >> 4U;
        const uint32_t minor = driverVer & 0xFU;
        if (major < 11U) {
            lib.close();
            return false;
        }
        // Use API version capped at 12.1 (struct layouts above match 12.x/11.x).
        const uint32_t useMajor = std::min(major, 12U);
        const uint32_t useMinor = useMajor < major ? 1U : std::min(minor, 1U);
        apiVer = useMajor | (useMinor << 24U);
        std::memset(&fns, 0, sizeof(fns));
        fns.version = nvStructVer(apiVer, 2U);
        if (createInstance(&fns) != NV_ENC_SUCCESS) {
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
    openParams.version = nvStructVer(nv.apiVer, 1U);
    openParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    openParams.device = ctx;
    openParams.apiVersion = nv.apiVer;
    if (nv.fns.nvEncOpenEncodeSessionEx(&openParams, &enc) == NV_ENC_SUCCESS && enc != nullptr) {
        uint32_t guidCount = 0;
        if (nv.fns.nvEncGetEncodeGUIDCount(enc, &guidCount) == NV_ENC_SUCCESS && guidCount > 0) {
            std::vector<NvGuid> guids(guidCount);
            uint32_t got = 0;
            if (nv.fns.nvEncGetEncodeGUIDs(enc, guids.data(), guidCount, &got) == NV_ENC_SUCCESS) {
                for (uint32_t i = 0; i < got; i++) {
                    if (guids[i] == NV_ENC_CODEC_H264_GUID) info.supportsH264 = true;
                    if (guids[i] == NV_ENC_CODEC_HEVC_GUID) info.supportsHevc = true;
                }
            }
        }
        if (info.supportsH264 || info.supportsHevc) {
            const NvGuid queryGuid =
                info.supportsHevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
            NV_ENC_CAPS_PARAM cap{};
            cap.version = nvStructVer(nv.apiVer, 1U);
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
    void* regResource = nullptr;
    void* bitstreamBuf = nullptr;

    PictureStart params;
    NV_ENC_INITIALIZE_PARAMS initParams{};
    NV_ENC_CONFIG encConfig{};
    uint32_t frameIdx = 0;
    bool hasUploadedFrame = false;

    std::vector<uint8_t> stagingNv12;
    std::vector<uint8_t> outputBuf;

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
    openParams.version = nvStructVer(st->nv.apiVer, 1U);
    openParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    openParams.device = st->ctx;
    openParams.apiVersion = st->nv.apiVer;
    const NVENCSTATUS openSt = st->nv.fns.nvEncOpenEncodeSessionEx(&openParams, &st->encoder);
    if (openSt != NV_ENC_SUCCESS || st->encoder == nullptr) {
        st->cleanup();
        res.detail = "nvEncOpenEncodeSessionEx failed.";
        res.code = openSt;
        return res;
    }

    const NvGuid codecGuid =
        what.video.codec == VideoCodec::Hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version = nvStructVer(st->nv.apiVer, 4U);
    presetCfg.presetCfg.version = nvStructVer(st->nv.apiVer, 8U);
    NVENCSTATUS presetSt = -1;
    if (st->nv.fns.nvEncGetEncodePresetConfigEx != nullptr) {
        presetSt = st->nv.fns.nvEncGetEncodePresetConfigEx(
            st->encoder, codecGuid, NV_ENC_PRESET_P1_GUID, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
            &presetCfg);
    }
    if (presetSt != NV_ENC_SUCCESS) {
        presetSt = st->nv.fns.nvEncGetEncodePresetConfig(st->encoder, codecGuid,
                                                         NV_ENC_PRESET_P1_GUID, &presetCfg);
    }
    if (presetSt != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncGetEncodePresetConfig failed.";
        res.code = presetSt;
        return res;
    }

    st->encConfig = presetCfg.presetCfg;
    st->encConfig.gopLength = NVENC_INFINITE_GOPLENGTH;
    st->encConfig.frameIntervalP = 1; // 0 B-frames
    const auto bps =
        static_cast<uint32_t>(std::clamp<uint64_t>(what.bitsPerSecond, 500'000ULL, 100'000'000ULL));
    const uint32_t fps = std::max(what.video.fps, 1U);
    st->encConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    st->encConfig.rcParams.averageBitRate = bps;
    st->encConfig.rcParams.maxBitRate = bps;
    st->encConfig.rcParams.vbvBufferSize = std::max<uint32_t>(bps / fps, 32768U);
    st->encConfig.rcParams.vbvInitialDelay = st->encConfig.rcParams.vbvBufferSize;
    st->encConfig.rcParams.lowDelayKeyFrameScale = 1;
    // Bit 9 = zeroReorderDelay in NV_ENC_RC_PARAMS::flags.
    st->encConfig.rcParams.flags |= (1U << 9U);

    st->initParams = {};
    st->initParams.version = nvStructVer(st->nv.apiVer, 5U);
    st->initParams.encodeGUID = codecGuid;
    st->initParams.presetGUID = NV_ENC_PRESET_P1_GUID;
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
    st->initParams.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    const NVENCSTATUS initSt = st->nv.fns.nvEncInitializeEncoder(st->encoder, &st->initParams);
    if (initSt != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncInitializeEncoder failed.";
        res.code = initSt;
        return res;
    }

    const size_t heightNv12 = static_cast<size_t>(what.video.height) * 3U / 2U;
    if (st->cuda.memAllocPitch(&st->devNv12, &st->devPitch, what.video.width, heightNv12, 16U) !=
        CUDA_SUCCESS) {
        st->cleanup();
        res.detail = "cuMemAllocPitch for NV12 surface failed.";
        return res;
    }

    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = nvStructVer(st->nv.apiVer, 4U);
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    reg.width = what.video.width;
    reg.height = what.video.height;
    reg.pitch = static_cast<uint32_t>(st->devPitch);
    reg.resourceToRegister = reinterpret_cast<void*>(st->devNv12);
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    if (st->nv.fns.nvEncRegisterResource(st->encoder, &reg) != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncRegisterResource failed.";
        return res;
    }
    st->regResource = reg.registeredResource;

    NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
    bs.version = nvStructVer(st->nv.apiVer, 1U);
    if (st->nv.fns.nvEncCreateBitstreamBuffer(st->encoder, &bs) != NV_ENC_SUCCESS) {
        st->cleanup();
        res.detail = "nvEncCreateBitstreamBuffer failed.";
        return res;
    }
    st->bitstreamBuf = bs.bitstreamBuffer;
    st->params = what;
    st->stagingNv12.resize(size_t{what.video.width} * what.video.height * 3U / 2U);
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

    if (req.order.bitsPerSecond > 0 &&
        req.order.bitsPerSecond != impl_->encConfig.rcParams.averageBitRate) {
        reconfigureBitrate(req.order.bitsPerSecond);
    }

    const uint32_t w = impl_->params.video.width;
    const uint32_t h = impl_->params.video.height;

    // Upload only when frame changed; `Again` re-encodes the last GPU NV12 surface.
    if (!req.stillAgain || !impl_->hasUploadedFrame) {
        bool uploaded = false;
        if (req.frame.isDmaBuf && req.frame.drmFormat == FOURCC_NV12 &&
            req.frame.drmModifier == DRM_MODIFIER_LINEAR && req.frame.width == w &&
            req.frame.height == h && impl_->cuda.importExtMem != nullptr &&
            impl_->cuda.extMemGetBuf != nullptr && impl_->cuda.destroyExtMem != nullptr &&
            req.frame.dmaBufFd[0] >= 0) {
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
                        cp.widthInBytes = w;
                        cp.height = size_t{h} * 3U / 2U;
                        uploaded = impl_->cuda.memcpy2D(&cp) == CUDA_SUCCESS;
                    }
                    impl_->cuda.destroyExtMem(extMem);
                } else {
                    ::close(dupFd);
                }
            }
        }
        if (!uploaded) {
            if (req.frame.data == nullptr) {
                popCtx();
                out.status = LinuxEncodeStatus::Failed;
                return out;
            }
            const size_t ySize = size_t{w} * h;
            const PixelSource ps{req.frame.data,   req.frame.dataSize, req.frame.width,
                                 req.frame.height, req.frame.stride,   req.frame.drmFormat};
            const Nv12Dest dst{
                impl_->stagingNv12.data(), w, impl_->stagingNv12.data() + ySize, w, w, h};
            if (!convertToNv12Bt709(ps, dst)) {
                popCtx();
                out.status = LinuxEncodeStatus::Failed;
                return out;
            }
            CUDA_MEMCPY2D cp{};
            cp.srcMemoryType = CU_MEMORYTYPE_HOST;
            cp.srcHost = impl_->stagingNv12.data();
            cp.srcPitch = w;
            cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            cp.dstDevice = impl_->devNv12;
            cp.dstPitch = impl_->devPitch;
            cp.widthInBytes = w;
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
    map.version = nvStructVer(impl_->nv.apiVer, 4U);
    map.registeredResource = impl_->regResource;
    const NVENCSTATUS mapSt = impl_->nv.fns.nvEncMapInputResource(impl_->encoder, &map);
    if (mapSt != NV_ENC_SUCCESS) {
        popCtx();
        out.status = LinuxEncodeStatus::Failed;
        out.code = mapSt;
        return out;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = nvStructVer(impl_->nv.apiVer, 6U);
    pic.inputWidth = w;
    pic.inputHeight = h;
    pic.inputPitch = static_cast<uint32_t>(impl_->devPitch);
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = impl_->bitstreamBuf;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = impl_->frameIdx++;
    if (req.keyframe) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEINTRA | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    const NVENCSTATUS encSt = impl_->nv.fns.nvEncEncodePicture(impl_->encoder, &pic);
    impl_->nv.fns.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
    if (encSt != NV_ENC_SUCCESS) {
        popCtx();
        out.status = LinuxEncodeStatus::Failed;
        out.code = encSt;
        return out;
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = nvStructVer(impl_->nv.apiVer, 1U);
    lock.outputBitstream = impl_->bitstreamBuf;
    const NVENCSTATUS lockSt = impl_->nv.fns.nvEncLockBitstream(impl_->encoder, &lock);
    if (lockSt != NV_ENC_SUCCESS) {
        popCtx();
        out.status = LinuxEncodeStatus::Failed;
        out.code = lockSt;
        return out;
    }

    const std::span<const uint8_t> raw(static_cast<const uint8_t*>(lock.bitstreamBufferPtr),
                                       lock.bitstreamSizeInBytes);
    const bool sanitized =
        !raw.empty() && sanitizeAnnexB(impl_->params.video.codec, raw, impl_->outputBuf);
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

bool NvencLinuxEncoder::reconfigureBitrate(uint64_t bitsPerSecond) {
    if (!impl_ || impl_->encoder == nullptr) return false;
    const auto bps =
        static_cast<uint32_t>(std::clamp<uint64_t>(bitsPerSecond, 500'000ULL, 100'000'000ULL));
    const uint32_t fps = std::max(impl_->params.video.fps, 1U);
    impl_->encConfig.rcParams.averageBitRate = bps;
    impl_->encConfig.rcParams.maxBitRate = bps;
    impl_->encConfig.rcParams.vbvBufferSize = std::max<uint32_t>(bps / fps, 32768U);
    impl_->encConfig.rcParams.vbvInitialDelay = impl_->encConfig.rcParams.vbvBufferSize;

    NV_ENC_RECONFIGURE_PARAMS rec{};
    rec.version = nvStructVer(impl_->nv.apiVer, 1U);
    rec.reInitEncodeParams = impl_->initParams;
    rec.flags = 0U; // resetEncoder = 0 (seamless mid-stream bitrate update)
    return impl_->nv.fns.nvEncReconfigureEncoder(impl_->encoder, &rec) == NV_ENC_SUCCESS;
}

void NvencLinuxEncoder::stop() {
    if (!impl_) return;
    impl_->cleanup();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
