// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_sound.h"

#include "platform/linux/screen/dl_loader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

namespace satellite::screen::linuxos {

namespace {

// ---- PipeWire 0.3 Audio Capture C ABI (runtime dlopen) ----------------------
struct PwThreadLoop;
struct PwLoop;
struct PwContext;
struct PwCore;
struct PwProperties;
struct PwStream;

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
constexpr uint32_t SPA_TYPE_OBJECT = 15U;
constexpr uint32_t SPA_TYPE_OBJECT_FORMAT = 0x40003U;
constexpr uint32_t SPA_PARAM_ENUM_FORMAT = 3U;
constexpr uint32_t SPA_FORMAT_MEDIA_TYPE = 1U;
constexpr uint32_t SPA_FORMAT_MEDIA_SUBTYPE = 2U;
constexpr uint32_t SPA_MEDIA_TYPE_AUDIO = 1U;
constexpr uint32_t SPA_MEDIA_SUBTYPE_RAW = 1U;
constexpr uint32_t SPA_FORMAT_AUDIO_FORMAT = 0x10001U;
constexpr uint32_t SPA_FORMAT_AUDIO_RATE = 0x10003U;
constexpr uint32_t SPA_FORMAT_AUDIO_CHANNELS = 0x10004U;
// SPA_AUDIO_FORMAT_F32_LE = SPA_AUDIO_FORMAT_START_Interleaved (0x100) + 27.
constexpr uint32_t SPA_AUDIO_FORMAT_F32_LE = 0x11BU;

constexpr int PW_DIRECTION_INPUT = 0;
constexpr uint32_t PW_ID_ANY = 0xFFFFFFFFU;
constexpr uint32_t PW_STREAM_FLAG_AUTOCONNECT = 1U << 0U;
constexpr uint32_t PW_STREAM_FLAG_MAP_BUFFERS = 1U << 2U;
constexpr uint32_t PW_STREAM_FLAG_RT_PROCESS = 1U << 5U;
constexpr int PW_STREAM_STATE_ERROR = -1;

struct PwAudioApi {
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
    using CoreDisconnectFn = int (*)(PwCore*);
    using PropertiesNewFn = PwProperties* (*)(const char*, ...);
    using StreamNewFn = PwStream* (*)(PwCore*, const char*, PwProperties*);
    using StreamDestroyFn = void (*)(PwStream*);
    using StreamAddListenerFn = void (*)(PwStream*, SpaHookBuf*, const PwStreamEvents*, void*);
    using StreamConnectFn = int (*)(PwStream*, int, uint32_t, uint32_t, const SpaPod**, uint32_t);
    using StreamDisconnectFn = int (*)(PwStream*);
    using StreamDequeueBufferFn = PwBuffer* (*)(PwStream*);
    using StreamQueueBufferFn = int (*)(PwStream*, PwBuffer*);

    InitFn init = nullptr;
    ThreadLoopNewFn threadLoopNew = nullptr;
    ThreadLoopStartFn threadLoopStart = nullptr;
    ThreadLoopStopFn threadLoopStop = nullptr;
    ThreadLoopDestroyFn threadLoopDestroy = nullptr;
    ThreadLoopLockFn threadLoopLock = nullptr;
    ThreadLoopUnlockFn threadLoopUnlock = nullptr;
    ThreadLoopGetLoopFn threadLoopGetLoop = nullptr;
    ContextNewFn contextNew = nullptr;
    ContextDestroyFn contextDestroy = nullptr;
    ContextConnectFn contextConnect = nullptr;
    CoreDisconnectFn coreDisconnect = nullptr;
    PropertiesNewFn propertiesNew = nullptr;
    StreamNewFn streamNew = nullptr;
    StreamDestroyFn streamDestroy = nullptr;
    StreamAddListenerFn streamAddListener = nullptr;
    StreamConnectFn streamConnect = nullptr;
    StreamDisconnectFn streamDisconnect = nullptr;
    StreamDequeueBufferFn streamDequeueBuffer = nullptr;
    StreamQueueBufferFn streamQueueBuffer = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libpipewire-0.3.so.0", "libpipewire-0.3.so"};
        if (!lib.openFirst(NAMES)) return false;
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
            lib.load("pw_core_disconnect", coreDisconnect) &&
            lib.load("pw_properties_new", propertiesNew) && lib.load("pw_stream_new", streamNew) &&
            lib.load("pw_stream_destroy", streamDestroy) &&
            lib.load("pw_stream_add_listener", streamAddListener) &&
            lib.load("pw_stream_connect", streamConnect) &&
            lib.load("pw_stream_disconnect", streamDisconnect) &&
            lib.load("pw_stream_dequeue_buffer", streamDequeueBuffer) &&
            lib.load("pw_stream_queue_buffer", streamQueueBuffer);
        if (!ok) {
            lib.close();
            return false;
        }
        return true;
    }
};

// ---- PulseAudio C ABI (runtime dlopen) --------------------------------------
struct PaThreadedMainloop;
struct PaMainloopApi;
struct PaContext;
struct PaStream;
struct PaOperation;

constexpr int PA_CONTEXT_READY = 4;
constexpr int PA_CONTEXT_FAILED = 5;
constexpr int PA_CONTEXT_TERMINATED = 6;
constexpr int PA_STREAM_READY = 2;
constexpr int PA_STREAM_FAILED = 3;
constexpr int PA_STREAM_TERMINATED = 4;
constexpr int PA_SAMPLE_FLOAT32LE = 5;
constexpr int PA_STREAM_ADJUST_LATENCY = 0x2000;

struct PaSampleSpec {
    int format;
    uint32_t rate;
    uint8_t channels;
};

struct PaBufferAttr {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
};

struct PaServerInfo {
    const char* userName;
    const char* hostName;
    const char* serverVersion;
    const char* serverName;
    PaSampleSpec sampleSpec;
    const char* defaultSinkName;
    const char* defaultSourceName;
};

struct PaSinkInfo {
    const char* name;
    uint32_t index;
    const char* description;
};

struct PulseApi {
    using MainloopNewFn = PaThreadedMainloop* (*)();
    using MainloopFreeFn = void (*)(PaThreadedMainloop*);
    using MainloopStartFn = int (*)(PaThreadedMainloop*);
    using MainloopStopFn = void (*)(PaThreadedMainloop*);
    using MainloopLockFn = void (*)(PaThreadedMainloop*);
    using MainloopUnlockFn = void (*)(PaThreadedMainloop*);
    using MainloopWaitFn = void (*)(PaThreadedMainloop*);
    using MainloopSignalFn = void (*)(PaThreadedMainloop*, int);
    using MainloopGetApiFn = PaMainloopApi* (*)(PaThreadedMainloop*);
    using ContextNewFn = PaContext* (*)(PaMainloopApi*, const char*);
    using ContextUnrefFn = void (*)(PaContext*);
    using ContextConnectFn = int (*)(PaContext*, const char*, int, const void*);
    using ContextDisconnectFn = void (*)(PaContext*);
    using ContextSetStateCbFn = void (*)(PaContext*, void (*)(PaContext*, void*), void*);
    using ContextGetStateFn = int (*)(const PaContext*);
    using ContextGetServerInfoFn =
        PaOperation* (*)(PaContext*, void (*)(PaContext*, const PaServerInfo*, void*), void*);
    using ContextGetSinkByNameFn = PaOperation* (*)(
        PaContext*, const char*, void (*)(PaContext*, const PaSinkInfo*, int, void*), void*);
    using OperationUnrefFn = void (*)(PaOperation*);
    using StreamNewFn = PaStream* (*)(PaContext*, const char*, const PaSampleSpec*, const void*);
    using StreamUnrefFn = void (*)(PaStream*);
    using StreamSetStateCbFn = void (*)(PaStream*, void (*)(PaStream*, void*), void*);
    using StreamSetReadCbFn = void (*)(PaStream*, void (*)(PaStream*, size_t, void*), void*);
    using StreamGetStateFn = int (*)(const PaStream*);
    using StreamConnectRecordFn = int (*)(PaStream*, const char*, const PaBufferAttr*, int);
    using StreamDisconnectFn = int (*)(PaStream*);
    using StreamPeekFn = int (*)(PaStream*, const void**, size_t*);
    using StreamDropFn = int (*)(PaStream*);

    MainloopNewFn mlNew = nullptr;
    MainloopFreeFn mlFree = nullptr;
    MainloopStartFn mlStart = nullptr;
    MainloopStopFn mlStop = nullptr;
    MainloopLockFn mlLock = nullptr;
    MainloopUnlockFn mlUnlock = nullptr;
    MainloopWaitFn mlWait = nullptr;
    MainloopSignalFn mlSignal = nullptr;
    MainloopGetApiFn mlGetApi = nullptr;
    ContextNewFn ctxNew = nullptr;
    ContextUnrefFn ctxUnref = nullptr;
    ContextConnectFn ctxConnect = nullptr;
    ContextDisconnectFn ctxDisconnect = nullptr;
    ContextSetStateCbFn ctxSetStateCb = nullptr;
    ContextGetStateFn ctxGetState = nullptr;
    ContextGetServerInfoFn ctxGetServerInfo = nullptr;
    ContextGetSinkByNameFn ctxGetSinkByName = nullptr;
    OperationUnrefFn opUnref = nullptr;
    StreamNewFn streamNew = nullptr;
    StreamUnrefFn streamUnref = nullptr;
    StreamSetStateCbFn streamSetStateCb = nullptr;
    StreamSetReadCbFn streamSetReadCb = nullptr;
    StreamGetStateFn streamGetState = nullptr;
    StreamConnectRecordFn streamConnectRecord = nullptr;
    StreamDisconnectFn streamDisconnect = nullptr;
    StreamPeekFn streamPeek = nullptr;
    StreamDropFn streamDrop = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libpulse.so.0", "libpulse.so"};
        if (!lib.openFirst(NAMES)) return false;
        const bool ok =
            lib.load("pa_threaded_mainloop_new", mlNew) &&
            lib.load("pa_threaded_mainloop_free", mlFree) &&
            lib.load("pa_threaded_mainloop_start", mlStart) &&
            lib.load("pa_threaded_mainloop_stop", mlStop) &&
            lib.load("pa_threaded_mainloop_lock", mlLock) &&
            lib.load("pa_threaded_mainloop_unlock", mlUnlock) &&
            lib.load("pa_threaded_mainloop_wait", mlWait) &&
            lib.load("pa_threaded_mainloop_signal", mlSignal) &&
            lib.load("pa_threaded_mainloop_get_api", mlGetApi) &&
            lib.load("pa_context_new", ctxNew) && lib.load("pa_context_unref", ctxUnref) &&
            lib.load("pa_context_connect", ctxConnect) &&
            lib.load("pa_context_disconnect", ctxDisconnect) &&
            lib.load("pa_context_set_state_callback", ctxSetStateCb) &&
            lib.load("pa_context_get_state", ctxGetState) &&
            lib.load("pa_context_get_server_info", ctxGetServerInfo) &&
            lib.load("pa_context_get_sink_info_by_name", ctxGetSinkByName) &&
            lib.load("pa_operation_unref", opUnref) && lib.load("pa_stream_new", streamNew) &&
            lib.load("pa_stream_unref", streamUnref) &&
            lib.load("pa_stream_set_state_callback", streamSetStateCb) &&
            lib.load("pa_stream_set_read_callback", streamSetReadCb) &&
            lib.load("pa_stream_get_state", streamGetState) &&
            lib.load("pa_stream_connect_record", streamConnectRecord) &&
            lib.load("pa_stream_disconnect", streamDisconnect) &&
            lib.load("pa_stream_peek", streamPeek) && lib.load("pa_stream_drop", streamDrop);
        if (!ok) {
            lib.close();
            return false;
        }
        return true;
    }
};

// Allocation-free fixed-block accumulator feeding exact 240-frame stereo blocks.
class BlockAccumulator {
  public:
    void push(const float* samples, size_t sampleCount, ISoundSink& sink,
              std::chrono::steady_clock::time_point capturedAt) noexcept {
        size_t offset = 0;
        while (offset < sampleCount) {
            const size_t space = PC_SOUND_BLOCK_SAMPLES - fill_;
            const size_t take = std::min(space, sampleCount - offset);
            std::memcpy(buf_.data() + fill_, samples + offset, take * sizeof(float));
            fill_ += take;
            offset += take;
            if (fill_ == PC_SOUND_BLOCK_SAMPLES) {
                sink.onSound(PcSoundBlock(buf_), capturedAt);
                fill_ = 0;
            }
        }
    }
    void reset() noexcept { fill_ = 0; }

  private:
    std::array<float, PC_SOUND_BLOCK_SAMPLES> buf_{};
    size_t fill_ = 0;
};

std::vector<uint8_t> buildAudioFormatPod() {
    std::vector<uint8_t> buf;
    buf.reserve(128);
    const auto pushU32 = [&](uint32_t v) {
        const size_t at = buf.size();
        buf.resize(at + 4);
        std::memcpy(buf.data() + at, &v, 4);
    };
    const auto pad8 = [&] {
        while ((buf.size() % 8U) != 0U) buf.push_back(0);
    };
    const auto addProp = [&](uint32_t key, uint32_t type, uint32_t value) {
        pad8();
        pushU32(key);
        pushU32(0);
        pushU32(4);
        pushU32(type);
        pushU32(value);
        pad8();
    };
    pushU32(0);
    pushU32(SPA_TYPE_OBJECT);
    pushU32(SPA_TYPE_OBJECT_FORMAT);
    pushU32(SPA_PARAM_ENUM_FORMAT);
    addProp(SPA_FORMAT_MEDIA_TYPE, SPA_TYPE_ID, SPA_MEDIA_TYPE_AUDIO);
    addProp(SPA_FORMAT_MEDIA_SUBTYPE, SPA_TYPE_ID, SPA_MEDIA_SUBTYPE_RAW);
    addProp(SPA_FORMAT_AUDIO_FORMAT, SPA_TYPE_ID, SPA_AUDIO_FORMAT_F32_LE);
    addProp(SPA_FORMAT_AUDIO_RATE, SPA_TYPE_INT, AUDIO_SAMPLE_RATE);
    addProp(SPA_FORMAT_AUDIO_CHANNELS, SPA_TYPE_INT, PC_SOUND_CHANNELS);
    const auto bodySize = static_cast<uint32_t>(buf.size() - 8U);
    std::memcpy(buf.data(), &bodySize, 4);
    return buf;
}

bool isNullSinkName(const std::string& name) noexcept {
    return name.empty() || name == "auto_null" || name.find("null") != std::string::npos;
}

struct PulseProbeState {
    PulseApi* api = nullptr;
    PaThreadedMainloop* ml = nullptr;
    bool ready = false;
    bool done = false;
    std::string defaultSink;
    std::string sinkDesc;

    static void onCtxState(PaContext* ctx, void* ud) {
        auto* const self = static_cast<PulseProbeState*>(ud);
        const int st = self->api->ctxGetState(ctx);
        if (st == PA_CONTEXT_READY) {
            self->ready = true;
            self->api->mlSignal(self->ml, 0);
        } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            self->done = true;
            self->api->mlSignal(self->ml, 0);
        }
    }

    static void onServerInfo(PaContext*, const PaServerInfo* info, void* ud) {
        auto* const self = static_cast<PulseProbeState*>(ud);
        if (info != nullptr && info->defaultSinkName != nullptr) {
            self->defaultSink = info->defaultSinkName;
        }
        self->done = true;
        self->api->mlSignal(self->ml, 0);
    }

    static void onSinkInfo(PaContext*, const PaSinkInfo* info, int eol, void* ud) {
        auto* const self = static_cast<PulseProbeState*>(ud);
        if (eol != 0) {
            self->done = true;
            self->api->mlSignal(self->ml, 0);
            return;
        }
        if (info != nullptr && info->description != nullptr) self->sinkDesc = info->description;
    }
};

} // namespace

struct LinuxSoundPort::Impl {
    LinuxSoundBackend backend = LinuxSoundBackend::None;
    ISoundSink* sink = nullptr;
    std::atomic<bool> stopping{false};
    BlockAccumulator accum;

    // PipeWire state
    PwAudioApi pw;
    PwThreadLoop* pwLoop = nullptr;
    PwContext* pwContext = nullptr;
    PwCore* pwCore = nullptr;
    PwStream* pwStream = nullptr;
    SpaHookBuf pwListener{};
    PwStreamEvents pwEvents{};

    // PulseAudio state
    PulseApi pa;
    PaThreadedMainloop* paMl = nullptr;
    PaContext* paCtx = nullptr;
    PaStream* paStream = nullptr;
    bool paReady = false;
    bool paFailed = false;

    static void onPwStateChanged(void* data, int /*old*/, int state, const char* /*err*/) {
        auto* const self = static_cast<Impl*>(data);
        if (self == nullptr || self->stopping.load(std::memory_order_acquire)) return;
        if (state == PW_STREAM_STATE_ERROR && self->sink != nullptr) {
            self->sink->onSoundFailed(-5);
        }
    }

    static void onPwProcess(void* data) {
        auto* const self = static_cast<Impl*>(data);
        if (self == nullptr || self->stopping.load(std::memory_order_acquire) ||
            self->sink == nullptr) {
            return;
        }
        PwBuffer* const b = self->pw.streamDequeueBuffer(self->pwStream);
        if (b == nullptr) return;
        if (b->buffer != nullptr && b->buffer->nDatas > 0 && b->buffer->datas != nullptr) {
            const SpaData& d = b->buffer->datas[0];
            if (d.data != nullptr && d.chunk != nullptr && d.chunk->size >= sizeof(float)) {
                const auto* const raw = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
                const size_t sampleCount = d.chunk->size / sizeof(float);
                self->accum.push(reinterpret_cast<const float*>(raw), sampleCount, *self->sink,
                                 std::chrono::steady_clock::now());
            }
        }
        self->pw.streamQueueBuffer(self->pwStream, b);
    }

    static void onPaCtxState(PaContext* ctx, void* ud) {
        auto* const self = static_cast<Impl*>(ud);
        const int st = self->pa.ctxGetState(ctx);
        if (st == PA_CONTEXT_READY) {
            self->paReady = true;
            self->pa.mlSignal(self->paMl, 0);
        } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            self->paFailed = true;
            self->pa.mlSignal(self->paMl, 0);
        }
    }

    static void onPaStreamState(PaStream* stream, void* ud) {
        auto* const self = static_cast<Impl*>(ud);
        const int st = self->pa.streamGetState(stream);
        if (st == PA_STREAM_READY) {
            self->paReady = true;
            self->pa.mlSignal(self->paMl, 0);
        } else if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
            self->paFailed = true;
            self->pa.mlSignal(self->paMl, 0);
            if (!self->stopping.load(std::memory_order_acquire) && self->sink != nullptr) {
                self->sink->onSoundFailed(-5);
            }
        }
    }

    static void onPaRead(PaStream* stream, size_t /*nbytes*/, void* ud) {
        auto* const self = static_cast<Impl*>(ud);
        if (self == nullptr || self->stopping.load(std::memory_order_acquire) ||
            self->sink == nullptr) {
            return;
        }
        const void* ptr = nullptr;
        size_t len = 0;
        while (self->pa.streamPeek(stream, &ptr, &len) == 0 && len > 0) {
            if (ptr != nullptr && len >= sizeof(float)) {
                self->accum.push(static_cast<const float*>(ptr), len / sizeof(float), *self->sink,
                                 std::chrono::steady_clock::now());
            }
            self->pa.streamDrop(stream);
        }
    }
};

LinuxSoundPort::LinuxSoundPort() = default;
LinuxSoundPort::~LinuxSoundPort() { LinuxSoundPort::stop(); }

void LinuxSoundPort::setChangeCallback(std::function<void()> changed) {
    const std::lock_guard<std::mutex> lock(cbMtx_);
    changed_ = std::move(changed);
}

LinuxSoundProbe LinuxSoundPort::probeBackends() const {
    LinuxSoundProbe probe;

    // 1. Probe PulseAudio / pipewire-pulse server for default sink name & presence.
    PulseApi pa;
    probe.pulseLibAvailable = pa.load();
    if (probe.pulseLibAvailable) {
        PaThreadedMainloop* const ml = pa.mlNew();
        if (ml != nullptr) {
            PaContext* const ctx = pa.ctxNew(pa.mlGetApi(ml), "Satellite Probe");
            if (ctx != nullptr) {
                PulseProbeState ps;
                ps.api = &pa;
                ps.ml = ml;
                pa.ctxSetStateCb(ctx, &PulseProbeState::onCtxState, &ps);
                pa.mlLock(ml);
                if (pa.mlStart(ml) == 0 && pa.ctxConnect(ctx, nullptr, 0, nullptr) == 0) {
                    while (!ps.ready && !ps.done) pa.mlWait(ml);
                    if (ps.ready) {
                        probe.pulseDaemonReachable = true;
                        ps.done = false;
                        PaOperation* const op1 =
                            pa.ctxGetServerInfo(ctx, &PulseProbeState::onServerInfo, &ps);
                        if (op1 != nullptr) {
                            while (!ps.done) pa.mlWait(ml);
                            pa.opUnref(op1);
                        }
                        if (!isNullSinkName(ps.defaultSink)) {
                            probe.pulseHasOutputSink = true;
                            ps.done = false;
                            PaOperation* const op2 = pa.ctxGetSinkByName(
                                ctx, ps.defaultSink.c_str(), &PulseProbeState::onSinkInfo, &ps);
                            if (op2 != nullptr) {
                                while (!ps.done) pa.mlWait(ml);
                                pa.opUnref(op2);
                            }
                            probe.pulseOutputName =
                                ps.sinkDesc.empty() ? ps.defaultSink : ps.sinkDesc;
                        }
                    }
                    pa.ctxDisconnect(ctx);
                }
                pa.mlUnlock(ml);
                pa.mlStop(ml);
                pa.ctxUnref(ctx);
            }
            pa.mlFree(ml);
        }
    }

    // 2. Probe PipeWire daemon reachability.
    PwAudioApi pw;
    probe.pipeWireLibAvailable = pw.load();
    if (probe.pipeWireLibAvailable) {
        int argc = 0;
        pw.init(&argc, nullptr);
        PwThreadLoop* const loop = pw.threadLoopNew("satellite-pw-probe", nullptr);
        if (loop != nullptr) {
            PwContext* const context = pw.contextNew(pw.threadLoopGetLoop(loop), nullptr, 0);
            if (context != nullptr) {
                PwCore* const core = pw.contextConnect(context, nullptr, 0);
                if (core != nullptr) {
                    probe.pipeWireDaemonReachable = true;
                    // When pipewire-pulse is present, reuse its exact sink check;
                    // otherwise PipeWire itself is running with default capture sink.
                    if (probe.pulseDaemonReachable) {
                        probe.pipeWireHasOutputSink = probe.pulseHasOutputSink;
                        probe.pipeWireOutputName = probe.pulseOutputName;
                    } else {
                        probe.pipeWireHasOutputSink = true;
                        probe.pipeWireOutputName = "PipeWire default output";
                    }
                    pw.coreDisconnect(core);
                }
                pw.contextDestroy(context);
            }
            pw.threadLoopDestroy(loop);
        }
    }
    return probe;
}

SoundSupport LinuxSoundPort::support() { return selectLinuxSound(probeBackends()).support; }

bool LinuxSoundPort::startPipeWire(ISoundSink& sink, std::string& errDetail, int64_t& errCode) {
    auto st = std::make_unique<Impl>();
    if (!st->pw.load()) {
        errDetail = "libpipewire-0.3.so.0 unavailable.";
        return false;
    }
    st->backend = LinuxSoundBackend::PipeWire;
    st->sink = &sink;

    int argc = 0;
    st->pw.init(&argc, nullptr);
    st->pwLoop = st->pw.threadLoopNew("satellite-pw-audio", nullptr);
    if (st->pwLoop == nullptr) {
        errDetail = "Failed to create PipeWire audio thread loop.";
        return false;
    }
    st->pwContext = st->pw.contextNew(st->pw.threadLoopGetLoop(st->pwLoop), nullptr, 0);
    if (st->pwContext == nullptr) {
        st->pw.threadLoopDestroy(st->pwLoop);
        errDetail = "Failed to create PipeWire audio context.";
        return false;
    }
    st->pwCore = st->pw.contextConnect(st->pwContext, nullptr, 0);
    if (st->pwCore == nullptr) {
        st->pw.contextDestroy(st->pwContext);
        st->pw.threadLoopDestroy(st->pwLoop);
        errDetail = "Could not connect to PipeWire daemon.";
        return false;
    }

    PwProperties* const props = st->pw.propertiesNew(
        "media.type", "Audio", "media.category", "Capture", "media.role", "Screen",
        "stream.capture.sink", "true", "node.latency", "240/48000", nullptr);
    st->pwStream = st->pw.streamNew(st->pwCore, "Satellite Sound", props);
    if (st->pwStream == nullptr) {
        st->pw.coreDisconnect(st->pwCore);
        st->pw.contextDestroy(st->pwContext);
        st->pw.threadLoopDestroy(st->pwLoop);
        errDetail = "Failed to create PipeWire audio capture stream.";
        return false;
    }

    st->pwEvents.stateChanged = &Impl::onPwStateChanged;
    st->pwEvents.process = &Impl::onPwProcess;
    st->pw.streamAddListener(st->pwStream, &st->pwListener, &st->pwEvents, st.get());

    const std::vector<uint8_t> podBytes = buildAudioFormatPod();
    const SpaPod* params[1] = {reinterpret_cast<const SpaPod*>(podBytes.data())};
    const uint32_t flags =
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS;
    const int rc =
        st->pw.streamConnect(st->pwStream, PW_DIRECTION_INPUT, PW_ID_ANY, flags, params, 1);
    if (rc < 0 || st->pw.threadLoopStart(st->pwLoop) < 0) {
        st->pw.streamDestroy(st->pwStream);
        st->pw.coreDisconnect(st->pwCore);
        st->pw.contextDestroy(st->pwContext);
        st->pw.threadLoopDestroy(st->pwLoop);
        errDetail = "Failed to connect PipeWire audio stream.";
        errCode = rc;
        return false;
    }
    impl_ = std::move(st);
    return true;
}

bool LinuxSoundPort::startPulseAudio(ISoundSink& sink, std::string& errDetail, int64_t& errCode) {
    auto st = std::make_unique<Impl>();
    if (!st->pa.load()) {
        errDetail = "libpulse.so.0 unavailable.";
        return false;
    }
    st->backend = LinuxSoundBackend::PulseAudio;
    st->sink = &sink;

    st->paMl = st->pa.mlNew();
    if (st->paMl == nullptr) {
        errDetail = "Failed to create PulseAudio mainloop.";
        return false;
    }
    st->paCtx = st->pa.ctxNew(st->pa.mlGetApi(st->paMl), "Satellite");
    if (st->paCtx == nullptr) {
        st->pa.mlFree(st->paMl);
        errDetail = "Failed to create PulseAudio context.";
        return false;
    }
    st->pa.ctxSetStateCb(st->paCtx, &Impl::onPaCtxState, st.get());
    st->pa.mlLock(st->paMl);
    if (st->pa.mlStart(st->paMl) != 0 || st->pa.ctxConnect(st->paCtx, nullptr, 0, nullptr) != 0) {
        st->pa.mlUnlock(st->paMl);
        st->pa.mlStop(st->paMl);
        st->pa.ctxUnref(st->paCtx);
        st->pa.mlFree(st->paMl);
        errDetail = "Could not connect to PulseAudio server.";
        return false;
    }
    while (!st->paReady && !st->paFailed) st->pa.mlWait(st->paMl);
    if (!st->paReady) {
        st->pa.ctxDisconnect(st->paCtx);
        st->pa.mlUnlock(st->paMl);
        st->pa.mlStop(st->paMl);
        st->pa.ctxUnref(st->paCtx);
        st->pa.mlFree(st->paMl);
        errDetail = "PulseAudio context failed.";
        errCode = -1;
        return false;
    }

    const PaSampleSpec spec{PA_SAMPLE_FLOAT32LE, AUDIO_SAMPLE_RATE, PC_SOUND_CHANNELS};
    st->paStream = st->pa.streamNew(st->paCtx, "Satellite Sound", &spec, nullptr);
    if (st->paStream == nullptr) {
        st->pa.ctxDisconnect(st->paCtx);
        st->pa.mlUnlock(st->paMl);
        st->pa.mlStop(st->paMl);
        st->pa.ctxUnref(st->paCtx);
        st->pa.mlFree(st->paMl);
        errDetail = "Failed to create PulseAudio record stream.";
        return false;
    }
    st->paReady = false;
    st->paFailed = false;
    st->pa.streamSetStateCb(st->paStream, &Impl::onPaStreamState, st.get());
    st->pa.streamSetReadCb(st->paStream, &Impl::onPaRead, st.get());

    const PaBufferAttr attr{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
                            static_cast<uint32_t>(PC_SOUND_BLOCK_SAMPLES * sizeof(float))};
    const int rc = st->pa.streamConnectRecord(st->paStream, "@DEFAULT_MONITOR@", &attr,
                                              PA_STREAM_ADJUST_LATENCY);
    if (rc == 0) {
        while (!st->paReady && !st->paFailed) st->pa.mlWait(st->paMl);
    }
    if (rc != 0 || !st->paReady) {
        st->pa.streamDisconnect(st->paStream);
        st->pa.streamUnref(st->paStream);
        st->pa.ctxDisconnect(st->paCtx);
        st->pa.mlUnlock(st->paMl);
        st->pa.mlStop(st->paMl);
        st->pa.ctxUnref(st->paCtx);
        st->pa.mlFree(st->paMl);
        errDetail = "Failed to attach PulseAudio @DEFAULT_MONITOR@.";
        errCode = rc;
        return false;
    }
    st->pa.mlUnlock(st->paMl);
    impl_ = std::move(st);
    return true;
}

SoundStartResult LinuxSoundPort::start(ISoundSink& sink) {
    stop();
    SoundStartResult res;
    const LinuxSoundDecision dec = selectLinuxSound(probeBackends());
    if (dec.support.reason != SoundReason::None) {
        res.started = false;
        res.reason = dec.support.reason;
        res.detail = dec.support.detail;
        return res;
    }

    std::string detail;
    int64_t code = 0;
    if (dec.backend == LinuxSoundBackend::PipeWire && startPipeWire(sink, detail, code)) {
        res.started = true;
        res.reason = SoundReason::None;
        return res;
    }
    if (startPulseAudio(sink, detail, code)) {
        res.started = true;
        res.reason = SoundReason::None;
        return res;
    }

    res.started = false;
    res.reason = SoundReason::CaptureFailed;
    res.detail = detail;
    res.code = code;
    return res;
}

void LinuxSoundPort::stop() {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_release);
    if (impl_->backend == LinuxSoundBackend::PipeWire) {
        if (impl_->pwLoop != nullptr) {
            impl_->pw.threadLoopLock(impl_->pwLoop);
            if (impl_->pwStream != nullptr) {
                impl_->pw.streamDisconnect(impl_->pwStream);
                impl_->pw.streamDestroy(impl_->pwStream);
                impl_->pwStream = nullptr;
            }
            impl_->pw.threadLoopUnlock(impl_->pwLoop);
            impl_->pw.threadLoopStop(impl_->pwLoop);
        }
        if (impl_->pwCore != nullptr) impl_->pw.coreDisconnect(impl_->pwCore);
        if (impl_->pwContext != nullptr) impl_->pw.contextDestroy(impl_->pwContext);
        if (impl_->pwLoop != nullptr) impl_->pw.threadLoopDestroy(impl_->pwLoop);
    } else if (impl_->backend == LinuxSoundBackend::PulseAudio) {
        if (impl_->paMl != nullptr) {
            impl_->pa.mlLock(impl_->paMl);
            if (impl_->paStream != nullptr) {
                impl_->pa.streamDisconnect(impl_->paStream);
                impl_->pa.streamUnref(impl_->paStream);
                impl_->paStream = nullptr;
            }
            if (impl_->paCtx != nullptr) {
                impl_->pa.ctxDisconnect(impl_->paCtx);
                impl_->pa.ctxUnref(impl_->paCtx);
                impl_->paCtx = nullptr;
            }
            impl_->pa.mlUnlock(impl_->paMl);
            impl_->pa.mlStop(impl_->paMl);
            impl_->pa.mlFree(impl_->paMl);
            impl_->paMl = nullptr;
        }
    }
    impl_.reset();
}

} // namespace satellite::screen::linuxos
