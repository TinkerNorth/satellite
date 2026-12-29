// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_rtsp_server.h"
#include "net/net_compat.h"
#include "test_util.h"

#include <array>
#include <cstring>
#include <string>
#include <vector>

using namespace satellite::gamestream;

namespace {

class RecordingMediaBridge final : public IGameStreamMediaBridge {
  public:
    bool startSession(const LaunchRequest&) override { return true; }
    bool applyStreamParams(const RtspSessionParams& params) override {
        lastParams = params;
        ++applyCount;
        return true;
    }
    void stopSession() override {}
    uint32_t currentAppId() const override { return 100U; }
    void onVideoFeedback(const VideoFeedbackEvent&) noexcept override {}

    RtspSessionParams lastParams{};
    int applyCount = 0;
};

std::string buildAnnounceRequest(int cseq, std::string_view sdp) {
    return "ANNOUNCE streamid=control/13/0 RTSP/1.0\r\n"
           "CSeq: " +
           std::to_string(cseq) +
           "\r\n"
           "Session: SATGS00001\r\n"
           "Content-type: application/sdp\r\n"
           "Content-length: " +
           std::to_string(sdp.size()) + "\r\n\r\n" + std::string(sdp);
}

std::string tcpRoundTripPlain(uint16_t port, std::string_view req) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    EXPECT(s != INVALID_SOCKET);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    EXPECT(::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    EXPECT(::send(s, req.data(), static_cast<int>(req.size()), 0) == static_cast<int>(req.size()));

    std::string out;
    std::array<char, 1024> buf{};
    for (;;) {
        const int n = ::recv(s, buf.data(), static_cast<int>(buf.size()), 0);
        if (n <= 0) { break; }
        out.append(buf.data(), static_cast<size_t>(n));
    }
    closesocket(s);
    return out;
}

std::vector<uint8_t> tcpRoundTripBin(uint16_t port, std::span<const uint8_t> req) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    EXPECT(s != INVALID_SOCKET);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    EXPECT(::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    EXPECT(::send(s, reinterpret_cast<const char*>(req.data()), static_cast<int>(req.size()), 0) ==
           static_cast<int>(req.size()));

    std::vector<uint8_t> out;
    std::array<uint8_t, 1024> buf{};
    for (;;) {
        const int n =
            ::recv(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0);
        if (n <= 0) { break; }
        out.insert(out.end(), buf.data(), buf.data() + n);
    }
    closesocket(s);
    return out;
}

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_rtsp", [] {
        HostIdentity id;
        id.codecModeSupport = SCM_H264 | SCM_HEVC | SCM_HEVC_MAIN10 | SCM_AV1_MAIN8 |
                              SCM_AV1_MAIN10 | SCM_HEVC_REXT10_444 | SCM_PYROWAVE_10;
        id.videoPort = 47998U;
        id.controlPort = 47999U;
        id.audioPort = 48000U;

        RecordingMediaBridge media;
        RtspSessionHandler handler(id, &media);

        LaunchRequest launch;
        launch.appId = 100U;
        for (size_t i = 0; i < 16U; ++i) { launch.riKey[i] = static_cast<uint8_t>(0x20U + i); }
        launch.riKeyId = 99U;

        bool readyCalled = false;
        handler.setStreamReadyCallback(
            [&](const RtspSessionParams&, const RtspSetupTokens&) { readyCalled = true; });
        handler.resetSession(launch);

        {
            TEST("OPTIONS, DESCRIBE, SETUP(audio/video/control), ANNOUNCE, PLAY negotiation");
            const std::string optResp =
                handler.handleRequest("OPTIONS rtsp://127.0.0.1:48010 RTSP/1.0\r\nCSeq: 1\r\n\r\n");
            EXPECT(optResp.find("RTSP/1.0 200 OK") == 0U);
            EXPECT(optResp.find("CSeq: 1") != std::string::npos);

            const std::string descResp =
                handler.handleRequest("DESCRIBE rtsp://127.0.0.1:48010 RTSP/1.0\r\nCSeq: "
                                      "2\r\nAccept: application/sdp\r\n\r\n");
            EXPECT(descResp.find("RTSP/1.0 200 OK") == 0U);
            EXPECT(descResp.find("codec=H265") != std::string::npos);
            EXPECT(descResp.find("codec=AV1") != std::string::npos);
            EXPECT(descResp.find("codec=PYROWAVE") != std::string::npos);
            EXPECT(descResp.find("a=x-ss-general.featureFlags:3") != std::string::npos);
            EXPECT(descResp.find("a=x-ml-general.encryptionSupported:7") != std::string::npos);

            const std::string setupAudio =
                handler.handleRequest("SETUP streamid=audio/0/0 RTSP/1.0\r\nCSeq: 3\r\n\r\n");
            EXPECT(setupAudio.find("server_port=48000") != std::string::npos);
            EXPECT(setupAudio.find("X-SS-Ping-Payload:") != std::string::npos);

            const std::string setupVideo =
                handler.handleRequest("SETUP streamid=video/0/0 RTSP/1.0\r\nCSeq: 4\r\n\r\n");
            EXPECT(setupVideo.find("server_port=47998") != std::string::npos);
            EXPECT(setupVideo.find("X-SS-Ping-Payload:") != std::string::npos);

            const std::string setupCtrl =
                handler.handleRequest("SETUP streamid=control/13/0 RTSP/1.0\r\nCSeq: 5\r\n\r\n");
            EXPECT(setupCtrl.find("server_port=47999") != std::string::npos);
            EXPECT(setupCtrl.find("X-SS-Connect-Data:") != std::string::npos);

            const std::string sdpHevcHdr444 = "v=0\r\n"
                                              "a=x-nv-video[0].clientViewportWd:3840\r\n"
                                              "a=x-nv-video[0].clientViewportHt:2160\r\n"
                                              "a=x-nv-video[0].maxFPS:120\r\n"
                                              "a=x-nv-video[0].clientRefreshRateX100:24000\r\n"
                                              "a=x-nv-video[0].packetSize:1392\r\n"
                                              "a=x-nv-video[0].dynamicRangeMode:1\r\n"
                                              "a=x-ss-video[0].chromaSamplingType:1\r\n"
                                              "a=x-ss-video[0].virtualDisplay:1\r\n"
                                              "a=x-ss-video[0].scaleFactor:125\r\n"
                                              "a=x-nv-vqos[0].bitStreamFormat:1\r\n"
                                              "a=x-nv-vqos[0].bw.minimumBitrateKbps:15000\r\n"
                                              "a=x-nv-vqos[0].bw.maximumBitrateKbps:80000\r\n"
                                              "a=x-ml-video.configuredBitrateKbps:60000\r\n"
                                              "a=x-nv-vqos[0].fec.repairPercent:15\r\n"
                                              "a=x-nv-audio.surround.numChannels:6\r\n"
                                              "a=x-nv-audio.surround.channelMask:63\r\n"
                                              "a=x-nv-audio.surround.enable:1\r\n"
                                              "a=x-nv-aqos.packetDuration:5\r\n"
                                              "a=x-ss-general.encryptionEnabled:7\r\n";

            const std::string annResp =
                handler.handleRequest(buildAnnounceRequest(6, sdpHevcHdr444));
            EXPECT(annResp.find("RTSP/1.0 200 OK") == 0U);
            EXPECT_EQ(media.applyCount, 1);
            EXPECT_EQ(media.lastParams.clientViewportWd, 3840U);
            EXPECT_EQ(media.lastParams.clientViewportHt, 2160U);
            EXPECT_EQ(media.lastParams.maxFps, 120U);
            EXPECT_EQ(media.lastParams.clientRefreshRateX100, 24000U);
            EXPECT(media.lastParams.doubleRefresh);
            EXPECT(media.lastParams.virtualDisplay);
            EXPECT_EQ(media.lastParams.scaleFactor, 125U);
            EXPECT_EQ(media.lastParams.dynamicRangeMode, 1U);
            EXPECT_EQ(media.lastParams.chromaSamplingType, 1U);
            EXPECT(media.lastParams.bitStreamFormat == BitStreamFormat::Hevc);
            EXPECT_EQ(media.lastParams.configuredBitrateKbps, 60000U);
            EXPECT_EQ(media.lastParams.audioNumChannels, 6U);
            EXPECT_EQ(media.lastParams.audioChannelMask, 0x003FU);
            EXPECT_EQ(media.lastParams.encryptionEnabled,
                      SS_ENC_CONTROL_V2 | SS_ENC_VIDEO | SS_ENC_AUDIO);

            const std::string playResp = handler.handleRequest(
                "PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 7\r\nSession: SATGS00001\r\n\r\n");
            EXPECT(playResp.find("RTSP/1.0 200 OK") == 0U);
            EXPECT(readyCalled);
        }

        {
            TEST("ANNOUNCE parses AV1 7.1 and PyroWave SDP attributes");
            RtspSessionParams av1Params;
            const std::string av1Sdp = "a=x-nv-vqos[0].bitStreamFormat:2\r\n"
                                       "a=x-nv-audio.surround.numChannels:8\r\n"
                                       "a=x-nv-audio.surround.channelMask:1599\r\n"
                                       "a=x-nv-audio.surround.enable:1\r\n";
            EXPECT(RtspSessionHandler::parseAnnounceSdp(av1Sdp, av1Params));
            EXPECT(av1Params.bitStreamFormat == BitStreamFormat::Av1);
            EXPECT_EQ(av1Params.audioNumChannels, 8U);
            EXPECT_EQ(av1Params.audioChannelMask, 0x063FU);

            RtspSessionParams pwParams;
            EXPECT(RtspSessionHandler::parseAnnounceSdp("a=x-nv-vqos[0].bitStreamFormat:100\r\n",
                                                        pwParams));
            EXPECT(pwParams.bitStreamFormat == BitStreamFormat::PyroWave);
        }

        {
            TEST("rtspenc:// AES-128-GCM codec seals, opens, and rejects tampered frames");
            const std::string plain =
                "OPTIONS rtspenc://127.0.0.1:48010 RTSP/1.0\r\nCSeq: 9\r\n\r\n";
            auto sealed = RtspEncCodec::seal(launch.riKey, 1U, 'C', plain);
            EXPECT(sealed.has_value() && !sealed->empty());
            if (sealed && !sealed->empty()) {
                auto encReply = handler.handleEncryptedFrame(*sealed);
                EXPECT(encReply.has_value());
                if (encReply) {
                    auto openedReply = RtspEncCodec::open(launch.riKey, 'H', *encReply);
                    EXPECT(openedReply.has_value());
                    if (openedReply) {
                        EXPECT(openedReply->plaintext.find("RTSP/1.0 200 OK") == 0U);
                        EXPECT(openedReply->plaintext.find("CSeq: 9") != std::string::npos);
                    }
                }

                // Tamper with a ciphertext byte -> GCM authentication fails!
                auto tampered = *sealed;
                tampered[tampered.size() - 1U] ^= 0x55U;
                EXPECT(!handler.handleEncryptedFrame(tampered).has_value());
            }
        }

        {
            TEST("live TCP RTSP server handles both plaintext rtsp:// and encrypted rtspenc://");
            GameStreamRtspServer server(handler);
            EXPECT(server.start("127.0.0.1", 0U));
            const uint16_t port = server.boundPort();
            EXPECT(port > 0U);

            const std::string plainResp =
                tcpRoundTripPlain(port, "OPTIONS rtsp://127.0.0.1 RTSP/1.0\r\nCSeq: 11\r\n\r\n");
            EXPECT(plainResp.find("RTSP/1.0 200 OK") == 0U);
            EXPECT(plainResp.find("CSeq: 11") != std::string::npos);

            const auto encReq = RtspEncCodec::seal(
                launch.riKey, 2U, 'C', "DESCRIBE rtspenc://127.0.0.1 RTSP/1.0\r\nCSeq: 12\r\n\r\n");
            EXPECT(encReq.has_value());
            if (encReq) {
                const auto encRespRaw = tcpRoundTripBin(port, *encReq);
                const auto decResp = RtspEncCodec::open(launch.riKey, 'H', encRespRaw);
                EXPECT(decResp.has_value());
                if (decResp) {
                    EXPECT(decResp->plaintext.find("RTSP/1.0 200 OK") == 0U);
                    EXPECT(decResp->plaintext.find("codec=AV1") != std::string::npos);
                }
            }

            server.stop();
        }

        {
            TEST("RTSP hardening: rejects oversized Content-length (413), bad CSeq/headers (400), "
                 "and strips response CRLF");
            const std::string tooLarge =
                handler.handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\nCSeq: "
                                      "20\r\nContent-length: 70000\r\n\r\n");
            EXPECT(tooLarge.find("RTSP/1.0 413 ") == 0U);

            const std::string badCseq =
                handler.handleRequest("OPTIONS rtsp://127.0.0.1 RTSP/1.0\r\nCSeq: abc\r\n\r\n");
            EXPECT(badCseq.find("RTSP/1.0 400 ") == 0U);

            const std::string badHdr = handler.handleRequest(
                "OPTIONS rtsp://127.0.0.1 RTSP/1.0\r\nCSeq: 21\r\nNotAValidHeader\r\n\r\n");
            EXPECT(badHdr.find("RTSP/1.0 400 ") == 0U);

            const std::string safeResp = RtspSessionHandler::buildResponse(
                200, "OK\r\nInjected: 1", 22, {{"X-Test", "val\r\nEvil: yes"}});
            EXPECT(safeResp.find("\r\nInjected:") == std::string::npos);
            EXPECT(safeResp.find("\r\nEvil:") == std::string::npos);
        }
    });
}
