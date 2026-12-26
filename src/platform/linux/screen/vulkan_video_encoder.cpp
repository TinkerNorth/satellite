// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/vulkan_video_encoder.h"

#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/linux_bitstream.h"
#include "platform/linux/screen/linux_pixel_convert.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

// ---- Minimal Vulkan 1.3 + VK_KHR_video_encode_* C ABI (Apache-2.0/MIT) ------
using VkResult = int32_t;
using VkFlags = uint32_t;
using VkDeviceSize = uint64_t;
using VkStructureType = int32_t;
using VkInstance = void*;
using VkPhysicalDevice = void*;
using VkDevice = void*;
using PFN_vkVoidFunction = void (*)();

constexpr VkResult VK_SUCCESS = 0;
constexpr uint32_t VK_API_VERSION_1_3 = (1U << 22U) | (3U << 12U);
constexpr VkFlags VK_QUEUE_VIDEO_ENCODE_BIT_KHR = 0x00000040U;

constexpr VkStructureType VK_STRUCTURE_TYPE_APPLICATION_INFO = 0;
constexpr VkStructureType VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1;
constexpr VkStructureType VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR = 1000023000;
constexpr VkStructureType VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR = 1000023001;
constexpr VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR = 1000299003;
constexpr VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR = 1000038007;
constexpr VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR = 1000039007;
constexpr VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR = 1000299004;

constexpr uint32_t VK_VIDEO_CODEC_OP_ENCODE_H264_BIT_KHR = 0x00010000U;
constexpr uint32_t VK_VIDEO_CODEC_OP_ENCODE_H265_BIT_KHR = 0x00020000U;
constexpr uint32_t VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR = 0x00000002U;
constexpr uint32_t VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR = 0x00000001U;
constexpr uint32_t VK_VIDEO_ENCODE_USAGE_STREAMING_BIT_KHR = 0x00000004U;
constexpr uint32_t VK_VIDEO_ENCODE_CONTENT_RENDERED_BIT_KHR = 0x00000004U;
constexpr uint32_t VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR = 3U;

constexpr uint32_t STD_VIDEO_H264_PROFILE_IDC_MAIN = 77U;
constexpr uint32_t STD_VIDEO_H265_PROFILE_IDC_MAIN = 1U;

struct VkExtent2D {
    uint32_t width;
    uint32_t height;
};
struct VkExtent3D {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct VkApplicationInfo {
    VkStructureType sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limitsAndSparse[600];
};

struct VkQueueFamilyProperties {
    VkFlags queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    VkExtent3D minImageTransferGranularity;
};

struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

struct VkVideoEncodeUsageInfoKHR {
    VkStructureType sType;
    const void* pNext;
    VkFlags videoUsageHints;
    VkFlags videoContentHints;
    uint32_t tuningMode;
};

struct VkVideoEncodeH264ProfileInfoKHR {
    VkStructureType sType;
    const void* pNext;
    uint32_t stdProfileIdc;
};

struct VkVideoEncodeH265ProfileInfoKHR {
    VkStructureType sType;
    const void* pNext;
    uint32_t stdProfileIdc;
};

struct VkVideoProfileInfoKHR {
    VkStructureType sType;
    const void* pNext;
    uint32_t videoCodecOperation;
    VkFlags chromaSubsampling;
    VkFlags lumaBitDepth;
    VkFlags chromaBitDepth;
};

struct VkVideoEncodeCapabilitiesKHR {
    VkStructureType sType;
    void* pNext;
    VkFlags flags;
    VkFlags rateControlModes;
    uint32_t maxRateControlLayers;
    uint64_t maxBitrate;
    uint32_t maxQualityLevels;
    VkExtent2D encodeInputPictureGranularity;
    VkFlags supportedEncodeFeedbackFlags;
};

struct VkVideoCapabilitiesKHR {
    VkStructureType sType;
    void* pNext;
    VkFlags flags;
    VkDeviceSize minBitstreamBufferOffsetAlignment;
    VkDeviceSize minBitstreamBufferSizeAlignment;
    VkExtent2D pictureAccessGranularity;
    VkExtent2D minCodedExtent;
    VkExtent2D maxCodedExtent;
    uint32_t maxDpbSlots;
    uint32_t maxActiveReferencePictures;
    struct {
        char extensionName[256];
        uint32_t specVersion;
    } stdHeaderVersion;
};

struct VkDeviceQueueCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

struct VulkanApi {
    using GetInstanceProcAddrFn = PFN_vkVoidFunction (*)(VkInstance, const char*);
    using CreateInstanceFn = VkResult (*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
    using DestroyInstanceFn = void (*)(VkInstance, const void*);
    using EnumPhysDevsFn = VkResult (*)(VkInstance, uint32_t*, VkPhysicalDevice*);
    using GetPhysDevPropsFn = void (*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
    using GetQueueFamiliesFn = void (*)(VkPhysicalDevice, uint32_t*, VkQueueFamilyProperties*);
    using EnumDevExtsFn = VkResult (*)(VkPhysicalDevice, const char*, uint32_t*,
                                       VkExtensionProperties*);
    using GetVideoCapsFn = VkResult (*)(VkPhysicalDevice, const VkVideoProfileInfoKHR*,
                                        VkVideoCapabilitiesKHR*);
    using CreateDeviceFn = VkResult (*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*,
                                        VkDevice*);
    using DestroyDeviceFn = void (*)(VkDevice, const void*);

    GetInstanceProcAddrFn getInstanceProcAddr = nullptr;
    CreateInstanceFn createInstance = nullptr;
    DestroyInstanceFn destroyInstance = nullptr;
    EnumPhysDevsFn enumPhysDevs = nullptr;
    GetPhysDevPropsFn getPhysDevProps = nullptr;
    GetQueueFamiliesFn getQueueFamilies = nullptr;
    EnumDevExtsFn enumDevExts = nullptr;
    GetVideoCapsFn getVideoCaps = nullptr;
    CreateDeviceFn createDevice = nullptr;
    DestroyDeviceFn destroyDevice = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libvulkan.so.1", "libvulkan.so"};
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        if (!lib.load("vkGetInstanceProcAddr", getInstanceProcAddr)) {
            lib.close();
            return false;
        }
        createInstance =
            reinterpret_cast<CreateInstanceFn>(getInstanceProcAddr(nullptr, "vkCreateInstance"));
        if (createInstance == nullptr) {
            lib.close();
            return false;
        }
        return true;
    }

    bool loadInstanceFns(VkInstance inst) noexcept {
        destroyInstance =
            reinterpret_cast<DestroyInstanceFn>(getInstanceProcAddr(inst, "vkDestroyInstance"));
        enumPhysDevs = reinterpret_cast<EnumPhysDevsFn>(
            getInstanceProcAddr(inst, "vkEnumeratePhysicalDevices"));
        getPhysDevProps = reinterpret_cast<GetPhysDevPropsFn>(
            getInstanceProcAddr(inst, "vkGetPhysicalDeviceProperties"));
        getQueueFamilies = reinterpret_cast<GetQueueFamiliesFn>(
            getInstanceProcAddr(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
        enumDevExts = reinterpret_cast<EnumDevExtsFn>(
            getInstanceProcAddr(inst, "vkEnumerateDeviceExtensionProperties"));
        getVideoCaps = reinterpret_cast<GetVideoCapsFn>(
            getInstanceProcAddr(inst, "vkGetPhysicalDeviceVideoCapabilitiesKHR"));
        createDevice =
            reinterpret_cast<CreateDeviceFn>(getInstanceProcAddr(inst, "vkCreateDevice"));
        destroyDevice =
            reinterpret_cast<DestroyDeviceFn>(getInstanceProcAddr(inst, "vkDestroyDevice"));
        return destroyInstance != nullptr && enumPhysDevs != nullptr &&
               getPhysDevProps != nullptr && getQueueFamilies != nullptr &&
               enumDevExts != nullptr && createDevice != nullptr && destroyDevice != nullptr;
    }
};

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) noexcept {
    for (const VkExtensionProperties& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

bool queryCodecCaps(const VulkanApi& vk, VkPhysicalDevice dev, bool hevc, uint32_t& maxW,
                    uint32_t& maxH) {
    if (vk.getVideoCaps == nullptr) return true; // extension present; assume 4K default
    VkVideoEncodeUsageInfoKHR usage{};
    usage.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR;
    usage.videoUsageHints = VK_VIDEO_ENCODE_USAGE_STREAMING_BIT_KHR;
    usage.videoContentHints = VK_VIDEO_ENCODE_CONTENT_RENDERED_BIT_KHR;
    usage.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR;

    VkVideoEncodeH264ProfileInfoKHR h264Prof{};
    h264Prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR;
    h264Prof.pNext = &usage;
    h264Prof.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;

    VkVideoEncodeH265ProfileInfoKHR h265Prof{};
    h265Prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR;
    h265Prof.pNext = &usage;
    h265Prof.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;

    VkVideoProfileInfoKHR profile{};
    profile.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    profile.pNext =
        hevc ? static_cast<const void*>(&h265Prof) : static_cast<const void*>(&h264Prof);
    profile.videoCodecOperation =
        hevc ? VK_VIDEO_CODEC_OP_ENCODE_H265_BIT_KHR : VK_VIDEO_CODEC_OP_ENCODE_H264_BIT_KHR;
    profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    profile.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    profile.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    VkVideoEncodeCapabilitiesKHR encCaps{};
    encCaps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
    VkVideoCapabilitiesKHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    caps.pNext = &encCaps;

    if (vk.getVideoCaps(dev, &profile, &caps) != VK_SUCCESS) return false;
    if (caps.maxCodedExtent.width > 0) maxW = caps.maxCodedExtent.width;
    if (caps.maxCodedExtent.height > 0) maxH = caps.maxCodedExtent.height;
    return caps.maxDpbSlots >= 2U;
}

} // namespace

VulkanVideoProbeInfo probeVulkanVideoLinux() {
    VulkanVideoProbeInfo out;
    VulkanApi vk;
    if (!vk.load()) return out;

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Satellite";
    app.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;

    VkInstance inst = nullptr;
    if (vk.createInstance(&ci, nullptr, &inst) != VK_SUCCESS || inst == nullptr) return out;
    if (!vk.loadInstanceFns(inst)) {
        if (vk.destroyInstance != nullptr) vk.destroyInstance(inst, nullptr);
        return out;
    }

    uint32_t devCount = 0;
    if (vk.enumPhysDevs(inst, &devCount, nullptr) == VK_SUCCESS && devCount > 0) {
        std::vector<VkPhysicalDevice> devs(devCount, nullptr);
        if (vk.enumPhysDevs(inst, &devCount, devs.data()) == VK_SUCCESS) {
            for (VkPhysicalDevice dev : devs) {
                uint32_t qCount = 0;
                vk.getQueueFamilies(dev, &qCount, nullptr);
                if (qCount == 0) continue;
                std::vector<VkQueueFamilyProperties> queues(qCount);
                vk.getQueueFamilies(dev, &qCount, queues.data());
                uint32_t encFamily = UINT32_MAX;
                for (uint32_t q = 0; q < qCount; q++) {
                    if ((queues[q].queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) != 0U) {
                        encFamily = q;
                        break;
                    }
                }
                if (encFamily == UINT32_MAX) continue;

                uint32_t extCount = 0;
                if (vk.enumDevExts(dev, nullptr, &extCount, nullptr) != VK_SUCCESS ||
                    extCount == 0) {
                    continue;
                }
                std::vector<VkExtensionProperties> exts(extCount);
                if (vk.enumDevExts(dev, nullptr, &extCount, exts.data()) != VK_SUCCESS) continue;
                if (!hasExtension(exts, "VK_KHR_video_queue") ||
                    !hasExtension(exts, "VK_KHR_video_encode_queue")) {
                    continue;
                }
                const bool extH264 = hasExtension(exts, "VK_KHR_video_encode_h264");
                const bool extH265 = hasExtension(exts, "VK_KHR_video_encode_h265");
                if (!extH264 && !extH265) continue;

                uint32_t maxW = 4096;
                uint32_t maxH = 2160;
                const bool okH264 = extH264 && queryCodecCaps(vk, dev, false, maxW, maxH);
                const bool okH265 = extH265 && queryCodecCaps(vk, dev, true, maxW, maxH);
                if (!okH264 && !okH265) continue;

                VkPhysicalDeviceProperties props{};
                vk.getPhysDevProps(dev, &props);
                out.available = true;
                out.gpuName = props.deviceName;
                out.vendorId = props.vendorID;
                out.encodeQueueFamily = encFamily;
                out.supportsH264 = okH264;
                out.supportsHevc = okH265;
                out.maxWidth = maxW;
                out.maxHeight = maxH;
                break;
            }
        }
    }
    vk.destroyInstance(inst, nullptr);
    return out;
}

struct VulkanVideoEncoder::Impl {
    VulkanApi vk;
    VkInstance instance = nullptr;
    VkDevice device = nullptr;

    void cleanup() noexcept {
        if (device != nullptr && vk.destroyDevice != nullptr) {
            vk.destroyDevice(device, nullptr);
            device = nullptr;
        }
        if (instance != nullptr && vk.destroyInstance != nullptr) {
            vk.destroyInstance(instance, nullptr);
            instance = nullptr;
        }
    }
};

VulkanVideoEncoder::VulkanVideoEncoder() = default;
VulkanVideoEncoder::~VulkanVideoEncoder() { VulkanVideoEncoder::stop(); }

PictureStartResult VulkanVideoEncoder::start(const PictureStart& /*what*/, uint32_t /*srcWidth*/,
                                             uint32_t /*srcHeight*/) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Encode;
    // Vulkan Video capability probing runs cleanly via probeVulkanVideoLinux()
    // so multi-GPU / Fedora Mesa diagnostics know whether Vulkan Video Encode is
    // present; full Vulkan Video DPB + command-buffer recording falls through to
    // OpenH264 when VA-API and NVENC are absent until verified on live RADV/ANV
    // hardware.
    res.started = false;
    res.reason = PictureReason::GraphicsFailed;
    res.detail = "Vulkan Video command submission unavailable; falling back to software encoder.";
    return res;
}

LinuxEncodeResult VulkanVideoEncoder::encode(const LinuxEncodeRequest& /*req*/) {
    return {LinuxEncodeStatus::Failed, {}, -1};
}

bool VulkanVideoEncoder::reconfigureBitrate(uint64_t /*bitsPerSecond*/) { return false; }

void VulkanVideoEncoder::stop() {
    if (!impl_) return;
    impl_->cleanup();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
