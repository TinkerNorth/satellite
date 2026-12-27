// SPDX-License-Identifier: LGPL-3.0-or-later

// Clean-room RTSP/1.0 (`rtsp://` and AES-128-GCM `rtspenc://`) session
// negotiator for GameStream / Sunshine / Apollo / Vibepollo hosts (TCP 48010).
#pragma once

#include "core/tracked_mutex.h"
#include "gamestream/gs_types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace satellite::gamestream {

struct RtspSetupTokens {
    std::string sessionId = "SATGS00001";
    std::string videoPingPayload = "SATVIDPING000001"; // 16 ASCII bytes
    std::string audioPingPayload = "SATAUDPING000001"; // 16 ASCII bytes
    uint32_t controlConnectData = 0x53415401U;
};

struct ParsedRtspRequest {
    std::string method;
    std::string target;
    int cseq = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::optional<std::string> header(std::string_view name) const;
};

// Clean-room `rtspenc://` AES-128-GCM envelope codec:
//   [typeAndSeq BE u32 = 0x80000000 | seq] [payloadLen BE u32 = 16 + ctLen]
//   [tag 16B] [ciphertext]
// 12-byte IV = [seq LE u32][dir ('C'|'H')]['R']['T']['S']['P'][0][0][0].
class RtspEncCodec {
  public:
    static constexpr uint32_t ENCRYPTED_FLAG = 0x80000000U;
    static constexpr size_t HEADER_BYTES = 8U;
    static constexpr size_t TAG_BYTES = 16U;

    static std::optional<std::vector<uint8_t>> seal(const std::array<uint8_t, 16>& riKey,
                                                    uint32_t seq, char direction,
                                                    std::string_view plaintext);

    struct OpenedMessage {
        uint32_t seq = 0;
        std::string plaintext;
    };
    static std::optional<OpenedMessage> open(const std::array<uint8_t, 16>& riKey, char direction,
                                             std::span<const uint8_t> frame);
};

// Pure stateless/session RTSP request parser & responder.
class RtspSessionHandler {
  public:
    using StreamReadyCallback =
        std::function<void(const RtspSessionParams&, const RtspSetupTokens&)>;

    RtspSessionHandler(HostIdentity identity, IGameStreamMediaBridge* mediaBridge);

    void resetSession(const LaunchRequest& launch, RtspSetupTokens tokens = {});
    void updateIdentity(HostIdentity identity);
    void setStreamReadyCallback(StreamReadyCallback cb) { onStreamReady_ = std::move(cb); }

    std::array<uint8_t, 16> activeRiKey() const;
    RtspSessionParams negotiatedParams() const;
    RtspSetupTokens setupTokens() const;

    // Parses an RTSP/1.0 request message (header + body).
    static std::optional<ParsedRtspRequest> parseRequest(std::string_view raw);

    // Parses Sunshine/Apollo/Vibepollo ANNOUNCE SDP attributes into `params`.
    static bool parseAnnounceSdp(std::string_view sdp, RtspSessionParams& params);

    // Handles a single plaintext RTSP request and returns the serialized RTSP/1.0 response.
    std::string handleRequest(std::string_view rawRequest);

    // Handles an encrypted `rtspenc://` binary frame and returns the encrypted response frame.
    std::optional<std::vector<uint8_t>> handleEncryptedFrame(std::span<const uint8_t> frame);

  private:
    std::string buildResponse(int code, std::string_view reason, int cseq,
                              const std::vector<std::pair<std::string, std::string>>& headers,
                              std::string_view body = {}) const;
    std::string handleDescribe(const ParsedRtspRequest& req) const;
    std::string handleSetup(const ParsedRtspRequest& req) const;
    std::string handleAnnounce(const ParsedRtspRequest& req);
    std::string handlePlay(const ParsedRtspRequest& req);

    mutable TrackedMutex mutex_{"gamestream.rtsp"};
    HostIdentity identity_;
    IGameStreamMediaBridge* mediaBridge_ = nullptr;
    std::array<uint8_t, 16> riKey_{};
    RtspSessionParams params_{};
    RtspSetupTokens tokens_{};
    uint32_t txEncSeq_ = 0;
    StreamReadyCallback onStreamReady_;
};

// Live TCP 48010 RTSP server accepting both plaintext `rtsp://` and encrypted `rtspenc://`.
class GameStreamRtspServer {
  public:
    explicit GameStreamRtspServer(RtspSessionHandler& handler);
    ~GameStreamRtspServer();
    GameStreamRtspServer(const GameStreamRtspServer&) = delete;
    GameStreamRtspServer& operator=(const GameStreamRtspServer&) = delete;

    // Pass port 0 for OS-assigned ephemeral port in tests.
    bool start(const std::string& bindHost, uint16_t port);
    void stop();
    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }

  private:
    void acceptLoop();
    void serveClient(intptr_t clientSock);

    RtspSessionHandler& handler_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<uint16_t> boundPort_{0};
    std::atomic<intptr_t> listenSock_{-1};
    std::thread acceptThread_;
};

} // namespace satellite::gamestream
