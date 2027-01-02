// SPDX-License-Identifier: LGPL-3.0-or-later

// End-to-end integration test for GameStreamSatelliteAdapter:
//   - IGameStreamHostPort lifecycle (default OFF, start, status, submitPin, stop)
//   - Live HTTP /serverinfo + mTLS HTTPS /applist, /appasset, /launch, /cancel
//   - ScreenService catalog, offline artwork, SyntheticPicture + SyntheticSound round-trip
//   - SessionService external virtual controller plug, KBM/pointer/touch/pen injection,
//     and lock-free backend haptics (rumble, lightbar, adaptive triggers, player LEDs)
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif

#include "adapters/screen/desktop_only.h"
#include "core/screen/gf_kernel.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "app/screen_service.h"
#include "core/byte_order.h"
#include "core/session_service.h"
#include "gamestream/gs_satellite_adapter.h"
#include "net/net_compat.h"
#include "net/session_crypto.h"
#include "net/udp_media_socket.h"
#include "test_util.h"

#include <httplib.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::gamestream;
using namespace satellite::screen;

namespace {

class RecordingGamepadPort final : public IGamepadPort {
  public:
    bool ensureBusOpen() override {
        busOpen_ = true;
        return true;
    }
    void closeBus() override { busOpen_ = false; }
    bool isBusOpen() const override { return busOpen_; }
    bool pluginDevice(uint32_t serial, GamepadIdentity identity) override {
        std::lock_guard<std::mutex> lk(mtx_);
        plugged_[serial] = identity;
        lastPluggedSerial_ = serial;
        lastPluggedIdentity_ = identity;
        ++plugCount_;
        return true;
    }
    bool supportsIdentity(GamepadIdentity) const override { return true; }
    bool unplugDevice(uint32_t serial) override {
        std::lock_guard<std::mutex> lk(mtx_);
        plugged_.erase(serial);
        ++unplugCount_;
        return true;
    }
    bool submitReport(uint32_t, const GamepadReport&) override { return true; }
    bool submitInput(uint32_t serial, const InputReport& input) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastInputSerial_ = serial;
        lastInput_ = input;
        ++inputCount_;
        return true;
    }
    void setRumbleCallback(RumbleCallback cb) override { rumbleCb_ = std::move(cb); }
    void setLightbarCallback(const LightbarCallback& cb) override { lightbarCb_ = cb; }
    void setTriggerEffectsCallback(const TriggerEffectsCallback& cb) override { triggerCb_ = cb; }
    void setPlayerLedsCallback(const PlayerLedsCallback& cb) override { playerLedsCb_ = cb; }

    bool submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                               int wheelH) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastMouseDx_ += dx;
        lastMouseDy_ += dy;
        lastMouseButtons_ = buttons;
        lastWheelV_ += wheelV;
        lastWheelH_ += wheelH;
        ++relMouseCount_;
        return true;
    }
    bool submitAbsolutePointer(uint16_t xNorm, uint16_t yNorm, const MouseButtons& buttons,
                               uint8_t flags, int, int) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastAbsX_ = xNorm;
        lastAbsY_ = yNorm;
        lastAbsButtons_ = buttons;
        lastAbsFlags_ = flags;
        ++absMouseCount_;
        return true;
    }
    bool submitKeyboard(uint16_t hidUsage, uint16_t modifiers, uint8_t flags) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastHidUsage_ = hidUsage;
        lastKeyMods_ = modifiers;
        lastKeyFlags_ = flags;
        ++keyboardCount_;
        return true;
    }
    void releaseAllKeys() override { ++releaseAllKeysCount_; }
    bool submitText(std::string_view utf8) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastText_.assign(utf8.data(), utf8.size());
        ++textCount_;
        return true;
    }
    bool submitTouch(const TouchReport& report) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastTouch_ = report;
        ++touchCount_;
        return true;
    }
    bool submitPen(const PenReport& report) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastPen_ = report;
        ++penCount_;
        return true;
    }
    bool supportsRelativeMouse() const override { return true; }
    bool supportsKeyboard() const override { return true; }
    bool supportsAbsolutePointer() const override { return true; }
    bool supportsTouchPen() const override { return true; }

    void fireRumble(uint32_t serial, const RumbleReport& r) {
        if (rumbleCb_) { rumbleCb_(serial, r); }
    }
    void fireLightbar(uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
        if (lightbarCb_) { lightbarCb_(serial, r, g, b); }
    }
    void fireTriggers(uint32_t serial, const TriggerEffectsReport& r) {
        if (triggerCb_) { triggerCb_(serial, r); }
    }
    void firePlayerLeds(uint32_t serial, uint8_t mask) {
        if (playerLedsCb_) { playerLedsCb_(serial, mask); }
    }

    mutable std::mutex mtx_;
    std::atomic<bool> busOpen_{false};
    std::unordered_map<uint32_t, GamepadIdentity> plugged_;
    uint32_t lastPluggedSerial_ = 0U;
    GamepadIdentity lastPluggedIdentity_ = GamepadIdentity::Xbox;
    int plugCount_ = 0;
    int unplugCount_ = 0;
    uint32_t lastInputSerial_ = 0U;
    InputReport lastInput_{};
    int inputCount_ = 0;
    int lastMouseDx_ = 0;
    int lastMouseDy_ = 0;
    MouseButtons lastMouseButtons_{};
    int lastWheelV_ = 0;
    int lastWheelH_ = 0;
    int relMouseCount_ = 0;
    uint16_t lastAbsX_ = 0U;
    uint16_t lastAbsY_ = 0U;
    MouseButtons lastAbsButtons_{};
    uint8_t lastAbsFlags_ = 0U;
    int absMouseCount_ = 0;
    uint16_t lastHidUsage_ = 0U;
    uint16_t lastKeyMods_ = 0U;
    uint8_t lastKeyFlags_ = 0U;
    int keyboardCount_ = 0;
    std::atomic<int> releaseAllKeysCount_{0};
    std::string lastText_;
    int textCount_ = 0;
    TouchReport lastTouch_{};
    int touchCount_ = 0;
    PenReport lastPen_{};
    int penCount_ = 0;

    RumbleCallback rumbleCb_;
    LightbarCallback lightbarCb_;
    TriggerEffectsCallback triggerCb_;
    PlayerLedsCallback playerLedsCb_;
};

class QuietClientPort final : public IClientPort {
  public:
    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {}
    void sendSessionClose(const Connection&, uint8_t) override {}
    void sendRumble(const Connection&, uint8_t, const RumbleReport&) override {}
    void sendLightbar(const Connection&, uint8_t, uint8_t, uint8_t, uint8_t) override {}
    void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {}
    void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override {}
    void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                          size_t) override {}
    void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                         size_t) override {}
    void sendMicLed(const Connection&, uint8_t, uint8_t) override {}
    void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
};

class QuietLogPort final : public ILogPort {
  public:
    void logMsg(LogLevel, const std::string&, const std::string&) override {}
};

class QuietCastPort final : public ICastPort {
  public:
    bool supported() const override { return false; }
    CastSearch search() override { return {}; }
    CastSearch found() const override { return {}; }
    void start(CastRef, uint32_t, bool) override {}
    void setSound(CastRef, bool) override {}
    void stop(CastRef, EndReason) override {}
    std::optional<CastPicture> picture(CastRef) const override { return std::nullopt; }
    void close() override {}
    void setFailedCallback(FailedCallback) override {}
    void setChangeCallback(std::function<void()>) override {}
};

class TrackingKeepAwakePort final : public IKeepAwakePort {
  public:
    void hold(bool awake) override { awake_.store(awake, std::memory_order_release); }
    std::atomic<bool> awake_{false};
};

class ControlledPicturePort final : public IPicturePort {
  public:
    PictureSupport support() override {
        PictureSupport out;
        out.reason = PictureReason::None;
        out.screen = SyntheticPicture::fullHd();
        out.screen.hdr10 = true;
        out.screen.encoders[1].hdr10 = true;
        out.hdr10Supported = true;
        out.encoderName = "controlled";
        out.maxReferenceDistance = 4U;
        return out;
    }
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override {
        const std::lock_guard<std::mutex> lk(mtx_);
        lastStart_ = what;
        sink_ = &sink;
        ++starts_;
        PictureStartResult out;
        out.started = true;
        return out;
    }
    PictureStartResult reconfigure(const PictureStart& next, IPictureSink& sink) override {
        const std::lock_guard<std::mutex> lk(mtx_);
        lastStart_ = next;
        sink_ = &sink;
        ++reconfigures_;
        PictureStartResult out;
        out.started = true;
        return out;
    }
    void stop() override {
        const std::lock_guard<std::mutex> lk(mtx_);
        sink_ = nullptr;
    }
    void setChangeCallback(std::function<void()>) override {}
    void orderChanged() noexcept override {}

    void emitKeyframe(bool hdr10) {
        IPictureSink* target = nullptr;
        {
            const std::lock_guard<std::mutex> lk(mtx_);
            target = sink_;
        }
        if (target == nullptr) return;
        const std::array<uint8_t, 5> idrBytes = {0, 0, 0, 1, 0x65};
        EncodedPicture pic;
        pic.annexB = idrBytes;
        pic.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
        pic.refFrame = 0U;
        pic.hdr10 = hdr10;
        target->onPicture(pic);
    }

    PictureStart lastStart() const {
        const std::lock_guard<std::mutex> lk(mtx_);
        return lastStart_;
    }

    mutable std::mutex mtx_;
    PictureStart lastStart_{};
    IPictureSink* sink_ = nullptr;
    std::atomic<uint32_t> starts_{0U};
    std::atomic<uint32_t> reconfigures_{0U};
    std::atomic<uint32_t> nextFrame_{1U};
};

class CatalogAppsPort final : public IAppsPort {
  public:
    std::vector<FoundApp> list() override { return library(); }
    std::vector<FoundApp> library() override {
        FoundApp desktop;
        desktop.id = std::string(DESKTOP_APP_ID);
        desktop.kind = std::string(DESKTOP_APP_ID);
        desktop.name = "Desktop";
        desktop.running = true;
        desktop.sessionModeHint = "desktop";

        FoundApp portal;
        portal.id = "steam:620";
        portal.kind = "game";
        portal.name = "Portal 2";
        portal.source = "steam";
        portal.category = "game";
        portal.sessionModeHint = "game";
        return {desktop, portal};
    }
    std::optional<AppArtFile> appArt(const std::string& id, std::string_view variant) override {
        if (id == "steam:620" && variant == "capsule") {
            AppArtFile art;
            art.contentType = "image/png";
            art.etag = "\"portal2-v1\"";
            art.bytes = std::string("\x89PNG\r\n\x1a\nPORTAL2", 15);
            return art;
        }
        return std::nullopt;
    }
    std::optional<int64_t> start(const std::string& id) override {
        std::lock_guard<std::mutex> lk(mtx_);
        startedApps_.push_back(id);
        return std::nullopt;
    }
    void bringForward(const std::string&) override {}
    AppCloseAttempt askToClose(const std::string&, bool) override {
        return AppCloseAttempt::AlreadyStopped;
    }
    void setChangeCallback(std::function<void()>) override {}

    mutable std::mutex mtx_;
    std::vector<std::string> startedApps_;
};

template <typename Pred> bool waitUntil(Pred&& pred, int timeoutMs = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

size_t buildInputHeader(uint8_t* out, uint32_t inputType, size_t bodyLen) noexcept {
    const size_t dataSize = 4U + bodyLen;
    satellite::writeLE16(out + 0, PKT_INPUT_DATA);
    satellite::writeLE16(out + 2, static_cast<uint16_t>(4U + dataSize));
    satellite::writeBE32(out + 4, static_cast<uint32_t>(dataSize));
    satellite::writeLE32(out + 8, inputType);
    return 12U;
}

std::string extractXmlTag(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    const size_t s = xml.find(open);
    if (s == std::string::npos) { return {}; }
    const size_t e = xml.find(close, s + open.size());
    if (e == std::string::npos) { return {}; }
    return xml.substr(s + open.size(), e - (s + open.size()));
}

// Local loopback UDP ENet peer for driving GameStreamControlServer over the real
// wire without ever calling ControlSession's single-consumer methods off-thread.
class LocalControlPeer {
  public:
    LocalControlPeer() {
        netInit();
        sock_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ != INVALID_SOCKET) { netSetRecvTimeoutMs(sock_, 50U); }
    }
    ~LocalControlPeer() {
        if (sock_ != INVALID_SOCKET) { closesocket(sock_); }
    }
    LocalControlPeer(const LocalControlPeer&) = delete;
    LocalControlPeer& operator=(const LocalControlPeer&) = delete;

    bool valid() const noexcept { return sock_ != INVALID_SOCKET; }

    bool connect(uint16_t port, uint32_t connectData, const std::array<uint8_t, 16>& riKey,
                 const ControlSession& session) {
        if (sock_ == INVALID_SOCKET || port == 0U || !cipher_.setKey(riKey)) { return false; }
        dst_ = sockaddr_in{};
        dst_.sin_family = AF_INET;
        dst_.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &dst_.sin_addr);
        txEncSeq_ = 1U;
        unrelSeq_ = 1U;
        buffered_.clear();

        std::array<uint8_t, 52> conn{};
        satellite::writeBE16(conn.data() + 0, static_cast<uint16_t>(ENET_PEER_ID_UNALLOCATED |
                                                                    ENET_HEADER_FLAG_SENT_TIME));
        satellite::writeBE16(conn.data() + 2, 1U);
        conn[4] = static_cast<uint8_t>(ENET_CMD_CONNECT | ENET_CMD_FLAG_ACKNOWLEDGE);
        conn[5] = 0xFFU;
        satellite::writeBE16(conn.data() + 6, 1U);
        satellite::writeBE16(conn.data() + 8, 1U); // clientPeerId
        satellite::writeBE32(conn.data() + 44, 0x12345678U);
        satellite::writeBE32(conn.data() + 48, connectData);
        if (!sendRaw(conn.data(), conn.size())) { return false; }

        // Wait for the server's ENET_CMD_VERIFY_CONNECT reply on this socket so
        // we know peerAddrStorage_ has latched onto this exact client UDP port.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        std::array<uint8_t, 1500> rx{};
        while (std::chrono::steady_clock::now() < deadline) {
            sockaddr_in src{};
            socklen_t srcLen = sizeof(src);
            const int n =
                ::recvfrom(sock_, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()),
                           0, reinterpret_cast<sockaddr*>(&src), &srcLen);
            if (n < 2) { continue; }
            const auto len = static_cast<size_t>(n);
            const uint16_t peerWord = satellite::readBE16(rx.data());
            const size_t off = (peerWord & ENET_HEADER_FLAG_SENT_TIME) != 0U ? 4U : 2U;
            if (off + 4U > len) { continue; }
            const uint8_t cmdType = rx[off] & ENET_CMD_MASK;
            if (cmdType == ENET_CMD_VERIFY_CONNECT) { return session.isEnetConnected(); }
            std::vector<uint8_t> decrypted;
            if (tryDecryptEnetPayload(rx.data(), len, decrypted)) {
                buffered_.push_back(std::move(decrypted));
            }
        }
        return false;
    }

    bool sendEncryptedControl(const uint8_t* plain, size_t plainLen) {
        if (sock_ == INVALID_SOCKET) { return false; }
        std::array<uint8_t, 512> enc{};
        const size_t encLen = cipher_.seal(txEncSeq_++, 'C', ControlCipherMode::SunshineV2, plain,
                                           plainLen, enc.data(), enc.size());
        if (encLen == 0U) { return false; }
        std::array<uint8_t, 540> enet{};
        satellite::writeBE16(enet.data() + 0, 0U);
        enet[2] = ENET_CMD_SEND_UNRELIABLE;
        enet[3] = CTRL_CHANNEL_GENERIC;
        satellite::writeBE16(enet.data() + 4, 1U);
        satellite::writeBE16(enet.data() + 6, unrelSeq_++);
        satellite::writeBE16(enet.data() + 8, static_cast<uint16_t>(encLen));
        std::memcpy(enet.data() + 10, enc.data(), encLen);
        return sendRaw(enet.data(), 10U + encLen);
    }

    bool recvEncryptedControl(std::vector<uint8_t>& plainOut, int timeoutMs = 4000) {
        if (!buffered_.empty()) {
            plainOut = std::move(buffered_.front());
            buffered_.pop_front();
            return true;
        }
        if (sock_ == INVALID_SOCKET) { return false; }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        std::array<uint8_t, 1500> rx{};
        while (std::chrono::steady_clock::now() < deadline) {
            sockaddr_in src{};
            socklen_t srcLen = sizeof(src);
            const int n =
                ::recvfrom(sock_, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()),
                           0, reinterpret_cast<sockaddr*>(&src), &srcLen);
            if (n < 2) { continue; }
            if (tryDecryptEnetPayload(rx.data(), static_cast<size_t>(n), plainOut)) { return true; }
        }
        return false;
    }

  private:
    bool tryDecryptEnetPayload(const uint8_t* rx, size_t len, std::vector<uint8_t>& plainOut) {
        const uint16_t peerWord = satellite::readBE16(rx);
        const size_t off = (peerWord & ENET_HEADER_FLAG_SENT_TIME) != 0U ? 4U : 2U;
        if (off + 4U > len) { return false; }
        const uint8_t cmdType = rx[off] & ENET_CMD_MASK;
        const uint8_t* encPtr = nullptr;
        size_t encLen = 0U;
        if (cmdType == ENET_CMD_SEND_RELIABLE && off + 6U <= len) {
            encLen = satellite::readBE16(rx + off + 4U);
            if (off + 6U + encLen <= len) { encPtr = rx + off + 6U; }
        } else if (cmdType == ENET_CMD_SEND_UNRELIABLE && off + 8U <= len) {
            encLen = satellite::readBE16(rx + off + 6U);
            if (off + 8U + encLen <= len) { encPtr = rx + off + 8U; }
        }
        if (encPtr == nullptr || encLen == 0U) { return false; }
        std::array<uint8_t, 1500> pt{};
        size_t ptLen = 0U;
        uint32_t seq = 0U;
        if (!cipher_.open('H', ControlCipherMode::SunshineV2, encPtr, encLen, pt.data(), pt.size(),
                          ptLen, seq)) {
            return false;
        }
        plainOut.assign(pt.data(), pt.data() + ptLen);
        return true;
    }

    bool sendRaw(const uint8_t* data, size_t len) {
        const int sent = ::sendto(sock_, reinterpret_cast<const char*>(data), static_cast<int>(len),
                                  0, reinterpret_cast<const sockaddr*>(&dst_), sizeof(dst_));
        return sent == static_cast<int>(len);
    }

    SOCKET sock_ = INVALID_SOCKET;
    sockaddr_in dst_{};
    ControlCipher cipher_;
    uint32_t txEncSeq_ = 1U;
    uint16_t unrelSeq_ = 1U;
    std::deque<std::vector<uint8_t>> buffered_;
};

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_adapter", [] {
        EXPECT(sodium_init() >= 0);

        RecordingGamepadPort gamepad;
        QuietClientPort client;
        QuietLogPort log;
        SessionService sessions(gamepad, client, log);
        sessions.setRandomBytes(fillRandomBytes);

        SyntheticPicture picture;
        SyntheticSound sound;
        CatalogAppsPort apps;
        QuietCastPort cast;
        TrackingKeepAwakePort keepAwake;
        UdpMediaSocket mediaSocket;
        ScreenEpoch epoch(1U);

        ScreenPorts ports{picture, sound, apps, cast, keepAwake, mediaSocket};
        ScreenSettings settings;
        settings.allowed = [] { return true; };
        settings.port = [] { return uint16_t{0}; };

        ScreenService screen(ports, settings, sessions, epoch, log, fastestGfKernel().multiplyAdd);
        screen.start();

        GameStreamSatelliteOptions opts;
        opts.bindHost = "127.0.0.1";
        opts.hostName = "Test-Rig";
        opts.uniqueId = "0123456789abcdef0123456789abcdef";
        opts.macAddress = "11:22:33:44:55:66";
        opts.localIp = "127.0.0.1";
        opts.enableMdns = false;
        opts.useEphemeralPortsForTest = true;

        GameStreamSatelliteAdapter adapter(opts, sessions, &screen, &log);
        satellite::IGameStreamHostPort& port = adapter;

        {
            TEST("IGameStreamHostPort defaults OFF, starts cleanly, and accepts PIN windows");
            const auto s0 = port.status();
            EXPECT(s0.compiled);
            EXPECT(!s0.enabled);
            EXPECT(!s0.running);
            EXPECT_EQ(s0.pairedClients, 0U);
            EXPECT_EQ(s0.activeSessions, 0U);
            EXPECT(!port.submitPin("1234"));

            EXPECT(port.start(0U, true));
            const auto s1 = port.status();
            EXPECT(s1.compiled);
            EXPECT(s1.enabled);
            EXPECT(s1.running);
            EXPECT(s1.httpPort > 0U);
            EXPECT(s1.httpsPort > 0U);
            EXPECT(s1.lastError.empty());

            EXPECT(port.submitPin("4242"));
            EXPECT(adapter.host().pairing().isPinWindowOpen());
            EXPECT(!port.submitPin("12")); // too short
        }

        // Prepare a paired Moonlight client certificate for live mTLS HTTPS tests.
        const auto cliId = satellite::net::makeCertificate("Moonlight-Test-Client");
        EXPECT(cliId.has_value());
        const auto paired =
            adapter.host().trustStore().addOrUpdateClient("client-uuid-1", "Deck", cliId->certPem);
        EXPECT(paired.has_value());
        EXPECT_EQ(port.status().pairedClients, 1U);

        uint64_t tmpNonce = 0U;
        randombytes_buf(&tmpNonce, sizeof(tmpNonce));
        const auto tmpDir = std::filesystem::temp_directory_path() /
                            ("satellite_test_gs_adapter_mtls_" + std::to_string(tmpNonce));
        std::filesystem::create_directories(tmpDir);
        const auto cliCertPath = tmpDir / "client.pem";
        const auto cliKeyPath = tmpDir / "client.key";
        {
            std::ofstream cf(cliCertPath, std::ios::binary);
            cf << cliId->certPem;
            std::ofstream kf(cliKeyPath, std::ios::binary);
            kf << cliId->keyPem;
        }

        const auto st = port.status();
        uint32_t portalAppId = 0U;

        {
            TEST("live HTTP /serverinfo and mTLS HTTPS /applist + /appasset bridge ScreenService");
            httplib::Client httpCli("127.0.0.1", static_cast<int>(st.httpPort));
            const auto infoRes = httpCli.Get("/serverinfo");
            EXPECT(infoRes && infoRes->status == 200);
            EXPECT(infoRes->body.find("<PairStatus>0</PairStatus>") != std::string::npos);
            EXPECT(infoRes->body.find("<hostname>Test-Rig</hostname>") != std::string::npos);
            EXPECT(
                infoRes->body.find("<uniqueid>01234567-89ab-cdef-0123-456789abcdef</uniqueid>") !=
                std::string::npos);
            EXPECT(infoRes->body.find("<DoubleRefreshSupport>1</DoubleRefreshSupport>") !=
                   std::string::npos);

            httplib::SSLClient httpsCli("127.0.0.1", static_cast<int>(st.httpsPort),
                                        cliCertPath.string(), cliKeyPath.string());
            httpsCli.enable_server_certificate_verification(false);

            const auto listRes = httpsCli.Get("/applist");
            EXPECT(listRes && listRes->status == 200);
            EXPECT(listRes->body.find("<AppTitle>Desktop</AppTitle>") != std::string::npos);
            EXPECT(listRes->body.find("<AppTitle>Portal 2</AppTitle>") != std::string::npos);

            const size_t portalPos = listRes->body.find("<AppTitle>Portal 2</AppTitle>");
            EXPECT(portalPos != std::string::npos);
            const std::string idStr = extractXmlTag(listRes->body.substr(portalPos), "ID");
            EXPECT(!idStr.empty());
            portalAppId = static_cast<uint32_t>(std::stoul(idStr));
            EXPECT(portalAppId >= 2U);

            const auto artRes = httpsCli.Get("/appasset?appid=" + std::to_string(portalAppId));
            EXPECT(artRes && artRes->status == 200);
            EXPECT_EQ(artRes->get_header_value("Content-Type"), std::string("image/png"));
            EXPECT_EQ(artRes->body.size(), size_t{15});
            EXPECT(artRes->body.find("PORTAL2") != std::string::npos);
        }

        {
            TEST(
                "live /launch + RTSP ANNOUNCE/PLAY streams video and 5ms audio from ScreenService");
            std::atomic<uint64_t> videoPackets{0U};
            std::atomic<uint64_t> audioPackets{0U};
            adapter.host().videoSender().setPacketSink(
                [](void* u, const uint8_t*, size_t len) noexcept {
                    if (len > VIDEO_RTP_HEADER_BYTES) {
                        static_cast<std::atomic<uint64_t>*>(u)->fetch_add(
                            1U, std::memory_order_relaxed);
                    }
                },
                &videoPackets);
            adapter.host().audioSender().setPacketSink(
                [](void* u, const uint8_t*, size_t len) noexcept {
                    if (len > AUDIO_RTP_HEADER_BYTES) {
                        static_cast<std::atomic<uint64_t>*>(u)->fetch_add(
                            1U, std::memory_order_relaxed);
                    }
                },
                &audioPackets);

            httplib::SSLClient httpsCli("127.0.0.1", static_cast<int>(st.httpsPort),
                                        cliCertPath.string(), cliKeyPath.string());
            httpsCli.enable_server_certificate_verification(false);
            const auto launchRes =
                httpsCli.Get("/launch?appid=" + std::to_string(portalAppId) +
                             "&mode=1280x720x60&rikey=00112233445566778899AABBCCDDEEFF&rikeyid=7"
                             "&virtualDisplay=1&double_refresh=1&surroundAudioInfo=196610");
            EXPECT(launchRes && launchRes->status == 200);
            EXPECT(launchRes->body.find("<gamesession>1</gamesession>") != std::string::npos);
            EXPECT_EQ(port.status().activeSessions, 1U);

            // Verify ScreenService started the requested app on its worker thread.
            EXPECT(waitUntil([&] {
                std::lock_guard<std::mutex> lk(apps.mtx_);
                return !apps.startedApps_.empty() && apps.startedApps_[0] == "steam:620";
            }));

            // Drive RTSP ANNOUNCE + PLAY so video/audio senders configure and stream.
            const std::string announce = "ANNOUNCE streamid=control/13/0 RTSP/1.0\r\n"
                                         "CSeq: 3\r\n"
                                         "Content-type: application/sdp\r\n\r\n"
                                         "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                         "a=x-nv-video[0].clientViewportHt:720\r\n"
                                         "a=x-nv-video[0].maxFPS:60\r\n"
                                         "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                         "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                         "a=x-nv-audio.surround.numChannels:2\r\n"
                                         "a=x-ss-general.encryptionEnabled:1\r\n";
            const std::string annReply = adapter.host().rtspHandler().handleRequest(announce);
            EXPECT(annReply.find("200 OK") != std::string::npos);
            const std::string playReply = adapter.host().rtspHandler().handleRequest(
                "PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 4\r\n\r\n");
            EXPECT(playReply.find("200 OK") != std::string::npos);

            // SyntheticPicture + SyntheticSound deliver real frames and 5ms PCM end-to-end!
            EXPECT(waitUntil([&] { return videoPackets.load() >= 3U; }, 4000));
            EXPECT(waitUntil([&] { return audioPackets.load() >= 4U; }, 4000));

            // D-103: /resume live reconfigure updates mode/HDR/bitrate without relaunching app,
            // and fires PKT_HDR_MODE cleanly on HDR10 -> SDR transitions over the live ENet UDP
            // control channel (zero off-thread ControlSession access).
            {
                std::array<uint8_t, 16> riKey{};
                for (size_t i = 0U; i < 16U; ++i) { riKey[i] = static_cast<uint8_t>(i * 0x11U); }

                const auto resumeHdr = httpsCli.Get("/resume?appid=" + std::to_string(portalAppId) +
                                                    "&mode=1920x1080x60&hdrMode=1&rikey="
                                                    "00112233445566778899AABBCCDDEEFF&rikeyid=2");
                EXPECT(resumeHdr && resumeHdr->status == 200);
                // App was NOT relaunched on /resume.
                {
                    std::lock_guard<std::mutex> lk(apps.mtx_);
                    EXPECT_EQ(apps.startedApps_.size(), size_t{1});
                }
                const std::string annHdr = "ANNOUNCE streamid=control/13/0 RTSP/1.0\r\n"
                                           "CSeq: 5\r\n"
                                           "Content-type: application/sdp\r\n\r\n"
                                           "a=x-nv-video[0].clientViewportWd:1920\r\n"
                                           "a=x-nv-video[0].clientViewportHt:1080\r\n"
                                           "a=x-nv-video[0].maxFPS:60\r\n"
                                           "a=x-nv-video[0].dynamicRangeMode:1\r\n"
                                           "a=x-nv-vqos[0].bitStreamFormat:1\r\n"
                                           "a=x-ml-video.configuredBitrateKbps:25000\r\n"
                                           "a=x-nv-audio.surround.numChannels:2\r\n"
                                           "a=x-ss-general.encryptionEnabled:1\r\n";
                EXPECT(adapter.host().rtspHandler().handleRequest(annHdr).find("200 OK") !=
                       std::string::npos);
                EXPECT(adapter.host()
                           .rtspHandler()
                           .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 6\r\n\r\n")
                           .find("200 OK") != std::string::npos);

                LocalControlPeer hdrPeer;
                EXPECT(
                    hdrPeer.connect(adapter.host().controlPort(),
                                    adapter.host().rtspHandler().setupTokens().controlConnectData,
                                    riKey, adapter.host().controlSession()));
                std::vector<uint8_t> hdrPkt;
                EXPECT(hdrPeer.recvEncryptedControl(hdrPkt));
                EXPECT(hdrPkt.size() >= 5U);
                if (hdrPkt.size() >= 5U) {
                    EXPECT_EQ(satellite::readLE16(hdrPkt.data()), PKT_HDR_MODE);
                    EXPECT_EQ(hdrPkt[4], uint8_t{1U});
                }

                // Transition HDR10 -> SDR: emits PKT_HDR_MODE(enabled=0) with zero HDR10 latch!
                const auto resumeSdr = httpsCli.Get(
                    "/resume?appid=" + std::to_string(portalAppId) +
                    "&mode=1280x720x60&hdrMode=0&rikey=00112233445566778899AABBCCDDEEFF&rikeyid=3");
                EXPECT(resumeSdr && resumeSdr->status == 200);
                const std::string annSdr = "ANNOUNCE streamid=control/13/0 RTSP/1.0\r\n"
                                           "CSeq: 7\r\n"
                                           "Content-type: application/sdp\r\n\r\n"
                                           "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                           "a=x-nv-video[0].clientViewportHt:720\r\n"
                                           "a=x-nv-video[0].maxFPS:60\r\n"
                                           "a=x-nv-video[0].dynamicRangeMode:0\r\n"
                                           "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                           "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                           "a=x-nv-audio.surround.numChannels:2\r\n"
                                           "a=x-ss-general.encryptionEnabled:1\r\n";
                EXPECT(adapter.host().rtspHandler().handleRequest(annSdr).find("200 OK") !=
                       std::string::npos);
                EXPECT(adapter.host()
                           .rtspHandler()
                           .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 8\r\n\r\n")
                           .find("200 OK") != std::string::npos);

                LocalControlPeer sdrPeer;
                EXPECT(
                    sdrPeer.connect(adapter.host().controlPort(),
                                    adapter.host().rtspHandler().setupTokens().controlConnectData,
                                    riKey, adapter.host().controlSession()));
                std::vector<uint8_t> sdrPkt;
                EXPECT(sdrPeer.recvEncryptedControl(sdrPkt));
                EXPECT(sdrPkt.size() >= 5U);
                if (sdrPkt.size() >= 5U) {
                    EXPECT_EQ(satellite::readLE16(sdrPkt.data()), PKT_HDR_MODE);
                    EXPECT_EQ(sdrPkt[4], uint8_t{0U});
                }
            }

            adapter.host().videoSender().setPacketSink(nullptr, nullptr);
            adapter.host().audioSender().setPacketSink(nullptr, nullptr);
        }

        {
            TEST(
                "ControlSession input bridges to SessionService virtual pads, KBM, mouse, haptics");
            std::array<uint8_t, 16> riKey{};
            for (size_t i = 0U; i < 16U; ++i) { riKey[i] = static_cast<uint8_t>(i * 0x11U); }

            LocalControlPeer ctrlPeer;
            EXPECT(ctrlPeer.connect(adapter.host().controlPort(),
                                    adapter.host().rtspHandler().setupTokens().controlConnectData,
                                    riKey, adapter.host().controlSession()));

            const auto sendPlainControl = [&](const uint8_t* plain, size_t len) {
                EXPECT(ctrlPeer.sendEncryptedControl(plain, len));
            };

            // 1. Controller arrival (PlayStation DualSense on slot 0) + gamepad report.
            {
                std::array<uint8_t, 64> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_CONTROLLER_ARRIVAL, 8U);
                p[off + 0] = 0U; // slot 0
                p[off + 1] = 2U; // PlayStation
                p[off + 2] = 0x40U;
                satellite::writeLE32(p.data() + off + 4, 0x0020FFFFU);
                sendPlainControl(p.data(), off + 8U);
            }
            EXPECT(waitUntil([&] {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                return gamepad.plugCount_ >= 1 &&
                       gamepad.lastPluggedIdentity_ == GamepadIdentity::DualSense;
            }));

            uint32_t pluggedSerial = 0U;
            {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                pluggedSerial = gamepad.lastPluggedSerial_;
            }
            EXPECT(pluggedSerial >= 1U);

            {
                std::array<uint8_t, 64> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_CONTROLLER_MULTI, 26U);
                satellite::writeLE16(p.data() + off + 2, 0U);       // slot 0
                satellite::writeLE16(p.data() + off + 4, 0x0001U);  // active mask
                satellite::writeLE16(p.data() + off + 8, 0x1001U);  // A + DPAD_UP
                p[off + 10] = 200U;                                 // LT
                p[off + 11] = 128U;                                 // RT
                satellite::writeLE16(p.data() + off + 12, 1234U);   // LX
                satellite::writeLE16(p.data() + off + 22, 0x0021U); // MISC + PADDLE1
                sendPlainControl(p.data(), off + 26U);
            }
            EXPECT(waitUntil([&] {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                return gamepad.inputCount_ >= 1;
            }));
            {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                EXPECT(gamepad.inputCount_ >= 1);
                EXPECT_EQ(gamepad.lastInputSerial_, pluggedSerial);
                EXPECT_EQ(gamepad.lastInput_.pad.wButtons, uint16_t{0x1001U});
                EXPECT_EQ(gamepad.lastInput_.pad.bLeftTrigger, uint8_t{200U});
                EXPECT_EQ(gamepad.lastInput_.pad.sThumbLX, int16_t{1234});
                EXPECT((gamepad.lastInput_.extButtons & EXT_BUTTON_RIGHT_PADDLE1) != 0U);
                EXPECT((gamepad.lastInput_.extButtons & EXT_BUTTON_MISC1) != 0U);
            }

            // 2. Keyboard VK_SPACE (0x20 -> HID 0x2C), UTF-8, rel/abs mouse, scroll.
            {
                std::array<uint8_t, 32> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_KEYBOARD_DOWN, 4U);
                p[off + 0] = 0U;
                satellite::writeLE16(p.data() + off + 1, 0x0020U); // VK_SPACE
                p[off + 3] = 0x01U;
                sendPlainControl(p.data(), off + 4U);
            }
            {
                std::array<uint8_t, 32> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_UTF8_TEXT, 2U);
                p[off + 0] = 'h';
                p[off + 1] = 'i';
                sendPlainControl(p.data(), off + 2U);
            }
            {
                std::array<uint8_t, 32> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_MOUSE_MOVE_REL, 4U);
                satellite::writeBE16(p.data() + off + 0, static_cast<uint16_t>(int16_t{15}));
                satellite::writeBE16(p.data() + off + 2, static_cast<uint16_t>(int16_t{-7}));
                sendPlainControl(p.data(), off + 4U);
            }
            {
                std::array<uint8_t, 32> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_MOUSE_MOVE_ABS, 10U);
                satellite::writeBE16(p.data() + off + 0, 640U);
                satellite::writeBE16(p.data() + off + 2, 360U);
                satellite::writeBE16(p.data() + off + 6, 1280U);
                satellite::writeBE16(p.data() + off + 8, 720U);
                sendPlainControl(p.data(), off + 10U);
            }
            EXPECT(waitUntil([&] {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                return gamepad.keyboardCount_ >= 1 && gamepad.textCount_ >= 1 &&
                       gamepad.relMouseCount_ >= 1 && gamepad.absMouseCount_ >= 1;
            }));
            {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                EXPECT_EQ(gamepad.keyboardCount_, 1);
                EXPECT_EQ(gamepad.lastHidUsage_, uint16_t{0x2CU});
                EXPECT_EQ(gamepad.lastKeyFlags_, KEYBOARD_FLAG_DOWN);
                EXPECT_EQ(gamepad.lastText_, std::string("hi"));
                EXPECT_EQ(gamepad.lastMouseDx_, 15);
                EXPECT_EQ(gamepad.lastMouseDy_, -7);
                EXPECT_EQ(gamepad.absMouseCount_, 1);
                EXPECT(gamepad.lastAbsX_ >= 32760U && gamepad.lastAbsX_ <= 32775U);
            }

            // 3. Backend haptics -> SessionService -> GameStreamHost outbound MPSC -> UDP ENet.
            gamepad.fireRumble(pluggedSerial, RumbleReport{32000U, 16000U, 200U});
            gamepad.fireLightbar(pluggedSerial, 10U, 20U, 30U);
            TriggerEffectsReport trig{};
            trig.left[0] = 2U;
            trig.right[0] = 6U;
            gamepad.fireTriggers(pluggedSerial, trig);
            gamepad.firePlayerLeds(pluggedSerial, 0x05U);

            std::vector<uint16_t> recvTypes;
            for (int i = 0; i < 4; ++i) {
                std::vector<uint8_t> pkt;
                EXPECT(ctrlPeer.recvEncryptedControl(pkt));
                if (pkt.size() >= 2U) { recvTypes.push_back(satellite::readLE16(pkt.data())); }
            }
            EXPECT_EQ(recvTypes.size(), size_t{4});
            if (recvTypes.size() == 4U) {
                EXPECT_EQ(recvTypes[0], PKT_RUMBLE_DATA);
                EXPECT_EQ(recvTypes[1], PKT_RGB_LED);
                EXPECT_EQ(recvTypes[2], PKT_ADAPTIVE_TRIGGERS);
                EXPECT_EQ(recvTypes[3], PKT_PLAYER_LEDS);
            }
        }

        {
            TEST(
                "HTTPS /cancel and IGameStreamHostPort::stop tear down session, pads, and sockets");
            httplib::SSLClient httpsCli("127.0.0.1", static_cast<int>(st.httpsPort),
                                        cliCertPath.string(), cliKeyPath.string());
            httpsCli.enable_server_certificate_verification(false);
            const auto cancelRes = httpsCli.Get("/cancel");
            EXPECT(cancelRes && cancelRes->status == 200);
            EXPECT(cancelRes->body.find("<cancel>1</cancel>") != std::string::npos);
            EXPECT_EQ(port.status().activeSessions, 0U);
            {
                std::lock_guard<std::mutex> lk(gamepad.mtx_);
                EXPECT(gamepad.plugged_.empty());
                EXPECT(gamepad.unplugCount_ >= 1);
            }

            port.stop();
            const auto afterStop = port.status();
            EXPECT(afterStop.compiled);
            EXPECT(!afterStop.enabled);
            EXPECT(!afterStop.running);
            EXPECT_EQ(afterStop.activeSessions, 0U);
        }

        screen.stop();

        {
            TEST("GameStream /resume clears stale RTSP params, RTSP dynamicRangeMode=0 overrides "
                 "launch hdrMode=1, and stale-IDR frames cannot prematurely emit PKT_HDR_MODE");
            ControlledPicturePort ctrlPic;
            SyntheticSound ctrlSound;
            CatalogAppsPort ctrlApps;
            QuietCastPort ctrlCast;
            TrackingKeepAwakePort ctrlAwake;
            UdpMediaSocket ctrlSock;
            ScreenEpoch ctrlEpoch(1U);
            ScreenPorts ctrlPorts{ctrlPic, ctrlSound, ctrlApps, ctrlCast, ctrlAwake, ctrlSock};
            ScreenService ctrlScreen(ctrlPorts, settings, sessions, ctrlEpoch, log,
                                     fastestGfKernel().multiplyAdd);
            ctrlScreen.start();

            GameStreamSatelliteOptions ctrlOpts;
            ctrlOpts.bindHost = "127.0.0.1";
            ctrlOpts.hostName = "Satellite-HDR-Guard";
            ctrlOpts.uniqueId = "abcdef0123456789abcdef0123456789";
            ctrlOpts.macAddress = "11:22:33:44:55:67";
            ctrlOpts.localIp = "127.0.0.1";
            ctrlOpts.enableMdns = false;
            ctrlOpts.useEphemeralPortsForTest = true;
            GameStreamSatelliteAdapter ctrlAdapter(std::move(ctrlOpts), sessions, &ctrlScreen,
                                                   &log);
            EXPECT(ctrlAdapter.start(0U, true));
            const auto cst = ctrlAdapter.status();
            EXPECT(cst.running);
            EXPECT(cliId.has_value());
            if (cliId) {
                EXPECT(ctrlAdapter.host()
                           .trustStore()
                           .addOrUpdateClient("client-uuid-hdr", "Deck", cliId->certPem)
                           .has_value());
            }

            httplib::SSLClient cHttps("127.0.0.1", static_cast<int>(cst.httpsPort),
                                      cliCertPath.string(), cliKeyPath.string());
            cHttps.enable_server_certificate_verification(false);
            const auto al = cHttps.Get("/applist");
            EXPECT(al && al->status == 200);
            const std::string idStr = extractXmlTag(al->body, "ID");
            EXPECT(!idStr.empty());
            const auto appNum = static_cast<uint32_t>(std::stoul(idStr));

            std::array<uint8_t, 16> riKey{};
            for (size_t i = 0U; i < 16U; ++i) { riKey[i] = static_cast<uint8_t>(i * 0x11U); }

            // 1. Launch HDR10 + RTSP ANNOUNCE dynamicRangeMode:1 + PLAY.
            const auto lHdr = cHttps.Get(
                "/launch?appid=" + std::to_string(appNum) +
                "&mode=1920x1080x60&hdrMode=1&rikey=00112233445566778899AABBCCDDEEFF&rikeyid=1");
            EXPECT(lHdr && lHdr->status == 200);
            EXPECT(ctrlAdapter.host()
                       .rtspHandler()
                       .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 1\r\n"
                                      "Content-type: application/sdp\r\n\r\n"
                                      "a=x-nv-video[0].clientViewportWd:1920\r\n"
                                      "a=x-nv-video[0].clientViewportHt:1080\r\n"
                                      "a=x-nv-video[0].maxFPS:60\r\n"
                                      "a=x-nv-video[0].dynamicRangeMode:1\r\n"
                                      "a=x-nv-vqos[0].bitStreamFormat:1\r\n"
                                      "a=x-ml-video.configuredBitrateKbps:25000\r\n"
                                      "a=x-nv-audio.surround.numChannels:2\r\n"
                                      "a=x-ss-general.encryptionEnabled:1\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(ctrlAdapter.host()
                       .rtspHandler()
                       .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 2\r\n\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(waitUntil([&] { return ctrlPic.starts_.load() >= 1U; }));
            EXPECT(ctrlPic.lastStart().video.hdr10);

            LocalControlPeer ctrlHdrPeer;
            EXPECT(ctrlHdrPeer.connect(
                ctrlAdapter.host().controlPort(),
                ctrlAdapter.host().rtspHandler().setupTokens().controlConnectData, riKey,
                ctrlAdapter.host().controlSession()));

            // Stale SDR keyframe MUST NOT consume pendingHdrPush_ == 1U (HDR10)!
            const uint64_t beforeStaleSdr = ctrlAdapter.host().controlSession().outboundEnqueued();
            ctrlPic.emitKeyframe(/*hdr10=*/false);
            EXPECT_EQ(ctrlAdapter.host().controlSession().outboundEnqueued(), beforeStaleSdr);
            // Matching HDR10 keyframe consumes pendingHdrPush_ == 1U cleanly!
            ctrlPic.emitKeyframe(/*hdr10=*/true);
            EXPECT_EQ(ctrlAdapter.host().controlSession().outboundEnqueued(), beforeStaleSdr + 1U);
            {
                std::vector<uint8_t> pkt;
                EXPECT(ctrlHdrPeer.recvEncryptedControl(pkt));
                EXPECT(pkt.size() >= 5U);
                if (pkt.size() >= 5U) {
                    EXPECT_EQ(satellite::readLE16(pkt.data()), PKT_HDR_MODE);
                    EXPECT_EQ(pkt[4], uint8_t{1U});
                }
            }

            // 2. /resume?mode=1280x720x60&hdrMode=0 MUST clear stale activeRtsp_ immediately
            //    so updateExternalMedia switches to 1280x720 SDR even before the new ANNOUNCE!
            const uint32_t reconfigsBeforeResume = ctrlPic.reconfigures_.load();
            const auto rSdr = cHttps.Get(
                "/resume?appid=" + std::to_string(appNum) +
                "&mode=1280x720x60&hdrMode=0&rikey=00112233445566778899AABBCCDDEEFF&rikeyid=2");
            EXPECT(rSdr && rSdr->status == 200);
            EXPECT(waitUntil([&] { return ctrlPic.reconfigures_.load() > reconfigsBeforeResume; }));
            const PictureStart afterResume = ctrlPic.lastStart();
            EXPECT_EQ(afterResume.video.width, 1280U);
            EXPECT_EQ(afterResume.video.height, 720U);
            EXPECT(!afterResume.video.hdr10);

            // 3. RTSP ANNOUNCE dynamicRangeMode:0 + PLAY -> stale HDR10 keyframe MUST NOT emit
            //    PKT_HDR_MODE(false); only matching SDR keyframe emits it!
            EXPECT(ctrlAdapter.host()
                       .rtspHandler()
                       .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 3\r\n"
                                      "Content-type: application/sdp\r\n\r\n"
                                      "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                      "a=x-nv-video[0].clientViewportHt:720\r\n"
                                      "a=x-nv-video[0].maxFPS:60\r\n"
                                      "a=x-nv-video[0].dynamicRangeMode:0\r\n"
                                      "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                      "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                      "a=x-nv-audio.surround.numChannels:2\r\n"
                                      "a=x-ss-general.encryptionEnabled:1\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(ctrlAdapter.host()
                       .rtspHandler()
                       .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 4\r\n\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(!ctrlPic.lastStart().video.hdr10);

            LocalControlPeer ctrlSdrPeer;
            EXPECT(ctrlSdrPeer.connect(
                ctrlAdapter.host().controlPort(),
                ctrlAdapter.host().rtspHandler().setupTokens().controlConnectData, riKey,
                ctrlAdapter.host().controlSession()));

            // Pre-reconfigure HDR10 keyframe MUST NOT consume pendingHdrPush_ == 2U (SDR)!
            const uint64_t beforeStaleHdr = ctrlAdapter.host().controlSession().outboundEnqueued();
            ctrlPic.emitKeyframe(/*hdr10=*/true);
            EXPECT_EQ(ctrlAdapter.host().controlSession().outboundEnqueued(), beforeStaleHdr);
            // Matching SDR keyframe emits PKT_HDR_MODE(false) cleanly!
            ctrlPic.emitKeyframe(/*hdr10=*/false);
            EXPECT_EQ(ctrlAdapter.host().controlSession().outboundEnqueued(), beforeStaleHdr + 1U);
            {
                std::vector<uint8_t> pkt;
                EXPECT(ctrlSdrPeer.recvEncryptedControl(pkt));
                EXPECT(pkt.size() >= 5U);
                if (pkt.size() >= 5U) {
                    EXPECT_EQ(satellite::readLE16(pkt.data()), PKT_HDR_MODE);
                    EXPECT_EQ(pkt[4], uint8_t{0U});
                }
            }

            // 4. Resume with hdrMode=1 then ANNOUNCE dynamicRangeMode:0 -> SDR wins (no || latch).
            const uint32_t reconfigsBeforeHdrResume = ctrlPic.reconfigures_.load();
            const auto lHdrThenSdr = cHttps.Get(
                "/resume?appid=" + std::to_string(appNum) +
                "&mode=1920x1080x60&hdrMode=1&rikey=00112233445566778899AABBCCDDEEFF&rikeyid=3");
            EXPECT(lHdrThenSdr && lHdrThenSdr->status == 200);
            EXPECT(
                waitUntil([&] { return ctrlPic.reconfigures_.load() > reconfigsBeforeHdrResume; }));
            EXPECT(ctrlPic.lastStart().video.hdr10);
            const uint32_t reconfigsBeforeOverridePlay = ctrlPic.reconfigures_.load();
            EXPECT(ctrlAdapter.host()
                       .rtspHandler()
                       .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 5\r\n"
                                      "Content-type: application/sdp\r\n\r\n"
                                      "a=x-nv-video[0].clientViewportWd:1920\r\n"
                                      "a=x-nv-video[0].clientViewportHt:1080\r\n"
                                      "a=x-nv-video[0].maxFPS:60\r\n"
                                      "a=x-nv-video[0].dynamicRangeMode:0\r\n"
                                      "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                      "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                      "a=x-nv-audio.surround.numChannels:2\r\n"
                                      "a=x-ss-general.encryptionEnabled:1\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(ctrlAdapter.host()
                       .rtspHandler()
                       .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 6\r\n\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(waitUntil(
                [&] { return ctrlPic.reconfigures_.load() > reconfigsBeforeOverridePlay; }));
            EXPECT(!ctrlPic.lastStart().video.hdr10);

            ctrlAdapter.stop();
            ctrlScreen.stop();
        }

        {
            TEST("Concurrent /resume HDR10<->SDR reconfigure, live packet-sink churn, and "
                 "teardown stress (race & lifetime regression)");
            SyntheticPicture stressPic;
            SyntheticSound stressSound;
            CatalogAppsPort stressApps;
            QuietCastPort stressCast;
            TrackingKeepAwakePort stressAwake;
            UdpMediaSocket stressSock;
            ScreenEpoch stressEpoch(1U);
            ScreenPorts stressPorts{stressPic,  stressSound, stressApps,
                                    stressCast, stressAwake, stressSock};
            ScreenService stressScreen(stressPorts, settings, sessions, stressEpoch, log,
                                       fastestGfKernel().multiplyAdd);
            stressScreen.start();

            GameStreamSatelliteOptions stressOpts;
            stressOpts.bindHost = "127.0.0.1";
            stressOpts.hostName = "Satellite-Stress";
            stressOpts.uniqueId = "fedcba9876543210fedcba9876543210";
            stressOpts.macAddress = "11:22:33:44:55:68";
            stressOpts.localIp = "127.0.0.1";
            stressOpts.enableMdns = false;
            stressOpts.useEphemeralPortsForTest = true;

            GameStreamSatelliteAdapter stressAdapter(std::move(stressOpts), sessions, &stressScreen,
                                                     &log);
            EXPECT(stressAdapter.start(0U, true));
            EXPECT(cliId.has_value());
            if (cliId) {
                EXPECT(stressAdapter.host()
                           .trustStore()
                           .addOrUpdateClient("client-uuid-stress", "Deck", cliId->certPem)
                           .has_value());
            }

            const auto sst = stressAdapter.status();
            httplib::SSLClient sHttps("127.0.0.1", static_cast<int>(sst.httpsPort),
                                      cliCertPath.string(), cliKeyPath.string());
            sHttps.enable_server_certificate_verification(false);

            std::array<uint8_t, 16> riKey{};
            std::string riKeyHex;
            riKeyHex.reserve(32U);
            constexpr std::string_view kHexDigits = "0123456789ABCDEF";
            for (size_t i = 0U; i < 16U; ++i) {
                riKey[i] = static_cast<uint8_t>(i * 0x11U);
                const auto hi = (static_cast<uint32_t>(riKey[i]) >> 4U) & 0x0FU;
                const auto lo = static_cast<uint32_t>(riKey[i]) & 0x0FU;
                riKeyHex.push_back(kHexDigits[hi]);
                riKeyHex.push_back(kHexDigits[lo]);
            }

            // 1. Hammer live videoSender/audioSender setPacketSink attach/detach with stack-local
            //    counters while SyntheticPicture + SyntheticSound stream at 60 FPS + 5 ms audio,
            //    simultaneously alternating /resume HDR10 <-> SDR + RTSP ANNOUNCE/PLAY!
            const auto l0 = sHttps.Get("/launch?appid=1&mode=1280x720x60&rikey=" + riKeyHex +
                                       "&rikeyid=1&surroundAudioInfo=196610");
            EXPECT(l0 && l0->status == 200);
            EXPECT(stressAdapter.host()
                       .rtspHandler()
                       .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 1\r\n"
                                      "Content-type: application/sdp\r\n\r\n"
                                      "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                      "a=x-nv-video[0].clientViewportHt:720\r\n"
                                      "a=x-nv-video[0].maxFPS:60\r\n"
                                      "a=x-nv-video[0].dynamicRangeMode:0\r\n"
                                      "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                      "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                      "a=x-nv-audio.surround.numChannels:2\r\n"
                                      "a=x-ss-general.encryptionEnabled:1\r\n")
                       .find("200 OK") != std::string::npos);
            EXPECT(stressAdapter.host()
                       .rtspHandler()
                       .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 2\r\n\r\n")
                       .find("200 OK") != std::string::npos);

            std::atomic<bool> stopSinkChurn{false};
            std::thread sinkChurn([&] {
                while (!stopSinkChurn.load(std::memory_order_acquire)) {
                    std::atomic<uint64_t> localVid{0U};
                    std::atomic<uint64_t> localAud{0U};
                    stressAdapter.host().videoSender().setPacketSink(
                        [](void* u, const uint8_t*, size_t len) noexcept {
                            if (len > VIDEO_RTP_HEADER_BYTES) {
                                static_cast<std::atomic<uint64_t>*>(u)->fetch_add(
                                    1U, std::memory_order_relaxed);
                            }
                        },
                        &localVid);
                    stressAdapter.host().audioSender().setPacketSink(
                        [](void* u, const uint8_t*, size_t len) noexcept {
                            if (len > AUDIO_RTP_HEADER_BYTES) {
                                static_cast<std::atomic<uint64_t>*>(u)->fetch_add(
                                    1U, std::memory_order_relaxed);
                            }
                        },
                        &localAud);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    stressAdapter.host().videoSender().setPacketSink(nullptr, nullptr);
                    stressAdapter.host().audioSender().setPacketSink(nullptr, nullptr);
                }
            });

            for (int iter = 0; iter < 8; ++iter) {
                const bool wantHdr = (iter % 2) == 0;
                const char* mode = wantHdr ? "1920x1080x60" : "1280x720x60";
                const char* wd = wantHdr ? "1920" : "1280";
                const char* ht = wantHdr ? "1080" : "720";
                const char* dr = wantHdr ? "1" : "0";
                const char* fmt = wantHdr ? "1" : "0";

                std::string resumeUrl = "/resume?appid=1&mode=";
                resumeUrl += mode;
                resumeUrl += "&hdrMode=";
                resumeUrl += dr;
                resumeUrl += "&rikey=";
                resumeUrl += riKeyHex;
                resumeUrl += "&rikeyid=";
                resumeUrl += std::to_string(iter + 10);
                const auto r = sHttps.Get(resumeUrl);
                EXPECT(r && r->status == 200);

                std::string ann = "ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: ";
                ann += std::to_string(iter * 2 + 10);
                ann += "\r\nContent-type: application/sdp\r\n\r\n"
                       "a=x-nv-video[0].clientViewportWd:";
                ann += wd;
                ann += "\r\na=x-nv-video[0].clientViewportHt:";
                ann += ht;
                ann += "\r\na=x-nv-video[0].maxFPS:60\r\n"
                       "a=x-nv-video[0].dynamicRangeMode:";
                ann += dr;
                ann += "\r\na=x-nv-vqos[0].bitStreamFormat:";
                ann += fmt;
                ann += "\r\na=x-ml-video.configuredBitrateKbps:20000\r\n"
                       "a=x-nv-audio.surround.numChannels:2\r\n"
                       "a=x-ss-general.encryptionEnabled:1\r\n";
                EXPECT(stressAdapter.host().rtspHandler().handleRequest(ann).find("200 OK") !=
                       std::string::npos);
                std::string playReq = "PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: ";
                playReq += std::to_string(iter * 2 + 11);
                playReq += "\r\n\r\n";
                EXPECT(stressAdapter.host().rtspHandler().handleRequest(playReq).find("200 OK") !=
                       std::string::npos);

                LocalControlPeer peer;
                EXPECT(peer.connect(
                    stressAdapter.host().controlPort(),
                    stressAdapter.host().rtspHandler().setupTokens().controlConnectData, riKey,
                    stressAdapter.host().controlSession()));

                // Send mouse button input concurrently with reconfigures & verify PKT_HDR_MODE.
                std::array<uint8_t, 24> btn{};
                const size_t off = buildInputHeader(btn.data(), INPUT_MOUSE_BUTTON_DOWN, 1U);
                btn[off] = 1U;
                EXPECT(peer.sendEncryptedControl(btn.data(), off + 1U));

                std::vector<uint8_t> pkt;
                EXPECT(peer.recvEncryptedControl(pkt));
                EXPECT(pkt.size() >= 5U);
                if (pkt.size() >= 5U) {
                    EXPECT_EQ(satellite::readLE16(pkt.data()), PKT_HDR_MODE);
                    EXPECT_EQ(pkt[4], static_cast<uint8_t>(wantHdr ? 1U : 0U));
                }
            }

            stopSinkChurn.store(true, std::memory_order_release);
            sinkChurn.join();

            // 2. Rapid /cancel + stop() + restart + destructor teardown without explicit /cancel.
            const auto cRes = sHttps.Get("/cancel");
            EXPECT(cRes && cRes->status == 200);
            stressAdapter.stop();

            for (int cycle = 0; cycle < 4; ++cycle) {
                GameStreamSatelliteOptions cycOpts;
                cycOpts.bindHost = "127.0.0.1";
                cycOpts.hostName = "Satellite-Teardown";
                cycOpts.uniqueId = "1234567890abcdef1234567890abcdef";
                cycOpts.macAddress = "11:22:33:44:55:69";
                cycOpts.localIp = "127.0.0.1";
                cycOpts.enableMdns = false;
                cycOpts.useEphemeralPortsForTest = true;
                GameStreamSatelliteAdapter cycAdapter(std::move(cycOpts), sessions, &stressScreen,
                                                      &log);
                EXPECT(cycAdapter.start(0U, true));
                if (cliId) {
                    EXPECT(cycAdapter.host()
                               .trustStore()
                               .addOrUpdateClient("client-uuid-cyc", "Deck", cliId->certPem)
                               .has_value());
                }
                const auto cst2 = cycAdapter.status();
                httplib::SSLClient cycHttps("127.0.0.1", static_cast<int>(cst2.httpsPort),
                                            cliCertPath.string(), cliKeyPath.string());
                cycHttps.enable_server_certificate_verification(false);
                const auto cl = cycHttps.Get("/launch?appid=1&mode=1280x720x60&rikey=" + riKeyHex +
                                             "&rikeyid=1&surroundAudioInfo=196610");
                EXPECT(cl && cl->status == 200);
                EXPECT(cycAdapter.host()
                           .rtspHandler()
                           .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 1\r\n"
                                          "Content-type: application/sdp\r\n\r\n"
                                          "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                          "a=x-nv-video[0].clientViewportHt:720\r\n"
                                          "a=x-nv-video[0].maxFPS:60\r\n"
                                          "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                          "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                          "a=x-nv-audio.surround.numChannels:2\r\n"
                                          "a=x-ss-general.encryptionEnabled:1\r\n")
                           .find("200 OK") != std::string::npos);
                EXPECT(cycAdapter.host()
                           .rtspHandler()
                           .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 2\r\n\r\n")
                           .find("200 OK") != std::string::npos);
                std::atomic<uint64_t> cycVid{0U};
                cycAdapter.host().videoSender().setPacketSink(
                    [](void* u, const uint8_t*, size_t len) noexcept {
                        if (len > VIDEO_RTP_HEADER_BYTES) {
                            static_cast<std::atomic<uint64_t>*>(u)->fetch_add(
                                1U, std::memory_order_relaxed);
                        }
                    },
                    &cycVid);
                EXPECT(waitUntil([&] { return cycVid.load() >= 2U; }, 4000));
                cycAdapter.host().videoSender().setPacketSink(nullptr, nullptr);
                // Destroy cycAdapter directly while live media is running (tests ~Adapter).
            }

            // X-18: forgetting a GameStream client via host.unpairClient() AND via mTLS HTTPS
            // /unpair terminates its active session, stops external media, wipes riKey, and
            // purges trust store + pending pairing.
            for (const bool viaHttpsUnpair : {false, true}) {
                TEST(viaHttpsUnpair
                         ? "X-18: mTLS HTTPS /unpair closes active GameStream session, stops "
                           "media, and wipes riKey"
                         : "X-18: GameStreamHost::unpairClient closes active session, stops "
                           "media, and wipes riKey");
                GameStreamSatelliteOptions uOpts;
                uOpts.bindHost = "127.0.0.1";
                uOpts.hostName = "Satellite-Unpair";
                uOpts.uniqueId = "abcdef0123456789abcdef0123456789";
                uOpts.macAddress = "11:22:33:44:55:70";
                uOpts.localIp = "127.0.0.1";
                uOpts.enableMdns = false;
                uOpts.useEphemeralPortsForTest = true;
                auto uAdapter = std::make_unique<GameStreamSatelliteAdapter>(
                    std::move(uOpts), sessions, &stressScreen, &log);
                EXPECT(uAdapter->start(0U, true));
                const std::string targetUuid = "client-uuid-forget";
                if (cliId) {
                    EXPECT(uAdapter->host()
                               .trustStore()
                               .addOrUpdateClient(targetUuid, "Deck", cliId->certPem)
                               .has_value());
                }
                const auto ust = uAdapter->status();
                httplib::SSLClient uHttps("127.0.0.1", static_cast<int>(ust.httpsPort),
                                          cliCertPath.string(), cliKeyPath.string());
                uHttps.enable_server_certificate_verification(false);
                const auto ul = uHttps.Get("/launch?appid=1&mode=1280x720x60&rikey=" + riKeyHex +
                                           "&rikeyid=5&surroundAudioInfo=196610");
                EXPECT(ul && ul->status == 200);
                EXPECT(uAdapter->host()
                           .rtspHandler()
                           .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 1\r\n"
                                          "Content-type: application/sdp\r\n\r\n"
                                          "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                          "a=x-nv-video[0].clientViewportHt:720\r\n"
                                          "a=x-nv-video[0].maxFPS:60\r\n"
                                          "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                          "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                          "a=x-nv-audio.surround.numChannels:2\r\n"
                                          "a=x-ss-general.encryptionEnabled:1\r\n")
                           .find("200 OK") != std::string::npos);
                EXPECT(uAdapter->host()
                           .rtspHandler()
                           .handleRequest("PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 2\r\n\r\n")
                           .find("200 OK") != std::string::npos);
                EXPECT(uAdapter->host().hasActiveSession());
                EXPECT(waitUntil([&] { return stressScreen.hasActiveMedia(); }, 3000));

                if (viaHttpsUnpair) {
                    const auto uRes = uHttps.Get("/unpair?uniqueid=" + targetUuid);
                    EXPECT(uRes && uRes->status == 200);
                    EXPECT(uRes->body.find("<unpaired>1</unpaired>") != std::string::npos);
                } else {
                    EXPECT(uAdapter->host().unpairClient(targetUuid));
                }

                EXPECT(!uAdapter->host().hasActiveSession());
                EXPECT(!uAdapter->host().trustStore().findByUuid(targetUuid).has_value());
                EXPECT(waitUntil([&] { return !stressScreen.hasActiveMedia(); }, 3000));
                const auto clearedKey = uAdapter->host().rtspHandler().activeRiKey();
                bool allZero = true;
                for (const uint8_t b : clearedKey) {
                    if (b != 0U) { allZero = false; }
                }
                EXPECT(allZero);
                uAdapter->stop();
            }

            stressScreen.stop();
        }

        TEST("X-18 B4: GameStreamHost::onClientUnpaired() generation & lock-order serialization "
             "against concurrent Client B /launch, in-flight onStreamReady(), and in-flight "
             "/launch");
        {
            struct BarrierGate {
                std::mutex mtx;
                std::condition_variable cv;
                bool armed = false;
                bool entered = false;
                bool released = false;

                void arm() {
                    std::lock_guard<std::mutex> lk(mtx);
                    armed = true;
                    entered = false;
                    released = false;
                }
                void pauseIfArmed() {
                    std::unique_lock<std::mutex> lk(mtx);
                    if (!armed) return;
                    entered = true;
                    cv.notify_all();
                    cv.wait_for(lk, std::chrono::seconds(5), [this] { return released; });
                    armed = false;
                }
                bool waitEntered() {
                    std::unique_lock<std::mutex> lk(mtx);
                    return cv.wait_for(lk, std::chrono::seconds(5), [this] { return entered; });
                }
                void release() {
                    std::lock_guard<std::mutex> lk(mtx);
                    released = true;
                    cv.notify_all();
                }
            };

            struct ControlledMediaBridge final : IGameStreamMediaBridge {
                BarrierGate startGate;
                BarrierGate stopMediaGate;
                BarrierGate stopCaptureGate;
                std::atomic<int> startCalls{0};
                std::atomic<int> beginStreamingCalls{0};
                std::atomic<int> stopMediaCalls{0};
                std::atomic<int> releaseInputsCalls{0};
                std::atomic<bool> mediaActive{false};
                std::atomic<uint32_t> appId{0};

                bool startSession(const LaunchRequest& req) override {
                    startCalls.fetch_add(1, std::memory_order_acq_rel);
                    startGate.pauseIfArmed();
                    appId.store(req.appId, std::memory_order_release);
                    mediaActive.store(true, std::memory_order_release);
                    return true;
                }
                bool applyStreamParams(const RtspSessionParams&) override { return true; }
                void stopMediaCapture() override { stopCaptureGate.pauseIfArmed(); }
                bool beginStreaming(const RtspSessionParams&) override {
                    beginStreamingCalls.fetch_add(1, std::memory_order_acq_rel);
                    mediaActive.store(true, std::memory_order_release);
                    return true;
                }
                void stopSessionMedia() override {
                    stopMediaCalls.fetch_add(1, std::memory_order_acq_rel);
                    stopMediaGate.pauseIfArmed();
                    mediaActive.store(false, std::memory_order_release);
                    appId.store(0U, std::memory_order_release);
                }
                void releaseSessionInputs() override {
                    releaseInputsCalls.fetch_add(1, std::memory_order_acq_rel);
                }
                void stopSession() override {
                    stopSessionMedia();
                    releaseSessionInputs();
                }
                uint32_t currentAppId() const override {
                    return appId.load(std::memory_order_acquire);
                }
                void onVideoFeedback(const VideoFeedbackEvent&) noexcept override {}
            };

            const auto makeKeyHex = [](char ch) { return std::string(32U, ch); };
            const auto makeLaunchReq = [](const std::string& hex) {
                GsHttpRequest r;
                r.path = "/launch";
                r.remoteIp = "127.0.0.1";
                r.query["appid"] = "1";
                r.query["mode"] = "1280x720x60";
                r.query["rikey"] = hex;
                r.query["rikeyid"] = "7";
                return r;
            };
            const auto certA = satellite::net::makeCertificate("b4-client-a");
            const auto certB = satellite::net::makeCertificate("b4-client-b");
            EXPECT(certA.has_value() && certB.has_value());
            if (certA && certB) {
                const std::string fpA = satellite::net::certSha256Hex(certA->certPem);
                const std::string fpB = satellite::net::certSha256Hex(certB->certPem);
                const std::string keyHexA = makeKeyHex('1');
                const std::string keyHexB = makeKeyHex('2');

                // (a) Client A unpair racing Client B /launch must NOT kill Client B's session
                //     or wipe Client B's riKey or release Client B's inputs.
                {
                    ControlledMediaBridge bridge;
                    GameStreamHostOptions hOpts;
                    hOpts.identity.hostName = "B4-RaceA";
                    hOpts.identity.uniqueId = "11111111111111111111111111111111";
                    hOpts.identity.localIp = "127.0.0.1";
                    hOpts.enableMdns = false;
                    auto host = std::make_unique<GameStreamHost>(hOpts, nullptr, &bridge, nullptr);
                    EXPECT(host->start());
                    EXPECT(host->trustStore()
                               .addOrUpdateClient("uuid-a", "ClientA", certA->certPem)
                               .has_value());
                    EXPECT(host->trustStore()
                               .addOrUpdateClient("uuid-b", "ClientB", certB->certPem)
                               .has_value());
                    EXPECT(host->trustStore().setClientPermissions("uuid-b", PERM_ALL));

                    const auto la = host->httpRouter().handleHttps(makeLaunchReq(keyHexA), fpA);
                    EXPECT_EQ(la.statusCode, 200);
                    EXPECT(host->hasActiveSession());

                    // Hold Client A's unpair inside stopSessionMedia() while Client B launches.
                    bridge.stopMediaGate.arm();
                    std::thread unpairA([&] { EXPECT(host->unpairClient("uuid-a")); });
                    EXPECT(bridge.stopMediaGate.waitEntered());

                    GsHttpResponse lb;
                    std::thread launchB(
                        [&] { lb = host->httpRouter().handleHttps(makeLaunchReq(keyHexB), fpB); });
                    // Wait until Client B's Step 1 advances sessionGen_ & updates RTSP key to 0x22.
                    EXPECT(waitUntil(
                        [&] { return host->rtspHandler().activeRiKey()[0] == uint8_t{0x22}; },
                        2000));
                    bridge.stopMediaGate.release();
                    unpairA.join();
                    launchB.join();

                    EXPECT_EQ(lb.statusCode, 200);
                    EXPECT(host->hasActiveSession());
                    EXPECT(bridge.mediaActive.load(std::memory_order_acquire));
                    EXPECT_EQ(bridge.releaseInputsCalls.load(std::memory_order_acquire), 0);
                    const auto liveKey = host->rtspHandler().activeRiKey();
                    for (const uint8_t b : liveKey) { EXPECT_EQ(b, uint8_t{0x22}); }
                    host->stop();
                }

                // (b) In-flight Client A onStreamReady() racing unpairClient("uuid-a") must NOT
                //     resurrect streaming after unpair.
                {
                    ControlledMediaBridge bridge;
                    GameStreamHostOptions hOpts;
                    hOpts.identity.hostName = "B4-RaceB";
                    hOpts.identity.uniqueId = "22222222222222222222222222222222";
                    hOpts.identity.localIp = "127.0.0.1";
                    hOpts.enableMdns = false;
                    auto host = std::make_unique<GameStreamHost>(hOpts, nullptr, &bridge, nullptr);
                    EXPECT(host->start());
                    EXPECT(host->trustStore()
                               .addOrUpdateClient("uuid-a", "ClientA", certA->certPem)
                               .has_value());

                    const auto la = host->httpRouter().handleHttps(makeLaunchReq(keyHexA), fpA);
                    EXPECT_EQ(la.statusCode, 200);
                    EXPECT(
                        host->rtspHandler()
                            .handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: 1\r\n"
                                           "Content-type: application/sdp\r\n\r\n"
                                           "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                           "a=x-nv-video[0].clientViewportHt:720\r\n"
                                           "a=x-nv-video[0].maxFPS:60\r\n"
                                           "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                           "a=x-nv-audio.surround.numChannels:2\r\n")
                            .find("200 OK") != std::string::npos);

                    bridge.stopCaptureGate.arm();
                    std::thread playThread([&] {
                        (void)host->rtspHandler().handleRequest(
                            "PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 2\r\n\r\n");
                    });
                    EXPECT(bridge.stopCaptureGate.waitEntered());

                    // While PLAY's onStreamReady() holds mediaConfigMutex_ inside stopMediaCapture,
                    // unpair Client A on another thread (advances sessionGen_ and waits on
                    // mediaConfigMutex_).
                    std::thread unpairA([&] { EXPECT(host->unpairClient("uuid-a")); });
                    EXPECT(waitUntil([&] { return !host->hasActiveSession(); }, 2000));
                    bridge.stopCaptureGate.release();
                    playThread.join();
                    unpairA.join();

                    EXPECT(!host->hasActiveSession());
                    EXPECT_EQ(bridge.beginStreamingCalls.load(std::memory_order_acquire), 0);
                    EXPECT(!bridge.mediaActive.load(std::memory_order_acquire));
                    host->stop();
                }

                // (c) In-flight Client A /launch racing unpairClient("uuid-a") returns 401 and
                //     leaves no active session or non-zero RTSP riKey.
                {
                    ControlledMediaBridge bridge;
                    GameStreamHostOptions hOpts;
                    hOpts.identity.hostName = "B4-RaceC";
                    hOpts.identity.uniqueId = "33333333333333333333333333333333";
                    hOpts.identity.localIp = "127.0.0.1";
                    hOpts.enableMdns = false;
                    auto host = std::make_unique<GameStreamHost>(hOpts, nullptr, &bridge, nullptr);
                    EXPECT(host->start());
                    EXPECT(host->trustStore()
                               .addOrUpdateClient("uuid-a", "ClientA", certA->certPem)
                               .has_value());

                    bridge.startGate.arm();
                    GsHttpResponse la;
                    std::thread launchA(
                        [&] { la = host->httpRouter().handleHttps(makeLaunchReq(keyHexA), fpA); });
                    EXPECT(bridge.startGate.waitEntered());

                    std::thread unpairA([&] { EXPECT(host->unpairClient("uuid-a")); });
                    EXPECT(waitUntil([&] { return !host->hasActiveSession(); }, 2000));
                    bridge.startGate.release();
                    launchA.join();
                    unpairA.join();

                    EXPECT_EQ(la.statusCode, 401);
                    EXPECT(!host->hasActiveSession());
                    EXPECT(!bridge.mediaActive.load(std::memory_order_acquire));
                    const auto clearedKey = host->rtspHandler().activeRiKey();
                    for (const uint8_t b : clearedKey) { EXPECT_EQ(b, uint8_t{0}); }

                    // Subsequent /launch after unpair is immediately rejected with 401.
                    const auto rejected =
                        host->httpRouter().handleHttps(makeLaunchReq(keyHexA), fpA);
                    EXPECT_EQ(rejected.statusCode, 401);
                    host->stop();
                }
            }
        }

        satellite::test::removeTestDir(tmpDir);
    });
}
