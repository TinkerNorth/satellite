// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/portal_pipewire_capture.h"

#include "core/bits.h"
#include "core/checked_io.h"
#include "core/mpsc_queue.h"
#include "platform/linux/screen/dmabuf_fence.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include "net/session_crypto.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>

namespace satellite::screen::linuxos {

namespace {

constexpr const char* PORTAL_DEST = "org.freedesktop.portal.Desktop";
constexpr const char* PORTAL_PATH = "/org/freedesktop/portal/desktop";
constexpr const char* PORTAL_SCREENCAST_IFACE = "org.freedesktop.portal.ScreenCast";
constexpr const char* PORTAL_REQUEST_IFACE = "org.freedesktop.portal.Request";
constexpr const char* PORTAL_SESSION_IFACE = "org.freedesktop.portal.Session";

constexpr uint32_t PORTAL_SOURCE_MONITOR = 1U;
constexpr uint32_t PORTAL_CURSOR_EMBEDDED = 2U;
constexpr uint32_t PORTAL_PERSIST_UNTIL_REVOKED = 2U;

constexpr std::array<const char*, 2> PIPEWIRE_SONAMES = {"libpipewire-0.3.so.0",
                                                         "libpipewire-0.3.so"};

// ---- Minimal PipeWire 0.3 + SPA POD C ABI -----------------------------------
struct PwThreadLoop;
struct PwLoop;
struct PwContext;
struct PwCore;
struct PwProperties;
struct PwStream;
struct PwRegistry;
struct PwProxy;

// Minimal SPA interface / dictionary / list ABI matching PipeWire 0.3 headers.
struct SpaListLite {
    SpaListLite* next;
    SpaListLite* prev;
};
struct SpaHookLite {
    SpaListLite link;
    struct {
        const void* funcs;
        void* data;
    } cb;
    void (*removed)(SpaHookLite*);
    void* priv;
};
struct SpaInterfaceLite {
    const char* type;
    uint32_t version;
    struct {
        const void* funcs;
        void* data;
    } cb;
};
struct SpaDictItemLite {
    const char* key;
    const char* value;
};
struct SpaDictLite {
    uint32_t flags;
    uint32_t nItems;
    const SpaDictItemLite* items;
};
struct PwCoreMethodsLite {
    uint32_t version;
    int (*addListener)(void* object, SpaHookLite* listener, const void* events, void* data);
    int (*hello)(void* object, uint32_t version);
    int (*sync)(void* object, uint32_t id, int seq);
    int (*pong)(void* object, uint32_t id, int seq);
    int (*error)(void* object, uint32_t id, int seq, int res, const char* message);
    PwRegistry* (*getRegistry)(void* object, uint32_t version, size_t userDataSize);
};
struct PwCoreEventsLite {
    uint32_t version;
    void (*info)(void* data, const void* info);
    void (*done)(void* data, uint32_t id, int seq);
};
struct PwRegistryMethodsLite {
    uint32_t version;
    int (*addListener)(void* object, SpaHookLite* listener, const void* events, void* data);
};
struct PwRegistryEventsLite {
    uint32_t version;
    void (*global)(void* data, uint32_t id, uint32_t permissions, const char* type,
                   uint32_t version, const SpaDictLite* props);
    void (*globalRemove)(void* data, uint32_t id);
};
struct PwObjectWithIfaceLite {
    SpaInterfaceLite iface;
};

struct SpaPod {
    uint32_t size;
    uint32_t type;
};

struct SpaChunk {
    uint32_t offset;
    uint32_t size;
    int32_t stride;
    int32_t flags;
};

struct SpaData {
    uint32_t type;
    uint32_t flags;
    int64_t fd;
    uint32_t mapoffset;
    uint32_t maxsize;
    void* data;
    SpaChunk* chunk;
};

struct SpaBuffer {
    uint32_t nMetas;
    uint32_t nDatas;
    void* metas;
    SpaData* datas;
};

struct PwBuffer {
    SpaBuffer* buffer;
    void* userData;
    uint64_t size;
    uint64_t requested;
    uint64_t time;
};

struct alignas(16) SpaHookBuf {
    uint8_t opaque[128]{};
};

struct PwStreamEvents {
    uint32_t version = 2;
    void (*destroy)(void*) = nullptr;
    void (*stateChanged)(void*, int, int, const char*) = nullptr;
    void (*controlInfo)(void*, uint32_t, const void*) = nullptr;
    void (*ioChanged)(void*, uint32_t, void*, uint32_t) = nullptr;
    void (*paramChanged)(void*, uint32_t, const SpaPod*) = nullptr;
    void (*addBuffer)(void*, PwBuffer*) = nullptr;
    void (*removeBuffer)(void*, PwBuffer*) = nullptr;
    void (*process)(void*) = nullptr;
    void (*drained)(void*) = nullptr;
    void (*command)(void*, const void*) = nullptr;
    void (*triggerDone)(void*) = nullptr;
};

constexpr uint32_t SPA_TYPE_ID = 3U;
constexpr uint32_t SPA_TYPE_INT = 4U;
constexpr uint32_t SPA_TYPE_LONG = 5U;
constexpr uint32_t SPA_TYPE_RECTANGLE = 10U;
constexpr uint32_t SPA_TYPE_FRACTION = 11U;
constexpr uint32_t SPA_TYPE_OBJECT = 15U;
constexpr uint32_t SPA_TYPE_CHOICE = 19U;

constexpr uint32_t SPA_CHOICE_RANGE = 1U;
constexpr uint32_t SPA_CHOICE_ENUM = 3U;
constexpr uint32_t SPA_CHOICE_FLAGS = 4U;

constexpr uint32_t SPA_TYPE_OBJECT_FORMAT = 0x40003U;
constexpr uint32_t SPA_TYPE_OBJECT_PARAM_BUFFERS = 0x40004U;
constexpr uint32_t SPA_PARAM_ENUM_FORMAT = 3U;
constexpr uint32_t SPA_PARAM_FORMAT = 4U;
constexpr uint32_t SPA_PARAM_BUFFERS = 5U;

constexpr uint32_t SPA_FORMAT_MEDIA_TYPE = 1U;
constexpr uint32_t SPA_FORMAT_MEDIA_SUBTYPE = 2U;
constexpr uint32_t SPA_MEDIA_TYPE_VIDEO = 2U;
constexpr uint32_t SPA_MEDIA_SUBTYPE_RAW = 1U;
constexpr uint32_t SPA_FORMAT_VIDEO_FORMAT = 0x20001U;
constexpr uint32_t SPA_FORMAT_VIDEO_MODIFIER = 0x20002U;
constexpr uint32_t SPA_FORMAT_VIDEO_SIZE = 0x20003U;
constexpr uint32_t SPA_FORMAT_VIDEO_FRAMERATE = 0x20004U;

constexpr uint32_t SPA_POD_PROP_FLAG_DONT_FIXATE = 1U << 4U;

constexpr uint32_t SPA_PARAM_BUFFERS_BUFFERS = 1U;
constexpr uint32_t SPA_PARAM_BUFFERS_DATATYPE = 6U;

constexpr uint32_t SPA_DATA_MEMPTR = 1U;
constexpr uint32_t SPA_DATA_MEMFD = 2U;
constexpr uint32_t SPA_DATA_DMABUF = 3U;

constexpr uint32_t SPA_VIDEO_FORMAT_RGBX = 7U;
constexpr uint32_t SPA_VIDEO_FORMAT_BGRX = 8U;
constexpr uint32_t SPA_VIDEO_FORMAT_XRGB = 9U;
constexpr uint32_t SPA_VIDEO_FORMAT_XBGR = 10U;
constexpr uint32_t SPA_VIDEO_FORMAT_RGBA = 11U;
constexpr uint32_t SPA_VIDEO_FORMAT_BGRA = 12U;
constexpr uint32_t SPA_VIDEO_FORMAT_ARGB = 13U;
constexpr uint32_t SPA_VIDEO_FORMAT_ABGR = 14U;
constexpr uint32_t SPA_VIDEO_FORMAT_NV12 = 23U;
constexpr uint32_t SPA_VIDEO_FORMAT_P010_LE = 62U;
constexpr uint32_t SPA_VIDEO_FORMAT_XRGB_210LE = 65U;

constexpr int PW_DIRECTION_INPUT = 0;
constexpr uint32_t PW_STREAM_FLAG_AUTOCONNECT = 1U << 0U;
constexpr uint32_t PW_STREAM_FLAG_MAP_BUFFERS = 1U << 2U;
constexpr int PW_STREAM_STATE_ERROR = -1;
constexpr int PW_STREAM_STATE_PAUSED = 2;
constexpr int PW_STREAM_STATE_STREAMING = 3;

struct PipeWireApi {
    using InitFn = void (*)(int*, char***);
    using ThreadLoopNewFn = PwThreadLoop* (*)(const char*, const void*);
    using ThreadLoopStartFn = int (*)(PwThreadLoop*);
    using ThreadLoopStopFn = void (*)(PwThreadLoop*);
    using ThreadLoopDestroyFn = void (*)(PwThreadLoop*);
    using ThreadLoopLockFn = void (*)(PwThreadLoop*);
    using ThreadLoopUnlockFn = void (*)(PwThreadLoop*);
    using ThreadLoopGetLoopFn = PwLoop* (*)(PwThreadLoop*);
    using ContextNewFn = PwContext* (*)(PwLoop*, PwProperties*, size_t);
    using ContextDestroyFn = void (*)(PwContext*);
    using ContextConnectFn = PwCore* (*)(PwContext*, PwProperties*, size_t);
    using ContextConnectFdFn = PwCore* (*)(PwContext*, int, PwProperties*, size_t);
    using CoreDisconnectFn = int (*)(PwCore*);
    using PropertiesNewFn = PwProperties* (*)(const char*, ...);
    using StreamNewFn = PwStream* (*)(PwCore*, const char*, PwProperties*);
    using StreamDestroyFn = void (*)(PwStream*);
    using StreamAddListenerFn = void (*)(PwStream*, SpaHookBuf*, const PwStreamEvents*, void*);
    using StreamConnectFn = int (*)(PwStream*, int, uint32_t, uint32_t, const SpaPod**, uint32_t);
    using StreamDisconnectFn = int (*)(PwStream*);
    using StreamUpdateParamsFn = int (*)(PwStream*, const SpaPod**, uint32_t);
    using StreamDequeueBufferFn = PwBuffer* (*)(PwStream*);
    using StreamQueueBufferFn = int (*)(PwStream*, PwBuffer*);
    using LoopInvokeFn = int (*)(PwLoop*,
                                 int (*)(PwLoop*, bool, uint32_t, const void*, size_t, void*),
                                 uint32_t, const void*, size_t, bool, void*);
    using ThreadLoopWaitFn = void (*)(PwThreadLoop*);
    using ThreadLoopTimedWaitFn = int (*)(PwThreadLoop*, int);
    using ThreadLoopSignalFn = void (*)(PwThreadLoop*, bool);
    using ProxyDestroyFn = void (*)(PwProxy*);

    InitFn init = nullptr;
    ThreadLoopNewFn threadLoopNew = nullptr;
    ThreadLoopStartFn threadLoopStart = nullptr;
    ThreadLoopStopFn threadLoopStop = nullptr;
    ThreadLoopDestroyFn threadLoopDestroy = nullptr;
    ThreadLoopLockFn threadLoopLock = nullptr;
    ThreadLoopUnlockFn threadLoopUnlock = nullptr;
    ThreadLoopGetLoopFn threadLoopGetLoop = nullptr;
    ThreadLoopWaitFn threadLoopWait = nullptr;
    ThreadLoopTimedWaitFn threadLoopTimedWait = nullptr;
    ThreadLoopSignalFn threadLoopSignal = nullptr;
    ContextNewFn contextNew = nullptr;
    ContextDestroyFn contextDestroy = nullptr;
    ContextConnectFn contextConnect = nullptr;
    ContextConnectFdFn contextConnectFd = nullptr;
    CoreDisconnectFn coreDisconnect = nullptr;
    PropertiesNewFn propertiesNew = nullptr;
    StreamNewFn streamNew = nullptr;
    StreamDestroyFn streamDestroy = nullptr;
    StreamAddListenerFn streamAddListener = nullptr;
    StreamConnectFn streamConnect = nullptr;
    StreamDisconnectFn streamDisconnect = nullptr;
    StreamUpdateParamsFn streamUpdateParams = nullptr;
    StreamDequeueBufferFn streamDequeueBuffer = nullptr;
    StreamQueueBufferFn streamQueueBuffer = nullptr;
    LoopInvokeFn loopInvoke = nullptr;
    ProxyDestroyFn proxyDestroy = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        if (!lib.openFirst(PIPEWIRE_SONAMES, /*noDelete=*/true)) return false;
        const bool ok =
            lib.load("pw_init", init) && lib.load("pw_thread_loop_new", threadLoopNew) &&
            lib.load("pw_thread_loop_start", threadLoopStart) &&
            lib.load("pw_thread_loop_stop", threadLoopStop) &&
            lib.load("pw_thread_loop_destroy", threadLoopDestroy) &&
            lib.load("pw_thread_loop_lock", threadLoopLock) &&
            lib.load("pw_thread_loop_unlock", threadLoopUnlock) &&
            lib.load("pw_thread_loop_get_loop", threadLoopGetLoop) &&
            lib.load("pw_context_new", contextNew) &&
            lib.load("pw_context_destroy", contextDestroy) &&
            lib.load("pw_context_connect", contextConnect) &&
            lib.load("pw_context_connect_fd", contextConnectFd) &&
            lib.load("pw_core_disconnect", coreDisconnect) &&
            lib.load("pw_properties_new", propertiesNew) && lib.load("pw_stream_new", streamNew) &&
            lib.load("pw_stream_destroy", streamDestroy) &&
            lib.load("pw_stream_add_listener", streamAddListener) &&
            lib.load("pw_stream_connect", streamConnect) &&
            lib.load("pw_stream_disconnect", streamDisconnect) &&
            lib.load("pw_stream_update_params", streamUpdateParams) &&
            lib.load("pw_stream_dequeue_buffer", streamDequeueBuffer) &&
            lib.load("pw_stream_queue_buffer", streamQueueBuffer);
        if (!ok) {
            lib.close();
            return false;
        }
        // Optional wake / registry sync helpers exported by libpipewire-0.3.
        (void)lib.load("pw_loop_invoke", loopInvoke);
        (void)lib.load("pw_thread_loop_wait", threadLoopWait);
        (void)lib.load("pw_thread_loop_timed_wait", threadLoopTimedWait);
        (void)lib.load("pw_thread_loop_signal", threadLoopSignal);
        (void)lib.load("pw_proxy_destroy", proxyDestroy);
        return true;
    }
};

// Minimal SPA POD writer (8-byte aligned per PipeWire's SPA specification).
class PodWriter {
  public:
    PodWriter() { buf_.reserve(512); }

    void pushU32(uint32_t v) {
        const size_t at = buf_.size();
        buf_.resize(at + 4);
        std::memcpy(buf_.data() + at, &v, 4);
    }
    void pushI32(int32_t v) {
        const size_t at = buf_.size();
        buf_.resize(at + 4);
        std::memcpy(buf_.data() + at, &v, 4);
    }
    void pushU64(uint64_t v) {
        const size_t at = buf_.size();
        buf_.resize(at + 8);
        std::memcpy(buf_.data() + at, &v, 8);
    }
    void pad8() {
        while ((buf_.size() % 8U) != 0U) buf_.push_back(0);
    }

    size_t beginObject(uint32_t objectType, uint32_t objectId) {
        pad8();
        const size_t start = buf_.size();
        pushU32(0); // size patched in endObject
        pushU32(SPA_TYPE_OBJECT);
        pushU32(objectType);
        pushU32(objectId);
        return start;
    }

    void endObject(size_t start) {
        const auto bodySize = static_cast<uint32_t>(buf_.size() - start - 8U);
        std::memcpy(buf_.data() + start, &bodySize, 4);
        pad8();
    }

    void addPropId(uint32_t key, uint32_t idVal) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(4);
        pushU32(SPA_TYPE_ID);
        pushU32(idVal);
        pad8();
    }

    void addPropChoiceIds(uint32_t key, std::span<const uint32_t> values) {
        if (values.empty()) return;
        pad8();
        pushU32(key);
        pushU32(0);
        const auto choiceSize = static_cast<uint32_t>(16U + values.size() * 4U);
        pushU32(choiceSize);
        pushU32(SPA_TYPE_CHOICE);
        pushU32(SPA_CHOICE_ENUM);
        pushU32(0);
        pushU32(4);
        pushU32(SPA_TYPE_ID);
        for (const uint32_t v : values) pushU32(v);
        pad8();
    }

    void addPropLong(uint32_t key, uint64_t value) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(8);
        pushU32(SPA_TYPE_LONG);
        pushU64(value);
        pad8();
    }

    void addPropChoiceModifiers(uint32_t key, std::span<const uint64_t> values) {
        if (values.empty()) return;
        pad8();
        pushU32(key);
        pushU32(SPA_POD_PROP_FLAG_DONT_FIXATE);
        const auto choiceSize = static_cast<uint32_t>(16U + values.size() * 8U);
        pushU32(choiceSize);
        pushU32(SPA_TYPE_CHOICE);
        pushU32(SPA_CHOICE_ENUM);
        pushU32(0);
        pushU32(8);
        pushU32(SPA_TYPE_LONG);
        for (const uint64_t v : values) pushU64(v);
        pad8();
    }

    void addPropChoiceRect(uint32_t key, uint32_t defW, uint32_t defH, uint32_t minW, uint32_t minH,
                           uint32_t maxW, uint32_t maxH) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(16U + 3U * 8U);
        pushU32(SPA_TYPE_CHOICE);
        pushU32(SPA_CHOICE_RANGE);
        pushU32(0);
        pushU32(8);
        pushU32(SPA_TYPE_RECTANGLE);
        pushU32(defW);
        pushU32(defH);
        pushU32(minW);
        pushU32(minH);
        pushU32(maxW);
        pushU32(maxH);
        pad8();
    }

    void addPropChoiceFraction(uint32_t key, uint32_t defNum, uint32_t defDen, uint32_t minNum,
                               uint32_t minDen, uint32_t maxNum, uint32_t maxDen) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(16U + 3U * 8U);
        pushU32(SPA_TYPE_CHOICE);
        pushU32(SPA_CHOICE_RANGE);
        pushU32(0);
        pushU32(8);
        pushU32(SPA_TYPE_FRACTION);
        pushU32(defNum);
        pushU32(defDen);
        pushU32(minNum);
        pushU32(minDen);
        pushU32(maxNum);
        pushU32(maxDen);
        pad8();
    }

    void addPropChoiceIntRange(uint32_t key, int32_t defVal, int32_t minVal, int32_t maxVal) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(16U + 3U * 4U);
        pushU32(SPA_TYPE_CHOICE);
        pushU32(SPA_CHOICE_RANGE);
        pushU32(0);
        pushU32(4);
        pushU32(SPA_TYPE_INT);
        pushI32(defVal);
        pushI32(minVal);
        pushI32(maxVal);
        pad8();
    }

    void addPropChoiceFlags(uint32_t key, int32_t flags) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(16U + 2U * 4U);
        pushU32(SPA_TYPE_CHOICE);
        pushU32(SPA_CHOICE_FLAGS);
        pushU32(0);
        pushU32(4);
        pushU32(SPA_TYPE_INT);
        pushI32(flags);
        pushI32(flags);
        pad8();
    }

    const SpaPod* pod() const noexcept { return reinterpret_cast<const SpaPod*>(buf_.data()); }

  private:
    std::vector<uint8_t> buf_;
};

uint32_t spaVideoFormatToFourCc(uint32_t spaFormat) noexcept {
    switch (spaFormat) {
    case SPA_VIDEO_FORMAT_BGRX:
        return FOURCC_XRGB8888;
    case SPA_VIDEO_FORMAT_BGRA:
        return FOURCC_ARGB8888;
    case SPA_VIDEO_FORMAT_RGBX:
        return FOURCC_XBGR8888;
    case SPA_VIDEO_FORMAT_RGBA:
        return FOURCC_ABGR8888;
    case SPA_VIDEO_FORMAT_XRGB:
        return FOURCC_BGRX8888;
    case SPA_VIDEO_FORMAT_ARGB:
        return FOURCC_BGRA8888;
    case SPA_VIDEO_FORMAT_XBGR:
        return FOURCC_RGBX8888;
    case SPA_VIDEO_FORMAT_ABGR:
        return FOURCC_RGBA8888;
    case SPA_VIDEO_FORMAT_NV12:
        return FOURCC_NV12;
    case SPA_VIDEO_FORMAT_P010_LE:
        return FOURCC_P010;
    case SPA_VIDEO_FORMAT_XRGB_210LE:
        return FOURCC_XRGB2101010;
    default:
        return FOURCC_XRGB8888;
    }
}

struct ParsedVideoFormat {
    uint32_t spaFormat = SPA_VIDEO_FORMAT_BGRX;
    uint32_t drmFormat = FOURCC_XRGB8888;
    uint64_t modifier = DRM_MODIFIER_INVALID;
    bool hasModifier = false;
    bool modifierNeedsFixation = false;
    std::vector<uint64_t> offeredModifiers;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
};

ParsedVideoFormat parseSpaVideoFormat(const SpaPod* pod) noexcept {
    ParsedVideoFormat out;
    if (pod == nullptr || pod->type != SPA_TYPE_OBJECT || pod->size < 8U) return out;
    const auto* const base = reinterpret_cast<const uint8_t*>(pod);
    const size_t totalEnd = 8U + pod->size;
    size_t pos = 16U; // skip pod header (8) + object type/id (8)
    while (pos + 16U <= totalEnd) {
        uint32_t key = 0;
        uint32_t propFlags = 0;
        uint32_t valSize = 0;
        uint32_t valType = 0;
        std::memcpy(&key, base + pos, 4);
        std::memcpy(&propFlags, base + pos + 4, 4);
        std::memcpy(&valSize, base + pos + 8, 4);
        std::memcpy(&valType, base + pos + 12, 4);
        const size_t payload = pos + 16U;
        if (payload + valSize > totalEnd) break;
        if (key == SPA_FORMAT_VIDEO_FORMAT && valType == SPA_TYPE_ID && valSize >= 4U) {
            uint32_t fmt = 0;
            std::memcpy(&fmt, base + payload, 4);
            out.spaFormat = fmt;
            out.drmFormat = spaVideoFormatToFourCc(fmt);
        } else if (key == SPA_FORMAT_VIDEO_MODIFIER) {
            const bool dontFixate = (propFlags & SPA_POD_PROP_FLAG_DONT_FIXATE) != 0U;
            if (valType == SPA_TYPE_LONG && valSize >= 8U) {
                std::memcpy(&out.modifier, base + payload, 8);
                out.hasModifier = true;
                out.modifierNeedsFixation = dontFixate;
                out.offeredModifiers.push_back(out.modifier);
            } else if (valType == SPA_TYPE_CHOICE && valSize >= 24U) {
                uint32_t childSize = 0;
                uint32_t childType = 0;
                std::memcpy(&childSize, base + payload + 8, 4);
                std::memcpy(&childType, base + payload + 12, 4);
                if (childType == SPA_TYPE_LONG && childSize == 8U) {
                    const size_t count = (valSize - 16U) / 8U;
                    for (size_t i = 0; i < count; ++i) {
                        uint64_t mod = 0;
                        std::memcpy(&mod, base + payload + 16U + i * 8U, 8);
                        out.offeredModifiers.push_back(mod);
                    }
                    if (!out.offeredModifiers.empty()) {
                        out.modifier = out.offeredModifiers[0];
                        out.hasModifier = true;
                        out.modifierNeedsFixation = true;
                    }
                }
            }
        } else if (key == SPA_FORMAT_VIDEO_SIZE && valType == SPA_TYPE_RECTANGLE && valSize >= 8U) {
            std::memcpy(&out.width, base + payload, 4);
            std::memcpy(&out.height, base + payload + 4, 4);
        } else if (key == SPA_FORMAT_VIDEO_FRAMERATE && valType == SPA_TYPE_FRACTION &&
                   valSize >= 8U) {
            uint32_t num = 0;
            uint32_t den = 1;
            std::memcpy(&num, base + payload, 4);
            std::memcpy(&den, base + payload + 4, 4);
            if (den > 0 && num > 0) {
                out.fpsNum = num;
                out.fpsDen = den;
                out.fps = std::max(1U, num / den);
            }
        }
        const size_t next = payload + valSize;
        pos = (next + 7U) & ~size_t{7U};
    }
    return out;
}

uint64_t chooseFixatedModifier(const std::vector<uint64_t>& offered) noexcept {
    // Prefer linear DRM modifier when offered (universally importable by VA-API VPP).
    for (const uint64_t m : offered) {
        if (m == DRM_MODIFIER_LINEAR) return DRM_MODIFIER_LINEAR;
    }
    for (const uint64_t m : offered) {
        if (m != DRM_MODIFIER_INVALID) return m;
    }
    return DRM_MODIFIER_INVALID;
}

void ensurePipeWireInitialized(PipeWireApi::InitFn initFn) {
    static std::once_flag pwInitOnce;
    std::call_once(pwInitOnce, [initFn] {
        int argc = 0;
        initFn(&argc, nullptr);
    });
}

// Lock-free return path for held PipeWire DMA-BUF PwBuffer* pointers.
// Non-loop threads push raw pointers into a bounded MPSC queue; the PipeWire
// loop thread drains them at the start of every onProcess() and tracks removed
// buffers in a loop-thread-private fixed array (zero mutexes, zero pw_thread_loop_lock,
// zero per-frame shared_ptr allocations).
struct PwBufferReturner {
    PipeWireApi* pw = nullptr;
    PwLoop* loop = nullptr;
    PwStream* stream = nullptr;
    std::atomic<bool> active{true};
    std::atomic<std::thread::id> loopThreadId{};
    satellite::MpscQueue<PwBuffer*, 16> returnQueue;

    // Loop-thread-private removed-buffer table (max 8 negotiated PipeWire buffers).
    std::array<PwBuffer*, 16> removed{};
    size_t removedCount = 0U;

    bool consumeIfRemovedOnLoop(PwBuffer* buf) noexcept {
        for (size_t i = 0U; i < removedCount; ++i) {
            if (removed[i] == buf) {
                removed[i] = removed[--removedCount];
                return true;
            }
        }
        return false;
    }

    void markRemovedOnLoop(PwBuffer* buf) noexcept {
        if (buf == nullptr) return;
        drainOnLoop();
        for (size_t i = 0U; i < removedCount; ++i) {
            if (removed[i] == buf) return;
        }
        if (removedCount < removed.size()) removed[removedCount++] = buf;
    }

    void drainOnLoop() noexcept {
        PwBuffer* buf = nullptr;
        while (returnQueue.pop(buf)) {
            if (buf == nullptr || consumeIfRemovedOnLoop(buf)) continue;
            if (active.load(std::memory_order_acquire) && stream != nullptr) {
                pw->streamQueueBuffer(stream, buf);
            }
        }
    }

    static int drainInvokeCallback(PwLoop* /*loop*/, bool /*async*/, uint32_t /*seq*/,
                                   const void* /*data*/, size_t /*size*/, void* userData) noexcept {
        auto* const self = static_cast<PwBufferReturner*>(userData);
        if (self != nullptr && self->active.load(std::memory_order_acquire)) {
            self->drainOnLoop();
        }
        return 0;
    }

    static void returnBufferCallback(void* ctx, void* token) noexcept {
        auto* const self = static_cast<PwBufferReturner*>(ctx);
        auto* const buf = static_cast<PwBuffer*>(token);
        if (self == nullptr || buf == nullptr || !self->active.load(std::memory_order_acquire)) {
            return;
        }
        if (std::this_thread::get_id() == self->loopThreadId.load(std::memory_order_acquire)) {
            if (!self->consumeIfRemovedOnLoop(buf) && self->stream != nullptr) {
                self->pw->streamQueueBuffer(self->stream, buf);
            }
            return;
        }
        static_cast<void>(self->returnQueue.push(buf));
        if (self->pw != nullptr && self->pw->loopInvoke != nullptr && self->loop != nullptr) {
            (void)self->pw->loopInvoke(self->loop, &PwBufferReturner::drainInvokeCallback, 0U,
                                       nullptr, 0U, /*block=*/false, self);
        }
    }
};

std::string makeRandomToken(const char* prefix) {
    uint32_t pair[2] = {};
    fillRandomBytes(reinterpret_cast<uint8_t*>(pair), sizeof(pair));
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%s_%08x%08x", prefix, pair[0], pair[1]);
    return satellite::io::formatted(n, buf) ? std::string(buf) : std::string(prefix);
}

struct PortalResponse {
    bool received = false;
    uint32_t responseCode = 2;
    std::string sessionHandle;
    std::string restoreToken;
    uint32_t nodeId = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

void parsePortalStreamsArray(const DbusApi& api, DBusIterBuf& streamsVariant, PortalResponse& out) {
    if (api.msgIterGetArgType(&streamsVariant) != DBUS_TYPE_ARRAY_CODE) return;
    DBusIterBuf arrayIter{};
    api.msgIterRecurse(&streamsVariant, &arrayIter);
    if (api.msgIterGetArgType(&arrayIter) != DBUS_TYPE_STRUCT_CODE) return;
    DBusIterBuf structIter{};
    api.msgIterRecurse(&arrayIter, &structIter);
    if (api.msgIterGetArgType(&structIter) != DBUS_TYPE_UINT32_CODE) return;
    api.msgIterGetBasic(&structIter, &out.nodeId);
    if (api.msgIterNext(&structIter) == 0U ||
        api.msgIterGetArgType(&structIter) != DBUS_TYPE_ARRAY_CODE) {
        return;
    }
    DBusIterBuf propsIter{};
    api.msgIterRecurse(&structIter, &propsIter);
    while (api.msgIterGetArgType(&propsIter) == DBUS_TYPE_DICT_ENTRY_CODE) {
        DBusIterBuf entry{};
        api.msgIterRecurse(&propsIter, &entry);
        if (api.msgIterGetArgType(&entry) == DBUS_TYPE_STRING_CODE) {
            const char* const key = dbusReadString(api, entry);
            if (key != nullptr && std::strcmp(key, "size") == 0 && api.msgIterNext(&entry) != 0U &&
                api.msgIterGetArgType(&entry) == DBUS_TYPE_VARIANT_CODE) {
                DBusIterBuf var{};
                api.msgIterRecurse(&entry, &var);
                if (api.msgIterGetArgType(&var) == DBUS_TYPE_STRUCT_CODE) {
                    DBusIterBuf sz{};
                    api.msgIterRecurse(&var, &sz);
                    int32_t w = 0;
                    int32_t h = 0;
                    if (api.msgIterGetArgType(&sz) == DBUS_TYPE_INT32_CODE) {
                        api.msgIterGetBasic(&sz, &w);
                        if (api.msgIterNext(&sz) != 0U &&
                            api.msgIterGetArgType(&sz) == DBUS_TYPE_INT32_CODE) {
                            api.msgIterGetBasic(&sz, &h);
                            if (w > 0 && h > 0) {
                                out.width = static_cast<uint32_t>(w);
                                out.height = static_cast<uint32_t>(h);
                            }
                        }
                    }
                }
            }
        }
        api.msgIterNext(&propsIter);
    }
}

PortalResponse waitPortalResponse(const DbusPrivateConnection& bus, const std::string& expectedPath,
                                  int timeoutMs) {
    PortalResponse out;
    const DbusApi& api = bus.api();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        while (DBusMessage* const raw = api.connPopMessage(bus.raw())) {
            const DbusMessageHandle msg(&api, raw);
            if (api.msgIsSignal(msg.get(), PORTAL_REQUEST_IFACE, "Response") == 0U) continue;
            const char* const path = api.msgGetPath(msg.get());
            if (path == nullptr || expectedPath != path) continue;

            DBusIterBuf iter{};
            if (api.msgIterInit(msg.get(), &iter) == 0U ||
                api.msgIterGetArgType(&iter) != DBUS_TYPE_UINT32_CODE) {
                return out;
            }
            api.msgIterGetBasic(&iter, &out.responseCode);
            out.received = true;
            if (api.msgIterNext(&iter) != 0U &&
                api.msgIterGetArgType(&iter) == DBUS_TYPE_ARRAY_CODE) {
                DBusIterBuf dictIter{};
                api.msgIterRecurse(&iter, &dictIter);
                while (api.msgIterGetArgType(&dictIter) == DBUS_TYPE_DICT_ENTRY_CODE) {
                    DBusIterBuf entry{};
                    api.msgIterRecurse(&dictIter, &entry);
                    const char* key = nullptr;
                    if (api.msgIterGetArgType(&entry) == DBUS_TYPE_STRING_CODE) {
                        key = dbusReadString(api, entry);
                    }
                    if (key != nullptr && api.msgIterNext(&entry) != 0U &&
                        api.msgIterGetArgType(&entry) == DBUS_TYPE_VARIANT_CODE) {
                        DBusIterBuf var{};
                        api.msgIterRecurse(&entry, &var);
                        if (std::strcmp(key, "session_handle") == 0 &&
                            api.msgIterGetArgType(&var) == DBUS_TYPE_STRING_CODE) {
                            const char* const val = dbusReadString(api, var);
                            if (val != nullptr) out.sessionHandle = val;
                        } else if (std::strcmp(key, "restore_token") == 0 &&
                                   api.msgIterGetArgType(&var) == DBUS_TYPE_STRING_CODE) {
                            const char* const val = dbusReadString(api, var);
                            if (val != nullptr) out.restoreToken = val;
                        } else if (std::strcmp(key, "streams") == 0) {
                            parsePortalStreamsArray(api, var, out);
                        }
                    }
                    api.msgIterNext(&dictIter);
                }
            }
            return out;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        if (left <= 0) break;
        const auto sliceMs = static_cast<int>(std::min<int64_t>(left, 100));
        if (api.connReadWrite(bus.raw(), sliceMs) == 0U) break;
    }
    return out;
}

std::string readReplyObjectPath(const DbusApi& api, DBusMessage* reply) {
    if (reply == nullptr) return {};
    DBusIterBuf iter{};
    if (api.msgIterInit(reply, &iter) == 0U) return {};
    if (api.msgIterGetArgType(&iter) != DBUS_TYPE_OBJECT_PATH_CODE) return {};
    const char* const path = dbusReadString(api, iter);
    return path != nullptr ? std::string(path) : std::string();
}

} // namespace

std::string detectConnectedDrmRenderNode() {
    std::error_code ec;
    const std::filesystem::path drmDir("/sys/class/drm");
    if (!std::filesystem::exists(drmDir, ec)) return {};
    for (const auto& entry : std::filesystem::directory_iterator(drmDir, ec)) {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("card") || name.find('-') == std::string::npos) continue;
        std::ifstream statusFile(entry.path() / "status");
        std::string status;
        if (!std::getline(statusFile, status) || status != "connected") continue;

        const size_t dash = name.find('-');
        const std::string cardName = name.substr(0, dash);
        const std::filesystem::path cardDevice =
            std::filesystem::canonical(drmDir / cardName / "device", ec);
        if (ec) continue;
        // Find sibling renderD* node pointing to the same PCI device.
        for (const auto& node : std::filesystem::directory_iterator(drmDir, ec)) {
            const std::string n = node.path().filename().string();
            if (!n.starts_with("renderD")) continue;
            const std::filesystem::path nodeDevice =
                std::filesystem::canonical(node.path() / "device", ec);
            if (!ec && nodeDevice == cardDevice) return "/dev/dri/" + n;
        }
    }
    return {};
}

struct PortalPipeWireCapture::Impl {
    PipeWireApi pw;
    DbusPrivateConnection bus;
    std::string sessionHandle;
    int pipeWireFd = -1;

    PwThreadLoop* loop = nullptr;
    PwContext* context = nullptr;
    PwCore* core = nullptr;
    PwStream* stream = nullptr;
    SpaHookBuf streamListener{};
    PwStreamEvents events{};

    CaptureCallbacks callbacks;
    ParsedVideoFormat format;
    bool preferDmaBuf = true;
    std::shared_ptr<PwBufferReturner> returner;
    std::atomic<uint64_t> sequence{0};
    std::atomic<bool> stopping{false};
    std::thread monitorThread;

    struct CachedMemFdMap {
        PwBuffer* buf = nullptr;
        void* addr = nullptr;
        size_t size = 0U;
    };
    std::array<CachedMemFdMap, 16> cachedMemFds{};

    void cacheMemFdOnLoop(PwBuffer* buf) noexcept {
        if (buf == nullptr || buf->buffer == nullptr || buf->buffer->nDatas == 0U ||
            buf->buffer->datas == nullptr) {
            return;
        }
        const SpaData& d0 = buf->buffer->datas[0];
        if (d0.type != SPA_DATA_MEMFD || d0.data != nullptr || d0.fd < 0 || d0.maxsize == 0U) {
            return;
        }
        for (CachedMemFdMap& entry : cachedMemFds) {
            if (entry.buf == buf) return;
        }
        void* const mapped = ::mmap(nullptr, d0.maxsize, PROT_READ, MAP_SHARED,
                                    static_cast<int>(d0.fd), static_cast<off_t>(d0.mapoffset));
        if (mapped == MAP_FAILED) return;
        for (CachedMemFdMap& entry : cachedMemFds) {
            if (entry.buf == nullptr) {
                entry.buf = buf;
                entry.addr = mapped;
                entry.size = d0.maxsize;
                return;
            }
        }
        static_cast<void>(::munmap(mapped, d0.maxsize));
    }

    void unmapMemFdOnLoop(PwBuffer* buf) noexcept {
        for (CachedMemFdMap& entry : cachedMemFds) {
            if (entry.buf == buf) {
                if (entry.addr != nullptr && entry.size > 0U) {
                    static_cast<void>(::munmap(entry.addr, entry.size));
                }
                entry = {};
            }
        }
    }

    void unmapAllCachedMemFds() noexcept {
        for (CachedMemFdMap& entry : cachedMemFds) {
            if (entry.addr != nullptr && entry.size > 0U) {
                static_cast<void>(::munmap(entry.addr, entry.size));
            }
            entry = {};
        }
    }

    const CachedMemFdMap* findCachedMemFdOnLoop(PwBuffer* buf) const noexcept {
        for (const CachedMemFdMap& entry : cachedMemFds) {
            if (entry.buf == buf && entry.addr != nullptr) return &entry;
        }
        return nullptr;
    }

    static void onAddBuffer(void* data, PwBuffer* buf) {
        auto* const self = static_cast<Impl*>(data);
        if (self == nullptr || buf == nullptr) return;
        if (self->returner) {
            self->returner->loopThreadId.store(std::this_thread::get_id(),
                                               std::memory_order_release);
        }
        self->cacheMemFdOnLoop(buf);
    }

    static void onStateChanged(void* data, int /*oldState*/, int state, const char* /*err*/) {
        auto* const self = static_cast<Impl*>(data);
        if (self == nullptr || self->stopping.load(std::memory_order_acquire)) return;
        if (self->returner) {
            self->returner->loopThreadId.store(std::this_thread::get_id(),
                                               std::memory_order_release);
        }
        if (state == PW_STREAM_STATE_PAUSED) {
            if (self->callbacks.onBlocked) self->callbacks.onBlocked(true);
        } else if (state == PW_STREAM_STATE_STREAMING) {
            if (self->callbacks.onBlocked) self->callbacks.onBlocked(false);
        } else if (state == PW_STREAM_STATE_ERROR) {
            if (self->callbacks.onFailed) self->callbacks.onFailed(-5);
        }
    }

    static void onRemoveBuffer(void* data, PwBuffer* buf) {
        auto* const self = static_cast<Impl*>(data);
        if (self != nullptr && buf != nullptr) {
            self->unmapMemFdOnLoop(buf);
            if (self->returner) {
                self->returner->loopThreadId.store(std::this_thread::get_id(),
                                                   std::memory_order_release);
                self->returner->markRemovedOnLoop(buf);
            }
        }
    }

    static void onParamChanged(void* data, uint32_t id, const SpaPod* param) {
        auto* const self = static_cast<Impl*>(data);
        if (self == nullptr || param == nullptr || id != SPA_PARAM_FORMAT) return;
        if (self->returner) {
            self->returner->loopThreadId.store(std::this_thread::get_id(),
                                               std::memory_order_release);
        }
        const ParsedVideoFormat next = parseSpaVideoFormat(param);

        // PipeWire DMA-BUF modifier fixation protocol: when SPA_FORMAT_VIDEO_MODIFIER
        // carries DONT_FIXATE or a CHOICE list, pick a concrete modifier and re-update
        // SPA_PARAM_ENUM_FORMAT without DONT_FIXATE before advertising SPA_PARAM_BUFFERS.
        if (next.modifierNeedsFixation && self->preferDmaBuf) {
            const uint64_t chosen = chooseFixatedModifier(next.offeredModifiers);
            constexpr std::array<uint32_t, 6> FALLBACK_FORMATS = {
                SPA_VIDEO_FORMAT_BGRX, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBX,
                SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_XRGB_210LE,
            };
            const uint32_t w = next.width > 0 ? next.width : 1920U;
            const uint32_t h = next.height > 0 ? next.height : 1080U;

            PodWriter fixatedPod;
            const size_t o1 = fixatedPod.beginObject(SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUM_FORMAT);
            fixatedPod.addPropId(SPA_FORMAT_MEDIA_TYPE, SPA_MEDIA_TYPE_VIDEO);
            fixatedPod.addPropId(SPA_FORMAT_MEDIA_SUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
            fixatedPod.addPropId(SPA_FORMAT_VIDEO_FORMAT, next.spaFormat);
            fixatedPod.addPropLong(SPA_FORMAT_VIDEO_MODIFIER, chosen);
            fixatedPod.addPropChoiceRect(SPA_FORMAT_VIDEO_SIZE, w, h, 1, 1, 8192, 8192);
            fixatedPod.addPropChoiceFraction(SPA_FORMAT_VIDEO_FRAMERATE, next.fpsNum, next.fpsDen,
                                             0, 1, 240, 1);
            fixatedPod.endObject(o1);

            PodWriter shmPod;
            const size_t o2 = shmPod.beginObject(SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUM_FORMAT);
            shmPod.addPropId(SPA_FORMAT_MEDIA_TYPE, SPA_MEDIA_TYPE_VIDEO);
            shmPod.addPropId(SPA_FORMAT_MEDIA_SUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
            shmPod.addPropChoiceIds(SPA_FORMAT_VIDEO_FORMAT, FALLBACK_FORMATS);
            shmPod.addPropChoiceRect(SPA_FORMAT_VIDEO_SIZE, w, h, 1, 1, 8192, 8192);
            shmPod.addPropChoiceFraction(SPA_FORMAT_VIDEO_FRAMERATE, next.fpsNum, next.fpsDen, 0, 1,
                                         240, 1);
            shmPod.endObject(o2);

            if (chosen != DRM_MODIFIER_INVALID) {
                const SpaPod* params[2] = {fixatedPod.pod(), shmPod.pod()};
                self->pw.streamUpdateParams(self->stream, params, 2);
            } else {
                const SpaPod* params[1] = {shmPod.pod()};
                self->pw.streamUpdateParams(self->stream, params, 1);
            }
            return;
        }

        const bool sizeChanged = self->format.width != 0 && (next.width != self->format.width ||
                                                             next.height != self->format.height);
        self->format = next;

        // Advertise buffer support for DMA-BUF (zero-copy when encoder supports
        // it and a modifier was negotiated), MemFd, and MemPtr.
        PodWriter bufPod;
        const size_t obj = bufPod.beginObject(SPA_TYPE_OBJECT_PARAM_BUFFERS, SPA_PARAM_BUFFERS);
        bufPod.addPropChoiceIntRange(SPA_PARAM_BUFFERS_BUFFERS, 4, 2, 8);
        const bool allowDmaBuf = self->preferDmaBuf && next.hasModifier;
        const uint32_t dataTypes = (allowDmaBuf ? (1U << SPA_DATA_DMABUF) : 0U) |
                                   (1U << SPA_DATA_MEMFD) | (1U << SPA_DATA_MEMPTR);
        bufPod.addPropChoiceFlags(SPA_PARAM_BUFFERS_DATATYPE, satellite::bits::asInt32(dataTypes));
        bufPod.endObject(obj);
        const SpaPod* params[1] = {bufPod.pod()};
        self->pw.streamUpdateParams(self->stream, params, 1);

        if (sizeChanged && self->callbacks.onModeChanged) self->callbacks.onModeChanged();
    }

    static void onProcess(void* data) {
        auto* const self = static_cast<Impl*>(data);
        if (self == nullptr || self->stopping.load(std::memory_order_acquire)) return;
        if (self->returner) {
            self->returner->loopThreadId.store(std::this_thread::get_id(),
                                               std::memory_order_release);
            self->returner->drainOnLoop();
        }
        // Drain any backlog of queued PipeWire buffers and keep only the newest
        // frame so a momentary encoder stall never creates multi-frame queue lag.
        PwBuffer* pwBuf = nullptr;
        for (;;) {
            PwBuffer* nextBuf = self->pw.streamDequeueBuffer(self->stream);
            if (nextBuf == nullptr) break;
            if (pwBuf != nullptr) { self->pw.streamQueueBuffer(self->stream, pwBuf); }
            pwBuf = nextBuf;
        }
        if (pwBuf == nullptr) return;

        bool transferredDmaBufHold = false;
        if (pwBuf->buffer != nullptr && pwBuf->buffer->nDatas > 0 &&
            pwBuf->buffer->datas != nullptr && self->format.width > 0 && self->format.height > 0 &&
            self->callbacks.onFrame) {
            SpaBuffer* const sb = pwBuf->buffer;
            const SpaData& d0 = sb->datas[0];
            CapturedFrame frame;
            frame.width = self->format.width;
            frame.height = self->format.height;
            frame.drmFormat = self->format.drmFormat;
            frame.drmModifier =
                self->format.hasModifier ? self->format.modifier : DRM_MODIFIER_LINEAR;
            frame.capturedAt = std::chrono::steady_clock::now();
            frame.sequence = self->sequence.fetch_add(1, std::memory_order_relaxed) + 1;

            if (d0.type == SPA_DATA_DMABUF && d0.fd >= 0) {
                // Fence synchronization is performed exclusively by the encoder
                // immediately before GPU import so the PipeWire loop thread never blocks.
                frame.isDmaBuf = true;
                frame.numPlanes = std::min<uint32_t>(sb->nDatas, 4U);
                for (uint32_t i = 0; i < frame.numPlanes; i++) {
                    frame.dmaBufFd[i] = static_cast<int>(sb->datas[i].fd);
                    if (sb->datas[i].chunk != nullptr) {
                        frame.planeOffset[i] = sb->datas[i].chunk->offset;
                        frame.planeStride[i] =
                            sb->datas[i].chunk->stride > 0
                                ? static_cast<uint32_t>(sb->datas[i].chunk->stride)
                                : frame.width * 4U;
                    }
                }
                // Keep pwBuf dequeued until GPU import/encode completes using a
                // zero-allocation lock-free return hook.
                if (self->returner) {
                    frame.bufferReturnFn = &PwBufferReturner::returnBufferCallback;
                    frame.bufferReturnCtx = self->returner.get();
                    frame.bufferReturnToken = pwBuf;
                    transferredDmaBufHold = true;
                }
                self->callbacks.onFrame(frame);
            } else if (d0.type == SPA_DATA_MEMFD && d0.fd >= 0 && d0.chunk != nullptr &&
                       d0.chunk->size > 0) {
                if (d0.data != nullptr) {
                    frame.data = static_cast<const uint8_t*>(d0.data) + d0.chunk->offset;
                    frame.dataSize = d0.chunk->size;
                    frame.stride = d0.chunk->stride > 0 ? static_cast<uint32_t>(d0.chunk->stride)
                                                        : frame.width * 4U;
                    self->callbacks.onFrame(frame);
                } else if (const CachedMemFdMap* cached = self->findCachedMemFdOnLoop(pwBuf)) {
                    if (d0.chunk->offset + d0.chunk->size <= cached->size) {
                        frame.data = static_cast<const uint8_t*>(cached->addr) + d0.chunk->offset;
                        frame.dataSize = d0.chunk->size;
                        frame.stride = d0.chunk->stride > 0
                                           ? static_cast<uint32_t>(d0.chunk->stride)
                                           : frame.width * 4U;
                        self->callbacks.onFrame(frame);
                    }
                } else if (d0.maxsize > 0) {
                    self->cacheMemFdOnLoop(pwBuf);
                    if (const CachedMemFdMap* newlyCached = self->findCachedMemFdOnLoop(pwBuf)) {
                        if (d0.chunk->offset + d0.chunk->size <= newlyCached->size) {
                            frame.data =
                                static_cast<const uint8_t*>(newlyCached->addr) + d0.chunk->offset;
                            frame.dataSize = d0.chunk->size;
                            frame.stride = d0.chunk->stride > 0
                                               ? static_cast<uint32_t>(d0.chunk->stride)
                                               : frame.width * 4U;
                            self->callbacks.onFrame(frame);
                        }
                    }
                }
            } else if (d0.type == SPA_DATA_MEMPTR && d0.data != nullptr && d0.chunk != nullptr &&
                       d0.chunk->size > 0) {
                frame.data = static_cast<const uint8_t*>(d0.data) + d0.chunk->offset;
                frame.dataSize = d0.chunk->size;
                frame.stride = d0.chunk->stride > 0 ? static_cast<uint32_t>(d0.chunk->stride)
                                                    : frame.width * 4U;
                self->callbacks.onFrame(frame);
            }
        }
        if (!transferredDmaBufHold) { self->pw.streamQueueBuffer(self->stream, pwBuf); }
    }
};

PortalPipeWireCapture::PortalPipeWireCapture(LoadTokenFn loadToken, SaveTokenFn saveToken)
    : loadToken_(std::move(loadToken)), saveToken_(std::move(saveToken)) {}

PortalPipeWireCapture::~PortalPipeWireCapture() { PortalPipeWireCapture::stop(); }

PortalProbeResult PortalPipeWireCapture::probe() const {
    PortalProbeResult out;
    {
        const std::lock_guard<std::mutex> lock(cacheMtx_);
        out.cachedWidth = cachedWidth_;
        out.cachedHeight = cachedHeight_;
        out.cachedRefreshHz = cachedRefreshHz_;
    }

    PipeWireApi pw;
    out.pipeWireAvailable = pw.load();

    DbusPrivateConnection bus;
    if (bus.connect(DBUS_BUS_SESSION_TYPE) && bus.nameHasOwner(PORTAL_DEST)) {
        const std::optional<uint32_t> sourceTypes = bus.getUint32Property(
            PORTAL_DEST, PORTAL_PATH, PORTAL_SCREENCAST_IFACE, "AvailableSourceTypes");
        out.portalAvailable =
            sourceTypes.has_value() && (*sourceTypes & PORTAL_SOURCE_MONITOR) != 0U;
    }
    return out;
}

PortalPipeWireCapture::PortalSessionInfo
PortalPipeWireCapture::openPortalSession(const std::string& savedToken, bool interactive,
                                         DbusPrivateConnection& bus) {
    PortalSessionInfo out;
    if (!bus.connect(DBUS_BUS_SESSION_TYPE)) {
        out.reason = PictureReason::GraphicsFailed;
        out.detail = "D-Bus session bus is unavailable.";
        return out;
    }
    const DbusApi& api = bus.api();
    const std::string sender = bus.sanitizedSenderName();
    if (sender.empty()) {
        out.reason = PictureReason::GraphicsFailed;
        out.detail = "Could not identify D-Bus sender.";
        return out;
    }

    bus.addMatch("type='signal',interface='org.freedesktop.portal.Request',member='Response'");
    bus.addMatch("type='signal',interface='org.freedesktop.portal.Session',member='Closed'");
    bus.addMatch("type='signal',interface='org.freedesktop.ScreenSaver',member='ActiveChanged'");
    bus.addMatch("type='signal',interface='org.gnome.ScreenSaver',member='ActiveChanged'");

    // 1. CreateSession
    const std::string createToken = makeRandomToken("sat_create");
    const std::string sessionToken = makeRandomToken("sat_sess");
    std::string expectedPath =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + createToken;
    {
        const DbusMessageHandle req(&api,
                                    api.msgNewMethodCall(PORTAL_DEST, PORTAL_PATH,
                                                         PORTAL_SCREENCAST_IFACE, "CreateSession"));
        if (!req) return out;
        DBusIterBuf iter{};
        DBusIterBuf dict{};
        api.msgIterInitAppend(req.get(), &iter);
        api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict);
        dbusAppendDictString(api, dict, "handle_token", createToken.c_str());
        dbusAppendDictString(api, dict, "session_handle_token", sessionToken.c_str());
        api.msgIterCloseContainer(&iter, &dict);
        const DbusMessageHandle reply = bus.call(req.get(), 5000);
        if (!reply) {
            out.detail = "xdg-desktop-portal CreateSession failed.";
            return out;
        }
        const std::string replyPath = readReplyObjectPath(api, reply.get());
        if (!replyPath.empty()) expectedPath = replyPath;
    }
    const PortalResponse created = waitPortalResponse(bus, expectedPath, 5000);
    if (!created.received || created.responseCode != 0U || created.sessionHandle.empty()) {
        out.detail = "xdg-desktop-portal CreateSession was rejected.";
        out.code = static_cast<int64_t>(created.responseCode);
        return out;
    }
    out.sessionHandle = created.sessionHandle;

    // 2. SelectSources (MONITOR, EMBEDDED cursor, persist_mode = 2, optional restore_token)
    const std::string selectToken = makeRandomToken("sat_select");
    expectedPath = "/org/freedesktop/portal/desktop/request/" + sender + "/" + selectToken;
    {
        const DbusMessageHandle req(&api,
                                    api.msgNewMethodCall(PORTAL_DEST, PORTAL_PATH,
                                                         PORTAL_SCREENCAST_IFACE, "SelectSources"));
        if (!req) {
            closePortalSession(bus, out.sessionHandle);
            return out;
        }
        DBusIterBuf iter{};
        DBusIterBuf dict{};
        api.msgIterInitAppend(req.get(), &iter);
        dbusAppendString(api, iter, DBUS_TYPE_OBJECT_PATH_CODE, out.sessionHandle.c_str());
        api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict);
        dbusAppendDictString(api, dict, "handle_token", selectToken.c_str());
        dbusAppendDictUint32(api, dict, "types", PORTAL_SOURCE_MONITOR);
        dbusAppendDictBool(api, dict, "multiple", false);
        dbusAppendDictUint32(api, dict, "cursor_mode", PORTAL_CURSOR_EMBEDDED);
        dbusAppendDictUint32(api, dict, "persist_mode", PORTAL_PERSIST_UNTIL_REVOKED);
        if (!savedToken.empty()) {
            dbusAppendDictString(api, dict, "restore_token", savedToken.c_str());
        }
        api.msgIterCloseContainer(&iter, &dict);
        const DbusMessageHandle reply = bus.call(req.get(), 5000);
        if (!reply) {
            closePortalSession(bus, out.sessionHandle);
            out.detail = "xdg-desktop-portal SelectSources failed.";
            return out;
        }
        const std::string replyPath = readReplyObjectPath(api, reply.get());
        if (!replyPath.empty()) expectedPath = replyPath;
    }
    const PortalResponse selected = waitPortalResponse(bus, expectedPath, 5000);
    if (!selected.received || selected.responseCode != 0U) {
        closePortalSession(bus, out.sessionHandle);
        out.detail = "xdg-desktop-portal SelectSources was declined.";
        out.code = static_cast<int64_t>(selected.responseCode);
        return out;
    }

    // 3. Start (wait longer when interactive picker is open on the PC)
    const std::string startToken = makeRandomToken("sat_start");
    expectedPath = "/org/freedesktop/portal/desktop/request/" + sender + "/" + startToken;
    {
        const DbusMessageHandle req(
            &api, api.msgNewMethodCall(PORTAL_DEST, PORTAL_PATH, PORTAL_SCREENCAST_IFACE, "Start"));
        if (!req) {
            closePortalSession(bus, out.sessionHandle);
            return out;
        }
        DBusIterBuf iter{};
        DBusIterBuf dict{};
        api.msgIterInitAppend(req.get(), &iter);
        dbusAppendString(api, iter, DBUS_TYPE_OBJECT_PATH_CODE, out.sessionHandle.c_str());
        dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, "");
        api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict);
        dbusAppendDictString(api, dict, "handle_token", startToken.c_str());
        api.msgIterCloseContainer(&iter, &dict);
        const DbusMessageHandle reply = bus.call(req.get(), 5000);
        if (!reply) {
            closePortalSession(bus, out.sessionHandle);
            out.detail = "xdg-desktop-portal Start failed.";
            return out;
        }
        const std::string replyPath = readReplyObjectPath(api, reply.get());
        if (!replyPath.empty()) expectedPath = replyPath;
    }
    const PortalResponse started =
        waitPortalResponse(bus, expectedPath, interactive ? 120000 : 10000);
    if (!started.received || started.responseCode != 0U || started.nodeId == 0U) {
        closePortalSession(bus, out.sessionHandle);
        out.reason = PictureReason::NotPermitted;
        out.detail = "Wayland ScreenCast permission was cancelled or revoked.";
        out.code = static_cast<int64_t>(started.responseCode);
        return out;
    }
    out.restoreToken = started.restoreToken;
    out.nodeId = started.nodeId;
    out.width = started.width;
    out.height = started.height;

    // Persist refreshed restore_token immediately (portals rotate tokens on Start).
    if (!out.restoreToken.empty() && saveToken_) saveToken_(out.restoreToken);
    if (out.width > 0 && out.height > 0) {
        const std::lock_guard<std::mutex> lock(cacheMtx_);
        cachedWidth_ = out.width;
        cachedHeight_ = out.height;
    }

    // 4. OpenPipeWireRemote (only needed when starting actual capture)
    if (!interactive) {
        const DbusMessageHandle req(&api, api.msgNewMethodCall(PORTAL_DEST, PORTAL_PATH,
                                                               PORTAL_SCREENCAST_IFACE,
                                                               "OpenPipeWireRemote"));
        if (!req) {
            closePortalSession(bus, out.sessionHandle);
            return out;
        }
        DBusIterBuf iter{};
        DBusIterBuf dict{};
        api.msgIterInitAppend(req.get(), &iter);
        dbusAppendString(api, iter, DBUS_TYPE_OBJECT_PATH_CODE, out.sessionHandle.c_str());
        api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict);
        api.msgIterCloseContainer(&iter, &dict);
        const DbusMessageHandle reply = bus.call(req.get(), 5000);
        if (!reply) {
            closePortalSession(bus, out.sessionHandle);
            out.detail = "OpenPipeWireRemote failed.";
            return out;
        }
        DBusIterBuf riter{};
        if (api.msgIterInit(reply.get(), &riter) != 0U &&
            api.msgIterGetArgType(&riter) == DBUS_TYPE_UNIX_FD_CODE) {
            int fd = -1;
            api.msgIterGetBasic(&riter, &fd);
            out.pipeWireFd = fd;
        }
        if (out.pipeWireFd < 0) {
            closePortalSession(bus, out.sessionHandle);
            out.detail = "OpenPipeWireRemote returned no file descriptor.";
            return out;
        }
    }

    out.ok = true;
    out.reason = PictureReason::None;
    return out;
}

void PortalPipeWireCapture::closePortalSession(DbusPrivateConnection& bus,
                                               const std::string& sessionHandle) {
    if (!bus.connected() || sessionHandle.empty()) return;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(&api, api.msgNewMethodCall(PORTAL_DEST, sessionHandle.c_str(),
                                                           PORTAL_SESSION_IFACE, "Close"));
    if (req) {
        const DbusMessageHandle ignored = bus.call(req.get(), 1000);
        if (!ignored) return;
    }
}

PortalConsentResult PortalPipeWireCapture::requestInteractiveConsent() {
    PortalConsentResult out;
    DbusPrivateConnection bus;
    const std::string saved = loadToken_ ? loadToken_() : std::string();
    const PortalSessionInfo info = openPortalSession(saved, /*interactive=*/true, bus);
    if (!info.sessionHandle.empty()) closePortalSession(bus, info.sessionHandle);
    if (!info.ok) {
        out.granted = false;
        out.reason = info.reason;
        out.detail = info.detail;
        out.code = info.code;
        return out;
    }
    out.granted = true;
    out.reason = PictureReason::None;
    out.restoreToken = info.restoreToken;
    out.width = info.width;
    out.height = info.height;
    out.refreshHz = 60;
    return out;
}

void PortalPipeWireCapture::runSessionMonitor() {
    if (!impl_) return;
    const DbusApi& api = impl_->bus.api();
    while (!impl_->stopping.load(std::memory_order_acquire) && impl_->bus.connected()) {
        if (api.connReadWrite(impl_->bus.raw(), 200) == 0U) break;
        while (DBusMessage* const raw = api.connPopMessage(impl_->bus.raw())) {
            const DbusMessageHandle msg(&api, raw);
            if (api.msgIsSignal(msg.get(), PORTAL_SESSION_IFACE, "Closed") != 0U) {
                const char* const path = api.msgGetPath(msg.get());
                if (path != nullptr && impl_->sessionHandle == path) {
                    if (impl_->callbacks.onBlocked) impl_->callbacks.onBlocked(true);
                    return;
                }
            }
            const bool ssSignal =
                api.msgIsSignal(msg.get(), "org.freedesktop.ScreenSaver", "ActiveChanged") != 0U ||
                api.msgIsSignal(msg.get(), "org.gnome.ScreenSaver", "ActiveChanged") != 0U;
            if (ssSignal) {
                DBusIterBuf iter{};
                if (api.msgIterInit(msg.get(), &iter) != 0U &&
                    api.msgIterGetArgType(&iter) == DBUS_TYPE_BOOLEAN_CODE) {
                    uint32_t locked = 0;
                    api.msgIterGetBasic(&iter, &locked);
                    if (impl_->callbacks.onBlocked) impl_->callbacks.onBlocked(locked != 0U);
                }
            }
        }
    }
}

PictureStartResult PortalPipeWireCapture::start(const CaptureCallbacks& callbacks) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Capture;

    const std::string savedToken = loadToken_ ? loadToken_() : std::string();
    if (savedToken.empty()) {
        res.started = false;
        res.reason = PictureReason::NotPermitted;
        res.detail = "Satellite needs permission to capture this PC's screen.";
        return res;
    }

    auto state = std::make_unique<Impl>();
    if (!state->pw.load()) {
        res.started = false;
        res.reason = PictureReason::GraphicsFailed;
        res.detail = "libpipewire-0.3.so.0 could not be loaded.";
        return res;
    }
    state->callbacks = callbacks;
    state->preferDmaBuf = preferDmaBuf_;

    const PortalSessionInfo info = openPortalSession(savedToken, /*interactive=*/false, state->bus);
    if (!info.ok) {
        if (info.reason == PictureReason::NotPermitted && saveToken_) {
            // Clear stale/revoked restore token so UI prompts Choose screen cleanly.
            saveToken_("");
        }
        res.started = false;
        res.reason = info.reason;
        res.detail = info.detail;
        res.code = info.code;
        return res;
    }

    state->sessionHandle = info.sessionHandle;
    state->pipeWireFd = info.pipeWireFd;
    state->format.width = info.width;
    state->format.height = info.height;

    ensurePipeWireInitialized(state->pw.init);
    state->loop = state->pw.threadLoopNew("satellite-pw-video", nullptr);
    if (state->loop == nullptr) {
        ::close(state->pipeWireFd);
        closePortalSession(state->bus, state->sessionHandle);
        res.detail = "Failed to create PipeWire thread loop.";
        return res;
    }
    state->context = state->pw.contextNew(state->pw.threadLoopGetLoop(state->loop), nullptr, 0);
    if (state->context == nullptr) {
        state->pw.threadLoopDestroy(state->loop);
        ::close(state->pipeWireFd);
        closePortalSession(state->bus, state->sessionHandle);
        res.detail = "Failed to create PipeWire context.";
        return res;
    }
    const int dupFd = ::fcntl(state->pipeWireFd, F_DUPFD_CLOEXEC, 0);
    state->core = state->pw.contextConnectFd(state->context, dupFd, nullptr, 0);
    if (state->core == nullptr) {
        if (dupFd >= 0) ::close(dupFd);
        state->pw.contextDestroy(state->context);
        state->pw.threadLoopDestroy(state->loop);
        ::close(state->pipeWireFd);
        closePortalSession(state->bus, state->sessionHandle);
        res.detail = "Failed to connect to PipeWire remote fd.";
        return res;
    }

    PwProperties* const props = state->pw.propertiesNew("media.type", "Video", "media.category",
                                                        "Capture", "media.role", "Screen", nullptr);
    state->stream = state->pw.streamNew(state->core, "Satellite Screen", props);
    if (state->stream == nullptr) {
        state->pw.coreDisconnect(state->core);
        state->pw.contextDestroy(state->context);
        state->pw.threadLoopDestroy(state->loop);
        ::close(state->pipeWireFd);
        closePortalSession(state->bus, state->sessionHandle);
        res.detail = "Failed to create PipeWire video stream.";
        return res;
    }

    state->returner = std::make_shared<PwBufferReturner>();
    state->returner->pw = &state->pw;
    state->returner->loop = state->pw.threadLoopGetLoop(state->loop);
    state->returner->stream = state->stream;

    state->events.stateChanged = &Impl::onStateChanged;
    state->events.paramChanged = &Impl::onParamChanged;
    state->events.addBuffer = &Impl::onAddBuffer;
    state->events.removeBuffer = &Impl::onRemoveBuffer;
    state->events.process = &Impl::onProcess;
    state->pw.streamAddListener(state->stream, &state->streamListener, &state->events, state.get());

    // Build two EnumFormat pods: DMA-BUF modifier-capable first, then plain MemFd/MemPtr fallback.
    constexpr std::array<uint32_t, 6> FORMATS = {
        SPA_VIDEO_FORMAT_BGRX, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBX,
        SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_XRGB_210LE,
    };
    constexpr std::array<uint64_t, 2> MODIFIERS = {DRM_MODIFIER_LINEAR, DRM_MODIFIER_INVALID};

    PodWriter dmabufPod;
    const size_t o1 = dmabufPod.beginObject(SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUM_FORMAT);
    dmabufPod.addPropId(SPA_FORMAT_MEDIA_TYPE, SPA_MEDIA_TYPE_VIDEO);
    dmabufPod.addPropId(SPA_FORMAT_MEDIA_SUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
    dmabufPod.addPropChoiceIds(SPA_FORMAT_VIDEO_FORMAT, FORMATS);
    dmabufPod.addPropChoiceModifiers(SPA_FORMAT_VIDEO_MODIFIER, MODIFIERS);
    dmabufPod.addPropChoiceRect(SPA_FORMAT_VIDEO_SIZE, 1920, 1080, 1, 1, 8192, 8192);
    dmabufPod.addPropChoiceFraction(SPA_FORMAT_VIDEO_FRAMERATE, 60, 1, 0, 1, 240, 1);
    dmabufPod.endObject(o1);

    PodWriter shmPod;
    const size_t o2 = shmPod.beginObject(SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUM_FORMAT);
    shmPod.addPropId(SPA_FORMAT_MEDIA_TYPE, SPA_MEDIA_TYPE_VIDEO);
    shmPod.addPropId(SPA_FORMAT_MEDIA_SUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
    shmPod.addPropChoiceIds(SPA_FORMAT_VIDEO_FORMAT, FORMATS);
    shmPod.addPropChoiceRect(SPA_FORMAT_VIDEO_SIZE, 1920, 1080, 1, 1, 8192, 8192);
    shmPod.addPropChoiceFraction(SPA_FORMAT_VIDEO_FRAMERATE, 60, 1, 0, 1, 240, 1);
    shmPod.endObject(o2);

    const SpaPod* params[2] = {dmabufPod.pod(), shmPod.pod()};
    const uint32_t paramCount = preferDmaBuf_ ? 2U : 1U;
    const SpaPod** const paramPtr = preferDmaBuf_ ? params : &params[1];
    const int rc = state->pw.streamConnect(state->stream, PW_DIRECTION_INPUT, info.nodeId,
                                           PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                                           paramPtr, paramCount);
    if (rc < 0 || state->pw.threadLoopStart(state->loop) < 0) {
        state->pw.streamDestroy(state->stream);
        state->pw.coreDisconnect(state->core);
        state->pw.contextDestroy(state->context);
        state->pw.threadLoopDestroy(state->loop);
        ::close(state->pipeWireFd);
        closePortalSession(state->bus, state->sessionHandle);
        res.detail = "Failed to connect PipeWire video stream.";
        res.code = rc;
        return res;
    }

    impl_ = std::move(state);
    impl_->monitorThread = std::thread([this] { runSessionMonitor(); });

    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

PictureStartResult PortalPipeWireCapture::startWithDirectNode(uint32_t nodeId, uint32_t hintWidth,
                                                              uint32_t hintHeight,
                                                              const CaptureCallbacks& callbacks) {
    stop();
    PictureStartResult res;
    res.stage = PictureStage::Capture;
    if (nodeId == 0U) {
        res.detail = "Invalid direct PipeWire node ID (0).";
        return res;
    }

    // Load libpipewire at runtime and attach directly to a compositor-supplied
    // virtual display PipeWire node ID (KWin ScreenCast2 / Mutter ScreenCast).
    auto state = std::make_unique<Impl>();
    if (!state->pw.load()) {
        res.detail = "libpipewire-0.3.so.0 could not be loaded.";
        return res;
    }
    state->callbacks = callbacks;
    state->preferDmaBuf = preferDmaBuf_;
    state->format.width = hintWidth;
    state->format.height = hintHeight;

    // Create an isolated PipeWire thread loop, context, and default daemon connection.
    ensurePipeWireInitialized(state->pw.init);
    state->loop = state->pw.threadLoopNew("satellite-pw-vdisplay", nullptr);
    if (state->loop == nullptr) {
        res.detail = "Failed to create PipeWire thread loop.";
        return res;
    }
    state->context = state->pw.contextNew(state->pw.threadLoopGetLoop(state->loop), nullptr, 0);
    if (state->context == nullptr) {
        state->pw.threadLoopDestroy(state->loop);
        res.detail = "Failed to create PipeWire context.";
        return res;
    }
    state->core = state->pw.contextConnect(state->context, nullptr, 0);
    if (state->core == nullptr) {
        state->pw.contextDestroy(state->context);
        state->pw.threadLoopDestroy(state->loop);
        res.detail = "Failed to connect to PipeWire daemon for virtual display node.";
        return res;
    }

    // Create the PipeWire video capture stream and bind the shared buffer returner
    // used by encodeThread_ to hand DMA-BUF frames back once encoding completes.
    PwProperties* const props = state->pw.propertiesNew("media.type", "Video", "media.category",
                                                        "Capture", "media.role", "Screen", nullptr);
    state->stream = state->pw.streamNew(state->core, "Satellite Virtual Display", props);
    if (state->stream == nullptr) {
        state->pw.coreDisconnect(state->core);
        state->pw.contextDestroy(state->context);
        state->pw.threadLoopDestroy(state->loop);
        res.detail = "Failed to create PipeWire virtual display stream.";
        return res;
    }

    state->returner = std::make_shared<PwBufferReturner>();
    state->returner->pw = &state->pw;
    state->returner->loop = state->pw.threadLoopGetLoop(state->loop);
    state->returner->stream = state->stream;

    state->events.stateChanged = &Impl::onStateChanged;
    state->events.paramChanged = &Impl::onParamChanged;
    state->events.addBuffer = &Impl::onAddBuffer;
    state->events.removeBuffer = &Impl::onRemoveBuffer;
    state->events.process = &Impl::onProcess;
    state->pw.streamAddListener(state->stream, &state->streamListener, &state->events, state.get());

    // Advertise SDR (BGRX/NV12) and HDR10 (P010/XRGB2101010) formats, preferring
    // DMA-BUF with linear/implicit modifiers before falling back to MemFd/SHM.
    constexpr std::array<uint32_t, 7> FORMATS = {
        SPA_VIDEO_FORMAT_BGRX,       SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBX,
        SPA_VIDEO_FORMAT_RGBA,       SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_P010_LE,
        SPA_VIDEO_FORMAT_XRGB_210LE,
    };
    constexpr std::array<uint64_t, 2> MODIFIERS = {DRM_MODIFIER_LINEAR, DRM_MODIFIER_INVALID};

    PodWriter dmabufPod;
    const size_t o1 = dmabufPod.beginObject(SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUM_FORMAT);
    dmabufPod.addPropId(SPA_FORMAT_MEDIA_TYPE, SPA_MEDIA_TYPE_VIDEO);
    dmabufPod.addPropId(SPA_FORMAT_MEDIA_SUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
    dmabufPod.addPropChoiceIds(SPA_FORMAT_VIDEO_FORMAT, FORMATS);
    dmabufPod.addPropChoiceModifiers(SPA_FORMAT_VIDEO_MODIFIER, MODIFIERS);
    dmabufPod.addPropChoiceRect(SPA_FORMAT_VIDEO_SIZE, hintWidth > 0 ? hintWidth : 1920,
                                hintHeight > 0 ? hintHeight : 1080, 1, 1, 8192, 8192);
    dmabufPod.addPropChoiceFraction(SPA_FORMAT_VIDEO_FRAMERATE, 60, 1, 0, 1, 500, 1);
    dmabufPod.endObject(o1);

    PodWriter shmPod;
    const size_t o2 = shmPod.beginObject(SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUM_FORMAT);
    shmPod.addPropId(SPA_FORMAT_MEDIA_TYPE, SPA_MEDIA_TYPE_VIDEO);
    shmPod.addPropId(SPA_FORMAT_MEDIA_SUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
    shmPod.addPropChoiceIds(SPA_FORMAT_VIDEO_FORMAT, FORMATS);
    shmPod.addPropChoiceRect(SPA_FORMAT_VIDEO_SIZE, hintWidth > 0 ? hintWidth : 1920,
                             hintHeight > 0 ? hintHeight : 1080, 1, 1, 8192, 8192);
    shmPod.addPropChoiceFraction(SPA_FORMAT_VIDEO_FRAMERATE, 60, 1, 0, 1, 500, 1);
    shmPod.endObject(o2);

    // Connect the input stream to the target node and start the PipeWire worker thread.
    const SpaPod* params[2] = {dmabufPod.pod(), shmPod.pod()};
    const uint32_t paramCount = preferDmaBuf_ ? 2U : 1U;
    const SpaPod** const paramPtr = preferDmaBuf_ ? params : &params[1];
    const int rc = state->pw.streamConnect(state->stream, PW_DIRECTION_INPUT, nodeId,
                                           PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                                           paramPtr, paramCount);
    if (rc < 0 || state->pw.threadLoopStart(state->loop) < 0) {
        state->pw.streamDestroy(state->stream);
        state->pw.coreDisconnect(state->core);
        state->pw.contextDestroy(state->context);
        state->pw.threadLoopDestroy(state->loop);
        res.detail = "Failed to connect direct PipeWire virtual display stream.";
        res.code = rc;
        return res;
    }

    impl_ = std::move(state);
    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

namespace {

struct GamescopeProbeState {
    PipeWireApi* pw = nullptr;
    PwThreadLoop* loop = nullptr;
    uint32_t foundNodeId = 0U;
    int syncSeq = 0;
    bool done = false;
};

// Inspects a PipeWire registry global and records the node ID when it matches
// Gamescope's Video/Source export (`node.name == "gamescope"`).
void onGamescopeRegistryGlobal(void* data, uint32_t id, uint32_t /*perms*/, const char* type,
                               uint32_t /*ver*/, const SpaDictLite* props) {
    auto* s = static_cast<GamescopeProbeState*>(data);
    if (s == nullptr || s->foundNodeId != 0U || type == nullptr || props == nullptr) return;
    if (std::strcmp(type, "PipeWire:Interface:Node") != 0) return;

    bool isGamescope = false;
    bool isVideoSource = false;
    for (uint32_t i = 0; i < props->nItems; ++i) {
        const SpaDictItemLite& item = props->items[i];
        if (item.key == nullptr || item.value == nullptr) continue;
        if (std::strcmp(item.key, "node.name") == 0 && std::strcmp(item.value, "gamescope") == 0) {
            isGamescope = true;
        } else if (std::strcmp(item.key, "media.class") == 0 &&
                   std::strcmp(item.value, "Video/Source") == 0) {
            isVideoSource = true;
        }
    }
    if (isGamescope && isVideoSource) {
        s->foundNodeId = id;
        s->done = true;
        s->pw->threadLoopSignal(s->loop, false);
    }
}

// Signals the probe loop once the PipeWire core round-trip sync completes.
void onGamescopeCoreDone(void* data, uint32_t id, int seq) {
    auto* s = static_cast<GamescopeProbeState*>(data);
    if (s != nullptr && id == 0U && seq == s->syncSeq) {
        s->done = true;
        s->pw->threadLoopSignal(s->loop, false);
    }
}

// Attaches listeners to the PipeWire registry and core, waits up to 1 second
// for either a matching Gamescope node or sync completion, and returns the ID.
uint32_t runGamescopeRegistrySync(PipeWireApi& pw, PwThreadLoop* loop, PwCore* core,
                                  const PwCoreMethodsLite* coreMethods, PwRegistry* registry) {
    GamescopeProbeState st{&pw, loop, 0U, 0, false};
    SpaHookLite regListener{};
    SpaHookLite coreListener{};
    const PwRegistryEventsLite regEvents{0U, &onGamescopeRegistryGlobal, nullptr};
    const PwCoreEventsLite coreEvents{0U, nullptr, &onGamescopeCoreDone};

    pw.threadLoopLock(loop);
    auto* coreObj = reinterpret_cast<PwObjectWithIfaceLite*>(core);
    auto* regObj = reinterpret_cast<PwObjectWithIfaceLite*>(registry);
    const auto* regMethods = static_cast<const PwRegistryMethodsLite*>(regObj->iface.cb.funcs);
    if (regMethods != nullptr && regMethods->addListener != nullptr) {
        regMethods->addListener(regObj->iface.cb.data, &regListener, &regEvents, &st);
        coreMethods->addListener(coreObj->iface.cb.data, &coreListener, &coreEvents, &st);
        st.syncSeq = coreMethods->sync(coreObj->iface.cb.data, 0U, 0);
        if (pw.threadLoopStart(loop) == 0 && !st.done) { pw.threadLoopTimedWait(loop, 1); }
    }
    pw.threadLoopUnlock(loop);
    return st.foundNodeId;
}

} // namespace

// Probes the active PipeWire graph for an existing Gamescope Video/Source node
// (SteamOS / Bazzite / ChimeraOS Gaming Mode) without opening a portal prompt.
uint32_t PortalPipeWireCapture::discoverGamescopeNodeId() {
    PipeWireApi pw;
    if (!pw.load() || pw.threadLoopTimedWait == nullptr || pw.threadLoopSignal == nullptr ||
        pw.proxyDestroy == nullptr) {
        return 0U;
    }
    ensurePipeWireInitialized(pw.init);
    PwThreadLoop* const loop = pw.threadLoopNew("satellite-pw-probe", nullptr);
    if (loop == nullptr) return 0U;
    PwContext* const ctx = pw.contextNew(pw.threadLoopGetLoop(loop), nullptr, 0);
    if (ctx == nullptr) {
        pw.threadLoopDestroy(loop);
        return 0U;
    }
    PwCore* const core = pw.contextConnect(ctx, nullptr, 0);
    if (core == nullptr) {
        pw.contextDestroy(ctx);
        pw.threadLoopDestroy(loop);
        return 0U;
    }

    auto* coreObj = reinterpret_cast<PwObjectWithIfaceLite*>(core);
    const auto* coreMethods = static_cast<const PwCoreMethodsLite*>(coreObj->iface.cb.funcs);
    PwRegistry* registry = nullptr;
    if (coreMethods != nullptr && coreMethods->getRegistry != nullptr &&
        coreMethods->addListener != nullptr && coreMethods->sync != nullptr) {
        registry = coreMethods->getRegistry(coreObj->iface.cb.data, 3U, 0U);
    }

    uint32_t foundNodeId = 0U;
    if (registry != nullptr) {
        foundNodeId = runGamescopeRegistrySync(pw, loop, core, coreMethods, registry);
        pw.threadLoopStop(loop);
        pw.proxyDestroy(reinterpret_cast<PwProxy*>(registry));
    }
    pw.coreDisconnect(core);
    pw.contextDestroy(ctx);
    pw.threadLoopDestroy(loop);
    return foundNodeId;
}

void PortalPipeWireCapture::stopProduction() {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_release);
    if (impl_->returner) { impl_->returner->active.store(false, std::memory_order_release); }
    if (impl_->loop != nullptr) {
        impl_->pw.threadLoopLock(impl_->loop);
        if (impl_->stream != nullptr) {
            impl_->pw.streamDisconnect(impl_->stream);
            impl_->pw.streamDestroy(impl_->stream);
            impl_->stream = nullptr;
        }
        if (impl_->returner) impl_->returner->stream = nullptr;
        impl_->pw.threadLoopUnlock(impl_->loop);
        impl_->pw.threadLoopStop(impl_->loop);
    }
}

void PortalPipeWireCapture::stop() {
    if (!impl_) return;
    stopProduction();
    impl_->unmapAllCachedMemFds();
    if (impl_->core != nullptr) {
        impl_->pw.coreDisconnect(impl_->core);
        impl_->core = nullptr;
    }
    if (impl_->context != nullptr) {
        impl_->pw.contextDestroy(impl_->context);
        impl_->context = nullptr;
    }
    if (impl_->loop != nullptr) {
        impl_->pw.threadLoopDestroy(impl_->loop);
        impl_->loop = nullptr;
    }
    if (impl_->pipeWireFd >= 0) {
        ::close(impl_->pipeWireFd);
        impl_->pipeWireFd = -1;
    }
    if (impl_->monitorThread.joinable()) impl_->monitorThread.join();
    if (!impl_->sessionHandle.empty()) closePortalSession(impl_->bus, impl_->sessionHandle);
    impl_->bus.close();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
