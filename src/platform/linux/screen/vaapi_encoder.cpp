// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/bitrate_reconfig.h"
#include "platform/linux/screen/vaapi_encoder.h"

#include "core/bits.h"
#include "core/screen/bitstream_vui.h"
#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/dmabuf_fence.h"
#include "platform/linux/screen/linux_bitstream.h"
#include "platform/linux/screen/linux_pixel_convert.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

// ---- Minimal VA-API 1.x C ABI (MIT, Intel libva) ----------------------------
using VADisplay = void*;
using VAStatus = int;
using VAConfigID = unsigned int;
using VAContextID = unsigned int;
using VASurfaceID = unsigned int;
using VABufferID = unsigned int;
using VAImageID = unsigned int;

constexpr VAStatus VA_STATUS_SUCCESS = 0;
constexpr unsigned int VA_INVALID_ID = 0xFFFFFFFFU;

constexpr int VA_PROFILE_NONE = -1;
constexpr int VA_PROFILE_H264_MAIN = 6;
constexpr int VA_PROFILE_H264_HIGH = 7;
constexpr int VA_PROFILE_H264_CONSTRAINED_BASELINE = 13;
constexpr int VA_PROFILE_HEVC_MAIN = 17;
constexpr int VA_PROFILE_HEVC_MAIN10 = 18;
constexpr int VA_PROFILE_AV1_PROFILE0 = 32;

constexpr int VA_ENTRYPOINT_VLD = 1;
constexpr int VA_ENTRYPOINT_ENC_SLICE = 6;
constexpr int VA_ENTRYPOINT_ENC_SLICE_LP = 8;
constexpr int VA_ENTRYPOINT_VIDEO_PROC = 10;

constexpr int VA_ATTRIB_RT_FORMAT = 0;
constexpr int VA_ATTRIB_RATE_CONTROL = 1;
constexpr int VA_ATTRIB_ENC_PACKED_HEADERS = 10;
constexpr int VA_ATTRIB_MAX_PICTURE_WIDTH = 26;
constexpr int VA_ATTRIB_MAX_PICTURE_HEIGHT = 27;

constexpr uint32_t VA_RT_FORMAT_YUV420 = 0x00000001U;
constexpr uint32_t VA_RT_FORMAT_YUV420_10 = 0x00000100U;
constexpr uint32_t VA_RT_FORMAT_RGB32 = 0x00020000U;
constexpr uint32_t VA_RT_FORMAT_RGB32_10 = 0x00200000U;
constexpr uint32_t VA_RC_CBR = 0x00000002U;
constexpr uint32_t VA_ENC_PACKED_HEADER_SEQUENCE = 0x00000001U;
constexpr uint32_t VA_ENC_PACKED_HEADER_PICTURE = 0x00000002U;
constexpr uint32_t VA_ENC_PACKED_HEADER_RAW_DATA = 0x00000010U;

constexpr int VA_BUF_ENC_CODED = 21;
constexpr int VA_BUF_ENC_SEQ_PARAM = 22;
constexpr int VA_BUF_ENC_PIC_PARAM = 23;
constexpr int VA_BUF_ENC_SLICE_PARAM = 24;
constexpr int VA_BUF_ENC_PACKED_HEADER_PARAM = 25;
constexpr int VA_BUF_ENC_PACKED_HEADER_DATA = 26;
constexpr int VA_BUF_ENC_MISC_PARAM = 27;
constexpr int VA_BUF_PROC_PIPELINE_PARAM = 41;

constexpr int VA_MISC_PARAM_TYPE_FRAMERATE = 1;
constexpr int VA_MISC_PARAM_TYPE_RATE_CONTROL = 2;
constexpr int VA_MISC_PARAM_TYPE_HRD = 3;

constexpr int VA_SURFACE_ATTRIB_PIXEL_FORMAT = 1;
constexpr int VA_SURFACE_ATTRIB_MEM_TYPE = 2;
constexpr int VA_SURFACE_ATTRIB_EXT_BUF_DESC = 3;
constexpr int VA_GENERIC_VALUE_TYPE_INTEGER = 1;
constexpr int VA_GENERIC_VALUE_TYPE_POINTER = 3;
constexpr int32_t VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 = 0x40000000;
constexpr uint32_t VA_SURFACE_ATTRIB_SETTABLE = 2U;

constexpr uint32_t VA_SRC_BT709 = 0x00000020U;
constexpr uint32_t VA_COLOR_STANDARD_BT709 = 1U;
constexpr uint32_t VA_COLOR_STANDARD_BT2020 = 13U;
constexpr uint32_t VA_SOURCE_RANGE_FULL = 2U;
constexpr uint32_t VA_SOURCE_RANGE_REDUCED = 1U;

struct VAConfigAttrib {
    int type;
    uint32_t value;
};

struct VAGenericValue {
    int type;
    union {
        int32_t i;
        float f;
        void* p;
        void (*fn)();
    } value;
};

struct VASurfaceAttrib {
    int type;
    uint32_t flags;
    VAGenericValue value;
};

struct VADRMPRIMESurfaceDescriptor {
    uint32_t fourcc;
    uint32_t width;
    uint32_t height;
    uint32_t numObjects;
    struct {
        int fd;
        uint32_t size;
        uint64_t drmFormatModifier;
    } objects[4];
    uint32_t numLayers;
    struct {
        uint32_t drmFormat;
        uint32_t numPlanes;
        uint32_t objectIndex[4];
        uint32_t offset[4];
        uint32_t pitch[4];
    } layers[4];
};

struct VAImageFormat {
    uint32_t fourcc;
    uint32_t byteOrder;
    uint32_t bitsPerPixel;
    uint32_t depth;
    uint32_t redMask;
    uint32_t greenMask;
    uint32_t blueMask;
    uint32_t alphaMask;
    uint32_t vaReserved[4];
};

struct VAImage {
    VAImageID imageId;
    VAImageFormat format;
    VABufferID buf;
    uint16_t width;
    uint16_t height;
    uint32_t dataSize;
    uint32_t numPlanes;
    uint32_t pitches[3];
    uint32_t offsets[3];
    int32_t numPaletteEntries;
    int32_t entryBytes;
    int8_t componentOrder[4];
    uint32_t vaReserved[4];
};

struct VACodedBufferSegment {
    uint32_t size;
    uint32_t bitOffset;
    uint32_t status;
    uint32_t reserved;
    void* buf;
    void* next;
    uint32_t vaReserved[4];
};

struct VARectangle {
    int16_t x;
    int16_t y;
    uint16_t width;
    uint16_t height;
};

struct VAProcColorProperties {
    uint8_t chromaSampleLocation;
    uint8_t colorRange;
    uint8_t colourPrimaries;
    uint8_t transferCharacteristics;
    uint8_t matrixCoefficients;
    uint8_t reserved[3];
};

struct VAProcPipelineParameterBuffer {
    VASurfaceID surface;
    const VARectangle* surfaceRegion;
    int surfaceColorStandard;
    const VARectangle* outputRegion;
    uint32_t outputBackgroundColor;
    int outputColorStandard;
    uint32_t pipelineFlags;
    uint32_t filterFlags;
    VABufferID* filters;
    uint32_t numFilters;
    VASurfaceID* forwardReferences;
    uint32_t numForwardReferences;
    VASurfaceID* backwardReferences;
    uint32_t numBackwardReferences;
    uint32_t rotationState;
    const void* blendState;
    uint32_t mirrorState;
    VABufferID* additionalOutputs;
    uint32_t numAdditionalOutputs;
    VAProcColorProperties inputColorProperties;
    VAProcColorProperties outputColorProperties;
    uint32_t processingMode;
    const void* outputHdrMetadata;
    uint32_t vaReserved[16];
};

struct VAEncPackedHeaderParameterBuffer {
    uint32_t type;
    uint32_t bitLength;
    uint8_t hasEmulationBytes;
    uint32_t vaReserved[4];
};

// Verify VAEncMiscParameterBuffer payload sits at exact byte offset 4 (matching libva's
// `struct { int type; uint32_t data[]; }`, never shifted to +8).
static_assert(offsetof(VaMiscRateControlLayout, bitsPerSecond) == 4U,
              "VAEncMiscParameterRateControl payload must begin at offset 4");
static_assert(offsetof(VaMiscHrdLayout, initialBufferFullness) == 4U,
              "VAEncMiscParameterHRD payload must begin at offset 4");
static_assert(offsetof(VaMiscFrameRateLayout, framerate) == 4U,
              "VAEncMiscParameterFrameRate payload must begin at offset 4");
static_assert(sizeof(VaMiscRateControlLayout) == 4U + 15U * sizeof(uint32_t),
              "VAEncMiscParameterRateControl size mismatch (targetFrameSize must be uint32_t)");

// H.264 encode parameter structures matching libva/va_enc_h264.h ABI.
struct VAPictureH264 {
    VASurfaceID pictureId;
    uint32_t frameIdx;
    uint32_t flags;
    int32_t topFieldOrderCnt;
    int32_t bottomFieldOrderCnt;
    uint32_t vaReserved[4];
};

struct VAEncSequenceParameterBufferH264 {
    uint8_t seqParameterSetId;
    uint8_t levelIdc;
    uint32_t intraPeriod;
    uint32_t intraIdrPeriod;
    uint32_t ipPeriod;
    uint32_t bitsPerSecond;
    uint32_t maxNumRefFrames;
    uint16_t pictureWidthInMbs;
    uint16_t pictureHeightInMbs;
    uint32_t seqFieldsValue;
    uint8_t bitDepthLumaMinus8;
    uint8_t bitDepthChromaMinus8;
    uint8_t numRefFramesInPicOrderCntCycle;
    int32_t offsetForNonRefPic;
    int32_t offsetForTopToBottomField;
    int32_t offsetForRefFrame[256];
    uint8_t frameCroppingFlag;
    uint32_t frameCropLeftOffset;
    uint32_t frameCropRightOffset;
    uint32_t frameCropTopOffset;
    uint32_t frameCropBottomOffset;
    uint8_t vuiParametersPresentFlag;
    uint32_t vuiFieldsValue;
    uint8_t aspectRatioIdc;
    uint32_t sarWidth;
    uint32_t sarHeight;
    uint32_t numUnitsInTick;
    uint32_t timeScale;
    uint32_t vaReserved[4];
};

struct VAEncPictureParameterBufferH264 {
    VAPictureH264 currPic;
    VAPictureH264 referenceFrames[16];
    VABufferID codedBuf;
    uint8_t picParameterSetId;
    uint8_t seqParameterSetId;
    uint8_t lastPicture;
    uint16_t frameNum;
    uint8_t picInitQp;
    uint8_t numRefIdxL0ActiveMinus1;
    uint8_t numRefIdxL1ActiveMinus1;
    int8_t chromaQpIndexOffset;
    int8_t secondChromaQpIndexOffset;
    uint32_t picFieldsValue;
    uint32_t vaReserved[4];
};

struct VAEncSliceParameterBufferH264 {
    uint32_t macroblockAddress;
    uint32_t numMacroblocks;
    uint32_t macroblockInfo;
    uint8_t sliceType;
    uint8_t picParameterSetId;
    uint16_t idrPicId;
    uint16_t picOrderCntLsb;
    int32_t deltaPicOrderCntBottom;
    int32_t deltaPicOrderCnt[2];
    uint8_t directSpatialMvPredFlag;
    uint8_t numRefIdxActiveOverrideFlag;
    uint8_t numRefIdxL0ActiveMinus1;
    uint8_t numRefIdxL1ActiveMinus1;
    VAPictureH264 refPicList0[32];
    VAPictureH264 refPicList1[32];
    uint8_t lumaLog2WeightDenom;
    uint8_t chromaLog2WeightDenom;
    uint8_t lumaWeightL0Flag;
    int16_t lumaWeightL0[32];
    int16_t lumaOffsetL0[32];
    uint8_t chromaWeightL0Flag;
    int16_t chromaWeightL0[32][2];
    int16_t chromaOffsetL0[32][2];
    uint8_t lumaWeightL1Flag;
    int16_t lumaWeightL1[32];
    int16_t lumaOffsetL1[32];
    uint8_t chromaWeightL1Flag;
    int16_t chromaWeightL1[32][2];
    int16_t chromaOffsetL1[32][2];
    uint8_t cabacInitIdc;
    int8_t sliceQpDelta;
    uint8_t disableDeblockingFilterIdc;
    int8_t sliceAlphaC0OffsetDiv2;
    int8_t sliceBetaOffsetDiv2;
    uint32_t vaReserved[4];
};

// HEVC encode parameter structures matching libva/va_enc_hevc.h ABI.
struct VAPictureHEVC {
    VASurfaceID pictureId;
    int32_t picOrderCnt;
    uint32_t flags;
    uint32_t vaReserved[4];
};

struct VAEncSequenceParameterBufferHEVC {
    uint8_t generalProfileIdc;
    uint8_t generalLevelIdc;
    uint8_t generalTierFlag;
    uint32_t intraPeriod;
    uint32_t intraIdrPeriod;
    uint32_t ipPeriod;
    uint32_t bitsPerSecond;
    uint16_t picWidthInLumaSamples;
    uint16_t picHeightInLumaSamples;
    uint32_t seqFieldsValue;
    uint8_t log2MinLumaCodingBlockSizeMinus3;
    uint8_t log2DiffMaxMinLumaCodingBlockSize;
    uint8_t log2MinTransformBlockSizeMinus2;
    uint8_t log2DiffMaxMinTransformBlockSize;
    uint8_t maxTransformHierarchyDepthInter;
    uint8_t maxTransformHierarchyDepthIntra;
    uint32_t pcmSampleBitDepthLumaMinus1;
    uint32_t pcmSampleBitDepthChromaMinus1;
    uint32_t log2MinPcmLumaCodingBlockSizeMinus3;
    uint32_t log2MaxPcmLumaCodingBlockSizeMinus3;
    uint8_t vuiParametersPresentFlag;
    uint32_t vuiFieldsValue;
    uint8_t aspectRatioIdc;
    uint32_t sarWidth;
    uint32_t sarHeight;
    uint32_t vuiNumUnitsInTick;
    uint32_t vuiTimeScale;
    uint32_t sccFieldsValue;
    uint32_t vaReserved[7];
};

struct VAEncPictureParameterBufferHEVC {
    VAPictureHEVC decodedCurrPic;
    VAPictureHEVC referenceFrames[15];
    VABufferID codedBuf;
    uint8_t collocatedRefPicIndex;
    uint8_t lastPicture;
    uint16_t picInitQp;
    uint8_t diffCuQpDeltaDepth;
    int8_t ppsCbQpOffset;
    int8_t ppsCrQpOffset;
    uint8_t numTileColumnsMinus1;
    uint8_t numTileRowsMinus1;
    uint8_t columnWidthMinus1[19];
    uint8_t rowHeightMinus1[21];
    uint8_t log2ParallelMergeLevelMinus2;
    uint8_t ctuMaxBitsizeAllowed;
    uint8_t numRefIdxL0DefaultActiveMinus1;
    uint8_t numRefIdxL1DefaultActiveMinus1;
    uint8_t slicePicParameterSetId;
    uint8_t nalUnitType;
    uint32_t picFieldsValue;
    uint8_t hierarchicalLevelPlus1;
    uint32_t vaReserved[8];
};

struct VAEncSliceParameterBufferHEVC {
    uint32_t sliceSegmentAddress;
    uint32_t numCtuInSlice;
    uint8_t sliceType;
    uint8_t slicePicParameterSetId;
    uint8_t numRefIdxL0ActiveMinus1;
    uint8_t numRefIdxL1ActiveMinus1;
    VAPictureHEVC refPicList0[15];
    VAPictureHEVC refPicList1[15];
    uint8_t lumaLog2WeightDenom;
    int8_t deltaChromaLog2WeightDenom;
    int8_t deltaLumaWeightL0[15];
    int8_t lumaOffsetL0[15];
    int8_t deltaChromaWeightL0[15][2];
    int8_t chromaOffsetL0[15][2];
    int8_t deltaLumaWeightL1[15];
    int8_t lumaOffsetL1[15];
    int8_t deltaChromaWeightL1[15][2];
    int8_t chromaOffsetL1[15][2];
    uint32_t maxNumMergeCand;
    int8_t sliceQpDelta;
    int8_t sliceCbQpOffset;
    int8_t sliceCrQpOffset;
    int8_t sliceBetaOffsetDiv2;
    int8_t sliceTcOffsetDiv2;
    uint32_t sliceFieldsValue;
    uint32_t predWeightTableBitOffset;
    uint32_t predWeightTableBitLength;
    uint32_t vaReserved[8];
};

VAPictureHEVC invalidHevcPic() noexcept {
    VAPictureHEVC pic{};
    pic.pictureId = VA_INVALID_ID;
    pic.flags = 1U; // VA_PICTURE_HEVC_INVALID
    return pic;
}

struct VaApi {
    using GetDisplayDrmFn = VADisplay (*)(int);
    using InitializeFn = VAStatus (*)(VADisplay, int*, int*);
    using TerminateFn = VAStatus (*)(VADisplay);
    using QueryVendorStringFn = const char* (*)(VADisplay);
    using MaxNumProfilesFn = int (*)(VADisplay);
    using MaxNumEntrypointsFn = int (*)(VADisplay);
    using QueryConfigProfilesFn = VAStatus (*)(VADisplay, int*, int*);
    using QueryConfigEntrypointsFn = VAStatus (*)(VADisplay, int, int*, int*);
    using GetConfigAttributesFn = VAStatus (*)(VADisplay, int, int, VAConfigAttrib*, int);
    using CreateConfigFn = VAStatus (*)(VADisplay, int, int, VAConfigAttrib*, int, VAConfigID*);
    using DestroyConfigFn = VAStatus (*)(VADisplay, VAConfigID);
    using CreateSurfacesFn = VAStatus (*)(VADisplay, unsigned int, unsigned int, unsigned int,
                                          VASurfaceID*, unsigned int, VASurfaceAttrib*,
                                          unsigned int);
    using DestroySurfacesFn = VAStatus (*)(VADisplay, VASurfaceID*, int);
    using CreateContextFn = VAStatus (*)(VADisplay, VAConfigID, int, int, int, VASurfaceID*, int,
                                         VAContextID*);
    using DestroyContextFn = VAStatus (*)(VADisplay, VAContextID);
    using CreateBufferFn = VAStatus (*)(VADisplay, VAContextID, int, unsigned int, unsigned int,
                                        void*, VABufferID*);
    using DestroyBufferFn = VAStatus (*)(VADisplay, VABufferID);
    using MapBufferFn = VAStatus (*)(VADisplay, VABufferID, void**);
    using UnmapBufferFn = VAStatus (*)(VADisplay, VABufferID);
    using BeginPictureFn = VAStatus (*)(VADisplay, VAContextID, VASurfaceID);
    using RenderPictureFn = VAStatus (*)(VADisplay, VAContextID, VABufferID*, int);
    using EndPictureFn = VAStatus (*)(VADisplay, VAContextID);
    using SyncSurfaceFn = VAStatus (*)(VADisplay, VASurfaceID);
    using DeriveImageFn = VAStatus (*)(VADisplay, VASurfaceID, VAImage*);
    using CreateImageFn = VAStatus (*)(VADisplay, VAImageFormat*, int, int, VAImage*);
    using PutImageFn = VAStatus (*)(VADisplay, VASurfaceID, VAImageID, int, int, unsigned int,
                                    unsigned int, int, int, unsigned int, unsigned int);
    using DestroyImageFn = VAStatus (*)(VADisplay, VAImageID);

    GetDisplayDrmFn getDisplayDrm = nullptr;
    InitializeFn initialize = nullptr;
    TerminateFn terminate = nullptr;
    QueryVendorStringFn queryVendorString = nullptr;
    MaxNumProfilesFn maxNumProfiles = nullptr;
    MaxNumEntrypointsFn maxNumEntrypoints = nullptr;
    QueryConfigProfilesFn queryConfigProfiles = nullptr;
    QueryConfigEntrypointsFn queryConfigEntrypoints = nullptr;
    GetConfigAttributesFn getConfigAttributes = nullptr;
    CreateConfigFn createConfig = nullptr;
    DestroyConfigFn destroyConfig = nullptr;
    CreateSurfacesFn createSurfaces = nullptr;
    DestroySurfacesFn destroySurfaces = nullptr;
    CreateContextFn createContext = nullptr;
    DestroyContextFn destroyContext = nullptr;
    CreateBufferFn createBuffer = nullptr;
    DestroyBufferFn destroyBuffer = nullptr;
    MapBufferFn mapBuffer = nullptr;
    UnmapBufferFn unmapBuffer = nullptr;
    BeginPictureFn beginPicture = nullptr;
    RenderPictureFn renderPicture = nullptr;
    EndPictureFn endPicture = nullptr;
    SyncSurfaceFn syncSurface = nullptr;
    DeriveImageFn deriveImage = nullptr;
    CreateImageFn createImage = nullptr;
    PutImageFn putImage = nullptr;
    DestroyImageFn destroyImage = nullptr;

    DynamicLibrary libva;
    DynamicLibrary libvaDrm;

    bool load() {
        if (libva.isOpen() && libvaDrm.isOpen()) return true;
        constexpr std::array<const char*, 2> VA_NAMES = {"libva.so.2", "libva.so"};
        constexpr std::array<const char*, 2> VA_DRM_NAMES = {"libva-drm.so.2", "libva-drm.so"};
        if (!libva.openFirst(VA_NAMES, /*noDelete=*/true) ||
            !libvaDrm.openFirst(VA_DRM_NAMES, /*noDelete=*/true)) {
            libva.close();
            libvaDrm.close();
            return false;
        }
        const bool ok =
            libvaDrm.load("vaGetDisplayDRM", getDisplayDrm) &&
            libva.load("vaInitialize", initialize) && libva.load("vaTerminate", terminate) &&
            libva.load("vaQueryVendorString", queryVendorString) &&
            libva.load("vaMaxNumProfiles", maxNumProfiles) &&
            libva.load("vaMaxNumEntrypoints", maxNumEntrypoints) &&
            libva.load("vaQueryConfigProfiles", queryConfigProfiles) &&
            libva.load("vaQueryConfigEntrypoints", queryConfigEntrypoints) &&
            libva.load("vaGetConfigAttributes", getConfigAttributes) &&
            libva.load("vaCreateConfig", createConfig) &&
            libva.load("vaDestroyConfig", destroyConfig) &&
            libva.load("vaCreateSurfaces", createSurfaces) &&
            libva.load("vaDestroySurfaces", destroySurfaces) &&
            libva.load("vaCreateContext", createContext) &&
            libva.load("vaDestroyContext", destroyContext) &&
            libva.load("vaCreateBuffer", createBuffer) &&
            libva.load("vaDestroyBuffer", destroyBuffer) && libva.load("vaMapBuffer", mapBuffer) &&
            libva.load("vaUnmapBuffer", unmapBuffer) &&
            libva.load("vaBeginPicture", beginPicture) &&
            libva.load("vaRenderPicture", renderPicture) &&
            libva.load("vaEndPicture", endPicture) && libva.load("vaSyncSurface", syncSurface) &&
            libva.load("vaDeriveImage", deriveImage) && libva.load("vaDestroyImage", destroyImage);
        if (!ok) {
            libva.close();
            libvaDrm.close();
            return false;
        }
        createImage = libva.loadOptional<CreateImageFn>("vaCreateImage");
        putImage = libva.loadOptional<PutImageFn>("vaPutImage");
        return true;
    }
};

uint32_t readSysfsHex(const std::filesystem::path& path) {
    std::ifstream f(path);
    std::string line;
    if (!std::getline(f, line)) return 0;
    std::string_view sv(line);
    if (sv.starts_with("0x") || sv.starts_with("0X")) sv.remove_prefix(2);
    uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value, 16);
    if (ec != std::errc{} || ptr == sv.data()) return 0;
    return value;
}

std::string friendlyGpuName(uint32_t vendorId, const std::string& vendorStr) {
    const size_t forPos = vendorStr.find(" for ");
    if (forPos != std::string::npos && forPos + 5 < vendorStr.size()) {
        std::string extracted = vendorStr.substr(forPos + 5);
        const size_t paren = extracted.find(" (");
        if (paren != std::string::npos) extracted.resize(paren);
        if (!extracted.empty()) return extracted;
    }
    if (vendorId == 0x1002U) return "AMD Radeon Graphics";
    if (vendorId == 0x8086U) return "Intel Graphics";
    if (vendorId == 0x10DEU) return "NVIDIA Graphics";
    return vendorStr.empty() ? std::string("Linux GPU") : vendorStr;
}

VAPictureH264 invalidH264Pic() noexcept {
    VAPictureH264 pic{};
    pic.pictureId = VA_INVALID_ID;
    pic.flags = 1U; // VA_PICTURE_H264_INVALID
    return pic;
}

} // namespace

std::vector<LinuxRenderNodeProbe> probeVaapiNodes(std::string_view captureRenderNode) {
    std::vector<LinuxRenderNodeProbe> out;
    VaApi api;
    if (!api.load()) return out;

    for (int idx = 128; idx < 136; idx++) {
        const std::string nodePath = "/dev/dri/renderD" + std::to_string(idx);
        const int fd = ::open(nodePath.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        LinuxRenderNodeProbe probe;
        probe.devicePath = nodePath;
        probe.matchesCaptureGpu = !captureRenderNode.empty() && captureRenderNode == nodePath;
        const std::filesystem::path sysBase =
            std::filesystem::path("/sys/class/drm") / ("renderD" + std::to_string(idx)) / "device";
        probe.vendorId = readSysfsHex(sysBase / "vendor");

        VADisplay dpy = api.getDisplayDrm(fd);
        int major = 0;
        int minor = 0;
        if (dpy != nullptr && api.initialize(dpy, &major, &minor) == VA_STATUS_SUCCESS) {
            probe.vaapiDriverLoaded = true;
            const char* const vendorRaw = api.queryVendorString(dpy);
            probe.driverVendor = vendorRaw != nullptr ? vendorRaw : "";
            probe.gpuName = friendlyGpuName(probe.vendorId, probe.driverVendor);

            const int maxProf = std::max(api.maxNumProfiles(dpy), 1);
            const int maxEp = std::max(api.maxNumEntrypoints(dpy), 1);
            std::vector<int> profiles(static_cast<size_t>(maxProf), 0);
            std::vector<int> eps(static_cast<size_t>(maxEp), 0);
            int numProf = 0;
            if (api.queryConfigProfiles(dpy, profiles.data(), &numProf) == VA_STATUS_SUCCESS) {
                for (int p = 0; p < numProf; p++) {
                    const int prof = profiles[static_cast<size_t>(p)];
                    int numEp = 0;
                    if (api.queryConfigEntrypoints(dpy, prof, eps.data(), &numEp) !=
                        VA_STATUS_SUCCESS) {
                        continue;
                    }
                    bool hasEnc = false;
                    bool hasEncLp = false;
                    for (int e = 0; e < numEp; e++) {
                        const int ep = eps[static_cast<size_t>(e)];
                        if (ep == VA_ENTRYPOINT_VLD || ep == VA_ENTRYPOINT_VIDEO_PROC) {
                            probe.vaapiHasDecodeOrVpp = true;
                        }
                        if (ep == VA_ENTRYPOINT_ENC_SLICE) hasEnc = true;
                        if (ep == VA_ENTRYPOINT_ENC_SLICE_LP) hasEncLp = true;
                    }
                    const bool isH264 = prof == VA_PROFILE_H264_HIGH ||
                                        prof == VA_PROFILE_H264_MAIN ||
                                        prof == VA_PROFILE_H264_CONSTRAINED_BASELINE;
                    const bool isHevcMain = prof == VA_PROFILE_HEVC_MAIN;
                    const bool isHevcMain10 = prof == VA_PROFILE_HEVC_MAIN10;
                    const bool isHevc = isHevcMain || isHevcMain10;
                    const bool isAv1 = prof == VA_PROFILE_AV1_PROFILE0;
                    if (isH264 && (hasEnc || hasEncLp)) {
                        probe.vaapiHasH264Encode = true;
                        if (hasEncLp) probe.vaapiHasLowPowerH264 = true;
                    }
                    if (isHevc && (hasEnc || hasEncLp)) {
                        probe.vaapiHasHevcEncode = true;
                        if (isHevcMain10) probe.vaapiHasHevcMain10Encode = true;
                        if (hasEncLp) probe.vaapiHasLowPowerHevc = true;
                    }
                    if (isAv1 && (hasEnc || hasEncLp)) { probe.vaapiHasAv1Encode = true; }
                    if ((isH264 || isHevc) && (hasEnc || hasEncLp)) {
                        const int chosenEp =
                            hasEncLp ? VA_ENTRYPOINT_ENC_SLICE_LP : VA_ENTRYPOINT_ENC_SLICE;
                        VAConfigAttrib attrs[2] = {{VA_ATTRIB_MAX_PICTURE_WIDTH, 0},
                                                   {VA_ATTRIB_MAX_PICTURE_HEIGHT, 0}};
                        if (api.getConfigAttributes(dpy, prof, chosenEp, attrs, 2) ==
                            VA_STATUS_SUCCESS) {
                            if (attrs[0].value != 0xFFFFFFFFU && attrs[0].value > probe.maxWidth) {
                                probe.maxWidth = attrs[0].value;
                            }
                            if (attrs[1].value != 0xFFFFFFFFU && attrs[1].value > probe.maxHeight) {
                                probe.maxHeight = attrs[1].value;
                            }
                        }
                    }
                }
            }
            // Check VPP on VAProfileNone too (for stock Mesa detection).
            int vppNum = 0;
            if (api.queryConfigEntrypoints(dpy, VA_PROFILE_NONE, eps.data(), &vppNum) ==
                VA_STATUS_SUCCESS) {
                for (int e = 0; e < vppNum; e++) {
                    if (eps[static_cast<size_t>(e)] == VA_ENTRYPOINT_VIDEO_PROC) {
                        probe.vaapiHasDecodeOrVpp = true;
                    }
                }
            }
            api.terminate(dpy);
            out.push_back(std::move(probe));
        }
        ::close(fd);
    }
    return out;
}

struct VaapiEncoder::Impl {
    VaApi api;
    int drmFd = -1;
    VADisplay dpy = nullptr;

    VAConfigID encConfig = VA_INVALID_ID;
    VAContextID encCtx = VA_INVALID_ID;
    VAConfigID vppConfig = VA_INVALID_ID;
    VAContextID vppCtx = VA_INVALID_ID;

    VASurfaceID inputSurface = VA_INVALID_ID;
    VASurfaceID reconSurfaces[2] = {VA_INVALID_ID, VA_INVALID_ID};
    VABufferID codedBuf = VA_INVALID_ID;
    VAImage cpuUploadImage{};
    bool hasCpuUploadImage = false;

    PictureStart params;
    int profile = VA_PROFILE_H264_MAIN;
    bool isHevc = false;
    bool isHdr10 = false;
    uint32_t currentBps = 0;
    BitrateReconfigGate bitrateGate;
    uint32_t frameNum = 0;
    uint32_t reconIdx = 0;
    uint16_t idrPicId = 0;
    bool hasPrevFrame = false;

    std::vector<uint8_t> packedVps;
    std::vector<uint8_t> packedSps;
    std::vector<uint8_t> packedPps;
    std::vector<uint8_t> stagingNv12;
    std::vector<uint16_t> stagingP010;
    std::vector<uint8_t> rawCodedBuf;
    std::vector<uint8_t> outputBuf;

    void destroyAll() noexcept {
        if (dpy != nullptr && api.libva.isOpen()) {
            if (hasCpuUploadImage) {
                api.destroyImage(dpy, cpuUploadImage.imageId);
                hasCpuUploadImage = false;
                cpuUploadImage = {};
            }
            if (codedBuf != VA_INVALID_ID) api.destroyBuffer(dpy, codedBuf);
            if (encCtx != VA_INVALID_ID) api.destroyContext(dpy, encCtx);
            if (encConfig != VA_INVALID_ID) api.destroyConfig(dpy, encConfig);
            if (vppCtx != VA_INVALID_ID) api.destroyContext(dpy, vppCtx);
            if (vppConfig != VA_INVALID_ID) api.destroyConfig(dpy, vppConfig);
            if (inputSurface != VA_INVALID_ID) api.destroySurfaces(dpy, &inputSurface, 1);
            if (reconSurfaces[0] != VA_INVALID_ID) api.destroySurfaces(dpy, reconSurfaces, 2);
            api.terminate(dpy);
        }
        dpy = nullptr;
        if (drmFd >= 0) {
            ::close(drmFd);
            drmFd = -1;
        }
    }

    static uint32_t queryDmaBufObjectSize(int fd, uint32_t fallbackEnd) noexcept {
        if (fd >= 0) {
            const off_t end = ::lseek(fd, 0, SEEK_END);
            if (end > 0) return static_cast<uint32_t>(end);
        }
        return fallbackEnd;
    }

    static bool sameDmaBufFile(int fdA, int fdB) noexcept {
        if (fdA == fdB) return true;
        if (fdA < 0 || fdB < 0) return false;
        struct stat stA{};
        struct stat stB{};
        return ::fstat(fdA, &stA) == 0 && ::fstat(fdB, &stB) == 0 && stA.st_dev == stB.st_dev &&
               stA.st_ino == stB.st_ino;
    }

    bool submitDmaBufVpp(const CapturedFrame& frame) {
        if (vppCtx == VA_INVALID_ID || !frame.isDmaBuf || frame.numPlanes == 0U) return false;
        const uint32_t planes = std::min<uint32_t>(frame.numPlanes, 4U);
        if (frame.dmaBufFd[0] >= 0) {
            // Mandatory explicit/implicit read fence wait before GPU import prevents
            // encoding stale or partially rendered tiles.
            static_cast<void>(synchronizeDmaBufForRead(frame.dmaBufFd[0]));
        }
        VADRMPRIMESurfaceDescriptor desc{};
        desc.fourcc = frame.drmFormat;
        desc.width = frame.width;
        desc.height = frame.height;
        desc.numObjects = 0U;
        desc.numLayers = 1U;
        desc.layers[0].drmFormat = frame.drmFormat;
        desc.layers[0].numPlanes = planes;

        for (uint32_t i = 0; i < planes; i++) {
            const int fd = frame.dmaBufFd[i];
            if (fd < 0) return false;
            const bool isYuv420 =
                (frame.drmFormat == FOURCC_NV12 || frame.drmFormat == FOURCC_P010);
            const uint32_t planeH = (isYuv420 && i > 0U) ? (frame.height / 2U) : frame.height;
            const uint32_t planeEnd = frame.planeOffset[i] + frame.planeStride[i] * planeH;
            const uint32_t queriedSize = queryDmaBufObjectSize(fd, planeEnd);

            uint32_t objIdx = desc.numObjects;
            for (uint32_t j = 0; j < desc.numObjects; j++) {
                if (sameDmaBufFile(desc.objects[j].fd, fd)) {
                    objIdx = j;
                    break;
                }
            }
            if (objIdx == desc.numObjects) {
                desc.objects[objIdx].fd = fd;
                desc.objects[objIdx].size = queriedSize;
                desc.objects[objIdx].drmFormatModifier = frame.drmModifier;
                ++desc.numObjects;
            } else {
                desc.objects[objIdx].size = std::max(desc.objects[objIdx].size, queriedSize);
            }
            desc.layers[0].objectIndex[i] = objIdx;
            desc.layers[0].offset[i] = frame.planeOffset[i];
            desc.layers[0].pitch[i] = frame.planeStride[i];
        }

        VASurfaceAttrib attribs[2]{};
        attribs[0].type = VA_SURFACE_ATTRIB_MEM_TYPE;
        attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attribs[0].value.type = VA_GENERIC_VALUE_TYPE_INTEGER;
        attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
        attribs[1].type = VA_SURFACE_ATTRIB_EXT_BUF_DESC;
        attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attribs[1].value.type = VA_GENERIC_VALUE_TYPE_POINTER;
        attribs[1].value.value.p = &desc;

        uint32_t rtFmt = VA_RT_FORMAT_RGB32;
        if (frame.drmFormat == FOURCC_NV12) {
            rtFmt = VA_RT_FORMAT_YUV420;
        } else if (frame.drmFormat == FOURCC_P010) {
            rtFmt = VA_RT_FORMAT_YUV420_10;
        } else if (frame.drmFormat == FOURCC_XRGB2101010 || frame.drmFormat == FOURCC_ARGB2101010 ||
                   frame.drmFormat == FOURCC_XBGR2101010 || frame.drmFormat == FOURCC_ABGR2101010) {
            rtFmt = VA_RT_FORMAT_RGB32_10;
        }
        VASurfaceID imported = VA_INVALID_ID;
        if (api.createSurfaces(dpy, rtFmt, frame.width, frame.height, &imported, 1, attribs, 2) !=
            VA_STATUS_SUCCESS) {
            return false;
        }

        VARectangle srcRect{0, 0, static_cast<uint16_t>(frame.width),
                            static_cast<uint16_t>(frame.height)};
        VARectangle dstRect{0, 0, static_cast<uint16_t>(params.video.width),
                            static_cast<uint16_t>(params.video.height)};
        VAProcPipelineParameterBuffer vpp{};
        vpp.surface = imported;
        vpp.surfaceRegion = &srcRect;
        vpp.surfaceColorStandard =
            static_cast<int>(isHdr10 ? VA_COLOR_STANDARD_BT2020 : VA_COLOR_STANDARD_BT709);
        vpp.outputRegion = &dstRect;
        vpp.outputColorStandard =
            static_cast<int>(isHdr10 ? VA_COLOR_STANDARD_BT2020 : VA_COLOR_STANDARD_BT709);
        vpp.filterFlags = isHdr10 ? 0U : VA_SRC_BT709;
        const bool isYuvInput = (frame.drmFormat == FOURCC_NV12 || frame.drmFormat == FOURCC_P010);
        vpp.inputColorProperties.colorRange =
            isYuvInput ? VA_SOURCE_RANGE_REDUCED : VA_SOURCE_RANGE_FULL;
        vpp.inputColorProperties.colourPrimaries =
            isHdr10 ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709;
        vpp.inputColorProperties.transferCharacteristics =
            isHdr10 ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709;
        vpp.inputColorProperties.matrixCoefficients =
            isHdr10 ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709;
        vpp.outputColorProperties.colorRange = VA_SOURCE_RANGE_REDUCED;
        vpp.outputColorProperties.colourPrimaries =
            isHdr10 ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709;
        vpp.outputColorProperties.transferCharacteristics =
            isHdr10 ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709;
        vpp.outputColorProperties.matrixCoefficients =
            isHdr10 ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709;

        VABufferID vppBuf = VA_INVALID_ID;
        bool ok = false;
        if (api.createBuffer(dpy, vppCtx, VA_BUF_PROC_PIPELINE_PARAM, sizeof(vpp), 1, &vpp,
                             &vppBuf) == VA_STATUS_SUCCESS) {
            if (api.beginPicture(dpy, vppCtx, inputSurface) == VA_STATUS_SUCCESS &&
                api.renderPicture(dpy, vppCtx, &vppBuf, 1) == VA_STATUS_SUCCESS &&
                api.endPicture(dpy, vppCtx) == VA_STATUS_SUCCESS) {
                ok = true;
            }
            api.destroyBuffer(dpy, vppBuf);
        }
        api.destroySurfaces(dpy, &imported, 1);
        return ok;
    }

    bool copyStagingIntoImage(const VAImage& img, uint32_t w, uint32_t h, size_t yCount) {
        void* mapped = nullptr;
        if (api.mapBuffer(dpy, img.buf, &mapped) != VA_STATUS_SUCCESS || mapped == nullptr) {
            return false;
        }
        auto* const base = static_cast<uint8_t*>(mapped);
        if (isHdr10) {
            const size_t rowBytes = size_t{w} * 2U;
            const auto* const srcY = reinterpret_cast<const uint8_t*>(stagingP010.data());
            const auto* const srcUv = reinterpret_cast<const uint8_t*>(stagingP010.data() + yCount);
            for (uint32_t row = 0; row < h; row++) {
                std::memcpy(base + img.offsets[0] + size_t{row} * img.pitches[0],
                            srcY + size_t{row} * rowBytes, rowBytes);
            }
            for (uint32_t row = 0; row < h / 2U; row++) {
                std::memcpy(base + img.offsets[1] + size_t{row} * img.pitches[1],
                            srcUv + size_t{row} * rowBytes, rowBytes);
            }
        } else {
            for (uint32_t row = 0; row < h; row++) {
                std::memcpy(base + img.offsets[0] + size_t{row} * img.pitches[0],
                            stagingNv12.data() + size_t{row} * w, w);
            }
            for (uint32_t row = 0; row < h / 2U; row++) {
                std::memcpy(base + img.offsets[1] + size_t{row} * img.pitches[1],
                            stagingNv12.data() + yCount + size_t{row} * w, w);
            }
        }
        api.unmapBuffer(dpy, img.buf);
        return true;
    }

    bool uploadCpuFrame(const CapturedFrame& frame) {
        if (frame.data == nullptr) return false;
        const uint32_t w = params.video.width;
        const uint32_t h = params.video.height;
        const size_t yCount = size_t{w} * h;
        const size_t uvCount = size_t{w} * (h / 2U);
        const PixelSource ps{frame.data,   frame.dataSize, frame.width,
                             frame.height, frame.stride,   frame.drmFormat};
        if (isHdr10) {
            if (stagingP010.size() < yCount + uvCount) stagingP010.resize(yCount + uvCount);
            const P010Dest dst{
                stagingP010.data(), w * 2U, stagingP010.data() + yCount, w * 2U, w, h};
            if (!convertToP010Bt2020Pq(ps, dst)) return false;
        } else {
            if (stagingNv12.size() < yCount + uvCount) stagingNv12.resize(yCount + uvCount);
            const Nv12Dest dst{stagingNv12.data(), w, stagingNv12.data() + yCount, w, w, h};
            if (!convertToNv12Bt709(ps, dst)) return false;
        }

        // Fast path: vaDeriveImage when the driver allows direct linear mapping.
        VAImage img{};
        if (api.deriveImage(dpy, inputSurface, &img) == VA_STATUS_SUCCESS) {
            const bool ok = copyStagingIntoImage(img, w, h, yCount);
            api.destroyImage(dpy, img.imageId);
            if (ok) return true;
        }

        // Portable path for tiled Intel iHD (Gen12/Xe/Arc) and AMD radeonsi/VCN:
        // upload via a reusable VAImage + vaPutImage.
        if (api.createImage == nullptr || api.putImage == nullptr) return false;
        if (!hasCpuUploadImage) {
            VAImageFormat fmt{};
            fmt.fourcc = isHdr10 ? FOURCC_P010 : FOURCC_NV12;
            fmt.byteOrder = 1U; // VA_LSB_FIRST
            fmt.bitsPerPixel = isHdr10 ? 24U : 12U;
            if (api.createImage(dpy, &fmt, static_cast<int>(w), static_cast<int>(h),
                                &cpuUploadImage) != VA_STATUS_SUCCESS) {
                return false;
            }
            hasCpuUploadImage = true;
        }
        if (!copyStagingIntoImage(cpuUploadImage, w, h, yCount)) return false;
        return api.putImage(dpy, inputSurface, cpuUploadImage.imageId, 0, 0, w, h, 0, 0, w, h) ==
               VA_STATUS_SUCCESS;
    }

    VABufferID makeMiscRateControlBuf(uint32_t bps) {
        VaMiscRateControlLayout param{};
        param.type = VA_MISC_PARAM_TYPE_RATE_CONTROL;
        param.bitsPerSecond = bps;
        param.targetPercentage = 95;
        param.windowSize = 1000;
        param.initialQp = 26;
        param.minQp = 14;
        param.maxQp = 48;
        VABufferID id = VA_INVALID_ID;
        api.createBuffer(dpy, encCtx, VA_BUF_ENC_MISC_PARAM, sizeof(param), 1, &param, &id);
        return id;
    }

    VABufferID makeMiscHrdBuf(uint32_t bps) {
        VaMiscHrdLayout param{};
        const uint32_t fps = std::max(params.video.fps, 1U);
        const uint32_t oneFrameBits = std::max<uint32_t>(bps / fps, 32768U);
        param.type = VA_MISC_PARAM_TYPE_HRD;
        param.initialBufferFullness = oneFrameBits;
        param.bufferSize = oneFrameBits;
        VABufferID id = VA_INVALID_ID;
        api.createBuffer(dpy, encCtx, VA_BUF_ENC_MISC_PARAM, sizeof(param), 1, &param, &id);
        return id;
    }

    VABufferID makeMiscFramerateBuf() {
        VaMiscFrameRateLayout param{};
        param.type = VA_MISC_PARAM_TYPE_FRAMERATE;
        param.framerate = std::max(params.video.fps, 1U);
        VABufferID id = VA_INVALID_ID;
        api.createBuffer(dpy, encCtx, VA_BUF_ENC_MISC_PARAM, sizeof(param), 1, &param, &id);
        return id;
    }
};

VaapiEncoder::VaapiEncoder(std::string renderNodePath)
    : renderNodePath_(std::move(renderNodePath)) {}

VaapiEncoder::~VaapiEncoder() { VaapiEncoder::stop(); }

PictureStartResult VaapiEncoder::start(const PictureStart& what, uint32_t /*srcWidth*/,
                                       uint32_t /*srcHeight*/) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Encode;

    const bool wantHevc = (what.video.codec == VideoCodec::Hevc);
    const bool wantHdr10 = wantHevc && what.video.hdr10 && what.hdrMode != HdrMode::Sdr;

    auto st = std::make_unique<Impl>();
    if (!st->api.load()) {
        res.reason = PictureReason::GraphicsFailed;
        res.detail = "libva.so.2 / libva-drm.so.2 could not be loaded.";
        return res;
    }
    const std::string node =
        renderNodePath_.empty() ? std::string("/dev/dri/renderD128") : renderNodePath_;
    st->drmFd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (st->drmFd < 0) {
        res.detail = "Could not open DRM render node " + node;
        return res;
    }
    st->dpy = st->api.getDisplayDrm(st->drmFd);
    int major = 0;
    int minor = 0;
    const VAStatus initSt = st->dpy != nullptr ? st->api.initialize(st->dpy, &major, &minor) : -1;
    if (initSt != VA_STATUS_SUCCESS) {
        st->destroyAll();
        res.detail = "vaInitialize failed.";
        res.code = initSt;
        return res;
    }

    // Pick profile & entrypoint (preferring VAEntrypointEncSliceLP over EncSlice).
    std::vector<int> candidates;
    if (wantHevc) {
        if (wantHdr10) {
            candidates = {VA_PROFILE_HEVC_MAIN10};
        } else {
            candidates = {VA_PROFILE_HEVC_MAIN};
        }
    } else {
        candidates = {VA_PROFILE_H264_HIGH, VA_PROFILE_H264_MAIN,
                      VA_PROFILE_H264_CONSTRAINED_BASELINE};
    }

    int chosenProfile = -1;
    int chosenEp = -1;
    const int maxEp = std::max(st->api.maxNumEntrypoints(st->dpy), 1);
    std::vector<int> eps(static_cast<size_t>(maxEp), 0);
    for (const int prof : candidates) {
        int count = 0;
        if (st->api.queryConfigEntrypoints(st->dpy, prof, eps.data(), &count) !=
            VA_STATUS_SUCCESS) {
            continue;
        }
        bool hasLp = false;
        bool hasStd = false;
        for (int i = 0; i < count; i++) {
            if (eps[static_cast<size_t>(i)] == VA_ENTRYPOINT_ENC_SLICE_LP) hasLp = true;
            if (eps[static_cast<size_t>(i)] == VA_ENTRYPOINT_ENC_SLICE) hasStd = true;
        }
        if (hasLp || hasStd) {
            chosenProfile = prof;
            chosenEp = hasLp ? VA_ENTRYPOINT_ENC_SLICE_LP : VA_ENTRYPOINT_ENC_SLICE;
            break;
        }
    }
    if (chosenProfile < 0) {
        st->destroyAll();
        res.reason = PictureReason::NoEncoder;
        res.detail = wantHdr10  ? "VA-API driver exposes no HEVC Main10 (10-bit) encode entrypoint."
                     : wantHevc ? "VA-API driver exposes no HEVC encode entrypoint."
                                : "VA-API driver exposes no H.264 encode entrypoint.";
        return res;
    }
    st->profile = chosenProfile;
    st->isHevc = wantHevc;
    st->isHdr10 = (chosenProfile == VA_PROFILE_HEVC_MAIN10);
    st->params = what;
    st->currentBps =
        static_cast<uint32_t>(std::clamp<uint64_t>(what.bitsPerSecond, 500'000ULL, 100'000'000ULL));

    const uint32_t surfaceRtFmt = st->isHdr10 ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    VAConfigAttrib encAttribs[3]{};
    encAttribs[0] = {VA_ATTRIB_RT_FORMAT, surfaceRtFmt};
    encAttribs[1] = {VA_ATTRIB_RATE_CONTROL, VA_RC_CBR};
    int encAttribCount = 2;

    VAConfigAttrib packedQuery = {VA_ATTRIB_ENC_PACKED_HEADERS, 0U};
    if (st->api.getConfigAttributes(st->dpy, chosenProfile, chosenEp, &packedQuery, 1) ==
            VA_STATUS_SUCCESS &&
        packedQuery.value != VA_INVALID_ID) {
        constexpr uint32_t DESIRED_PACKED = VA_ENC_PACKED_HEADER_SEQUENCE |
                                            VA_ENC_PACKED_HEADER_PICTURE |
                                            VA_ENC_PACKED_HEADER_RAW_DATA;
        const uint32_t supportedPacked = packedQuery.value & DESIRED_PACKED;
        if (supportedPacked != 0U) {
            encAttribs[encAttribCount++] = {VA_ATTRIB_ENC_PACKED_HEADERS, supportedPacked};
        }
    }
    const VAStatus cfgSt = st->api.createConfig(st->dpy, chosenProfile, chosenEp, encAttribs,
                                                encAttribCount, &st->encConfig);
    if (cfgSt != VA_STATUS_SUCCESS) {
        st->destroyAll();
        res.detail = "vaCreateConfig for VA-API encode failed.";
        res.code = cfgSt;
        return res;
    }

    const uint32_t w = what.video.width;
    const uint32_t h = what.video.height;
    VASurfaceAttrib pixAttrib{};
    pixAttrib.type = VA_SURFACE_ATTRIB_PIXEL_FORMAT;
    pixAttrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
    pixAttrib.value.type = VA_GENERIC_VALUE_TYPE_INTEGER;
    pixAttrib.value.value.i = static_cast<int32_t>(st->isHdr10 ? FOURCC_P010 : FOURCC_NV12);

    if (st->api.createSurfaces(st->dpy, surfaceRtFmt, w, h, &st->inputSurface, 1, &pixAttrib, 1) !=
            VA_STATUS_SUCCESS ||
        st->api.createSurfaces(st->dpy, surfaceRtFmt, w, h, st->reconSurfaces, 2, &pixAttrib, 1) !=
            VA_STATUS_SUCCESS) {
        st->destroyAll();
        res.detail = "vaCreateSurfaces for VA-API encode failed.";
        return res;
    }

    VASurfaceID ctxSurfaces[3] = {st->inputSurface, st->reconSurfaces[0], st->reconSurfaces[1]};
    if (st->api.createContext(st->dpy, st->encConfig, static_cast<int>(w), static_cast<int>(h), 1,
                              ctxSurfaces, 3, &st->encCtx) != VA_STATUS_SUCCESS) {
        st->destroyAll();
        res.detail = "vaCreateContext for VA-API encode failed.";
        return res;
    }

    const uint32_t codedSize = std::max<uint32_t>(what.maxFrameBytes, w * h * 2U);
    if (st->api.createBuffer(st->dpy, st->encCtx, VA_BUF_ENC_CODED, codedSize, 1, nullptr,
                             &st->codedBuf) != VA_STATUS_SUCCESS) {
        st->destroyAll();
        res.detail = "vaCreateBuffer for coded bitstream failed.";
        return res;
    }

    // Optional VPP context for zero-copy DMA-BUF RGB/BGRx -> BT.709 NV12 or BT.2020 PQ P010.
    if (st->api.createConfig(st->dpy, VA_PROFILE_NONE, VA_ENTRYPOINT_VIDEO_PROC, nullptr, 0,
                             &st->vppConfig) == VA_STATUS_SUCCESS) {
        if (st->api.createContext(st->dpy, st->vppConfig, static_cast<int>(w), static_cast<int>(h),
                                  0, &st->inputSurface, 1, &st->vppCtx) != VA_STATUS_SUCCESS) {
            st->api.destroyConfig(st->dpy, st->vppConfig);
            st->vppConfig = VA_INVALID_ID;
            st->vppCtx = VA_INVALID_ID;
        }
    }

    PackedHeaderParams hp;
    hp.width = w;
    hp.height = h;
    hp.fps = what.video.fps;
    hp.maxRefFrames = 1U;
    hp.hdr10 = st->isHdr10;
    if (st->isHevc) {
        hp.levelIdc = (w > 1920U || h > 1080U) ? 150U : 120U;
        st->packedVps = buildHevcVpsNal(hp);
        st->packedSps = buildHevcSpsNal(hp);
        st->packedPps = buildHevcPpsNal(hp);
    } else {
        hp.profileIdc = chosenProfile == VA_PROFILE_H264_HIGH   ? 100U
                        : chosenProfile == VA_PROFILE_H264_MAIN ? 77U
                                                                : 66U;
        hp.levelIdc = 42U;
        hp.cabac = chosenProfile != VA_PROFILE_H264_CONSTRAINED_BASELINE;
        st->packedSps = buildH264SpsNal(hp);
        st->packedPps = buildH264PpsNal(hp);
    }
    const size_t initialReserve = std::min<uint32_t>(codedSize, 2U * 1024U * 1024U);
    st->rawCodedBuf.reserve(initialReserve);
    st->outputBuf.reserve(initialReserve);

    impl_ = std::move(st);
    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

LinuxEncodeResult VaapiEncoder::encode(const LinuxEncodeRequest& req) {
    LinuxEncodeResult out;
    if (!impl_) return out;

    bool bitrateChanged = false;
    if (!req.stillAgain && req.order.bitsPerSecond > 0ULL) {
        const uint64_t targetBps =
            std::clamp<uint64_t>(req.order.bitsPerSecond, 500'000ULL, 100'000'000ULL);
        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
        if (impl_->bitrateGate.shouldReconfigure(impl_->currentBps, targetBps, nowUs)) {
            if (reconfigureBitrate(targetBps)) {
                impl_->bitrateGate.record(nowUs);
                bitrateChanged = true;
            }
        }
    }

    // On `Again`, or on static-screen Keyframe/Repair where the capture DMA-BUF fd
    // was already imported into `inputSurface` and returned to PipeWire, keep the
    // cached GPU NV12/P010 surface untouched so zero pixel upload occurs and closed
    // fds never demote DMA-BUF to CPU SHM.
    const bool reuseCachedSurface =
        impl_->hasPrevFrame &&
        (req.stillAgain ||
         (req.frame.isDmaBuf && req.frame.dmaBufFd[0] < 0 && req.frame.data == nullptr));
    if (!reuseCachedSurface) {
        const bool imported = req.frame.isDmaBuf && impl_->submitDmaBufVpp(req.frame);
        if (!imported && !impl_->uploadCpuFrame(req.frame)) {
            out.status = LinuxEncodeStatus::Failed;
            out.code = -1;
            return out;
        }
        impl_->hasPrevFrame = true;
    }

    const bool idr = req.keyframe || impl_->frameNum == 0;
    if (idr) impl_->frameNum = 0;

    const uint32_t w = impl_->params.video.width;
    const uint32_t h = impl_->params.video.height;
    const VASurfaceID curRecon = impl_->reconSurfaces[impl_->reconIdx & 1U];
    const VASurfaceID refRecon = impl_->reconSurfaces[(impl_->reconIdx + 1U) & 1U];

    std::array<VABufferID, 16> bufs{};
    size_t bufCount = 0U;

    const auto pushBufId = [&](VABufferID id) {
        if (id != VA_INVALID_ID && bufCount < bufs.size()) bufs[bufCount++] = id;
    };
    const auto addBuf = [&](int type, uint32_t size, void* data) -> bool {
        if (bufCount >= bufs.size()) return false;
        VABufferID id = VA_INVALID_ID;
        if (impl_->api.createBuffer(impl_->dpy, impl_->encCtx, type, size, 1, data, &id) !=
            VA_STATUS_SUCCESS) {
            return false;
        }
        bufs[bufCount++] = id;
        return true;
    };

    if (impl_->isHevc) {
        const uint32_t ctuW = (w + 63U) / 64U;
        const uint32_t ctuH = (h + 63U) / 64U;
        if (idr) {
            VAEncSequenceParameterBufferHEVC seq{};
            seq.generalProfileIdc = impl_->isHdr10 ? 2U : 1U;
            seq.generalLevelIdc = (w > 1920U || h > 1080U) ? 150U : 120U;
            seq.intraPeriod = 0xFFFFFFFFU;
            seq.intraIdrPeriod = 0xFFFFFFFFU;
            seq.ipPeriod = 1U;
            seq.bitsPerSecond = impl_->currentBps;
            seq.picWidthInLumaSamples = static_cast<uint16_t>((w + 7U) & ~7U);
            seq.picHeightInLumaSamples = static_cast<uint16_t>((h + 7U) & ~7U);
            const uint32_t bitDepthMinus8 = impl_->isHdr10 ? 2U : 0U;
            // seq_fields: chroma_format_idc=1 (bits 0..1), bit_depth_luma_minus8 (bits 3..5),
            // bit_depth_chroma_minus8 (bits 6..8), strong_intra_smoothing_enabled_flag (bit 13).
            seq.seqFieldsValue = 1U | (bitDepthMinus8 << 3U) | (bitDepthMinus8 << 6U) | (1U << 13U);
            seq.log2MinLumaCodingBlockSizeMinus3 = 0U;
            seq.log2DiffMaxMinLumaCodingBlockSize = 3U;
            seq.log2MinTransformBlockSizeMinus2 = 0U;
            seq.log2DiffMaxMinTransformBlockSize = 3U;
            seq.vuiParametersPresentFlag = 1U;
            addBuf(VA_BUF_ENC_SEQ_PARAM, sizeof(seq), &seq);

            VAEncPackedHeaderParameterBuffer vpsHdr{};
            vpsHdr.type = VA_ENC_PACKED_HEADER_SEQUENCE;
            vpsHdr.bitLength = static_cast<uint32_t>(impl_->packedVps.size() * 8U);
            vpsHdr.hasEmulationBytes = 1;
            addBuf(VA_BUF_ENC_PACKED_HEADER_PARAM, sizeof(vpsHdr), &vpsHdr);
            addBuf(VA_BUF_ENC_PACKED_HEADER_DATA, static_cast<uint32_t>(impl_->packedVps.size()),
                   impl_->packedVps.data());

            VAEncPackedHeaderParameterBuffer spsHdr{};
            spsHdr.type = VA_ENC_PACKED_HEADER_SEQUENCE;
            spsHdr.bitLength = static_cast<uint32_t>(impl_->packedSps.size() * 8U);
            spsHdr.hasEmulationBytes = 1;
            addBuf(VA_BUF_ENC_PACKED_HEADER_PARAM, sizeof(spsHdr), &spsHdr);
            addBuf(VA_BUF_ENC_PACKED_HEADER_DATA, static_cast<uint32_t>(impl_->packedSps.size()),
                   impl_->packedSps.data());

            VAEncPackedHeaderParameterBuffer ppsHdr{};
            ppsHdr.type = VA_ENC_PACKED_HEADER_PICTURE;
            ppsHdr.bitLength = static_cast<uint32_t>(impl_->packedPps.size() * 8U);
            ppsHdr.hasEmulationBytes = 1;
            addBuf(VA_BUF_ENC_PACKED_HEADER_PARAM, sizeof(ppsHdr), &ppsHdr);
            addBuf(VA_BUF_ENC_PACKED_HEADER_DATA, static_cast<uint32_t>(impl_->packedPps.size()),
                   impl_->packedPps.data());
        }

        if (idr || bitrateChanged) {
            pushBufId(impl_->makeMiscRateControlBuf(impl_->currentBps));
            pushBufId(impl_->makeMiscHrdBuf(impl_->currentBps));
            pushBufId(impl_->makeMiscFramerateBuf());
        }

        VAEncPictureParameterBufferHEVC pic{};
        pic.decodedCurrPic.pictureId = curRecon;
        pic.decodedCurrPic.picOrderCnt = static_cast<int32_t>(impl_->frameNum & 0x7FFFFFFFU);
        for (VAPictureHEVC& ref : pic.referenceFrames) ref = invalidHevcPic();
        if (!idr) {
            pic.referenceFrames[0].pictureId = refRecon;
            pic.referenceFrames[0].picOrderCnt =
                static_cast<int32_t>((impl_->frameNum - 1U) & 0x7FFFFFFFU);
            pic.referenceFrames[0].flags = 0U;
        }
        pic.codedBuf = impl_->codedBuf;
        pic.collocatedRefPicIndex = 0xFFU;
        pic.picInitQp = req.stillAgain ? 34U : 26U;
        pic.nalUnitType = idr ? 19U : 1U; // IDR_W_RADL = 19, TRAIL_R = 1
        // pic_fields: idr_pic_flag (bit 0), coding_type (bits 1..2: 1=I, 2=P),
        // reference_pic_flag (bit 3), loop_filter_across_slices_enabled_flag (bit 13).
        pic.picFieldsValue = (idr ? 1U : 0U) | ((idr ? 1U : 2U) << 1U) | (1U << 3U) | (1U << 13U);
        addBuf(VA_BUF_ENC_PIC_PARAM, sizeof(pic), &pic);

        VAEncSliceParameterBufferHEVC slice{};
        slice.sliceSegmentAddress = 0U;
        slice.numCtuInSlice = ctuW * ctuH;
        slice.sliceType = idr ? 2U : 1U; // HEVC: I = 2, P = 1
        for (VAPictureHEVC& ref : slice.refPicList0) ref = invalidHevcPic();
        for (VAPictureHEVC& ref : slice.refPicList1) ref = invalidHevcPic();
        if (!idr) slice.refPicList0[0] = pic.referenceFrames[0];
        slice.maxNumMergeCand = 5U;
        slice.sliceQpDelta = req.stillAgain ? 8 : 0;
        // slice_fields: last_slice_of_pic_flag (bit 0), slice_loop_filter_across_slices_enabled
        // (bit 6).
        slice.sliceFieldsValue = 1U | (1U << 6U);
        addBuf(VA_BUF_ENC_SLICE_PARAM, sizeof(slice), &slice);
    } else {
        const uint32_t mbW = (w + 15U) / 16U;
        const uint32_t mbH = (h + 15U) / 16U;
        if (idr) {
            VAEncSequenceParameterBufferH264 seq{};
            seq.seqParameterSetId = 0;
            seq.levelIdc = 42;
            seq.intraPeriod = 0xFFFFFFFFU;
            seq.intraIdrPeriod = 0xFFFFFFFFU;
            seq.ipPeriod = 1;
            seq.bitsPerSecond = impl_->currentBps;
            seq.maxNumRefFrames = 1;
            seq.pictureWidthInMbs = static_cast<uint16_t>(mbW);
            seq.pictureHeightInMbs = static_cast<uint16_t>(mbH);
            seq.seqFieldsValue = (1U << 0U) | (1U << 2U) | (1U << 5U) | (2U << 10U);
            const uint32_t cropR = (mbW * 16U - w) / 2U;
            const uint32_t cropB = (mbH * 16U - h) / 2U;
            if (cropR != 0 || cropB != 0) {
                seq.frameCroppingFlag = 1;
                seq.frameCropRightOffset = cropR;
                seq.frameCropBottomOffset = cropB;
            }
            seq.vuiParametersPresentFlag = 1;
            addBuf(VA_BUF_ENC_SEQ_PARAM, sizeof(seq), &seq);

            VAEncPackedHeaderParameterBuffer spsHdr{};
            spsHdr.type = VA_ENC_PACKED_HEADER_SEQUENCE;
            spsHdr.bitLength = static_cast<uint32_t>(impl_->packedSps.size() * 8U);
            spsHdr.hasEmulationBytes = 1;
            addBuf(VA_BUF_ENC_PACKED_HEADER_PARAM, sizeof(spsHdr), &spsHdr);
            addBuf(VA_BUF_ENC_PACKED_HEADER_DATA, static_cast<uint32_t>(impl_->packedSps.size()),
                   impl_->packedSps.data());

            VAEncPackedHeaderParameterBuffer ppsHdr{};
            ppsHdr.type = VA_ENC_PACKED_HEADER_PICTURE;
            ppsHdr.bitLength = static_cast<uint32_t>(impl_->packedPps.size() * 8U);
            ppsHdr.hasEmulationBytes = 1;
            addBuf(VA_BUF_ENC_PACKED_HEADER_PARAM, sizeof(ppsHdr), &ppsHdr);
            addBuf(VA_BUF_ENC_PACKED_HEADER_DATA, static_cast<uint32_t>(impl_->packedPps.size()),
                   impl_->packedPps.data());
        }

        if (idr || bitrateChanged) {
            pushBufId(impl_->makeMiscRateControlBuf(impl_->currentBps));
            pushBufId(impl_->makeMiscHrdBuf(impl_->currentBps));
            pushBufId(impl_->makeMiscFramerateBuf());
        }

        const uint16_t curFrameNum = vaapiWrapH264FrameNum(impl_->frameNum);
        const uint16_t prevFrameNum = vaapiWrapH264FrameNum(impl_->frameNum - 1U);

        VAEncPictureParameterBufferH264 pic{};
        pic.currPic.pictureId = curRecon;
        pic.currPic.frameIdx = curFrameNum;
        pic.currPic.topFieldOrderCnt = static_cast<int32_t>((impl_->frameNum * 2U) & 0x7FFFFFFFU);
        pic.currPic.bottomFieldOrderCnt = pic.currPic.topFieldOrderCnt;
        for (VAPictureH264& ref : pic.referenceFrames) ref = invalidH264Pic();
        if (!idr) {
            pic.referenceFrames[0].pictureId = refRecon;
            pic.referenceFrames[0].frameIdx = prevFrameNum;
            pic.referenceFrames[0].flags = 8U; // VA_PICTURE_H264_SHORT_TERM_REFERENCE
            pic.referenceFrames[0].topFieldOrderCnt =
                static_cast<int32_t>(((impl_->frameNum - 1U) * 2U) & 0x7FFFFFFFU);
            pic.referenceFrames[0].bottomFieldOrderCnt = pic.referenceFrames[0].topFieldOrderCnt;
        }
        pic.codedBuf = impl_->codedBuf;
        pic.frameNum = curFrameNum;
        pic.picInitQp = req.stillAgain ? 34 : 26;
        const uint32_t cabacBit =
            impl_->profile != VA_PROFILE_H264_CONSTRAINED_BASELINE ? (1U << 3U) : 0U;
        const uint32_t transform8x8Bit = impl_->profile == VA_PROFILE_H264_HIGH ? (1U << 8U) : 0U;
        pic.picFieldsValue = (idr ? 1U : 0U) | (1U << 1U) | cabacBit | transform8x8Bit | (1U << 9U);
        addBuf(VA_BUF_ENC_PIC_PARAM, sizeof(pic), &pic);

        VAEncSliceParameterBufferH264 slice{};
        slice.macroblockAddress = 0;
        slice.numMacroblocks = mbW * mbH;
        slice.macroblockInfo = VA_INVALID_ID;
        slice.sliceType = idr ? 2 : 0; // I = 2, P = 0
        slice.idrPicId = idr ? impl_->idrPicId : 0U;
        if (idr) impl_->idrPicId = static_cast<uint16_t>((impl_->idrPicId + 1U) & 0xFFFFU);
        slice.numRefIdxActiveOverrideFlag = idr ? 0 : 1;
        slice.numRefIdxL0ActiveMinus1 = 0;
        for (VAPictureH264& ref : slice.refPicList0) ref = invalidH264Pic();
        for (VAPictureH264& ref : slice.refPicList1) ref = invalidH264Pic();
        if (!idr) slice.refPicList0[0] = pic.referenceFrames[0];
        slice.sliceQpDelta = req.stillAgain ? 8 : 0;
        addBuf(VA_BUF_ENC_SLICE_PARAM, sizeof(slice), &slice);
    }

    const VAStatus beg = impl_->api.beginPicture(impl_->dpy, impl_->encCtx, impl_->inputSurface);
    const VAStatus rnd = beg == VA_STATUS_SUCCESS
                             ? impl_->api.renderPicture(impl_->dpy, impl_->encCtx, bufs.data(),
                                                        static_cast<int>(bufCount))
                             : beg;
    const VAStatus end =
        rnd == VA_STATUS_SUCCESS ? impl_->api.endPicture(impl_->dpy, impl_->encCtx) : rnd;

    for (size_t i = 0U; i < bufCount; ++i) impl_->api.destroyBuffer(impl_->dpy, bufs[i]);

    if (end != VA_STATUS_SUCCESS ||
        impl_->api.syncSurface(impl_->dpy, impl_->inputSurface) != VA_STATUS_SUCCESS) {
        out.status = LinuxEncodeStatus::Failed;
        out.code = end;
        return out;
    }

    void* segPtr = nullptr;
    if (impl_->api.mapBuffer(impl_->dpy, impl_->codedBuf, &segPtr) != VA_STATUS_SUCCESS ||
        segPtr == nullptr) {
        out.status = LinuxEncodeStatus::Failed;
        return out;
    }

    impl_->rawCodedBuf.clear();
    for (auto* seg = static_cast<VACodedBufferSegment*>(segPtr); seg != nullptr;
         seg = static_cast<VACodedBufferSegment*>(seg->next)) {
        if (seg->buf != nullptr && seg->size > 0) {
            const auto* const bytes = static_cast<const uint8_t*>(seg->buf);
            impl_->rawCodedBuf.insert(impl_->rawCodedBuf.end(), bytes, bytes + seg->size);
        }
    }
    impl_->api.unmapBuffer(impl_->dpy, impl_->codedBuf);

    impl_->frameNum++;
    impl_->reconIdx++;

    if (impl_->rawCodedBuf.empty()) {
        out.status = LinuxEncodeStatus::LeftOut;
        return out;
    }
    const ColorProfile profile =
        impl_->isHdr10 ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> seiMeta =
        impl_->isHdr10 ? std::optional<Hdr10MasteringMetadata>{Hdr10MasteringMetadata{}}
                       : std::nullopt;
    sanitizeAnnexB(impl_->isHevc ? VideoCodec::Hevc : VideoCodec::H264, impl_->rawCodedBuf,
                   impl_->outputBuf, profile, seiMeta);
    out.status = LinuxEncodeStatus::Ok;
    out.annexB = impl_->outputBuf;
    return out;
}

bool VaapiEncoder::isHdr10Active() const noexcept { return impl_ && impl_->isHdr10; }

bool VaapiEncoder::reconfigureBitrate(uint64_t bitsPerSecond) {
    if (!impl_) return false;
    impl_->currentBps =
        static_cast<uint32_t>(std::clamp<uint64_t>(bitsPerSecond, 500'000ULL, 100'000'000ULL));
    return true;
}

void VaapiEncoder::stop() {
    if (!impl_) return;
    impl_->destroyAll();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
