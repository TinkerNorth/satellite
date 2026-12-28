// SPDX-License-Identifier: LGPL-3.0-or-later

// Strict reader of a browser's WebRTC SDP offer and writer of the PC's lean media-sender
// answer: ICE lite, passive DTLS, BUNDLE, rtcp-mux, H.264 packetization mode 1 sendonly,
// optional Opus sendonly, and the application section rejected (RFC 8866, 8829, 8843,
// 5761, 6184, 7587). Pure core: no sockets, no OpenSSL.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::cast {

inline constexpr size_t FINGERPRINT_BYTES = 32;
using Fingerprint = std::array<uint8_t, FINGERPRINT_BYTES>;

inline constexpr std::string_view EXT_URI_TWCC =
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01";
inline constexpr std::string_view EXT_URI_PLAYOUT_DELAY =
    "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay";
inline constexpr std::string_view EXT_URI_MID = "urn:ietf:params:rtp-hdrext:sdes:mid";

std::string formatFingerprint(const Fingerprint& digest);
std::optional<Fingerprint> parseFingerprint(std::string_view text);

enum class SdpMediaKind : uint8_t { Video, Audio, Application, Other };
enum class SdpSetup : uint8_t { None, Actpass, Active, Passive };
enum class SdpDirection : uint8_t { SendRecv, RecvOnly, SendOnly, Inactive };

struct RtcpFeedbackFlags {
    bool nack = false;
    bool pli = false;
    bool fir = false;
    bool transportCc = false;
    bool operator==(const RtcpFeedbackFlags&) const = default;
};

struct H264Offer {
    uint8_t payloadType = 0;
    uint8_t packetizationMode = 0;
    uint8_t profileIdc = 0;
    uint8_t profileIop = 0;
    uint8_t levelIdc = 0;
    bool levelAsymmetryAllowed = false;
    std::string profileLevelId;
    RtcpFeedbackFlags feedback;
};

struct OpusOffer {
    uint8_t payloadType = 0;
    uint32_t minPtimeMs = 10;
    uint32_t maxPtimeMs = 60;
    bool useInbandFec = false;
    bool stereo = false;
    RtcpFeedbackFlags feedback;
};

struct RtpExtensionIds {
    uint8_t twcc = 0;
    uint8_t playoutDelay = 0;
    uint8_t mid = 0;
    bool operator==(const RtpExtensionIds&) const = default;
};

struct MediaSectionOffer {
    SdpMediaKind kind = SdpMediaKind::Other;
    std::string rawKind;
    std::string proto;
    std::string firstFmt;
    std::string mid;
    SdpDirection direction = SdpDirection::SendRecv;
    bool rtcpMux = false;
    bool rtcpRsize = false;
    std::string iceUfrag;
    std::string icePwd;
    std::optional<Fingerprint> fingerprint;
    SdpSetup setup = SdpSetup::None;
    RtpExtensionIds extensions;
    std::vector<H264Offer> h264;
    std::optional<OpusOffer> opus;
    uint32_t ptimeMs = 0;
    uint32_t maxPtimeMs = 0;
    uint16_t sctpPort = 0;
    uint32_t maxMessageSize = 0;
};

struct ParsedSdpOffer {
    std::vector<std::string> bundleMids;
    std::vector<MediaSectionOffer> sections;
};

// Rejects malformed, oversized or incomplete offers.
std::optional<ParsedSdpOffer> parseOfferSdp(std::string_view sdp);

struct SdpAnswerConfig {
    std::string localUfrag;
    std::string localPwd;
    Fingerprint localFingerprint{};
    std::string cname;
    // WRT-08: Distinct MediaStream IDs and RTCP SDES CNAMEs prevent Chromium's
    // RtpStreamsSynchronizer from delaying video frames behind the audio jitter buffer.
    std::string videoStreamId = "satellite-v";
    std::string audioStreamId = "satellite-a";
    bool syncAudioVideo = false;
    bool enableDataChannel = true;
    uint32_t videoSsrc = 0;
    uint32_t audioSsrc = 0;
    bool wantAudio = false;
    uint16_t port = 0;
    // Local IPv4 addresses (network byte order) reaching the Cast device.
    std::vector<uint32_t> candidateIpv4s;
    // Preferred H.264 profile_idc (0x64 High, 0x4D Main, 0x42 Baseline).
    uint8_t preferredProfileIdc = 0x64;
};

struct BuiltSdpAnswer {
    std::string sdp;
    std::string remoteUfrag;
    std::string remotePwd;
    Fingerprint remoteFingerprint{};
    std::string videoMid;
    std::string audioMid;
    std::string appMid;
    std::string videoCname;
    std::string audioCname;
    uint8_t videoPayloadType = 0;
    RtcpFeedbackFlags videoFeedback;
    RtpExtensionIds videoExtensions;
    bool audioAccepted = false;
    uint8_t audioPayloadType = 0;
    uint32_t audioPtimeMs = 20;
    bool audioInbandFec = false;
    RtcpFeedbackFlags audioFeedback;
    RtpExtensionIds audioExtensions;
    bool dataChannelAccepted = false;
    uint16_t sctpPort = 5000;
    uint32_t maxMessageSize = 65536;
};

// Builds the answer SDP and returns the negotiated parameters. Nothing when the offer
// lacks usable ICE credentials, DTLS fingerprint, passive-compatible setup, rtcp-mux or
// H.264 packetization mode 1.
std::optional<BuiltSdpAnswer> buildAnswerSdp(const ParsedSdpOffer& offer,
                                             const SdpAnswerConfig& config);

} // namespace satellite::cast
