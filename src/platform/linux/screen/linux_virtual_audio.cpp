// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_virtual_audio.h"

#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/linux_display_topology.h"

#include <signal.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>

namespace satellite::screen::linuxos {

namespace {

// ---- PipeWire 0.3 minimal client ABI for pw_core_create_object --------------
struct PwThreadLoop;
struct PwLoop;
struct PwContext;
struct PwCore;
struct PwProperties;
struct PwProxy;

struct SpaDictItem {
    const char* key;
    const char* value;
};
struct SpaDict {
    uint32_t flags;
    uint32_t nItems;
    const SpaDictItem* items;
};
struct SpaCallbacks {
    const void* funcs;
    void* data;
};
struct SpaInterface {
    const char* type;
    uint32_t version;
    SpaCallbacks cb;
};
struct PwCoreMethods {
    uint32_t version;
    int (*addListener)(void* object, void* listener, const void* events, void* data);
    int (*hello)(void* object, uint32_t version);
    int (*sync)(void* object, uint32_t id, int seq);
    int (*pong)(void* object, uint32_t id, int seq);
    int (*error)(void* object, uint32_t id, int seq, int res, const char* message);
    void* (*getRegistry)(void* object, uint32_t version, size_t userDataSize);
    void* (*createObject)(void* object, const char* factoryName, const char* type, uint32_t version,
                          const SpaDict* props, size_t userDataSize);
    int (*destroy)(void* object, void* proxy);
};

constexpr uint32_t PW_VERSION_NODE = 3U;

struct PwNullSinkApi {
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
    using ProxyDestroyFn = void (*)(PwProxy*);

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
    ProxyDestroyFn proxyDestroy = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libpipewire-0.3.so.0", "libpipewire-0.3.so"};
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        const bool ok = lib.load("pw_init", init) &&
                        lib.load("pw_thread_loop_new", threadLoopNew) &&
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
                        lib.load("pw_proxy_destroy", proxyDestroy);
        if (!ok) {
            lib.close();
            return false;
        }
        return true;
    }
};

// ---- PulseAudio / pipewire-pulse default sink switch ABI --------------------
struct PaThreadedMainloop;
struct PaMainloopApi;
struct PaContext;
struct PaOperation;

constexpr int PA_CONTEXT_READY = 4;
constexpr int PA_CONTEXT_FAILED = 5;
constexpr int PA_CONTEXT_TERMINATED = 6;
constexpr auto PA_TIMEOUT = std::chrono::milliseconds(1500);

struct PaSampleSpecMin {
    int format;
    uint32_t rate;
    uint8_t channels;
};

struct PaServerInfoMin {
    const char* userName;
    const char* hostName;
    const char* serverVersion;
    const char* serverName;
    PaSampleSpecMin sampleSpec;
    const char* defaultSinkName;
    const char* defaultSourceName;
};

struct PulseDefaultSinkApi {
    using MainloopNewFn = PaThreadedMainloop* (*)();
    using MainloopFreeFn = void (*)(PaThreadedMainloop*);
    using MainloopStartFn = int (*)(PaThreadedMainloop*);
    using MainloopStopFn = void (*)(PaThreadedMainloop*);
    using MainloopLockFn = void (*)(PaThreadedMainloop*);
    using MainloopUnlockFn = void (*)(PaThreadedMainloop*);
    using MainloopGetApiFn = PaMainloopApi* (*)(PaThreadedMainloop*);
    using ContextNewFn = PaContext* (*)(PaMainloopApi*, const char*);
    using ContextUnrefFn = void (*)(PaContext*);
    using ContextConnectFn = int (*)(PaContext*, const char*, int, const void*);
    using ContextDisconnectFn = void (*)(PaContext*);
    using ContextSetStateCbFn = void (*)(PaContext*, void (*)(PaContext*, void*), void*);
    using ContextGetStateFn = int (*)(const PaContext*);
    using ContextGetServerInfoFn =
        PaOperation* (*)(PaContext*, void (*)(PaContext*, const PaServerInfoMin*, void*), void*);
    using ContextSetDefaultSinkFn = PaOperation* (*)(PaContext*, const char*,
                                                     void (*)(PaContext*, int, void*), void*);
    using OperationUnrefFn = void (*)(PaOperation*);

    MainloopNewFn mlNew = nullptr;
    MainloopFreeFn mlFree = nullptr;
    MainloopStartFn mlStart = nullptr;
    MainloopStopFn mlStop = nullptr;
    MainloopLockFn mlLock = nullptr;
    MainloopUnlockFn mlUnlock = nullptr;
    MainloopGetApiFn mlGetApi = nullptr;
    ContextNewFn ctxNew = nullptr;
    ContextUnrefFn ctxUnref = nullptr;
    ContextConnectFn ctxConnect = nullptr;
    ContextDisconnectFn ctxDisconnect = nullptr;
    ContextSetStateCbFn ctxSetStateCb = nullptr;
    ContextGetStateFn ctxGetState = nullptr;
    ContextGetServerInfoFn ctxGetServerInfo = nullptr;
    ContextSetDefaultSinkFn ctxSetDefaultSink = nullptr;
    OperationUnrefFn opUnref = nullptr;
    DynamicLibrary lib;

    bool load() {
        if (lib.isOpen()) return true;
        constexpr std::array<const char*, 2> NAMES = {"libpulse.so.0", "libpulse.so"};
        if (!lib.openFirst(NAMES, /*noDelete=*/true)) return false;
        const bool ok = lib.load("pa_threaded_mainloop_new", mlNew) &&
                        lib.load("pa_threaded_mainloop_free", mlFree) &&
                        lib.load("pa_threaded_mainloop_start", mlStart) &&
                        lib.load("pa_threaded_mainloop_stop", mlStop) &&
                        lib.load("pa_threaded_mainloop_lock", mlLock) &&
                        lib.load("pa_threaded_mainloop_unlock", mlUnlock) &&
                        lib.load("pa_threaded_mainloop_get_api", mlGetApi) &&
                        lib.load("pa_context_new", ctxNew) &&
                        lib.load("pa_context_unref", ctxUnref) &&
                        lib.load("pa_context_connect", ctxConnect) &&
                        lib.load("pa_context_disconnect", ctxDisconnect) &&
                        lib.load("pa_context_set_state_callback", ctxSetStateCb) &&
                        lib.load("pa_context_get_state", ctxGetState) &&
                        lib.load("pa_context_get_server_info", ctxGetServerInfo) &&
                        lib.load("pa_context_set_default_sink", ctxSetDefaultSink) &&
                        lib.load("pa_operation_unref", opUnref);
        if (!ok) {
            lib.close();
            return false;
        }
        return true;
    }
};

struct PaOpSync {
    PulseDefaultSinkApi* pa = nullptr;
    std::mutex mtx;
    std::condition_variable cv;
    bool ready = false;
    bool done = false;
    bool success = false;
    std::string defaultSink;

    static void onState(PaContext* ctx, void* ud) {
        auto* const self = static_cast<PaOpSync*>(ud);
        const int st = self->pa->ctxGetState(ctx);
        if (st == PA_CONTEXT_READY) {
            {
                const std::lock_guard<std::mutex> lk(self->mtx);
                self->ready = true;
            }
            self->cv.notify_all();
        } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            {
                const std::lock_guard<std::mutex> lk(self->mtx);
                self->done = true;
            }
            self->cv.notify_all();
        }
    }

    static void onServerInfo(PaContext*, const PaServerInfoMin* info, void* ud) {
        auto* const self = static_cast<PaOpSync*>(ud);
        {
            const std::lock_guard<std::mutex> lk(self->mtx);
            if (info != nullptr && info->defaultSinkName != nullptr) {
                self->defaultSink = info->defaultSinkName;
            }
            self->done = true;
        }
        self->cv.notify_all();
    }

    static void onSuccess(PaContext*, int ok, void* ud) {
        auto* const self = static_cast<PaOpSync*>(ud);
        {
            const std::lock_guard<std::mutex> lk(self->mtx);
            self->success = (ok != 0);
            self->done = true;
        }
        self->cv.notify_all();
    }
};

bool queryAndOptionallySetPulseDefaultSink(std::string* outCurrentSink,
                                           const std::string* newDefaultSink) {
    PulseDefaultSinkApi pa;
    if (!pa.load()) return false;
    PaThreadedMainloop* const ml = pa.mlNew();
    if (ml == nullptr) return false;
    PaContext* const ctx = pa.ctxNew(pa.mlGetApi(ml), "Satellite Sink Router");
    if (ctx == nullptr) {
        pa.mlFree(ml);
        return false;
    }

    PaOpSync sync;
    sync.pa = &pa;
    pa.ctxSetStateCb(ctx, &PaOpSync::onState, &sync);
    pa.mlLock(ml);
    const bool started = (pa.mlStart(ml) == 0 && pa.ctxConnect(ctx, nullptr, 0, nullptr) == 0);
    pa.mlUnlock(ml);

    bool ok = false;
    if (started) {
        bool isReady = false;
        {
            std::unique_lock<std::mutex> lk(sync.mtx);
            isReady = sync.cv.wait_for(lk, PA_TIMEOUT, [&] { return sync.ready || sync.done; }) &&
                      sync.ready;
        }
        if (isReady) {
            ok = true;
            if (outCurrentSink != nullptr) {
                {
                    const std::lock_guard<std::mutex> lk(sync.mtx);
                    sync.done = false;
                }
                pa.mlLock(ml);
                PaOperation* const op = pa.ctxGetServerInfo(ctx, &PaOpSync::onServerInfo, &sync);
                pa.mlUnlock(ml);
                if (op != nullptr) {
                    {
                        std::unique_lock<std::mutex> lk(sync.mtx);
                        sync.cv.wait_for(lk, PA_TIMEOUT, [&] { return sync.done; });
                    }
                    pa.mlLock(ml);
                    pa.opUnref(op);
                    pa.mlUnlock(ml);
                    const std::lock_guard<std::mutex> lk(sync.mtx);
                    *outCurrentSink = sync.defaultSink;
                }
            }
            if (newDefaultSink != nullptr && !newDefaultSink->empty()) {
                {
                    const std::lock_guard<std::mutex> lk(sync.mtx);
                    sync.done = false;
                    sync.success = false;
                }
                pa.mlLock(ml);
                PaOperation* const op =
                    pa.ctxSetDefaultSink(ctx, newDefaultSink->c_str(), &PaOpSync::onSuccess, &sync);
                pa.mlUnlock(ml);
                if (op != nullptr) {
                    {
                        std::unique_lock<std::mutex> lk(sync.mtx);
                        sync.cv.wait_for(lk, PA_TIMEOUT, [&] { return sync.done; });
                    }
                    pa.mlLock(ml);
                    pa.opUnref(op);
                    pa.mlUnlock(ml);
                    const std::lock_guard<std::mutex> lk(sync.mtx);
                    ok = sync.success;
                } else {
                    ok = false;
                }
            }
        }
        pa.mlLock(ml);
        pa.ctxSetStateCb(ctx, nullptr, nullptr);
        pa.ctxDisconnect(ctx);
        pa.mlUnlock(ml);
    }
    pa.mlStop(ml);
    pa.ctxUnref(ctx);
    pa.mlFree(ml);
    return ok;
}

void ensurePwOnce(PwNullSinkApi::InitFn initFn) {
    static std::once_flag once;
    std::call_once(once, [initFn] {
        int argc = 0;
        initFn(&argc, nullptr);
    });
}

std::string currentLinuxBootId() {
    std::string id;
    if (readPosixFile("/proc/sys/kernel/random/boot_id", id)) {
        while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
        if (!id.empty()) return id;
    }
    return "linux-boot-unknown";
}

bool isLinuxPidAlive(uint64_t pid) noexcept {
    if (pid == 0ULL) return false;
    const int rc = ::kill(static_cast<pid_t>(pid), 0);
    return rc == 0 || errno == EPERM;
}

int64_t unixTimeMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::vector<std::pair<std::string, std::string>> buildPipeWireNullSinkProperties() {
    const std::string quantum = std::to_string(LINUX_PW_VIRTUAL_SINK_QUANTUM);
    return {
        {"factory.name", "support.null-audio-sink"},
        {"node.name", LINUX_VIRTUAL_SINK_NAME},
        {"node.description", LINUX_VIRTUAL_SINK_DESC},
        {"media.class", "Audio/Sink"},
        {"audio.channels", "2"},
        {"audio.position", "[ FL FR ]"},
        {"audio.rate", "48000"},
        {"node.force-quantum", quantum},
        {"clock.quantum-limit", quantum},
        {"node.driver", "true"},
        {"object.linger", "false"},
        {"monitor.channel-volumes", "true"},
    };
}

std::string defaultLinuxAudioJournalPath() {
    const char* const xdg = std::getenv("XDG_STATE_HOME");
    std::string stateHome = xdg != nullptr ? std::string(xdg) : std::string();
    if (stateHome.empty()) {
        const char* const home = std::getenv("HOME");
        stateHome = (home != nullptr && home[0] != '\0') ? (std::string(home) + "/.local/state")
                                                         : std::string("/tmp");
    }
    return stateHome + "/satellite/audio_state_journal.json";
}

struct LinuxVirtualAudioSink::Impl {
    PwNullSinkApi pw;
    PwThreadLoop* loop = nullptr;
    PwContext* context = nullptr;
    PwCore* core = nullptr;
    PwProxy* nodeProxy = nullptr;
    std::string previousDefaultSink;
    bool defaultSwitched = false;

    void teardown() {
        if (defaultSwitched && !previousDefaultSink.empty()) {
            static_cast<void>(queryAndOptionallySetPulseDefaultSink(nullptr, &previousDefaultSink));
            defaultSwitched = false;
        }
        if (loop != nullptr) {
            pw.threadLoopLock(loop);
            if (nodeProxy != nullptr) {
                pw.proxyDestroy(nodeProxy);
                nodeProxy = nullptr;
            }
            pw.threadLoopUnlock(loop);
            pw.threadLoopStop(loop);
        }
        if (core != nullptr) {
            pw.coreDisconnect(core);
            core = nullptr;
        }
        if (context != nullptr) {
            pw.contextDestroy(context);
            context = nullptr;
        }
        if (loop != nullptr) {
            pw.threadLoopDestroy(loop);
            loop = nullptr;
        }
    }
};

LinuxVirtualAudioSink::LinuxVirtualAudioSink(std::string journalPathOverride)
    : journalPath_(journalPathOverride.empty() ? defaultLinuxAudioJournalPath()
                                               : std::move(journalPathOverride)) {}

LinuxVirtualAudioSink::~LinuxVirtualAudioSink() { deactivate(); }

bool LinuxVirtualAudioSink::recoverFromDirtyJournalOnStartup(std::string& errorDetail) {
    errorDetail.clear();
    std::string raw;
    if (!readPosixFile(journalPath_, raw)) return true;
    const std::optional<AudioStateJournal> parsed = parseAudioStateJournal(raw);
    if (!parsed) return true;

    const auto selfPid = static_cast<uint64_t>(::getpid());
    if (!shouldReplayAudioJournal(*parsed, selfPid, isLinuxPidAlive(parsed->ownerPid),
                                  currentLinuxBootId())) {
        return true;
    }

    bool ok = true;
    if (!parsed->previousDefaultDeviceName.empty() &&
        parsed->previousDefaultDeviceName != LINUX_VIRTUAL_SINK_NAME) {
        ok = queryAndOptionallySetPulseDefaultSink(nullptr, &parsed->previousDefaultDeviceName);
        if (!ok) errorDetail = "Failed to restore previous default Linux audio sink from journal";
    }
    AudioStateJournal cleared = *parsed;
    cleared.dirty = false;
    static_cast<void>(atomicWritePosixFile(journalPath_, serializeAudioStateJournal(cleared)));
    return ok;
}

bool LinuxVirtualAudioSink::activate(std::string& errorDetail) {
    deactivate();
    errorDetail.clear();

    auto st = std::make_unique<Impl>();
    if (!st->pw.load()) {
        errorDetail = "libpipewire-0.3.so.0 unavailable";
        return false;
    }

    ensurePwOnce(st->pw.init);
    st->loop = st->pw.threadLoopNew("satellite-pw-nullsink", nullptr);
    if (st->loop == nullptr) {
        errorDetail = "Failed to create PipeWire thread loop for null sink";
        return false;
    }
    st->context = st->pw.contextNew(st->pw.threadLoopGetLoop(st->loop), nullptr, 0U);
    if (st->context == nullptr) {
        st->teardown();
        errorDetail = "Failed to create PipeWire context for null sink";
        return false;
    }
    st->core = st->pw.contextConnect(st->context, nullptr, 0U);
    if (st->core == nullptr) {
        st->teardown();
        errorDetail = "Could not connect to PipeWire daemon for null sink";
        return false;
    }

    // Create the in-process PipeWire null-audio-sink via the frozen PipeWire 0.3
    // pw_core_methods::create_object interface. Because object.linger="false",
    // PipeWire destroys this sink immediately if Satellite exits or crashes.
    const std::vector<std::pair<std::string, std::string>> propPairs =
        buildPipeWireNullSinkProperties();
    std::vector<SpaDictItem> items;
    items.reserve(propPairs.size());
    for (const auto& kv : propPairs) items.push_back({kv.first.c_str(), kv.second.c_str()});
    const SpaDict dict{0U, static_cast<uint32_t>(items.size()), items.data()};

    const auto* const iface = reinterpret_cast<const SpaInterface*>(st->core);
    const auto* const methods =
        iface != nullptr ? static_cast<const PwCoreMethods*>(iface->cb.funcs) : nullptr;
    if (iface == nullptr || methods == nullptr || methods->createObject == nullptr) {
        st->teardown();
        errorDetail = "PipeWire core create_object interface unavailable";
        return false;
    }

    void* const created = methods->createObject(
        iface->cb.data, "adapter", "PipeWire:Interface:Node", PW_VERSION_NODE, &dict, 0U);
    if (created == nullptr) {
        st->teardown();
        errorDetail = "PipeWire failed to instantiate support.null-audio-sink";
        return false;
    }
    st->nodeProxy = static_cast<PwProxy*>(created);

    if (st->pw.threadLoopStart(st->loop) < 0) {
        st->teardown();
        errorDetail = "Failed to start PipeWire null-sink thread loop";
        return false;
    }

    // Save prior default sink into atomic audio_state_journal.json BEFORE switching.
    std::string priorSink;
    if (queryAndOptionallySetPulseDefaultSink(&priorSink, nullptr) && !priorSink.empty() &&
        priorSink != LINUX_VIRTUAL_SINK_NAME) {
        AudioStateJournal journal;
        journal.version = TOPOLOGY_JOURNAL_VERSION;
        journal.dirty = true;
        journal.ownerPid = static_cast<uint64_t>(::getpid());
        journal.bootId = currentLinuxBootId();
        journal.startedAtMs = unixTimeMs();
        journal.platform = "linux";
        journal.previousDefaultDeviceId = priorSink;
        journal.previousDefaultDeviceName = priorSink;
        journal.virtualSinkName = LINUX_VIRTUAL_SINK_NAME;
        static_cast<void>(atomicWritePosixFile(journalPath_, serializeAudioStateJournal(journal)));

        const std::string targetSink(LINUX_VIRTUAL_SINK_NAME);
        if (queryAndOptionallySetPulseDefaultSink(nullptr, &targetSink)) {
            st->previousDefaultSink = priorSink;
            st->defaultSwitched = true;
        }
    }

    impl_ = std::move(st);
    return true;
}

void LinuxVirtualAudioSink::deactivate() noexcept {
    try {
        if (!impl_) return;
        impl_->teardown();
        impl_.reset();

        std::string raw;
        if (readPosixFile(journalPath_, raw)) {
            if (const std::optional<AudioStateJournal> parsed = parseAudioStateJournal(raw)) {
                AudioStateJournal cleared = *parsed;
                cleared.dirty = false;
                static_cast<void>(
                    atomicWritePosixFile(journalPath_, serializeAudioStateJournal(cleared)));
            }
        }
    } catch (...) { impl_.reset(); }
}

bool LinuxVirtualAudioSink::active() const noexcept {
    return impl_ != nullptr && impl_->nodeProxy != nullptr;
}

} // namespace satellite::screen::linuxos
