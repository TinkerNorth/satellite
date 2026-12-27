// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/wayland_image_copy_capture.h"

#include "core/tracked_mutex.h"
#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/dmabuf_fence.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

// ---- Minimal libwayland-client C ABI (runtime dlopen) -----------------------
struct wl_display;
struct wl_proxy;
struct wl_array {
    size_t size;
    size_t alloc;
    void* data;
};
struct wl_interface;
struct wl_message {
    const char* name;
    const char* signature;
    const wl_interface* const* types;
};
struct wl_interface {
    const char* name;
    int version;
    int method_count;
    const wl_message* methods;
    int event_count;
    const wl_message* events;
};

constexpr uint32_t WL_MARSHAL_FLAG_DESTROY = 1U << 0U;
constexpr uint32_t WL_SHM_FORMAT_ARGB8888 = 0U;
constexpr uint32_t WL_SHM_FORMAT_XRGB8888 = 1U;
constexpr uint32_t EXT_CAPTURE_OPTION_PAINT_CURSORS = 1U;

// Static protocol interface descriptors (zero external protocol headers).
const wl_interface* const NO_TYPES[8] = {};

const wl_message WL_REGISTRY_REQUESTS[1] = {{"bind", "usun", NO_TYPES}};
const wl_message WL_REGISTRY_EVENTS[2] = {
    {"global", "usu", NO_TYPES},
    {"global_remove", "u", NO_TYPES},
};
const wl_interface IFACE_WL_REGISTRY = {"wl_registry",        1, 1,
                                        WL_REGISTRY_REQUESTS, 2, WL_REGISTRY_EVENTS};

const wl_message WL_OUTPUT_EVENTS[6] = {
    {"geometry", "iiiiissi", NO_TYPES}, {"mode", "uiii", NO_TYPES}, {"done", "", NO_TYPES},
    {"scale", "i", NO_TYPES},           {"name", "s", NO_TYPES},    {"description", "s", NO_TYPES},
};
const wl_interface IFACE_WL_OUTPUT = {"wl_output", 4, 0, nullptr, 6, WL_OUTPUT_EVENTS};

const wl_message WL_BUFFER_REQUESTS[1] = {{"destroy", "", NO_TYPES}};
const wl_message WL_BUFFER_EVENTS[1] = {{"release", "", NO_TYPES}};
const wl_interface IFACE_WL_BUFFER = {"wl_buffer", 1, 1, WL_BUFFER_REQUESTS, 1, WL_BUFFER_EVENTS};

const wl_interface* const SHM_POOL_CREATE_BUF_TYPES[6] = {&IFACE_WL_BUFFER, nullptr, nullptr,
                                                          nullptr,          nullptr, nullptr};
const wl_message WL_SHM_POOL_REQUESTS[2] = {
    {"create_buffer", "niiiiu", SHM_POOL_CREATE_BUF_TYPES},
    {"destroy", "", NO_TYPES},
};
const wl_interface IFACE_WL_SHM_POOL = {"wl_shm_pool", 1, 2, WL_SHM_POOL_REQUESTS, 0, nullptr};

const wl_interface* const SHM_CREATE_POOL_TYPES[3] = {&IFACE_WL_SHM_POOL, nullptr, nullptr};
const wl_message WL_SHM_REQUESTS[1] = {{"create_pool", "nhi", SHM_CREATE_POOL_TYPES}};
const wl_message WL_SHM_EVENTS[1] = {{"format", "u", NO_TYPES}};
const wl_interface IFACE_WL_SHM = {"wl_shm", 1, 1, WL_SHM_REQUESTS, 1, WL_SHM_EVENTS};

const wl_message EXT_SOURCE_REQUESTS[1] = {{"destroy", "", NO_TYPES}};
const wl_interface IFACE_EXT_SOURCE = {
    "ext_image_copy_capture_source_v1", 1, 1, EXT_SOURCE_REQUESTS, 0, nullptr};

const wl_interface* const EXT_OUTPUT_SRC_TYPES[2] = {&IFACE_EXT_SOURCE, &IFACE_WL_OUTPUT};
const wl_message EXT_OUTPUT_SRC_MGR_REQUESTS[2] = {
    {"create_source", "no", EXT_OUTPUT_SRC_TYPES},
    {"destroy", "", NO_TYPES},
};
const wl_interface IFACE_EXT_OUTPUT_SRC_MGR = {
    "ext_output_image_capture_source_manager_v1", 1, 2, EXT_OUTPUT_SRC_MGR_REQUESTS, 0, nullptr};

const wl_interface* const EXT_FRAME_ATTACH_TYPES[1] = {&IFACE_WL_BUFFER};
const wl_message EXT_FRAME_REQUESTS[4] = {
    {"destroy", "", NO_TYPES},
    {"attach_buffer", "o", EXT_FRAME_ATTACH_TYPES},
    {"damage_buffer", "iiii", NO_TYPES},
    {"capture", "", NO_TYPES},
};
const wl_message EXT_FRAME_EVENTS[5] = {
    {"transform", "u", NO_TYPES},
    {"damage", "iiii", NO_TYPES},
    {"presentation_time", "uuu", NO_TYPES},
    {"ready", "", NO_TYPES},
    {"failed", "u", NO_TYPES},
};
const wl_interface IFACE_EXT_FRAME = {
    "ext_image_copy_capture_frame_v1", 1, 4, EXT_FRAME_REQUESTS, 5, EXT_FRAME_EVENTS};

const wl_interface* const EXT_SESSION_CREATE_FRAME_TYPES[1] = {&IFACE_EXT_FRAME};
const wl_message EXT_SESSION_REQUESTS[2] = {
    {"create_frame", "n", EXT_SESSION_CREATE_FRAME_TYPES},
    {"destroy", "", NO_TYPES},
};
const wl_message EXT_SESSION_EVENTS[6] = {
    {"buffer_size", "uu", NO_TYPES},  {"shm_format", "u", NO_TYPES},
    {"dmabuf_device", "a", NO_TYPES}, {"dmabuf_format", "ua", NO_TYPES},
    {"done", "", NO_TYPES},           {"stopped", "", NO_TYPES},
};
const wl_interface IFACE_EXT_SESSION = {
    "ext_image_copy_capture_session_v1", 1, 2, EXT_SESSION_REQUESTS, 6, EXT_SESSION_EVENTS};

const wl_interface* const EXT_MGR_CREATE_SESSION_TYPES[3] = {&IFACE_EXT_SESSION, &IFACE_EXT_SOURCE,
                                                             nullptr};
const wl_message EXT_MGR_REQUESTS[3] = {
    {"create_session", "nou", EXT_MGR_CREATE_SESSION_TYPES},
    {"create_pointer_cursor_session", "noo", NO_TYPES},
    {"destroy", "", NO_TYPES},
};
const wl_interface IFACE_EXT_MGR = {
    "ext_image_copy_capture_manager_v1", 1, 3, EXT_MGR_REQUESTS, 0, nullptr};

const wl_interface* const DMABUF_CREATE_IMMED_TYPES[5] = {&IFACE_WL_BUFFER, nullptr, nullptr,
                                                          nullptr, nullptr};
const wl_message DMABUF_PARAMS_REQUESTS[4] = {
    {"destroy", "", NO_TYPES},
    {"add", "huuuuu", NO_TYPES},
    {"create", "iiuu", NO_TYPES},
    {"create_immed", "niiuu", DMABUF_CREATE_IMMED_TYPES},
};
const wl_interface IFACE_DMABUF_PARAMS = {"zwp_linux_buffer_params_v1", 4, 4,
                                          DMABUF_PARAMS_REQUESTS,       0, nullptr};

const wl_interface* const DMABUF_CREATE_PARAMS_TYPES[1] = {&IFACE_DMABUF_PARAMS};
const wl_message DMABUF_REQUESTS[2] = {
    {"destroy", "", NO_TYPES},
    {"create_params", "n", DMABUF_CREATE_PARAMS_TYPES},
};
const wl_interface IFACE_DMABUF = {"zwp_linux_dmabuf_v1", 4, 2, DMABUF_REQUESTS, 0, nullptr};

struct WaylandApi {
    using DisplayConnectFn = wl_display* (*)(const char*);
    using DisplayDisconnectFn = void (*)(wl_display*);
    using DisplayGetFdFn = int (*)(wl_display*);
    using DisplayRoundtripFn = int (*)(wl_display*);
    using DisplayDispatchPendingFn = int (*)(wl_display*);
    using DisplayFlushFn = int (*)(wl_display*);
    using DisplayPrepareReadFn = int (*)(wl_display*);
    using DisplayReadEventsFn = int (*)(wl_display*);
    using DisplayCancelReadFn = void (*)(wl_display*);
    using ProxyAddListenerFn = int (*)(wl_proxy*, void (**)(), void*);
    using ProxyDestroyFn = void (*)(wl_proxy*);
    using ProxyMarshalFlagsFn = wl_proxy* (*)(wl_proxy*, uint32_t, const wl_interface*, uint32_t,
                                              uint32_t, ...);

    DisplayConnectFn displayConnect = nullptr;
    DisplayDisconnectFn displayDisconnect = nullptr;
    DisplayGetFdFn displayGetFd = nullptr;
    DisplayRoundtripFn displayRoundtrip = nullptr;
    DisplayDispatchPendingFn displayDispatchPending = nullptr;
    DisplayFlushFn displayFlush = nullptr;
    DisplayPrepareReadFn displayPrepareRead = nullptr;
    DisplayReadEventsFn displayReadEvents = nullptr;
    DisplayCancelReadFn displayCancelRead = nullptr;
    ProxyAddListenerFn proxyAddListener = nullptr;
    ProxyDestroyFn proxyDestroy = nullptr;
    ProxyMarshalFlagsFn proxyMarshalFlags = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libwayland-client.so.0",
                                                      "libwayland-client.so"};
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        const bool ok = lib.load("wl_display_connect", displayConnect) &&
                        lib.load("wl_display_disconnect", displayDisconnect) &&
                        lib.load("wl_display_get_fd", displayGetFd) &&
                        lib.load("wl_display_roundtrip", displayRoundtrip) &&
                        lib.load("wl_display_dispatch_pending", displayDispatchPending) &&
                        lib.load("wl_display_flush", displayFlush) &&
                        lib.load("wl_display_prepare_read", displayPrepareRead) &&
                        lib.load("wl_display_read_events", displayReadEvents) &&
                        lib.load("wl_display_cancel_read", displayCancelRead) &&
                        lib.load("wl_proxy_add_listener", proxyAddListener) &&
                        lib.load("wl_proxy_destroy", proxyDestroy) &&
                        lib.load("wl_proxy_marshal_flags", proxyMarshalFlags);
        if (!ok) {
            lib.close();
            return false;
        }
        return true;
    }
};

// Minimal libgbm.so.1 runtime ABI for zero-copy DMA-BUF capture surfaces.
struct gbm_device;
struct gbm_bo;
constexpr uint32_t GBM_BO_USE_RENDERING = 1U << 2U;
constexpr uint32_t GBM_BO_USE_LINEAR = 1U << 4U;

struct GbmApi {
    using CreateDeviceFn = gbm_device* (*)(int);
    using DestroyDeviceFn = void (*)(gbm_device*);
    using BoCreateFn = gbm_bo* (*)(gbm_device*, uint32_t, uint32_t, uint32_t, uint32_t);
    using BoDestroyFn = void (*)(gbm_bo*);
    using BoGetFdFn = int (*)(gbm_bo*);
    using BoGetStrideFn = uint32_t (*)(gbm_bo*);
    using BoGetOffsetFn = uint32_t (*)(gbm_bo*, int);
    using BoGetModifierFn = uint64_t (*)(gbm_bo*);

    CreateDeviceFn createDevice = nullptr;
    DestroyDeviceFn destroyDevice = nullptr;
    BoCreateFn boCreate = nullptr;
    BoDestroyFn boDestroy = nullptr;
    BoGetFdFn boGetFd = nullptr;
    BoGetStrideFn boGetStride = nullptr;
    BoGetOffsetFn boGetOffset = nullptr;
    BoGetModifierFn boGetModifier = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libgbm.so.1", "libgbm.so"};
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        const bool ok =
            lib.load("gbm_create_device", createDevice) &&
            lib.load("gbm_device_destroy", destroyDevice) && lib.load("gbm_bo_create", boCreate) &&
            lib.load("gbm_bo_destroy", boDestroy) && lib.load("gbm_bo_get_fd", boGetFd) &&
            lib.load("gbm_bo_get_stride", boGetStride);
        if (!ok) {
            lib.close();
            return false;
        }
        boGetOffset = lib.loadOptional<BoGetOffsetFn>("gbm_bo_get_offset");
        boGetModifier = lib.loadOptional<BoGetModifierFn>("gbm_bo_get_modifier");
        return true;
    }
};

struct BoundOutput {
    uint32_t globalName = 0U;
    wl_proxy* proxy = nullptr;
    std::string name;
};

struct RegistryState {
    WaylandApi* wl = nullptr;
    uint32_t captureMgrName = 0U;
    uint32_t captureMgrVer = 0U;
    uint32_t outputSrcMgrName = 0U;
    uint32_t outputSrcMgrVer = 0U;
    uint32_t shmName = 0U;
    uint32_t dmaBufName = 0U;
    uint32_t dmaBufVer = 0U;
    bool hasExplicitSyncObj = false;
    std::vector<BoundOutput> outputs;
};

struct OutputListenerTable {
    void (*geometry)(void*, wl_proxy*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*,
                     const char*, int32_t) = nullptr;
    void (*mode)(void*, wl_proxy*, uint32_t, int32_t, int32_t, int32_t) = nullptr;
    void (*done)(void*, wl_proxy*) = nullptr;
    void (*scale)(void*, wl_proxy*, int32_t) = nullptr;
    void (*name)(void*, wl_proxy*, const char*) = nullptr;
    void (*description)(void*, wl_proxy*, const char*) = nullptr;
};

void onOutputGeometry(void*, wl_proxy*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*,
                      const char*, int32_t) {}
void onOutputMode(void*, wl_proxy*, uint32_t, int32_t, int32_t, int32_t) {}
void onOutputDone(void*, wl_proxy*) {}
void onOutputScale(void*, wl_proxy*, int32_t) {}
void onOutputName(void* data, wl_proxy*, const char* name) {
    auto* const out = static_cast<BoundOutput*>(data);
    if (out != nullptr && name != nullptr) out->name = name;
}
void onOutputDescription(void*, wl_proxy*, const char*) {}

const OutputListenerTable OUTPUT_LISTENER = {
    onOutputGeometry, onOutputMode, onOutputDone, onOutputScale, onOutputName, onOutputDescription,
};

struct RegistryListenerTable {
    void (*global)(void*, wl_proxy*, uint32_t, const char*, uint32_t) = nullptr;
    void (*globalRemove)(void*, wl_proxy*, uint32_t) = nullptr;
};

void onRegistryGlobal(void* data, wl_proxy* registry, uint32_t name, const char* iface,
                      uint32_t version) {
    auto* const st = static_cast<RegistryState*>(data);
    if (st == nullptr || iface == nullptr) return;
    if (std::strcmp(iface, "ext_image_copy_capture_manager_v1") == 0) {
        st->captureMgrName = name;
        st->captureMgrVer = std::min(version, 1U);
    } else if (std::strcmp(iface, "ext_output_image_capture_source_manager_v1") == 0) {
        st->outputSrcMgrName = name;
        st->outputSrcMgrVer = std::min(version, 1U);
    } else if (std::strcmp(iface, "wl_shm") == 0) {
        st->shmName = name;
    } else if (std::strcmp(iface, "zwp_linux_dmabuf_v1") == 0) {
        st->dmaBufName = name;
        st->dmaBufVer = std::min(version, 4U);
    } else if (std::strcmp(iface, "wp_linux_drm_syncobj_manager_v1") == 0) {
        st->hasExplicitSyncObj = true;
    } else if (std::strcmp(iface, "wl_output") == 0 && st->wl != nullptr) {
        const uint32_t bindVer = std::min(version, 4U);
        wl_proxy* const outProxy = st->wl->proxyMarshalFlags(
            registry, 0U, &IFACE_WL_OUTPUT, bindVer, 0U, name, "wl_output", bindVer, nullptr);
        if (outProxy != nullptr) { st->outputs.push_back(BoundOutput{name, outProxy, {}}); }
    }
}

void onRegistryGlobalRemove(void*, wl_proxy*, uint32_t) {}

const RegistryListenerTable REGISTRY_LISTENER = {onRegistryGlobal, onRegistryGlobalRemove};

int createAnonymousMemFd(size_t byteSize) noexcept {
    int fd = -1;
#ifdef SYS_memfd_create
    fd = static_cast<int>(::syscall(SYS_memfd_create, "satellite-wl-shm", 0x0001U));
#endif
    if (fd < 0) return -1;
    if (::ftruncate(fd, static_cast<off_t>(byteSize)) != 0) {
        static_cast<void>(::close(fd));
        return -1;
    }
    return fd;
}

uint32_t wlShmToDrmFourCc(uint32_t wlFmt) noexcept {
    if (wlFmt == WL_SHM_FORMAT_ARGB8888) return FOURCC_ARGB8888;
    if (wlFmt == WL_SHM_FORMAT_XRGB8888) return FOURCC_XRGB8888;
    return wlFmt;
}

} // namespace

WaylandImageCopyProbe probeWaylandExtImageCopyCapture() {
    WaylandImageCopyProbe out;
    WaylandApi wl;
    if (!wl.load()) return out;

    wl_display* const dpy = wl.displayConnect(nullptr);
    if (dpy == nullptr) return out;
    out.waylandReachable = true;

    wl_proxy* const registry = wl.proxyMarshalFlags(reinterpret_cast<wl_proxy*>(dpy), 1U,
                                                    &IFACE_WL_REGISTRY, 1U, 0U, nullptr);
    if (registry != nullptr) {
        RegistryState st;
        st.wl = &wl;
        static_cast<void>(wl.proxyAddListener(
            registry,
            reinterpret_cast<void (**)()>(const_cast<RegistryListenerTable*>(&REGISTRY_LISTENER)),
            &st));
        static_cast<void>(wl.displayRoundtrip(dpy));
        for (BoundOutput& o : st.outputs) {
            static_cast<void>(wl.proxyAddListener(
                o.proxy,
                reinterpret_cast<void (**)()>(const_cast<OutputListenerTable*>(&OUTPUT_LISTENER)),
                &o));
        }
        static_cast<void>(wl.displayRoundtrip(dpy));

        out.supported = (st.captureMgrName != 0U && st.outputSrcMgrName != 0U);
        out.hasDmaBuf = (st.dmaBufName != 0U);
        out.hasExplicitSyncObj = st.hasExplicitSyncObj;
        out.hasShm = (st.shmName != 0U);
        for (const BoundOutput& o : st.outputs) {
            if (!o.name.empty()) out.outputNames.push_back(o.name);
            wl.proxyDestroy(o.proxy);
        }
        wl.proxyDestroy(registry);
    }
    wl.displayDisconnect(dpy);
    return out;
}

struct WaylandImageCopyCapture::Impl {
    WaylandApi wl;
    GbmApi gbm;
    wl_display* dpy = nullptr;
    wl_proxy* registry = nullptr;
    wl_proxy* captureMgr = nullptr;
    wl_proxy* outputSrcMgr = nullptr;
    wl_proxy* shm = nullptr;
    wl_proxy* dmaBuf = nullptr;
    wl_proxy* source = nullptr;
    wl_proxy* session = nullptr;

    static constexpr size_t WL_RING_SLOTS = 3U;

    struct DmaSlot {
        gbm_bo* bo = nullptr;
        int fd = -1;
        uint32_t stride = 0U;
        uint32_t offset = 0U;
        uint64_t modifier = DRM_MODIFIER_LINEAR;
        wl_proxy* wlBuffer = nullptr;
    };

    struct ShmSlot {
        int fd = -1;
        void* map = nullptr;
        size_t size = 0U;
        wl_proxy* pool = nullptr;
        wl_proxy* wlBuffer = nullptr;
    };

    struct SlotReturner {
        std::atomic<bool> active{true};
        std::array<std::atomic<bool>, WL_RING_SLOTS> inUse{};

        void reset() noexcept {
            for (auto& flag : inUse) flag.store(false, std::memory_order_release);
        }

        static void returnCallback(void* ctx, void* token) noexcept {
            auto* const self = static_cast<SlotReturner*>(ctx);
            const auto rawIdx = reinterpret_cast<uintptr_t>(token);
            if (self == nullptr || rawIdx == 0U || rawIdx > WL_RING_SLOTS ||
                !self->active.load(std::memory_order_acquire)) {
                return;
            }
            self->inUse[rawIdx - 1U].store(false, std::memory_order_release);
        }
    };

    int drmFd = -1;
    gbm_device* gbmDev = nullptr;
    std::array<DmaSlot, WL_RING_SLOTS> dmaSlots{};
    bool dmaRingReady = false;
    std::array<ShmSlot, WL_RING_SLOTS> shmSlots{};
    bool shmRingReady = false;
    size_t nextRingSlot = 0U;
    std::shared_ptr<SlotReturner> slotReturner = std::make_shared<SlotReturner>();

    uint32_t bufWidth = 0U;
    uint32_t bufHeight = 0U;
    uint32_t chosenShmFmt = WL_SHM_FORMAT_XRGB8888;
    uint32_t chosenDmaFourCc = FOURCC_XRGB8888;
    bool hasDmaBufOffer = false;
    bool constraintsReady = false;
    bool sessionStopped = false;
    bool frameDone = false;
    bool frameFailed = false;
    uint32_t frameFailReason = 0U;

    CaptureCallbacks callbacks;
    std::string targetOutput;
    bool preferDmaBuf = true;
    bool includeCursor = true;
    LinuxZeroCopyLadder ladder;
    // Lock-free cross-thread signals so runLoop() (ThreadRole::ScreenPicture)
    // takes zero mutexes while honoring encoder DMA-BUF strike demotions.
    std::atomic<uint32_t> externalFailures{0U};
    std::atomic<bool> externalSuccess{false};
    std::atomic<uint8_t> activePath{static_cast<uint8_t>(LinuxCapturePath::None)};
    std::atomic<bool> stopping{false};
    uint64_t sequence = 0ULL;
    std::thread thread;

    void releaseBuffers() noexcept {
        for (DmaSlot& slot : dmaSlots) {
            if (slot.wlBuffer != nullptr && wl.lib.isOpen()) {
                static_cast<void>(
                    wl.proxyMarshalFlags(slot.wlBuffer, 0U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                slot.wlBuffer = nullptr;
            }
            if (slot.fd >= 0) {
                static_cast<void>(::close(slot.fd));
                slot.fd = -1;
            }
            if (slot.bo != nullptr && gbm.lib.isOpen()) {
                gbm.boDestroy(slot.bo);
                slot.bo = nullptr;
            }
            slot.stride = 0U;
            slot.offset = 0U;
            slot.modifier = DRM_MODIFIER_LINEAR;
        }
        dmaRingReady = false;
        for (ShmSlot& slot : shmSlots) {
            if (slot.wlBuffer != nullptr && wl.lib.isOpen()) {
                static_cast<void>(
                    wl.proxyMarshalFlags(slot.wlBuffer, 0U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                slot.wlBuffer = nullptr;
            }
            if (slot.pool != nullptr && wl.lib.isOpen()) {
                static_cast<void>(
                    wl.proxyMarshalFlags(slot.pool, 1U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                slot.pool = nullptr;
            }
            if (slot.map != nullptr) {
                static_cast<void>(::munmap(slot.map, slot.size));
                slot.map = nullptr;
                slot.size = 0U;
            }
            if (slot.fd >= 0) {
                static_cast<void>(::close(slot.fd));
                slot.fd = -1;
            }
        }
        shmRingReady = false;
        nextRingSlot = 0U;
        if (slotReturner) slotReturner->reset();
    }

    bool allocateDmaBufTarget() {
        if (dmaBuf == nullptr || !gbm.load() || bufWidth < 2U || bufHeight < 2U) return false;
        if (drmFd < 0) {
            std::string node = detectConnectedDrmRenderNode();
            if (node.empty()) node = "/dev/dri/renderD128";
            drmFd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
            if (drmFd < 0) return false;
            gbmDev = gbm.createDevice(drmFd);
            if (gbmDev == nullptr) return false;
        }
        for (DmaSlot& slot : dmaSlots) {
            slot.bo = gbm.boCreate(gbmDev, bufWidth, bufHeight, chosenDmaFourCc,
                                   GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
            if (slot.bo == nullptr) {
                releaseBuffers();
                return false;
            }
            slot.fd = gbm.boGetFd(slot.bo);
            if (slot.fd < 0) {
                releaseBuffers();
                return false;
            }
            slot.stride = gbm.boGetStride(slot.bo);
            slot.offset = gbm.boGetOffset != nullptr ? gbm.boGetOffset(slot.bo, 0) : 0U;
            slot.modifier =
                gbm.boGetModifier != nullptr ? gbm.boGetModifier(slot.bo) : DRM_MODIFIER_LINEAR;

            wl_proxy* const params =
                wl.proxyMarshalFlags(dmaBuf, 1U, &IFACE_DMABUF_PARAMS, 4U, 0U, nullptr);
            if (params == nullptr) {
                releaseBuffers();
                return false;
            }
            const auto modHi = static_cast<uint32_t>(slot.modifier >> 32U);
            const auto modLo = static_cast<uint32_t>(slot.modifier & 0xFFFFFFFFU);
            static_cast<void>(wl.proxyMarshalFlags(params, 1U, nullptr, 4U, 0U, slot.fd, 0U,
                                                   slot.offset, slot.stride, modHi, modLo));
            slot.wlBuffer = wl.proxyMarshalFlags(
                params, 3U, &IFACE_WL_BUFFER, 4U, 0U, nullptr, static_cast<int32_t>(bufWidth),
                static_cast<int32_t>(bufHeight), chosenDmaFourCc, 0U);
            static_cast<void>(
                wl.proxyMarshalFlags(params, 0U, nullptr, 4U, WL_MARSHAL_FLAG_DESTROY));
            if (slot.wlBuffer == nullptr) {
                releaseBuffers();
                return false;
            }
        }
        dmaRingReady = true;
        return true;
    }

    bool allocateShmTarget() {
        if (shm == nullptr || bufWidth < 2U || bufHeight < 2U) return false;
        const uint32_t stride = bufWidth * 4U;
        const size_t total = static_cast<size_t>(stride) * bufHeight;
        for (ShmSlot& slot : shmSlots) {
            slot.fd = createAnonymousMemFd(total);
            if (slot.fd < 0) {
                releaseBuffers();
                return false;
            }
            void* const mapped =
                ::mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, slot.fd, 0);
            if (mapped == MAP_FAILED) {
                releaseBuffers();
                return false;
            }
            slot.map = mapped;
            slot.size = total;
            slot.pool = wl.proxyMarshalFlags(shm, 0U, &IFACE_WL_SHM_POOL, 1U, 0U, nullptr, slot.fd,
                                             static_cast<int32_t>(total));
            if (slot.pool == nullptr) {
                releaseBuffers();
                return false;
            }
            slot.wlBuffer = wl.proxyMarshalFlags(
                slot.pool, 0U, &IFACE_WL_BUFFER, 1U, 0U, nullptr, 0, static_cast<int32_t>(bufWidth),
                static_cast<int32_t>(bufHeight), static_cast<int32_t>(stride), chosenShmFmt);
            if (slot.wlBuffer == nullptr) {
                releaseBuffers();
                return false;
            }
        }
        shmRingReady = true;
        return true;
    }

    struct SessionListener {
        void (*bufferSize)(void*, wl_proxy*, uint32_t, uint32_t) = nullptr;
        void (*shmFormat)(void*, wl_proxy*, uint32_t) = nullptr;
        void (*dmaBufDevice)(void*, wl_proxy*, wl_array*) = nullptr;
        void (*dmaBufFormat)(void*, wl_proxy*, uint32_t, wl_array*) = nullptr;
        void (*done)(void*, wl_proxy*) = nullptr;
        void (*stopped)(void*, wl_proxy*) = nullptr;
    };

    struct FrameListener {
        void (*transform)(void*, wl_proxy*, uint32_t) = nullptr;
        void (*damage)(void*, wl_proxy*, int32_t, int32_t, int32_t, int32_t) = nullptr;
        void (*presentationTime)(void*, wl_proxy*, uint32_t, uint32_t, uint32_t) = nullptr;
        void (*ready)(void*, wl_proxy*) = nullptr;
        void (*failed)(void*, wl_proxy*, uint32_t) = nullptr;
    };

    static void onSessBufSize(void* ud, wl_proxy*, uint32_t w, uint32_t h) {
        auto* const self = static_cast<Impl*>(ud);
        if (self != nullptr) {
            self->bufWidth = w;
            self->bufHeight = h;
        }
    }
    static void onSessShmFmt(void* ud, wl_proxy*, uint32_t fmt) {
        auto* const self = static_cast<Impl*>(ud);
        if (self == nullptr) return;
        if (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_ARGB8888) {
            self->chosenShmFmt = fmt;
        }
    }
    static void onSessDmaDev(void*, wl_proxy*, wl_array*) {}
    static void onSessDmaFmt(void* ud, wl_proxy*, uint32_t fmt, wl_array*) {
        auto* const self = static_cast<Impl*>(ud);
        if (self == nullptr) return;
        if (fmt == FOURCC_XRGB8888 || fmt == FOURCC_ARGB8888 || fmt == FOURCC_XRGB2101010) {
            self->chosenDmaFourCc = fmt;
            self->hasDmaBufOffer = true;
        }
    }
    static void onSessDone(void* ud, wl_proxy*) {
        auto* const self = static_cast<Impl*>(ud);
        if (self != nullptr) self->constraintsReady = true;
    }
    static void onSessStopped(void* ud, wl_proxy*) {
        auto* const self = static_cast<Impl*>(ud);
        if (self != nullptr) self->sessionStopped = true;
    }

    static void onFrameTransform(void*, wl_proxy*, uint32_t) {}
    static void onFrameDamage(void*, wl_proxy*, int32_t, int32_t, int32_t, int32_t) {}
    static void onFramePresTime(void*, wl_proxy*, uint32_t, uint32_t, uint32_t) {}
    static void onFrameReady(void* ud, wl_proxy*) {
        auto* const self = static_cast<Impl*>(ud);
        if (self != nullptr) {
            self->frameDone = true;
            self->frameFailed = false;
        }
    }
    static void onFrameFailed(void* ud, wl_proxy*, uint32_t reason) {
        auto* const self = static_cast<Impl*>(ud);
        if (self != nullptr) {
            self->frameDone = true;
            self->frameFailed = true;
            self->frameFailReason = reason;
        }
    }

    bool waitWaylandEvent(int timeoutMs) noexcept {
        if (dpy == nullptr) return false;
        while (wl.displayPrepareRead(dpy) != 0) {
            if (wl.displayDispatchPending(dpy) < 0) return false;
        }
        static_cast<void>(wl.displayFlush(dpy));
        struct pollfd pfd{};
        pfd.fd = wl.displayGetFd(dpy);
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, timeoutMs);
        if (rc > 0) {
            if (wl.displayReadEvents(dpy) < 0) return false;
            return wl.displayDispatchPending(dpy) >= 0;
        }
        wl.displayCancelRead(dpy);
        return rc == 0;
    }

    void runLoop() {
        const ScopedThreadRole role(ThreadRole::ScreenPicture);
        static const FrameListener FRAME_LISTENER = {
            &Impl::onFrameTransform, &Impl::onFrameDamage, &Impl::onFramePresTime,
            &Impl::onFrameReady,     &Impl::onFrameFailed,
        };

        bool usingDmaBuf = false;
        const auto syncLadder = [&]() noexcept -> bool {
            bool demoted = false;
            if (externalSuccess.exchange(false, std::memory_order_acq_rel)) {
                ladder.recordSuccess();
            }
            const uint32_t fails = externalFailures.exchange(0U, std::memory_order_acq_rel);
            for (uint32_t i = 0U; i < fails; ++i) {
                if (ladder.recordFailure()) demoted = true;
            }
            activePath.store(static_cast<uint8_t>(ladder.currentPath()), std::memory_order_release);
            return demoted;
        };
        const auto ensureBuffer = [&]() -> bool {
            if (syncLadder()) releaseBuffers();
            const bool wantDma = ladder.isZeroCopy();
            if (wantDma && hasDmaBufOffer && dmaRingReady) {
                usingDmaBuf = true;
                return true;
            }
            if (!wantDma && shmRingReady) {
                usingDmaBuf = false;
                return true;
            }
            releaseBuffers();
            if (wantDma && hasDmaBufOffer && allocateDmaBufTarget()) {
                usingDmaBuf = true;
                return true;
            }
            if (allocateShmTarget()) {
                usingDmaBuf = false;
                return true;
            }
            return false;
        };

        const auto acquireFreeSlot = [&]() noexcept -> size_t {
            for (size_t attempt = 0U; attempt < WL_RING_SLOTS; ++attempt) {
                const size_t idx = (nextRingSlot + attempt) % WL_RING_SLOTS;
                if (!slotReturner->inUse[idx].load(std::memory_order_acquire)) {
                    nextRingSlot = (idx + 1U) % WL_RING_SLOTS;
                    return idx;
                }
            }
            return WL_RING_SLOTS;
        };

        while (!stopping.load(std::memory_order_acquire) && !sessionStopped) {
            if (!constraintsReady) {
                if (!waitWaylandEvent(100)) break;
                continue;
            }
            if (!ensureBuffer()) {
                if (callbacks.onFailed) callbacks.onFailed(-12);
                break;
            }

            const size_t slotIdx = acquireFreeSlot();
            if (slotIdx >= WL_RING_SLOTS) {
                // All 3 ring buffers are still held by the encoder; wait briefly
                // instead of overwriting an in-flight compositor target.
                if (!waitWaylandEvent(2)) break;
                continue;
            }

            wl_proxy* const frameObj =
                wl.proxyMarshalFlags(session, 0U, &IFACE_EXT_FRAME, 1U, 0U, nullptr);
            if (frameObj == nullptr) {
                if (callbacks.onFailed) callbacks.onFailed(-5);
                break;
            }
            frameDone = false;
            frameFailed = false;
            frameFailReason = 0U;
            static_cast<void>(wl.proxyAddListener(
                frameObj,
                reinterpret_cast<void (**)()>(const_cast<FrameListener*>(&FRAME_LISTENER)), this));

            wl_proxy* const targetBuf =
                usingDmaBuf ? dmaSlots[slotIdx].wlBuffer : shmSlots[slotIdx].wlBuffer;
            static_cast<void>(wl.proxyMarshalFlags(frameObj, 1U, nullptr, 1U, 0U, targetBuf));
            static_cast<void>(wl.proxyMarshalFlags(frameObj, 2U, nullptr, 1U, 0U, 0, 0,
                                                   static_cast<int32_t>(bufWidth),
                                                   static_cast<int32_t>(bufHeight)));
            static_cast<void>(wl.proxyMarshalFlags(frameObj, 3U, nullptr, 1U, 0U));
            static_cast<void>(wl.displayFlush(dpy));

            while (!stopping.load(std::memory_order_acquire) && !frameDone && !sessionStopped) {
                if (!waitWaylandEvent(50)) {
                    sessionStopped = true;
                    break;
                }
            }
            static_cast<void>(
                wl.proxyMarshalFlags(frameObj, 0U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));

            if (stopping.load(std::memory_order_acquire) || sessionStopped) break;
            if (frameFailed) {
                // reason 2 = buffer_constraints changed -> wait for new constraints & reallocate.
                if (frameFailReason == 2U) {
                    releaseBuffers();
                    constraintsReady = false;
                    continue;
                }
                if (usingDmaBuf) {
                    if (ladder.recordFailure()) releaseBuffers();
                    activePath.store(static_cast<uint8_t>(ladder.currentPath()),
                                     std::memory_order_release);
                }
                continue;
            }

            CapturedFrame cf;
            cf.width = bufWidth;
            cf.height = bufHeight;
            cf.capturedAt = std::chrono::steady_clock::now();
            cf.sequence = ++sequence;
            if (usingDmaBuf && dmaSlots[slotIdx].fd >= 0) {
                // Fence synchronization happens in the encoder immediately before GPU import.
                const DmaSlot& ds = dmaSlots[slotIdx];
                cf.isDmaBuf = true;
                cf.drmFormat = chosenDmaFourCc;
                cf.drmModifier = ds.modifier;
                cf.numPlanes = 1U;
                cf.dmaBufFd[0] = ds.fd;
                cf.planeOffset[0] = ds.offset;
                cf.planeStride[0] = ds.stride;
                slotReturner->inUse[slotIdx].store(true, std::memory_order_release);
                cf.bufferReturnFn = &SlotReturner::returnCallback;
                cf.bufferReturnCtx = slotReturner.get();
                cf.bufferReturnToken =
                    reinterpret_cast<void*>(static_cast<uintptr_t>(slotIdx + 1U));
            } else if (shmSlots[slotIdx].map != nullptr) {
                const ShmSlot& ss = shmSlots[slotIdx];
                cf.isDmaBuf = false;
                cf.drmFormat = wlShmToDrmFourCc(chosenShmFmt);
                cf.data = static_cast<const uint8_t*>(ss.map);
                cf.dataSize = ss.size;
                cf.stride = bufWidth * 4U;
                slotReturner->inUse[slotIdx].store(true, std::memory_order_release);
                cf.bufferReturnFn = &SlotReturner::returnCallback;
                cf.bufferReturnCtx = slotReturner.get();
                cf.bufferReturnToken =
                    reinterpret_cast<void*>(static_cast<uintptr_t>(slotIdx + 1U));
            }
            if (callbacks.onFrame) {
                callbacks.onFrame(cf);
            } else {
                cf.releaseBuffer();
            }
        }

        if (sessionStopped && !stopping.load(std::memory_order_acquire) && callbacks.onFailed) {
            callbacks.onFailed(-5);
        }
    }

    void teardownWayland() noexcept {
        releaseBuffers();
        if (wl.lib.isOpen()) {
            if (session != nullptr) {
                static_cast<void>(
                    wl.proxyMarshalFlags(session, 1U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                session = nullptr;
            }
            if (source != nullptr) {
                static_cast<void>(
                    wl.proxyMarshalFlags(source, 0U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                source = nullptr;
            }
            if (captureMgr != nullptr) {
                static_cast<void>(
                    wl.proxyMarshalFlags(captureMgr, 2U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                captureMgr = nullptr;
            }
            if (outputSrcMgr != nullptr) {
                static_cast<void>(
                    wl.proxyMarshalFlags(outputSrcMgr, 1U, nullptr, 1U, WL_MARSHAL_FLAG_DESTROY));
                outputSrcMgr = nullptr;
            }
            if (dmaBuf != nullptr) {
                static_cast<void>(
                    wl.proxyMarshalFlags(dmaBuf, 0U, nullptr, 4U, WL_MARSHAL_FLAG_DESTROY));
                dmaBuf = nullptr;
            }
            if (shm != nullptr) {
                wl.proxyDestroy(shm);
                shm = nullptr;
            }
            if (registry != nullptr) {
                wl.proxyDestroy(registry);
                registry = nullptr;
            }
            if (dpy != nullptr) {
                wl.displayDisconnect(dpy);
                dpy = nullptr;
            }
        }
        if (gbmDev != nullptr && gbm.lib.isOpen()) {
            gbm.destroyDevice(gbmDev);
            gbmDev = nullptr;
        }
        if (drmFd >= 0) {
            static_cast<void>(::close(drmFd));
            drmFd = -1;
        }
    }
};

WaylandImageCopyCapture::WaylandImageCopyCapture() = default;
WaylandImageCopyCapture::~WaylandImageCopyCapture() { WaylandImageCopyCapture::stop(); }

bool WaylandImageCopyCapture::notifyDmaBufImportFailure() noexcept {
    if (!impl_) return false;
    const uint32_t prev = impl_->externalFailures.fetch_add(1U, std::memory_order_acq_rel);
    return (prev + 1U) >= LINUX_ZEROCOPY_STRIKE_BUDGET;
}

void WaylandImageCopyCapture::notifyFrameSuccess() noexcept {
    if (!impl_) return;
    impl_->externalSuccess.store(true, std::memory_order_release);
}

LinuxCapturePath WaylandImageCopyCapture::activeCapturePath() const noexcept {
    if (!impl_) return LinuxCapturePath::None;
    return static_cast<LinuxCapturePath>(impl_->activePath.load(std::memory_order_acquire));
}

PictureStartResult WaylandImageCopyCapture::start(const CaptureCallbacks& callbacks) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Capture;

    auto st = std::make_unique<Impl>();
    st->callbacks = callbacks;
    st->targetOutput = targetOutputName_;
    st->preferDmaBuf = preferDmaBuf_;
    st->includeCursor = includeCursor_;

    if (!st->wl.load()) {
        res.detail = "libwayland-client.so.0 unavailable";
        return res;
    }
    st->dpy = st->wl.displayConnect(nullptr);
    if (st->dpy == nullptr) {
        res.detail = "Failed to connect to Wayland display";
        return res;
    }
    st->registry = st->wl.proxyMarshalFlags(reinterpret_cast<wl_proxy*>(st->dpy), 1U,
                                            &IFACE_WL_REGISTRY, 1U, 0U, nullptr);
    if (st->registry == nullptr) {
        st->teardownWayland();
        res.detail = "Failed to bind wl_registry";
        return res;
    }

    RegistryState reg;
    reg.wl = &st->wl;
    static_cast<void>(st->wl.proxyAddListener(
        st->registry,
        reinterpret_cast<void (**)()>(const_cast<RegistryListenerTable*>(&REGISTRY_LISTENER)),
        &reg));
    static_cast<void>(st->wl.displayRoundtrip(st->dpy));
    for (BoundOutput& o : reg.outputs) {
        static_cast<void>(st->wl.proxyAddListener(
            o.proxy,
            reinterpret_cast<void (**)()>(const_cast<OutputListenerTable*>(&OUTPUT_LISTENER)), &o));
    }
    static_cast<void>(st->wl.displayRoundtrip(st->dpy));

    if (reg.captureMgrName == 0U || reg.outputSrcMgrName == 0U || reg.outputs.empty()) {
        for (const BoundOutput& o : reg.outputs) st->wl.proxyDestroy(o.proxy);
        st->teardownWayland();
        res.reason = PictureReason::GraphicsFailed;
        res.detail = "Wayland compositor does not advertise ext-image-copy-capture-v1";
        return res;
    }

    wl_proxy* chosenOutput = reg.outputs.front().proxy;
    if (!st->targetOutput.empty()) {
        for (const BoundOutput& o : reg.outputs) {
            if (o.name == st->targetOutput) {
                chosenOutput = o.proxy;
                break;
            }
        }
    }

    st->captureMgr = st->wl.proxyMarshalFlags(
        st->registry, 0U, &IFACE_EXT_MGR, reg.captureMgrVer, 0U, reg.captureMgrName,
        "ext_image_copy_capture_manager_v1", reg.captureMgrVer, nullptr);
    st->outputSrcMgr = st->wl.proxyMarshalFlags(
        st->registry, 0U, &IFACE_EXT_OUTPUT_SRC_MGR, reg.outputSrcMgrVer, 0U, reg.outputSrcMgrName,
        "ext_output_image_capture_source_manager_v1", reg.outputSrcMgrVer, nullptr);
    if (reg.shmName != 0U) {
        st->shm = st->wl.proxyMarshalFlags(st->registry, 0U, &IFACE_WL_SHM, 1U, 0U, reg.shmName,
                                           "wl_shm", 1U, nullptr);
    }
    if (reg.dmaBufName != 0U) {
        st->dmaBuf =
            st->wl.proxyMarshalFlags(st->registry, 0U, &IFACE_DMABUF, reg.dmaBufVer, 0U,
                                     reg.dmaBufName, "zwp_linux_dmabuf_v1", reg.dmaBufVer, nullptr);
    }

    LinuxZeroCopyCapabilities zc;
    zc.hasExtImageCopy = true;
    zc.hasDmaBuf = (st->dmaBuf != nullptr);
    zc.hasExplicitSyncObj = reg.hasExplicitSyncObj;
    zc.hasImplicitSyncFile = true;
    zc.hasShm = (st->shm != nullptr);
    zc.encoderSupportsDmaBuf = st->preferDmaBuf;
    st->ladder.reset(zc);
    st->activePath.store(static_cast<uint8_t>(st->ladder.currentPath()), std::memory_order_release);

    if (st->captureMgr != nullptr && st->outputSrcMgr != nullptr) {
        st->source = st->wl.proxyMarshalFlags(st->outputSrcMgr, 0U, &IFACE_EXT_SOURCE, 1U, 0U,
                                              nullptr, chosenOutput);
        if (st->source != nullptr) {
            const uint32_t options = st->includeCursor ? EXT_CAPTURE_OPTION_PAINT_CURSORS : 0U;
            st->session = st->wl.proxyMarshalFlags(st->captureMgr, 0U, &IFACE_EXT_SESSION, 1U, 0U,
                                                   nullptr, st->source, options);
        }
    }
    for (const BoundOutput& o : reg.outputs) st->wl.proxyDestroy(o.proxy);

    if (st->session == nullptr) {
        st->teardownWayland();
        res.detail = "Failed to create ext_image_copy_capture_session_v1";
        return res;
    }

    static const Impl::SessionListener SESS_LISTENER = {
        &Impl::onSessBufSize, &Impl::onSessShmFmt, &Impl::onSessDmaDev,
        &Impl::onSessDmaFmt,  &Impl::onSessDone,   &Impl::onSessStopped,
    };
    static_cast<void>(st->wl.proxyAddListener(
        st->session,
        reinterpret_cast<void (**)()>(const_cast<Impl::SessionListener*>(&SESS_LISTENER)),
        st.get()));
    static_cast<void>(st->wl.displayRoundtrip(st->dpy));

    st->thread = std::thread([ptr = st.get()] { ptr->runLoop(); });
    impl_ = std::move(st);
    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

void WaylandImageCopyCapture::stopProduction() {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_release);
    if (impl_->slotReturner) {
        impl_->slotReturner->active.store(false, std::memory_order_release);
    }
    if (impl_->thread.joinable()) impl_->thread.join();
}

void WaylandImageCopyCapture::stop() {
    if (!impl_) return;
    stopProduction();
    impl_->teardownWayland();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
