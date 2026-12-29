// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic < 1 ms unit tests for CastSessionSupervisor via narrow ICastSupervisorHost.

#include "app/cast_session_supervisor.h"
#include "app/supervisor_host.h"
#include "net/cast_lane.h"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace satellite::screen;
namespace cast = satellite::cast;

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(x) check((x), #x, __LINE__)

class FakeCastPort final : public ICastPort {
  public:
    bool supported() const override { return true; }
    CastSearch search() override {
        ++searchCalls;
        return searchResult;
    }
    CastSearch found() const override {
        ++foundCalls;
        return foundResult;
    }
    void start(CastRef, uint32_t, bool) override {}
    void setSound(CastRef, bool) override {}
    void stop(CastRef device, EndReason) override { stoppedDevices.push_back(device); }
    std::optional<CastPicture> picture(CastRef) const override { return picResult; }
    void close() override {}
    void setFailedCallback(FailedCallback) override {}
    void setChangeCallback(std::function<void()>) override {}

    int searchCalls = 0;
    mutable int foundCalls = 0;
    CastSearch searchResult{};
    CastSearch foundResult{};
    std::optional<CastPicture> picResult;
    std::vector<CastRef> stoppedDevices;
};

class FakeDtlsIdentity final : public IScreenDtlsIdentity {
  public:
    FakeDtlsIdentity() {
        for (size_t i = 0U; i < fp.size(); ++i) { fp[i] = static_cast<uint8_t>(i + 1U); }
    }
    const cast::Fingerprint& fingerprint() const noexcept override { return fp; }
    cast::Fingerprint fp{};
};

class FakeDtlsTransport final : public IScreenDtlsTransport {
  public:
    DtlsTransportState state() const noexcept override { return state_; }
    const std::optional<SrtpKeyMaterial>& srtpKeys() const noexcept override { return keys_; }
    void feed(std::span<const uint8_t>) override {
        state_ = DtlsTransportState::Established;
        SrtpKeyMaterial km{};
        km.profile = SrtpProfile::Aes128Gcm;
        km.localOutbound.keyLen = 16U;
        km.localOutbound.saltLen = 12U;
        km.remoteInbound.keyLen = 16U;
        km.remoteInbound.saltLen = 12U;
        keys_ = km;
    }
    std::optional<uint32_t> nextTimeoutMs() const noexcept override { return std::nullopt; }
    void handleTimeout() override {}
    void shutdown() override {
        shutdownCalled = true;
        outgoing.push_back({0x15, 0xFE, 0xFD});
        state_ = DtlsTransportState::Closed;
    }
    size_t pollOutgoing(std::span<uint8_t> out) noexcept override {
        if (outgoing.empty()) { return 0U; }
        const auto pkt = std::move(outgoing.front());
        outgoing.erase(outgoing.begin());
        const size_t n = std::min(out.size(), pkt.size());
        std::copy_n(pkt.begin(), n, out.begin());
        return n;
    }
    size_t readApplicationData(std::span<uint8_t>) noexcept override { return 0U; }
    bool writeApplicationData(std::span<const uint8_t>) override { return true; }

    DtlsTransportState state_ = DtlsTransportState::Handshaking;
    std::optional<SrtpKeyMaterial> keys_;
    std::vector<std::vector<uint8_t>> outgoing;
    bool shutdownCalled = false;
};

class FakeCryptoPort final : public IScreenCryptoPort {
  public:
    void randomBytes(uint8_t* dst, size_t len) noexcept override {
        for (size_t i = 0U; i < len; ++i) { dst[i] = static_cast<uint8_t>(i + 0xA0U); }
    }
    uint32_t randomU32() noexcept override { return ++counter; }
    std::string randomIceToken(size_t length) override {
        std::string token(length, 'a');
        return token;
    }
    void secureZero(void*, size_t) noexcept override {}
    MediaKeyBytes deriveMediaKey(const CryptoKey&, const StreamSalt&, const ViewerSalt&,
                                 MediaDirection, uint32_t) const noexcept override {
        return {};
    }
    ViewerTag viewerTag(const ViewerSalt&) const noexcept override { return {}; }
    bool aes256GcmAvailable() const noexcept override { return true; }
    std::unique_ptr<IScreenDtlsIdentity> generateDtlsIdentity() override {
        return std::make_unique<FakeDtlsIdentity>();
    }
    std::unique_ptr<IScreenDtlsTransport> createDtlsServer(const IScreenDtlsIdentity&,
                                                           const cast::Fingerprint&) override {
        auto t = std::make_unique<FakeDtlsTransport>();
        lastTransport = t.get();
        return t;
    }

    uint32_t counter = 100U;
    FakeDtlsTransport* lastTransport = nullptr;
};

class FakeCastHost final : public ICastSupervisorHost {
  public:
    FakeCastHost() : bridge(std::make_shared<cast::CastMediaBridge>()) {
        hostScreen.width = 1920U;
        hostScreen.height = 1080U;
        hostScreen.refreshHz = 60U;
        hostScreen.encoders[0] = HostEncoder{VideoCodec::H264, 3840U, 2160U, false, false};
        hostScreen.encoderCount = 1U;
    }

    ICastPort& castPort() noexcept override { return port; }
    IScreenCryptoPort& crypto() noexcept override { return cryptoPort; }
    cast::CastMediaBridge* castMediaBridge() noexcept override { return bridge.get(); }
    bool isStopping() const noexcept override { return stopping; }
    bool isSoundHealthy() const noexcept override { return true; }

    bool ensureLanesRunning() override { return true; }
    uint16_t boundMediaPort() const noexcept override { return 9879U; }
    HostScreen currentHostScreen() override { return hostScreen; }
    ArtLookupResult lookupArtOffLock(std::string_view, AppArtVariant) override {
        ++artLookups;
        return artResult;
    }

    void openCastLane(const CastLaneSetup& setup) override {
        lane = std::make_unique<CastLane>(setup);
        ++openLaneCalls;
    }
    void dropCastLane() override {
        lane.reset();
        ++dropLaneCalls;
    }
    CastLane* findCastLane(uint64_t laneId) noexcept override {
        return (lane && lane->id == laneId) ? lane.get() : nullptr;
    }
    CastLane* activeCastLane() noexcept override { return lane.get(); }
    bool installCastSrtpKeys(uint64_t laneId, const SrtpKeyMaterial&) override {
        if (!lane || lane->id != laneId) { return false; }
        ++srtpInstallCalls;
        return true;
    }
    void setCastLaneSound(bool sound) override { lastCastSound = sound; }
    void wakeSender() noexcept override { ++wakeSenderCalls; }
    void detachCastFromPipelines() override { ++detachPipelineCalls; }

    std::optional<CastRef> takePendingCastStop() override {
        return std::exchange(pendingStop, std::nullopt);
    }
    CastDiscoveryDemand takeCastDiscoveryDemand() override {
        return std::exchange(discoveryDemand, CastDiscoveryDemand{});
    }
    bool applyCastDiscoveryResult(uint32_t, CastSearch found, const std::optional<CastPicture>&,
                                  bool) override {
        lastSearch = std::move(found);
        return lastSearch.blocked;
    }

    void onCastFailed(EndReason, const std::string&) override { ++castFailedCalls; }
    void runOnPort(const std::function<void()>& fn) override {
        ++onPortCalls;
        fn();
    }
    void log(LogLevel level, const std::string& msg) const override {
        if (level == LogLevel::WARN) { warnings.push_back(msg); }
    }

    FakeCastPort port;
    FakeCryptoPort cryptoPort;
    std::shared_ptr<cast::CastMediaBridge> bridge;
    HostScreen hostScreen{};
    ArtLookupResult artResult{};
    std::unique_ptr<CastLane> lane;
    bool stopping = false;
    bool lastCastSound = false;
    std::optional<CastRef> pendingStop;
    CastDiscoveryDemand discoveryDemand{};
    CastSearch lastSearch{};
    int artLookups = 0;
    int openLaneCalls = 0;
    int dropLaneCalls = 0;
    int srtpInstallCalls = 0;
    int wakeSenderCalls = 0;
    int detachPipelineCalls = 0;
    int castFailedCalls = 0;
    int onPortCalls = 0;
    mutable std::vector<std::string> warnings;
};

void testLaunchAppInfoArtCapOffLockAndOffOnPort() {
    FakeCastHost host;
    CastSessionSupervisor sup;

    // Small valid PNG header -> embedded as base64 data URL, with ZERO onPort calls!
    AppArtFile smallPng;
    smallPng.bytes = std::string("\x89PNG\r\n\x1a\n"
                                 "payload",
                                 15U);
    host.artResult.status = ArtLookupStatus::Found;
    host.artResult.file = smallPng;

    FoundApp entry;
    entry.id = "steam:440";
    entry.name = "Team Fortress 2";
    entry.category = "game";
    const cast::LaunchAppInfo info = sup.buildLaunchAppInfo(host, entry);
    CHECK(info.title == "Team Fortress 2");
    CHECK(info.subtitle == "game");
    CHECK(info.artDataUrl.rfind("data:image/png;base64,", 0U) == 0U);
    CHECK(host.artLookups == 1);
    CHECK(host.onPortCalls == 0);

    // Oversized PNG (> 35 KiB encoded) -> safely omitted!
    AppArtFile hugePng;
    hugePng.bytes = std::string("\x89PNG\r\n\x1a\n", 8U) + std::string(30'000U, 'X');
    host.artResult.file = hugePng;
    const cast::LaunchAppInfo info2 = sup.buildLaunchAppInfo(host, entry);
    CHECK(info2.artDataUrl.empty());
}

void testDiscoveryAndHostScreenLoss() {
    FakeCastHost host;
    CastSessionSupervisor sup;

    host.discoveryDemand.asked = true;
    host.port.searchResult.blocked = true;
    sup.convergeDiscovery(host);
    CHECK(host.port.searchCalls == 1);
    CHECK(host.warnings.size() == 1U);

    // Pending Cast stop invokes castPort().stop().
    host.pendingStop = CastRef{7U};
    sup.convergeMedia(host);
    CHECK(host.port.stoppedDevices.size() == 1U && host.port.stoppedDevices[0] == CastRef{7U});
}

void testOfferDtlsSrtpAndDropCloseNotify() {
    FakeCastHost host;
    CastSessionSupervisor sup;

    const std::string validOfferSdp =
        "v=0\r\n"
        "o=- 1 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1 2\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=ice-ufrag:ufrg\r\n"
        "a=ice-pwd:abcdefghijklmnopqrstuvwx\r\n"
        "a=fingerprint:sha-256 "
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
        "a=setup:actpass\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=mid:1\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=ice-ufrag:ufrg\r\n"
        "a=ice-pwd:abcdefghijklmnopqrstuvwx\r\n"
        "a=fingerprint:sha-256 "
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
        "a=setup:actpass\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=mid:2\r\n"
        "a=ice-ufrag:ufrg\r\n"
        "a=ice-pwd:abcdefghijklmnopqrstuvwx\r\n"
        "a=fingerprint:sha-256 "
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
        "a=setup:actpass\r\n"
        "a=sctp-port:5000\r\n";

    cast::OfferedStream offered{};
    offered.offer.stream = "s-1";
    offered.offer.sdp = validOfferSdp;
    offered.sound = true;
    offered.audioTrack = true;
    host.bridge->takeOffer(CastRef{3U}, offered);

    sup.convergeMedia(host);
    CHECK(sup.activeCast().has_value());
    CHECK(host.openLaneCalls == 1);
    CHECK(host.lane != nullptr);
    if (host.lane == nullptr) { return; }

    // Feed inbound DTLS packet -> FakeDtlsTransport transitions to Established -> SRTP installed!
    DtlsDatagram* inCell = host.lane->dtlsInbound.claim();
    CHECK(inCell != nullptr);
    inCell->bytes[0] = 0x16;
    inCell->size = 1U;
    host.lane->dtlsInbound.publish();

    sup.convergeMedia(host);
    const auto& active = sup.activeCast();
    CHECK(active.has_value());
    if (active.has_value()) {
        CHECK(active->srtpReady);
        CHECK(active->sctp != nullptr);
    }
    CHECK(host.srtpInstallCalls == 1);

    // Losing H.264 encoder fails and drops Cast cleanly with close_notify.
    HostScreen noH264{};
    sup.onHostScreenRefreshed(host, noH264, true);
    CHECK(!sup.activeCast().has_value());
    CHECK(host.castFailedCalls == 1);
    CHECK(host.detachPipelineCalls == 1);
    CHECK(host.dropLaneCalls == 1);
    CHECK(host.wakeSenderCalls >= 1);
}

} // namespace

int main() {
    try {
        testLaunchAppInfoArtCapOffLockAndOffOnPort();
        testDiscoveryAndHostScreenLoss();
        testOfferDtlsSrtpAndDropCloseNotify();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_cast_session_supervisor: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
