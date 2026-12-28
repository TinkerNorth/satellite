// SPDX-License-Identifier: LGPL-3.0-or-later
// Strict parsing of real Chrome WebRTC SDP offers and generation of the lean
// ICE-lite / passive-DTLS / sendonly H.264+Opus answer.
#include "core/cast/webrtc_sdp.h"
#include "core/ipv4_util.h"
#include "test_util.h"

#include <fstream>
#include <iterator>
#include <string>

using namespace satellite::cast;

namespace {

std::string loadFixture(const char* name) {
    const std::string path = std::string(CAST_FIXTURES) + "/" + name;
    std::ifstream in(path, std::ios::binary);
    EXPECT_TELLING(in.is_open(), path);
    if (!in.is_open()) return {};
    return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

SdpAnswerConfig sampleConfig(bool wantAudio = true) {
    SdpAnswerConfig cfg;
    cfg.localUfrag = "satUfrag";
    cfg.localPwd = "satellitePassword0123456";
    for (size_t i = 0; i < cfg.localFingerprint.size(); ++i) {
        cfg.localFingerprint[i] = static_cast<uint8_t>(i);
    }
    cfg.cname = "satellite-cast";
    cfg.videoSsrc = 0x11223344U;
    cfg.audioSsrc = 0x55667788U;
    cfg.wantAudio = wantAudio;
    cfg.port = 9880;
    cfg.candidateIpv4s = {satellite::parseIPv4Nbo("192.0.2.10")};
    return cfg;
}

void testFingerprintRoundTrip() {
    TEST("fingerprint formats uppercase hex with colons and parses either case");
    Fingerprint fp{};
    for (size_t i = 0; i < fp.size(); ++i) fp[i] = static_cast<uint8_t>(i * 7U + 3U);
    const std::string formatted = formatFingerprint(fp);
    EXPECT_EQ(formatted.size(), size_t{95});
    const auto parsed = parseFingerprint(formatted);
    EXPECT(parsed.has_value() && *parsed == fp);

    std::string lower = formatted;
    for (char& c : lower) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    }
    EXPECT(parseFingerprint(lower) == fp);

    EXPECT(!parseFingerprint(""));
    EXPECT(!parseFingerprint(formatted.substr(0, 94)));
    EXPECT(!parseFingerprint(formatted + ":00"));
    std::string badSep = formatted;
    badSep[2] = '-';
    EXPECT(!parseFingerprint(badSep));
    std::string badHex = formatted;
    badHex[0] = 'G';
    EXPECT(!parseFingerprint(badHex));
}

void testRealChromeOfferWithAudio() {
    TEST("parses a real Chrome webrtc-media offer with audio and writes a lean answer");
    const std::string raw = loadFixture("chrome_offer_audio.sdp");
    const auto offer = parseOfferSdp(raw);
    EXPECT(offer.has_value());
    if (!offer) return;
    EXPECT_EQ(offer->sections.size(), size_t{3});
    EXPECT(offer->sections[0].kind == SdpMediaKind::Video);
    EXPECT(offer->sections[1].kind == SdpMediaKind::Audio);
    EXPECT(offer->sections[2].kind == SdpMediaKind::Application);
    EXPECT_EQ(offer->sections[0].extensions.twcc, uint8_t{4});
    EXPECT_EQ(offer->sections[0].extensions.playoutDelay, uint8_t{5});
    EXPECT_EQ(offer->sections[0].extensions.mid, uint8_t{9});
    const auto& opus = offer->sections[1].opus;
    EXPECT(opus.has_value());
    if (opus) { EXPECT_EQ(opus->payloadType, uint8_t{111}); }

    const auto built = buildAnswerSdp(*offer, sampleConfig(true));
    EXPECT(built.has_value());
    if (!built) return;
    EXPECT_EQ(built->remoteUfrag, std::string("testUfrag"));
    EXPECT_EQ(built->remotePwd, std::string("testPassword0123456789AB"));
    EXPECT_EQ(built->videoMid, std::string("0"));
    EXPECT_EQ(built->audioMid, std::string("1"));
    EXPECT_EQ(built->videoPayloadType, uint8_t{118}); // High profile mode 1 (64001f)
    EXPECT(built->videoFeedback.nack && built->videoFeedback.pli && built->videoFeedback.fir &&
           built->videoFeedback.transportCc);
    EXPECT(built->audioAccepted);
    EXPECT_EQ(built->audioPayloadType, uint8_t{111});
    EXPECT_EQ(built->audioPtimeMs, uint32_t{20});
    EXPECT(built->audioInbandFec);

    const std::string& sdp = built->sdp;
    EXPECT(built->dataChannelAccepted);
    EXPECT_EQ(built->videoCname, std::string("satellite-cast-v"));
    EXPECT_EQ(built->audioCname, std::string("satellite-cast-a"));
    EXPECT(sdp.find("\r\na=ice-lite\r\n") != std::string::npos);
    EXPECT(sdp.find("\r\na=group:BUNDLE 0 1 2\r\n") != std::string::npos);
    EXPECT(sdp.find("\r\na=setup:passive\r\n") != std::string::npos);
    EXPECT(sdp.find("\r\nm=video 9880 UDP/TLS/RTP/SAVPF 118\r\n") != std::string::npos);
    EXPECT(sdp.find("\r\nm=audio 9880 UDP/TLS/RTP/SAVPF 111\r\n") != std::string::npos);
    EXPECT(sdp.find("\r\nm=application 9880 UDP/DTLS/SCTP webrtc-datachannel\r\n") !=
           std::string::npos);
    EXPECT(sdp.find("a=candidate:1 1 udp 2130706431 192.0.2.10 9880 typ host\r\n") !=
           std::string::npos);
    EXPECT(sdp.find("a=rtcp-fb:118 goog-remb") == std::string::npos);
    // WRT-08 regression: distinct MediaStream IDs and distinct RTCP SDES CNAMEs!
    EXPECT(sdp.find("a=msid:satellite-v ") != std::string::npos);
    EXPECT(sdp.find("a=msid:satellite-a ") != std::string::npos);
    EXPECT(sdp.find("a=ssrc:287454020 cname:satellite-cast-v\r\n") != std::string::npos);
    EXPECT(sdp.find("a=ssrc:1432778632 cname:satellite-cast-a\r\n") != std::string::npos);

    TEST("declines audio cleanly when sound is off");
    const auto videoOnlyAnswer = buildAnswerSdp(*offer, sampleConfig(false));
    EXPECT(videoOnlyAnswer.has_value());
    if (!videoOnlyAnswer) return;
    EXPECT(!videoOnlyAnswer->audioAccepted);
    EXPECT(videoOnlyAnswer->sdp.find("\r\na=group:BUNDLE 0 2\r\n") != std::string::npos);
    EXPECT(videoOnlyAnswer->sdp.find("\r\nm=audio 0 ") != std::string::npos);
    EXPECT(videoOnlyAnswer->sdp.find("\r\nm=application 9880 ") != std::string::npos);
}

void testRealChromeOfferVideoOnly() {
    TEST("parses a real Chrome video-only offer and selects constrained baseline when preferred");
    const std::string raw = loadFixture("chrome_offer_video.sdp");
    const auto offer = parseOfferSdp(raw);
    EXPECT(offer.has_value());
    if (!offer) return;
    EXPECT_EQ(offer->sections.size(), size_t{2});
    SdpAnswerConfig cfg = sampleConfig(true);
    cfg.preferredProfileIdc = 0x42; // Baseline
    const auto built = buildAnswerSdp(*offer, cfg);
    EXPECT(built.has_value());
    if (!built) return;
    EXPECT(!built->audioAccepted);
    EXPECT(built->videoPayloadType == 102 || built->videoPayloadType == 108);
    EXPECT(built->sdp.find("\r\na=group:BUNDLE 0 1\r\n") != std::string::npos);
    EXPECT(built->sdp.find("\r\nm=application 9880 ") != std::string::npos);
}

void testOpusPtimeHonoured() {
    TEST("honours the offer's preferred Opus ptime within minptime/maxptime");
    const std::string base =
        "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0 1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 102\r\n"
        "a=ice-ufrag:ufrag1\r\na=ice-pwd:password0123456789012345\r\n"
        "a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "01:23:45:67:89:AB:CD:EF:FE:DC:BA:98:76:54:32:10\r\n"
        "a=setup:actpass\r\na=mid:0\r\na=recvonly\r\na=rtcp-mux\r\n"
        "a=rtpmap:102 H264/90000\r\n"
        "a=fmtp:102 packetization-mode=1;profile-level-id=42e01f\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=ice-ufrag:ufrag1\r\na=ice-pwd:password0123456789012345\r\n"
        "a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "01:23:45:67:89:AB:CD:EF:FE:DC:BA:98:76:54:32:10\r\n"
        "a=setup:actpass\r\na=mid:1\r\na=recvonly\r\na=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=fmtp:111 minptime=10;useinbandfec=1\r\n";

    const auto with10 = parseOfferSdp(base + "a=ptime:10\r\n");
    EXPECT(with10.has_value());
    if (with10) {
        const auto ans10 = buildAnswerSdp(*with10, sampleConfig(true));
        EXPECT(ans10 && ans10->audioPtimeMs == 10U);
        EXPECT(ans10 && ans10->sdp.find("a=ptime:10\r\n") != std::string::npos);
    }

    const auto with40 = parseOfferSdp(base + "a=ptime:40\r\n");
    EXPECT(with40.has_value());
    if (with40) {
        const auto ans40 = buildAnswerSdp(*with40, sampleConfig(true));
        EXPECT(ans40 && ans40->audioPtimeMs == 40U);
    }

    const auto clamped = parseOfferSdp(base + "a=ptime:60\r\na=maxptime:20\r\n");
    EXPECT(clamped.has_value());
    if (clamped) {
        const auto ansClamped = buildAnswerSdp(*clamped, sampleConfig(true));
        EXPECT(ansClamped && ansClamped->audioPtimeMs == 20U);
    }
}

void testRejectsInvalidOffers() {
    TEST("rejects passive setup, missing rtcp-mux, missing mode-1 H.264 and malformed SDP");
    const std::string good =
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 102\r\n"
        "a=ice-ufrag:ufrag1\r\na=ice-pwd:password0123456789012345\r\n"
        "a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "01:23:45:67:89:AB:CD:EF:FE:DC:BA:98:76:54:32:10\r\n"
        "a=setup:actpass\r\na=mid:0\r\na=recvonly\r\na=rtcp-mux\r\n"
        "a=rtpmap:102 H264/90000\r\n"
        "a=fmtp:102 packetization-mode=1;profile-level-id=42e01f\r\n";

    const auto parsedGood = parseOfferSdp(good);
    EXPECT(parsedGood.has_value());
    if (parsedGood) EXPECT(buildAnswerSdp(*parsedGood, sampleConfig(false)).has_value());

    const auto replace = [](std::string text, const std::string& from, const std::string& to) {
        const size_t pos = text.find(from);
        if (pos != std::string::npos) text.replace(pos, from.size(), to);
        return text;
    };

    // Passive offer cannot be answered by passive DTLS sender.
    const auto passive = parseOfferSdp(replace(good, "setup:actpass", "setup:passive"));
    EXPECT(passive.has_value());
    if (passive) EXPECT(!buildAnswerSdp(*passive, sampleConfig(false)).has_value());
    // Packetization mode 0 alone is refused.
    const auto mode0 = parseOfferSdp(replace(good, "packetization-mode=1", "packetization-mode=0"));
    EXPECT(mode0.has_value());
    if (mode0) EXPECT(!buildAnswerSdp(*mode0, sampleConfig(false)).has_value());
    // Missing rtcp-mux is refused.
    const auto noMux = parseOfferSdp(replace(good, "a=rtcp-mux\r\n", ""));
    EXPECT(noMux.has_value());
    if (noMux) EXPECT(!buildAnswerSdp(*noMux, sampleConfig(false)).has_value());
    // Missing version or bad line syntax fails parse.
    EXPECT(!parseOfferSdp("").has_value());
    EXPECT(!parseOfferSdp("not an sdp line").has_value());
    EXPECT(!parseOfferSdp(replace(good, "v=0", "v=1")).has_value());
    EXPECT(!parseOfferSdp(replace(good, "ufrag1", "bad ufrag")).has_value());
}

} // namespace

int main() {
    return satellite::test::runMain("test_webrtc_sdp", [] {
        testFingerprintRoundTrip();
        testRealChromeOfferWithAudio();
        testRealChromeOfferVideoOnly();
        testOpusPtimeHonoured();
        testRejectsInvalidOffers();
    });
}
