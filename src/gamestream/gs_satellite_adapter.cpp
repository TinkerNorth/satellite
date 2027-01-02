// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_satellite_adapter.h"

#include "core/checked_io.h"
#include "core/screen/app_table.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "net/sha256_util.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <utility>

namespace satellite::gamestream {
namespace {

constexpr uint32_t DESKTOP_GAMESTREAM_ID = 1U;
constexpr size_t MAX_CLIPBOARD_BYTES = 65536U;
constexpr int64_t PING_REPOLL_INTERVAL_MS = 500;

int64_t steadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool shouldPollPeerPing(bool hasPeer, std::atomic<int64_t>& lastPollMs) noexcept {
    if (!hasPeer) { return true; }
    const int64_t nowMs = steadyNowMs();
    const int64_t prevMs = lastPollMs.load(std::memory_order_relaxed);
    if (nowMs - prevMs < PING_REPOLL_INTERVAL_MS) { return false; }
    lastPollMs.store(nowMs, std::memory_order_relaxed);
    return true;
}

uint32_t fnv1a32(std::string_view s) noexcept {
    uint32_t h = 2166136261U;
    for (const char c : s) {
        h ^= static_cast<uint8_t>(c);
        h *= 16777619U;
    }
    return h;
}

uint32_t deriveNumericAppId(std::string_view appId,
                            const std::unordered_map<uint32_t, std::string>& used) {
    if (appId.empty() || appId == screen::DESKTOP_APP_ID) { return DESKTOP_GAMESTREAM_ID; }
    uint32_t id = (fnv1a32(appId) & 0x7FFFFFFFU);
    if (id < 2U) { id += 2U; }
    while (true) {
        const auto it = used.find(id);
        if (it == used.end() || it->second == appId) { return id; }
        id = (id == 0x7FFFFFFFU) ? 2U : (id + 1U);
    }
}

uint16_t deriveHttpsPort(uint16_t httpPort) noexcept {
    if (httpPort == 0U) { return 0U; }
    return httpPort > 5U ? static_cast<uint16_t>(httpPort - 5U) : DEFAULT_HTTPS_PORT;
}

uint8_t channelsFromSurroundInfo(uint32_t surroundAudioInfo) noexcept {
    const uint32_t ch = surroundAudioInfo & 0xFFU;
    if (ch == 6U || ch == 8U) { return static_cast<uint8_t>(ch); }
    return 2U;
}

screen::VideoCodec mapBitStreamFormat(BitStreamFormat fmt) noexcept {
    switch (fmt) {
    case BitStreamFormat::Hevc:
        return screen::VideoCodec::Hevc;
    case BitStreamFormat::Av1:
        return screen::VideoCodec::Av1;
    case BitStreamFormat::PyroWave:
        return screen::VideoCodec::PyroWave;
    case BitStreamFormat::H264:
        return screen::VideoCodec::H264;
    }
    return screen::VideoCodec::H264;
}

GamepadIdentity mapMoonlightControllerIdentity(const ControllerArrivalEvent& ev) noexcept {
    // Moonlight / Limelight LI_CTYPE_* constants:
    // 0 = unknown, 1 = Xbox, 2 = PlayStation, 3 = Nintendo.
    if (ev.type == 3U) { return GamepadIdentity::SwitchPro; }
    if (ev.type == 2U) {
        // Capabilities bit 0x20 / 0x04 / 0x08 indicate PlayStation DualSense / DS4 features.
        // Prefer DualSense when adaptive trigger or extended motion/RGB caps are set.
        if ((ev.capabilities & 0x40U) != 0U || (ev.supportedButtons & 0x00200000U) != 0U) {
            return GamepadIdentity::DualSense;
        }
        return GamepadIdentity::DS4;
    }
    return GamepadIdentity::Xbox;
}

uint16_t clampNormalizedU16(float v) noexcept {
    if (!std::isfinite(v)) { return 0U; }
    const float clamped = std::clamp(v, 0.0F, 1.0F);
    return static_cast<uint16_t>(std::lround(clamped * 65535.0F));
}

int16_t clampSigned16(float v) noexcept {
    if (!std::isfinite(v)) { return 0; }
    const float clamped = std::clamp(v, -32768.0F, 32767.0F);
    return static_cast<int16_t>(std::lround(clamped));
}

uint32_t mapExtendedButtons(uint32_t moonlightButtons) noexcept {
    uint32_t ext = 0U;
    if ((moonlightButtons & 0x00010000U) != 0U) { ext |= EXT_BUTTON_RIGHT_PADDLE1; }
    if ((moonlightButtons & 0x00020000U) != 0U) { ext |= EXT_BUTTON_LEFT_PADDLE1; }
    if ((moonlightButtons & 0x00040000U) != 0U) { ext |= EXT_BUTTON_RIGHT_PADDLE2; }
    if ((moonlightButtons & 0x00080000U) != 0U) { ext |= EXT_BUTTON_LEFT_PADDLE2; }
    if ((moonlightButtons & 0x00100000U) != 0U) { ext |= EXT_BUTTON_LEFT_PAD_CLICK; }
    if ((moonlightButtons & 0x00200000U) != 0U) { ext |= EXT_BUTTON_MISC1; }
    return ext;
}

uint8_t mapMoonlightBatteryStatus(uint8_t state) noexcept {
    // Moonlight LI_BATTERY_STATE_*: 0=unknown, 1=notPresent, 2=discharging,
    // 3=charging, 4=notCharging, 5=full.
    switch (state) {
    case 2U:
        return BATTERY_STATUS_DISCHARGING;
    case 3U:
        return BATTERY_STATUS_CHARGING;
    case 5U:
        return BATTERY_STATUS_FULL;
    case 1U:
    case 4U:
        return BATTERY_STATUS_WIRED;
    default:
        return BATTERY_STATUS_UNKNOWN;
    }
}

uint32_t codecMaskFromOverview(const screen::ScreenOverview& ov) noexcept {
    if (ov.screen.encoderCount == 0U) {
        return SCM_H264 | SCM_HEVC | SCM_HEVC_MAIN10 | SCM_AV1_MAIN8 | SCM_AV1_MAIN10;
    }
    uint32_t mask = 0U;
    const size_t n = std::min<size_t>(ov.screen.encoderCount, ov.screen.encoders.size());
    for (size_t i = 0U; i < n; ++i) {
        const auto& enc = ov.screen.encoders[i];
        switch (enc.codec) {
        case screen::VideoCodec::H264:
            mask |= SCM_H264;
            if (enc.chroma444) { mask |= SCM_H264_HIGH8_444; }
            break;
        case screen::VideoCodec::Hevc:
            mask |= SCM_HEVC;
            if (enc.hdr10 || ov.hdr10Supported) { mask |= SCM_HEVC_MAIN10; }
            if (enc.chroma444) {
                mask |= SCM_HEVC_REXT8_444;
                if (enc.hdr10 || ov.hdr10Supported) { mask |= SCM_HEVC_REXT10_444; }
            }
            break;
        case screen::VideoCodec::Av1:
            mask |= SCM_AV1_MAIN8;
            if (enc.hdr10 || ov.hdr10Supported) { mask |= SCM_AV1_MAIN10; }
            if (enc.chroma444) {
                mask |= SCM_AV1_HIGH8_444;
                if (enc.hdr10 || ov.hdr10Supported) { mask |= SCM_AV1_HIGH10_444; }
            }
            break;
        case screen::VideoCodec::PyroWave:
            mask |= SCM_PYROWAVE_8;
            if (enc.hdr10 || ov.hdr10Supported) { mask |= SCM_PYROWAVE_10; }
            break;
        }
    }
    return mask != 0U ? mask : SCM_H264;
}

} // namespace

uint16_t vkCodeToHidUsage(uint16_t vk) noexcept {
    if (vk >= 0x41U && vk <= 0x5AU) { return static_cast<uint16_t>(0x04U + (vk - 0x41U)); } // A..Z
    if (vk >= 0x31U && vk <= 0x39U) { return static_cast<uint16_t>(0x1EU + (vk - 0x31U)); } // 1..9
    if (vk == 0x30U) { return 0x27U; }                                                      // 0
    if (vk >= 0x70U && vk <= 0x7BU) {
        return static_cast<uint16_t>(0x3AU + (vk - 0x70U));
    } // F1..F12
    switch (vk) {
    case 0x0DU:
        return 0x28U; // VK_RETURN
    case 0x1BU:
        return 0x29U; // VK_ESCAPE
    case 0x08U:
        return 0x2AU; // VK_BACK
    case 0x09U:
        return 0x2BU; // VK_TAB
    case 0x20U:
        return 0x2CU; // VK_SPACE
    case 0xBDU:
        return 0x2DU; // VK_OEM_MINUS
    case 0xBBU:
        return 0x2EU; // VK_OEM_PLUS
    case 0xDBU:
        return 0x2FU; // VK_OEM_4 ([)
    case 0xDDU:
        return 0x30U; // VK_OEM_6 (])
    case 0xDCU:
        return 0x31U; // VK_OEM_5 (\)
    case 0xBAU:
        return 0x33U; // VK_OEM_1 (;)
    case 0xDEU:
        return 0x34U; // VK_OEM_7 (')
    case 0xC0U:
        return 0x35U; // VK_OEM_3 (`)
    case 0xBCU:
        return 0x36U; // VK_OEM_COMMA
    case 0xBEU:
        return 0x37U; // VK_OEM_PERIOD
    case 0xBFU:
        return 0x38U; // VK_OEM_2 (/)
    case 0x14U:
        return 0x39U; // VK_CAPITAL
    case 0x2DU:
        return 0x49U; // VK_INSERT
    case 0x24U:
        return 0x4AU; // VK_HOME
    case 0x21U:
        return 0x4BU; // VK_PRIOR (PageUp)
    case 0x2EU:
        return 0x4CU; // VK_DELETE
    case 0x23U:
        return 0x4DU; // VK_END
    case 0x22U:
        return 0x4EU; // VK_NEXT (PageDown)
    case 0x27U:
        return 0x4FU; // VK_RIGHT
    case 0x25U:
        return 0x50U; // VK_LEFT
    case 0x28U:
        return 0x51U; // VK_DOWN
    case 0x26U:
        return 0x52U; // VK_UP
    case 0x11U:
    case 0xA2U:
        return 0xE0U; // VK_CONTROL / VK_LCONTROL
    case 0x10U:
    case 0xA0U:
        return 0xE1U; // VK_SHIFT / VK_LSHIFT
    case 0x12U:
    case 0xA4U:
        return 0xE2U; // VK_MENU / VK_LMENU
    case 0x5BU:
        return 0xE3U; // VK_LWIN
    case 0xA3U:
        return 0xE4U; // VK_RCONTROL
    case 0xA1U:
        return 0xE5U; // VK_RSHIFT
    case 0xA5U:
        return 0xE6U; // VK_RMENU
    case 0x5CU:
        return 0xE7U; // VK_RWIN
    default:
        return 0U;
    }
}

std::string formatMachineIdAsUuid(std::string_view raw) {
    if (raw.size() == 32U) {
        std::string uuid;
        uuid.reserve(36U);
        uuid.append(raw.substr(0, 8));
        uuid.push_back('-');
        uuid.append(raw.substr(8, 4));
        uuid.push_back('-');
        uuid.append(raw.substr(12, 4));
        uuid.push_back('-');
        uuid.append(raw.substr(16, 4));
        uuid.push_back('-');
        uuid.append(raw.substr(20, 12));
        return uuid;
    }
    return std::string(raw);
}

GameStreamHostOptions
GameStreamSatelliteAdapter::makeHostOptions(const GameStreamSatelliteOptions& options) {
    GameStreamHostOptions out;
    out.isolatedTrustDir = options.isolatedTrustDir;
    out.bindHost = options.bindHost;
    out.enableMdns = options.enableMdns;
    out.useEphemeralPortsForTest = options.useEphemeralPortsForTest;
    out.identity.hostName = options.hostName.empty() ? "Satellite" : options.hostName;
    out.identity.uniqueId = formatMachineIdAsUuid(options.uniqueId);
    out.identity.macAddress = options.macAddress.empty() ? "00:00:00:00:00:00" : options.macAddress;
    out.identity.localIp = options.localIp.empty() ? "127.0.0.1" : options.localIp;
    out.identity.maxControllerSlots = static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS);
    return out;
}

GameStreamSatelliteAdapter::GameStreamSatelliteAdapter(GameStreamSatelliteOptions options,
                                                       SessionService& sessions,
                                                       screen::IExternalMediaHost* screen,
                                                       ILogPort* log)
    : options_(std::move(options)), sessions_(sessions), screen_(screen), log_(log),
      clipboardBuf_(std::make_unique<char[]>(MAX_CLIPBOARD_BYTES)),
      host_(makeHostOptions(options_), this, this, this) {
    for (auto& s : slotSerial_) { s.store(0U, std::memory_order_relaxed); }
    for (auto& id : slotIdentity_) {
        id.store(static_cast<uint8_t>(GamepadIdentity::Xbox), std::memory_order_relaxed);
    }
    for (auto& p : slotPlugPending_) { p.store(false, std::memory_order_relaxed); }
    for (auto& m : serialToSlot_) { m.store(0xFFU, std::memory_order_relaxed); }
    for (auto& seq : pendingGamepadSeq_) { seq.store(0U, std::memory_order_relaxed); }
    for (auto& g : hasPendingGamepad_) { g.store(false, std::memory_order_relaxed); }

    feedbackCallbacks_.user = this;
    feedbackCallbacks_.onRumble = &GameStreamSatelliteAdapter::onBackendRumbleThunk;
    feedbackCallbacks_.onLightbar = &GameStreamSatelliteAdapter::onBackendLightbarThunk;
    feedbackCallbacks_.onTriggerEffects = &GameStreamSatelliteAdapter::onBackendTriggersThunk;
    feedbackCallbacks_.onPlayerLeds = &GameStreamSatelliteAdapter::onBackendPlayerLedsThunk;

    if (screen_ != nullptr) {
        screen_->setExternalStopCallback([this] { stopSession(); });
    }
}

GameStreamSatelliteAdapter::~GameStreamSatelliteAdapter() {
    if (screen_ != nullptr) { screen_->setExternalStopCallback({}); }
    try {
        stop();
    } catch (const std::exception& e) {
        satellite::io::stderrWritten(
            std::fprintf(stderr, "gamestream: shutdown error: %s\n", e.what()));
    } catch (...) {
        satellite::io::stderrWritten(std::fprintf(stderr, "gamestream: shutdown error\n"));
    }
}

void GameStreamSatelliteAdapter::note(LogLevel level, const std::string& message) const {
    if (log_ != nullptr) { log_->logMsg(level, "gamestream", message); }
}

HostIdentity GameStreamSatelliteAdapter::buildLiveIdentity(uint16_t httpPort,
                                                           bool allowDoubleRefresh) const {
    HostIdentity id = makeHostOptions(options_).identity;
    if (options_.refreshIdentity) { options_.refreshIdentity(id); }

    if (options_.useEphemeralPortsForTest || httpPort == 0U) {
        id.httpPort = 0U;
        id.httpsPort = 0U;
        id.videoPort = 0U;
        id.controlPort = 0U;
        id.audioPort = 0U;
        id.rtspPort = 0U;
    } else {
        id.httpPort = httpPort;
        id.httpsPort = deriveHttpsPort(httpPort);
        id.videoPort = static_cast<uint16_t>(httpPort + 9U);
        id.controlPort = static_cast<uint16_t>(httpPort + 10U);
        id.audioPort = static_cast<uint16_t>(httpPort + 11U);
        id.rtspPort = static_cast<uint16_t>(httpPort + 21U);
    }
    id.doubleRefreshSupported = allowDoubleRefresh;

    if (screen_ != nullptr) {
        const screen::ScreenOverview ov = screen_->overview();
        id.codecModeSupport = codecMaskFromOverview(ov);
        id.hdrSupported = ov.hdr10Supported;
        id.virtualDisplaySupported =
            (ov.virtualDisplayDriver.id != screen::VirtualDisplayDriverId::None &&
             ov.virtualDisplayDriver.installed);
        if (ov.screen.width >= 640U && ov.screen.height >= 480U) {
            const uint32_t hz = ov.screen.refreshHz > 0U ? ov.screen.refreshHz : 60U;
            const bool alreadyListed = std::any_of(
                id.displayModes.begin(), id.displayModes.end(), [&](const DisplayModeSpec& m) {
                    return m.width == ov.screen.width && m.height == ov.screen.height &&
                           m.refreshRate == hz;
                });
            if (!alreadyListed) {
                id.displayModes.insert(id.displayModes.begin(),
                                       DisplayModeSpec{ov.screen.width, ov.screen.height, hz});
            }
        }
    }
    return id;
}

// Said in the log once, however often it is tried.
bool GameStreamSatelliteAdapter::fail(const std::string& why) {
    {
        std::lock_guard<TrackedMutex> lock(stateMutex_);
        if (lastError_ == why) { return false; }
        lastError_ = why;
    }
    note(LogLevel::ERR, why);
    return false;
}

bool GameStreamSatelliteAdapter::start(uint16_t httpPort, bool allowDoubleRefresh) {
    const std::lock_guard<std::mutex> starting(startStopMutex_);
    const uint16_t targetHttp =
        options_.useEphemeralPortsForTest ? 0U : (httpPort != 0U ? httpPort : DEFAULT_HTTP_PORT);
    // Probe screen overview & refresh network identity outside stateMutex_ to avoid lock nesting.
    const HostIdentity id = buildLiveIdentity(targetHttp, allowDoubleRefresh);
    bool portsChanged = false;
    {
        std::lock_guard<TrackedMutex> lock(stateMutex_);
        portsChanged = host_.isEnabled() && !options_.useEphemeralPortsForTest &&
                       targetHttp != configuredHttpPort_;
        configuredHttpPort_ = targetHttp;
        configuredHttpsPort_ = deriveHttpsPort(targetHttp);
        allowDoubleRefresh_.store(allowDoubleRefresh, std::memory_order_release);
    }

    // Perform network socket teardown/bind & thread starts outside stateMutex_.
    if (portsChanged) { host_.setEnabled(false); }
    host_.updateHostIdentity(id);

    // Without its id or its certificate, every client would take this PC for another one.
    if (id.uniqueId.empty() || !host_.start()) {
        return fail("GameStream's certificate or its pairings cannot be read");
    }
    if (const auto before = std::exchange(logged_, host_.trustStore().notice());
        logged_ && logged_ != before) {
        note(LogLevel::WARN, logLineOf(*logged_));
    }

    startPlugWorker();
    if (!host_.setEnabled(true)) {
        return fail("failed to bind GameStream listeners on port " + std::to_string(targetHttp));
    }

    {
        std::lock_guard<TrackedMutex> lock(stateMutex_);
        lastError_.clear();
    }
    note(LogLevel::INFO, "GameStream host listening on HTTP " + std::to_string(host_.httpPort()) +
                             " / HTTPS " + std::to_string(host_.httpsPort()) + " / RTSP " +
                             std::to_string(host_.rtspPort()));
    return true;
}

void GameStreamSatelliteAdapter::stop() {
    const std::lock_guard<std::mutex> stopping(startStopMutex_);
    const bool wasRunning = host_.isEnabled();
    // Perform all host/media teardown and thread joins strictly outside stateMutex_.
    // Stopping the host first joins HTTP/HTTPS/RTSP threads and tears down any
    // active session before stopping external media, preventing a concurrent
    // RTSP PLAY from re-enabling streamingReady_ after drain.
    host_.setEnabled(false);
    host_.stop();
    stopMediaCapture();
    pendingHdrPush_.store(0U, std::memory_order_release);
    lastHdrEnabled_.store(false, std::memory_order_release);
    externalMediaStarted_.store(false, std::memory_order_release);
    activeAppId_.store(0U, std::memory_order_release);
    if (screen_ != nullptr) { screen_->stopExternalMedia(); }
    stopPlugWorker();
    releaseAllVirtualControllers();
    sessions_.gamepadBackend().releaseAllKeys();
    mouseButtonsMask_.store(0U, std::memory_order_release);
    if (wasRunning) { note(LogLevel::INFO, "GameStream host stopped"); }
}

satellite::GameStreamStatus GameStreamSatelliteAdapter::status() const {
    const auto pairedCount = static_cast<uint32_t>(host_.clients().size());
    std::lock_guard<TrackedMutex> lock(stateMutex_);
    satellite::GameStreamStatus st;
    st.compiled = true;
    const bool running = host_.isEnabled();
    st.enabled = running;
    st.running = running;
    st.httpPort = running ? host_.httpPort() : configuredHttpPort_;
    st.httpsPort = running ? host_.httpsPort() : configuredHttpsPort_;
    st.pairedClients = pairedCount;
    st.activeSessions =
        (host_.hasActiveSession() || activeAppId_.load(std::memory_order_acquire) != 0U) ? 1U : 0U;
    st.lastError = lastError_;
    return st;
}

bool GameStreamSatelliteAdapter::submitPin(const std::string& pin) {
    return host_.openPairingWindow(pin, 120U);
}

// ── IGameStreamAppCatalog ────────────────────────────────────────────────────
std::vector<AppEntry> GameStreamSatelliteAdapter::listApps() const {
    std::vector<screen::FoundApp> found;
    bool hdr = true;
    if (screen_ != nullptr) {
        const auto lib = screen_->library();
        found = lib.apps;
        const auto ov = screen_->overview();
        hdr = ov.hdr10Supported;
        if (found.empty()) {
            for (const auto& shown : ov.apps) { found.push_back(shown.app); }
        }
    }

    if (found.empty()) {
        screen::FoundApp desktop;
        desktop.id = std::string(screen::DESKTOP_APP_ID);
        desktop.name = "Desktop";
        desktop.sessionModeHint = "desktop";
        found.push_back(std::move(desktop));
    }

    std::lock_guard<TrackedMutex> lock(catalogMutex_);
    appIdToString_.clear();
    std::vector<AppEntry> out;
    out.reserve(found.size());
    for (const auto& app : found) {
        const uint32_t numericId = deriveNumericAppId(app.id, appIdToString_);
        appIdToString_[numericId] = app.id;
        AppEntry entry;
        entry.id = numericId;
        entry.title = app.name.empty() ? app.id : app.name;
        entry.hdrSupported = hdr;
        entry.virtualDisplayDefault = (app.sessionModeHint == "game");
        out.push_back(std::move(entry));
    }
    return out;
}

std::string GameStreamSatelliteAdapter::resolveAppIdString(uint32_t appId) const {
    if (appId == 0U || appId == DESKTOP_GAMESTREAM_ID) {
        return std::string(screen::DESKTOP_APP_ID);
    }
    {
        std::lock_guard<TrackedMutex> lock(catalogMutex_);
        const auto it = appIdToString_.find(appId);
        if (it != appIdToString_.end()) { return it->second; }
    }
    // Refresh catalog once in case /launch or /appasset arrived before /applist.
    (void)listApps();
    std::lock_guard<TrackedMutex> lock(catalogMutex_);
    const auto it = appIdToString_.find(appId);
    return it != appIdToString_.end() ? it->second : std::string(screen::DESKTOP_APP_ID);
}

std::vector<uint8_t> GameStreamSatelliteAdapter::getAppAssetPng(uint32_t appId) const {
    if (screen_ == nullptr) { return {}; }
    const std::string idStr = resolveAppIdString(appId);
    for (const std::string_view variant : {"capsule", "hero", "icon"}) {
        if (const auto art = screen_->appArt(idStr, variant); art && !art->bytes.empty()) {
            return {art->bytes.begin(), art->bytes.end()};
        }
    }
    return {};
}

// ── IGameStreamMediaBridge + IExternalMediaSink ──────────────────────────────
screen::ExternalMediaRequest
GameStreamSatelliteAdapter::buildExternalRequestLocked(const LaunchRequest& launch,
                                                       const RtspSessionParams* rtsp,
                                                       const std::string& resolvedAppId) const {
    screen::ExternalMediaRequest req;
    req.appId = resolvedAppId;
    req.clientIdentitySlot =
        screen::deriveClientIdentitySlot("gamestream", launch.clientUuid, &net::sha256Chunks);
    req.matchClientMode = true;

    const bool allowDouble = allowDoubleRefresh_.load(std::memory_order_acquire);
    if (rtsp != nullptr) {
        req.video.codec = mapBitStreamFormat(rtsp->bitStreamFormat);
        req.video.width = rtsp->clientViewportWd > 0U ? rtsp->clientViewportWd : launch.width;
        req.video.height = rtsp->clientViewportHt > 0U ? rtsp->clientViewportHt : launch.height;
        req.video.fps = rtsp->maxFps > 0U ? rtsp->maxFps : launch.fps;
        req.video.hdr10 = (rtsp->dynamicRangeMode != 0U);
        req.video.bitDepth = req.video.hdr10 ? 10U : 8U;
        req.video.chroma = (rtsp->chromaSamplingType != 0U) ? screen::ChromaSubsampling::Yuv444
                                                            : screen::ChromaSubsampling::Yuv420;
        req.initialBitrateBps =
            uint64_t{std::max<uint32_t>(rtsp->configuredBitrateKbps, 500U)} * 1000ULL;
        req.minBitrateBps = uint64_t{std::max<uint32_t>(rtsp->minBitrateKbps, 500U)} * 1000ULL;
        req.maxBitrateBps =
            uint64_t{std::max({rtsp->maxBitrateKbps, rtsp->configuredBitrateKbps, 500U})} * 1000ULL;
        const bool useVdd = rtsp->virtualDisplay || launch.virtualDisplay;
        req.displayStrategy =
            useVdd ? screen::DisplayStrategy::VirtualCapture : screen::DisplayStrategy::Auto;
        req.video.displayMode = req.displayStrategy;
        const bool useDouble = allowDouble && (rtsp->doubleRefresh || launch.doubleRefresh);
        req.refreshMultiplier =
            useDouble ? screen::RefreshMultiplier::X2 : screen::RefreshMultiplier::X1;
        req.hdrMode = req.video.hdr10 ? screen::HdrMode::Hdr10 : screen::HdrMode::Sdr;
        req.audioChannels = launch.localAudioPlayMode
                                ? 0U
                                : static_cast<uint8_t>(
                                      (rtsp->audioNumChannels == 6U || rtsp->audioNumChannels == 8U)
                                          ? rtsp->audioNumChannels
                                          : 2U);
    } else {
        req.video.codec = screen::VideoCodec::H264;
        req.video.width = launch.width > 0U ? launch.width : 1920U;
        req.video.height = launch.height > 0U ? launch.height : 1080U;
        req.video.fps = launch.fps > 0U ? launch.fps : 60U;
        req.video.hdr10 = launch.hdrMode;
        req.video.bitDepth = launch.hdrMode ? 10U : 8U;
        req.displayStrategy = launch.virtualDisplay ? screen::DisplayStrategy::VirtualCapture
                                                    : screen::DisplayStrategy::Auto;
        req.video.displayMode = req.displayStrategy;
        req.refreshMultiplier = (allowDouble && launch.doubleRefresh)
                                    ? screen::RefreshMultiplier::X2
                                    : screen::RefreshMultiplier::X1;
        req.hdrMode = launch.hdrMode ? screen::HdrMode::Hdr10 : screen::HdrMode::Sdr;
        req.audioChannels =
            launch.localAudioPlayMode ? 0U : channelsFromSurroundInfo(launch.surroundAudioInfo);
    }
    return req;
}

bool GameStreamSatelliteAdapter::startSession(const LaunchRequest& request) {
    // On /resume while external media is already active, keep the virtual display and app
    // alive and reconfigure via ScreenService::updateExternalMedia() rather than tearing down.
    const bool resumingLive = request.resume &&
                              externalMediaStarted_.load(std::memory_order_acquire) &&
                              activeAppId_.load(std::memory_order_acquire) != 0U;
    stopMediaCapture();
    if (resumingLive) {
        const uint32_t effectiveAppId =
            request.appId != 0U ? request.appId : activeAppId_.load(std::memory_order_acquire);
        const std::string appIdStr = resolveAppIdString(effectiveAppId);
        screen::ExternalMediaRequest extReq;
        {
            std::lock_guard<TrackedMutex> lock(stateMutex_);
            activeLaunch_ = request;
            activeLaunch_.appId = effectiveAppId;
            // Clear stale prior RTSP params so /resume query parameters (mode=, hdrMode=)
            // take effect cleanly until the new RTSP ANNOUNCE arrives.
            hasRtspParams_ = false;
            activeRtsp_ = RtspSessionParams{};
            if (request.fps > 0U) { activeFps_.store(request.fps, std::memory_order_release); }
            extReq = buildExternalRequestLocked(activeLaunch_, nullptr, appIdStr);
            extReq.launchApp = false;
        }
        if (screen_ != nullptr) { (void)screen_->updateExternalMedia(extReq); }
        return true;
    }

    externalMediaStarted_.store(false, std::memory_order_release);
    pendingHdrPush_.store(0U, std::memory_order_release);
    lastHdrEnabled_.store(false, std::memory_order_release);
    if (screen_ != nullptr) { screen_->stopExternalMedia(); }

    const std::string appIdStr = resolveAppIdString(request.appId);
    {
        std::lock_guard<TrackedMutex> lock(stateMutex_);
        activeLaunch_ = request;
        hasRtspParams_ = false;
        activeRtsp_ = RtspSessionParams{};
        activeAppId_.store(request.appId, std::memory_order_release);
        activeFps_.store(std::max<uint32_t>(request.fps, 1U), std::memory_order_release);
        videoFrameCounter_.store(0U, std::memory_order_release);
    }
    if (screen_ != nullptr) { screen_->launchExternalApp(appIdStr); }
    return true;
}

bool GameStreamSatelliteAdapter::applyStreamParams(const RtspSessionParams& params) {
    {
        std::lock_guard<TrackedMutex> lock(stateMutex_);
        activeRtsp_ = params;
        hasRtspParams_ = true;
        if (params.maxFps > 0U) { activeFps_.store(params.maxFps, std::memory_order_release); }
    }
    if (screen_ != nullptr && externalMediaStarted_.load(std::memory_order_acquire) &&
        params.configuredBitrateKbps > 0U) {
        screen_->setExternalTargetBitrateBps(uint64_t{params.configuredBitrateKbps} * 1000ULL);
    }
    return true;
}

void GameStreamSatelliteAdapter::stopMediaCapture() {
    streamingReady_.store(false, std::memory_order_seq_cst);
    while (mediaCallbackInFlight_.load(std::memory_order_seq_cst) != 0U) {
        std::this_thread::yield();
    }
}

void GameStreamSatelliteAdapter::emitHdrModePacket(uint8_t hdrPush) noexcept {
    if (hdrPush == 1U) {
        HdrMetadata meta;
        meta.maxDisplayLuminance = 1000U;
        meta.minDisplayLuminance = 50U;
        meta.maxContentLightLevel = 1000U;
        meta.maxFrameAverageLightLevel = 400U;
        (void)host_.pushHdrMode(true, meta);
    } else if (hdrPush == 2U) {
        // Zero one-way HDR10 latch: explicitly signal SDR transition over ENet control channel.
        (void)host_.pushHdrMode(false, HdrMetadata{});
    }
}

void GameStreamSatelliteAdapter::flushPendingHdrPush() noexcept {
    emitHdrModePacket(pendingHdrPush_.exchange(0U, std::memory_order_acq_rel));
}

bool GameStreamSatelliteAdapter::beginStreaming(const RtspSessionParams& params) {
    const std::string appIdStr = resolveAppIdString(activeAppId_.load(std::memory_order_acquire));
    screen::ExternalMediaRequest extReq;
    bool hdrEnabled = false;
    {
        std::lock_guard<TrackedMutex> lock(stateMutex_);
        activeRtsp_ = params;
        hasRtspParams_ = true;
        if (params.maxFps > 0U) { activeFps_.store(params.maxFps, std::memory_order_release); }
        extReq = buildExternalRequestLocked(activeLaunch_, &activeRtsp_, appIdStr);
        extReq.launchApp = false; // App was already launched during /launch.
        hdrEnabled = extReq.video.hdr10;
    }
    lastVideoPingPollMs_.store(0, std::memory_order_relaxed);
    lastAudioPingPollMs_.store(0, std::memory_order_relaxed);
    const bool prevHdr = lastHdrEnabled_.exchange(hdrEnabled, std::memory_order_acq_rel);
    const uint8_t desiredPush = hdrEnabled ? 1U : (prevHdr ? 2U : 0U);
    pendingHdrPush_.store(desiredPush, std::memory_order_release);
    streamingReady_.store(true, std::memory_order_seq_cst);
    if (screen_ != nullptr) {
        if (externalMediaStarted_.load(std::memory_order_acquire)) {
            if (screen_->updateExternalMedia(extReq)) { return true; }
        }
        const bool started = screen_->startExternalMedia(extReq, this);
        externalMediaStarted_.store(started, std::memory_order_release);
        return started;
    }
    flushPendingHdrPush();
    return true;
}

void GameStreamSatelliteAdapter::stopSessionMedia() {
    stopMediaCapture();
    pendingHdrPush_.store(0U, std::memory_order_release);
    if (lastHdrEnabled_.exchange(false, std::memory_order_acq_rel)) {
        (void)host_.pushHdrMode(false, HdrMetadata{});
    }
    externalMediaStarted_.store(false, std::memory_order_release);
    activeAppId_.store(0U, std::memory_order_release);
    if (screen_ != nullptr) { screen_->stopExternalMedia(); }
}

void GameStreamSatelliteAdapter::releaseSessionInputs() {
    releaseAllVirtualControllers();
    sessions_.gamepadBackend().releaseAllKeys();
    mouseButtonsMask_.store(0U, std::memory_order_release);
}

void GameStreamSatelliteAdapter::stopSession() {
    stopSessionMedia();
    releaseSessionInputs();
}

uint32_t GameStreamSatelliteAdapter::currentAppId() const {
    return activeAppId_.load(std::memory_order_acquire);
}

void GameStreamSatelliteAdapter::onVideoFeedback(const VideoFeedbackEvent& event) noexcept {
    if (screen_ == nullptr) { return; }
    switch (event.kind) {
    case VideoFeedbackEvent::Kind::RequestIdr:
        screen_->requestExternalKeyframe();
        return;
    case VideoFeedbackEvent::Kind::InvalidateRefFrames: {
        const auto snap = host_.abrSnapshot();
        if (snap.hasConfirmedLtrFrame && snap.lastConfirmedLtrFrame > 0U &&
            snap.lastConfirmedLtrFrame < event.firstLostFrame) {
            screen_->requestExternalRepair(snap.lastConfirmedLtrFrame);
        } else {
            screen_->requestExternalKeyframe();
        }
        return;
    }
    case VideoFeedbackEvent::Kind::FrameFecStatus: {
        const auto snap = host_.abrSnapshot();
        if (snap.targetBitrateKbps > 0U) {
            screen_->setExternalTargetBitrateBps(uint64_t{snap.targetBitrateKbps} * 1000ULL);
        }
        if (host_.videoSender().consumeIdrRequest()) { screen_->requestExternalKeyframe(); }
        return;
    }
    }
}

void GameStreamSatelliteAdapter::onExternalVideoFrame(
    const screen::EncodedPicture& picture) noexcept {
    if (!streamingReady_.load(std::memory_order_acquire) || picture.annexB.empty()) { return; }
    mediaCallbackInFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (streamingReady_.load(std::memory_order_seq_cst)) {
        if (shouldPollPeerPing(host_.videoSender().hasPeer(), lastVideoPingPollMs_)) {
            (void)host_.videoSender().pollClientPing();
        }

        const uint64_t seq = videoFrameCounter_.fetch_add(1U, std::memory_order_relaxed);
        const uint32_t fps = std::max<uint32_t>(activeFps_.load(std::memory_order_relaxed), 1U);
        const auto rtpTs = static_cast<uint32_t>((seq * 90000ULL) / fps);
        const uint64_t latencyUs = uint64_t{picture.captureWaitUs} + uint64_t{picture.encodeUs};
        const uint16_t latencyTenthsMs =
            static_cast<uint16_t>(std::min<uint64_t>(latencyUs / 100ULL, 65535ULL));

        const uint8_t desiredPush = pendingHdrPush_.load(std::memory_order_acquire);
        if (picture.refFrame == 0U && desiredPush != 0U && picture.hdr10 == (desiredPush == 1U)) {
            uint8_t expected = desiredPush;
            if (pendingHdrPush_.compare_exchange_strong(expected, 0U, std::memory_order_acq_rel,
                                                        std::memory_order_acquire)) {
                emitHdrModePacket(desiredPush);
            }
        }
        (void)host_.sendVideoFrame(picture.frame, rtpTs, picture.annexB.data(),
                                   picture.annexB.size(), picture.refFrame == 0U, latencyTenthsMs);
    }
    mediaCallbackInFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

void GameStreamSatelliteAdapter::onExternalAudioPcm5ms(const float* interleavedPcm,
                                                       size_t totalSamples) noexcept {
    if (!streamingReady_.load(std::memory_order_acquire) || interleavedPcm == nullptr ||
        totalSamples == 0U) {
        return;
    }
    mediaCallbackInFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (streamingReady_.load(std::memory_order_seq_cst)) {
        if (shouldPollPeerPing(host_.audioSender().hasPeer(), lastAudioPingPollMs_)) {
            (void)host_.audioSender().pollClientPing();
        }
        (void)host_.sendAudioPcm5ms(interleavedPcm, totalSamples);
    }
    mediaCallbackInFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

// ── Virtual controller plug worker & backend feedback thunks ─────────────────
void GameStreamSatelliteAdapter::startPlugWorker() {
    if (plugWorker_.joinable()) { return; }
    plugStop_.store(false, std::memory_order_seq_cst);
    plugWorker_ = std::thread([this] { plugWorkerLoop(); });
}

void GameStreamSatelliteAdapter::stopPlugWorker() {
    plugStop_.store(true, std::memory_order_seq_cst);
    plugWake_.notify();
    if (plugWorker_.joinable()) { plugWorker_.join(); }
    PlugCmd discard;
    while (plugQueue_.pop(discard)) {}
    for (auto& p : slotPlugPending_) { p.store(false, std::memory_order_release); }
    for (auto& g : hasPendingGamepad_) { g.store(false, std::memory_order_release); }
}

void GameStreamSatelliteAdapter::enqueueSlotPlug(uint8_t slot, GamepadIdentity identity) noexcept {
    if (slot >= MAX_BACKEND_CONTROLLERS) { return; }
    slotIdentity_[slot].store(static_cast<uint8_t>(identity), std::memory_order_release);
    if (slotSerial_[slot].load(std::memory_order_acquire) != 0U) { return; }
    if (slotPlugPending_[slot].exchange(true, std::memory_order_acq_rel)) { return; }
    if (plugQueue_.push(PlugCmd{slot, identity})) {
        plugWake_.notify();
    } else {
        slotPlugPending_[slot].store(false, std::memory_order_release);
    }
}

void GameStreamSatelliteAdapter::plugWorkerLoop() {
    while (!plugStop_.load(std::memory_order_seq_cst)) {
        PlugCmd cmd;
        while (plugQueue_.pop(cmd)) {
            if (cmd.slot >= MAX_BACKEND_CONTROLLERS) { continue; }
            if (slotSerial_[cmd.slot].load(std::memory_order_acquire) == 0U &&
                !plugStop_.load(std::memory_order_seq_cst)) {
                const uint32_t serial =
                    sessions_.allocateExternalController(cmd.identity, &feedbackCallbacks_);
                if (serial != 0U && serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
                    serialToSlot_[serial].store(cmd.slot, std::memory_order_release);
                    // Drain any buffered initial gamepad state BEFORE publishing slotSerial_
                    // so onGamepad() never races on pendingGamepad_ or reorders input.
                    if (hasPendingGamepad_[cmd.slot].exchange(false, std::memory_order_acq_rel)) {
                        InputReport snap{};
                        bool valid = false;
                        for (int attempt = 0; attempt < 8; ++attempt) {
                            const uint64_t s1 =
                                pendingGamepadSeq_[cmd.slot].load(std::memory_order_acquire);
                            if ((s1 & 1U) != 0U) {
                                std::this_thread::yield();
                                continue;
                            }
                            snap = pendingGamepad_[cmd.slot];
                            std::atomic_thread_fence(std::memory_order_acquire);
                            const uint64_t s2 =
                                pendingGamepadSeq_[cmd.slot].load(std::memory_order_relaxed);
                            if (s1 == s2) {
                                valid = true;
                                break;
                            }
                        }
                        if (valid) { (void)sessions_.gamepadBackend().submitInput(serial, snap); }
                    }
                    slotSerial_[cmd.slot].store(serial, std::memory_order_release);
                }
            }
            slotPlugPending_[cmd.slot].store(false, std::memory_order_release);
        }

        plugWake_.sleepUnless(
            [this] { return plugStop_.load(std::memory_order_seq_cst) || !plugQueue_.empty(); });
    }
}

void GameStreamSatelliteAdapter::releaseAllVirtualControllers() {
    for (size_t slot = 0U; slot < MAX_BACKEND_CONTROLLERS; ++slot) {
        const uint32_t serial = slotSerial_[slot].exchange(0U, std::memory_order_acq_rel);
        slotPlugPending_[slot].store(false, std::memory_order_release);
        hasPendingGamepad_[slot].store(false, std::memory_order_release);
        if (serial != 0U && serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
            serialToSlot_[serial].store(0xFFU, std::memory_order_release);
            sessions_.releaseExternalController(serial);
        }
    }
}

void GameStreamSatelliteAdapter::onBackendRumbleThunk(void* user, uint32_t serial,
                                                      const RumbleReport& report) noexcept {
    auto* self = static_cast<GameStreamSatelliteAdapter*>(user);
    if (self == nullptr || serial == 0U ||
        serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    const uint8_t slot = self->serialToSlot_[serial].load(std::memory_order_acquire);
    if (slot >= MAX_BACKEND_CONTROLLERS) { return; }
    RumbleFeedback fb;
    fb.slot = slot;
    fb.lowFreq = report.strongMagnitude;
    fb.highFreq = report.weakMagnitude;
    (void)self->host_.pushRumble(fb);
}

void GameStreamSatelliteAdapter::onBackendLightbarThunk(void* user, uint32_t serial, uint8_t r,
                                                        uint8_t g, uint8_t b) noexcept {
    auto* self = static_cast<GameStreamSatelliteAdapter*>(user);
    if (self == nullptr || serial == 0U ||
        serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    const uint8_t slot = self->serialToSlot_[serial].load(std::memory_order_acquire);
    if (slot >= MAX_BACKEND_CONTROLLERS) { return; }
    RgbLedFeedback fb;
    fb.slot = slot;
    fb.r = r;
    fb.g = g;
    fb.b = b;
    (void)self->host_.pushRgbLed(fb);
}

void GameStreamSatelliteAdapter::onBackendTriggersThunk(
    void* user, uint32_t serial, const TriggerEffectsReport& report) noexcept {
    auto* self = static_cast<GameStreamSatelliteAdapter*>(user);
    if (self == nullptr || serial == 0U ||
        serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    const uint8_t slot = self->serialToSlot_[serial].load(std::memory_order_acquire);
    if (slot >= MAX_BACKEND_CONTROLLERS) { return; }
    AdaptiveTriggerFeedback fb;
    fb.slot = slot;
    fb.eventFlags = 0x0CU; // left + right trigger effect blocks valid
    std::memcpy(fb.leftBlock.data(), report.left, TRIGGER_EFFECT_BLOCK_BYTES);
    std::memcpy(fb.rightBlock.data(), report.right, TRIGGER_EFFECT_BLOCK_BYTES);
    (void)self->host_.pushAdaptiveTriggers(fb);
}

void GameStreamSatelliteAdapter::onBackendPlayerLedsThunk(void* user, uint32_t serial,
                                                          uint8_t ledMask) noexcept {
    auto* self = static_cast<GameStreamSatelliteAdapter*>(user);
    if (self == nullptr || serial == 0U ||
        serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    const uint8_t slot = self->serialToSlot_[serial].load(std::memory_order_acquire);
    if (slot >= MAX_BACKEND_CONTROLLERS) { return; }
    PlayerLedsFeedback fb;
    fb.slot = slot;
    fb.ledMask = ledMask;
    (void)self->host_.pushPlayerLeds(fb);
}

// ── IGameStreamInputBridge ───────────────────────────────────────────────────
void GameStreamSatelliteAdapter::onControllerArrival(const ControllerArrivalEvent& event) noexcept {
    if (event.slot >= MAX_BACKEND_CONTROLLERS) { return; }
    enqueueSlotPlug(event.slot, mapMoonlightControllerIdentity(event));
}

void GameStreamSatelliteAdapter::onGamepad(const GamepadState& state) noexcept {
    if (state.slot >= MAX_BACKEND_CONTROLLERS) { return; }

    InputReport report;
    report.pad.wButtons = static_cast<uint16_t>(state.buttons & 0xFFFFU);
    report.pad.bLeftTrigger = state.leftTrigger;
    report.pad.bRightTrigger = state.rightTrigger;
    report.pad.sThumbLX = state.leftX;
    report.pad.sThumbLY = state.leftY;
    report.pad.sThumbRX = state.rightX;
    report.pad.sThumbRY = state.rightY;
    report.extButtons = mapExtendedButtons(state.buttons);

    const uint32_t serial = slotSerial_[state.slot].load(std::memory_order_acquire);
    if (serial == 0U) {
        const uint64_t seq = pendingGamepadSeq_[state.slot].load(std::memory_order_relaxed);
        pendingGamepadSeq_[state.slot].store(seq + 1U, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        pendingGamepad_[state.slot] = report;
        hasPendingGamepad_[state.slot].store(true, std::memory_order_relaxed);
        pendingGamepadSeq_[state.slot].store(seq + 2U, std::memory_order_release);
        const auto id =
            static_cast<GamepadIdentity>(slotIdentity_[state.slot].load(std::memory_order_acquire));
        enqueueSlotPlug(state.slot, id);
        return;
    }
    (void)sessions_.gamepadBackend().submitInput(serial, report);
}

void GameStreamSatelliteAdapter::onControllerTouchpad(
    const ControllerTouchpadEvent& event) noexcept {
    if (event.slot >= MAX_BACKEND_CONTROLLERS) { return; }
    const uint32_t serial = slotSerial_[event.slot].load(std::memory_order_acquire);
    if (serial == 0U) { return; }

    TouchpadReport rep;
    const bool active = (event.eventType == 1U || event.eventType == 2U);
    rep.finger0.active = active;
    rep.finger0.trackingId = static_cast<uint8_t>(event.pointerId & 0xFFU);
    rep.finger0.x = clampSigned16((event.x * 65535.0F) - 32768.0F);
    rep.finger0.y = clampSigned16((event.y * 65535.0F) - 32768.0F);
    (void)sessions_.gamepadBackend().submitTouchpad(serial, rep);
}

void GameStreamSatelliteAdapter::onControllerMotion(const ControllerMotionEvent& event) noexcept {
    if (event.slot >= MAX_BACKEND_CONTROLLERS) { return; }
    const uint32_t serial = slotSerial_[event.slot].load(std::memory_order_acquire);
    if (serial == 0U) { return; }

    MotionReport rep;
    if (event.motionType == 1U) {
        // Moonlight accel is m/s^2; Satellite MotionReport uses g / MOTION_ACCEL_SCALE_G.
        const float invGScale = 1.0F / (9.80665F * MOTION_ACCEL_SCALE_G);
        rep.accelX = clampSigned16(event.x * invGScale);
        rep.accelY = clampSigned16(event.y * invGScale);
        rep.accelZ = clampSigned16(event.z * invGScale);
    } else if (event.motionType == 2U) {
        const float invGyro = 1.0F / MOTION_GYRO_SCALE_DEG_S;
        rep.gyroX = clampSigned16(event.x * invGyro);
        rep.gyroY = clampSigned16(event.y * invGyro);
        rep.gyroZ = clampSigned16(event.z * invGyro);
    } else {
        return;
    }
    (void)sessions_.gamepadBackend().submitMotion(serial, rep);
}

void GameStreamSatelliteAdapter::onControllerBattery(const ControllerBatteryEvent& event) noexcept {
    if (event.slot >= MAX_BACKEND_CONTROLLERS) { return; }
    const uint32_t serial = slotSerial_[event.slot].load(std::memory_order_acquire);
    if (serial == 0U) { return; }

    BatteryReport rep;
    rep.status = mapMoonlightBatteryStatus(event.state);
    rep.level = event.percentage <= 100U ? event.percentage : BATTERY_LEVEL_UNKNOWN;
    (void)sessions_.gamepadBackend().submitBattery(serial, rep);
}

void GameStreamSatelliteAdapter::onKeyboard(const KeyboardEvent& event) noexcept {
    const uint16_t hidUsage = vkCodeToHidUsage(event.vkCode);
    if (hidUsage == 0U) { return; }
    const uint8_t flags = event.down ? KEYBOARD_FLAG_DOWN : 0U;
    (void)sessions_.gamepadBackend().submitKeyboard(hidUsage, event.modifiers, flags);
}

void GameStreamSatelliteAdapter::onUtf8Text(const Utf8TextEvent& event) noexcept {
    if (event.length == 0U || event.length > event.bytes.size()) { return; }
    (void)sessions_.gamepadBackend().submitText(std::string_view(event.bytes.data(), event.length));
}

MouseButtons GameStreamSatelliteAdapter::mouseButtonsSnapshot() const noexcept {
    const uint8_t mask = mouseButtonsMask_.load(std::memory_order_acquire);
    MouseButtons buttons{};
    buttons.left = (mask & 0x01U) != 0U;
    buttons.middle = (mask & 0x02U) != 0U;
    buttons.right = (mask & 0x04U) != 0U;
    buttons.back = (mask & 0x08U) != 0U;
    buttons.forward = (mask & 0x10U) != 0U;
    return buttons;
}

void GameStreamSatelliteAdapter::onRelativeMouse(const RelativeMouseEvent& event) noexcept {
    (void)sessions_.gamepadBackend().submitRelativeMouseEx(event.dx, event.dy,
                                                           mouseButtonsSnapshot(), 0, 0);
}

void GameStreamSatelliteAdapter::onAbsoluteMouse(const AbsoluteMouseEvent& event) noexcept {
    const float refW = event.refWidth > 0 ? static_cast<float>(event.refWidth) : 1.0F;
    const float refH = event.refHeight > 0 ? static_cast<float>(event.refHeight) : 1.0F;
    const uint16_t xNorm = clampNormalizedU16(static_cast<float>(event.x) / refW);
    const uint16_t yNorm = clampNormalizedU16(static_cast<float>(event.y) / refH);
    const auto flags =
        static_cast<uint8_t>(POINTER_ABS_FLAG_HAS_MOVE | POINTER_ABS_FLAG_HAS_BUTTONS);
    (void)sessions_.gamepadBackend().submitAbsolutePointer(xNorm, yNorm, mouseButtonsSnapshot(),
                                                           flags, 0, 0);
}

void GameStreamSatelliteAdapter::onMouseButton(const MouseButtonEvent& event) noexcept {
    uint8_t bit = 0U;
    switch (event.button) {
    case 1U:
        bit = 0x01U;
        break;
    case 2U:
        bit = 0x02U;
        break;
    case 3U:
        bit = 0x04U;
        break;
    case 4U:
        bit = 0x08U;
        break;
    case 5U:
        bit = 0x10U;
        break;
    default:
        return;
    }
    if (event.down) {
        mouseButtonsMask_.fetch_or(bit, std::memory_order_acq_rel);
    } else {
        mouseButtonsMask_.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel);
    }
    (void)sessions_.gamepadBackend().submitRelativeMouseEx(0, 0, mouseButtonsSnapshot(), 0, 0);
}

void GameStreamSatelliteAdapter::onMouseScroll(const MouseScrollEvent& event) noexcept {
    const int wheelV = event.horizontal ? 0 : static_cast<int>(event.delta);
    const int wheelH = event.horizontal ? static_cast<int>(event.delta) : 0;
    (void)sessions_.gamepadBackend().submitRelativeMouseEx(0, 0, mouseButtonsSnapshot(), wheelV,
                                                           wheelH);
}

void GameStreamSatelliteAdapter::onTouch(const TouchEvent& event) noexcept {
    TouchReport rep;
    rep.contactCount = 1U;
    TouchPoint& pt = rep.points[0];
    pt.pointerId = event.pointerId;
    pt.eventType = event.eventType;
    pt.rotationDeg =
        event.rotation <= 360U ? static_cast<uint8_t>(event.rotation / 2U) : uint8_t{0xFFU};
    pt.xNorm = clampNormalizedU16(event.x);
    pt.yNorm = clampNormalizedU16(event.y);
    pt.pressure = clampNormalizedU16(event.pressureOrDistance);
    pt.contactRadius = clampNormalizedU16(std::max(event.contactAreaMajor, event.contactAreaMinor));
    (void)sessions_.gamepadBackend().submitTouch(rep);
}

void GameStreamSatelliteAdapter::onPen(const PenEvent& event) noexcept {
    PenReport rep;
    rep.eventType = event.eventType;
    rep.toolAndBtns =
        static_cast<uint8_t>((event.toolType & 0x0FU) | ((event.penButtons & 0x0FU) << 4U));
    rep.xNorm = clampNormalizedU16(event.x);
    rep.yNorm = clampNormalizedU16(event.y);
    rep.pressure = clampNormalizedU16(event.pressureOrDistance);
    rep.tiltXDeg = event.tilt <= 90U ? static_cast<int16_t>(event.tilt) : int16_t{0x7FFF};
    rep.tiltYDeg = 0;
    rep.rotationDeg = event.rotation;
    (void)sessions_.gamepadBackend().submitPen(rep);
}

void GameStreamSatelliteAdapter::onClipboardSet(std::string_view utf8) noexcept {
    const size_t n = std::min(utf8.size(), MAX_CLIPBOARD_BYTES);
    const uint64_t seq = clipboardSeq_.load(std::memory_order_relaxed);
    clipboardSeq_.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (n > 0U && clipboardBuf_) { std::memcpy(clipboardBuf_.get(), utf8.data(), n); }
    clipboardLen_ = n;
    clipboardSeq_.store(seq + 2U, std::memory_order_release);
}

size_t GameStreamSatelliteAdapter::readClipboard(char* outBuf, size_t maxBytes) noexcept {
    if (outBuf == nullptr || maxBytes == 0U || !clipboardBuf_) { return 0U; }
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint64_t s1 = clipboardSeq_.load(std::memory_order_acquire);
        if ((s1 & 1U) != 0U) {
            std::this_thread::yield();
            continue;
        }
        const size_t n = std::min(clipboardLen_, maxBytes);
        if (n > 0U) { std::memcpy(outBuf, clipboardBuf_.get(), n); }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = clipboardSeq_.load(std::memory_order_relaxed);
        if (s1 == s2) { return n; }
    }
    return 0U;
}

} // namespace satellite::gamestream
