// SPDX-License-Identifier: LGPL-3.0-or-later

// In-process WebRTC Cast receiver peer for testing Satellite's live Cast media sender
// over real loopback UDP sockets: builds a real Chrome-like SDP offer, parses Satellite's
// SDP answer, completes ICE-lite STUN nomination, runs an active OpenSSL DTLS-SRTP client
// verifying the answer fingerprint, receives & unprotects SRTP H.264/Opus + SRTCP SR, and
// sends real SRTCP compound RR/TWCC/NACK/PLI/FIR/BYE back to Satellite.
#pragma once

#include "core/bits.h"
#include "core/cast/rtcp_wire.h"
#include "core/cast/sha1_hmac.h"
#include "core/cast/srtp_math.h"
#include "core/cast/stun_wire.h"
#include "core/cast/webrtc_sdp.h"
#include "net/dtls_transport.h"
#include "net/srtp_session.h"
#include "screen_lane_viewer.h"

#include <openssl/err.h>
#include <openssl/srtp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace satellite::cast::test {

class CastWebRtcPeer {
  public:
    static constexpr uint8_t VIDEO_PT = 96;
    static constexpr uint8_t AUDIO_PT = 111;
    static constexpr uint8_t TWCC_EXT_ID = 5;
    static constexpr uint8_t PLAYOUT_EXT_ID = 6;
    static constexpr uint8_t MID_EXT_ID = 3;
    static constexpr uint8_t AUDIO_TWCC_EXT_ID = 7;
    static constexpr uint8_t AUDIO_MID_EXT_ID = 4;

    CastWebRtcPeer() {
        auto id = net::EphemeralDtlsIdentity::generate();
        if (id) identity_ = std::move(*id);
        offerSdp_ = buildOfferSdp();
    }

    ~CastWebRtcPeer() { stop(); }
    CastWebRtcPeer(const CastWebRtcPeer&) = delete;
    CastWebRtcPeer& operator=(const CastWebRtcPeer&) = delete;

    const std::string& offerSdp() const noexcept { return offerSdp_; }

    // Called from FakeTv's thread when STREAM_ANSWER arrives.
    void onAnswer(const std::string& sdp) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            answerSdp_ = sdp;
            if (!parseAnswer(sdp)) return;
        }
        startMediaLoop();
    }

    void stop() {
        stopping_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

    // Request the media loop to send NACK for a captured sequence number (or drop the next
    // video RTP packet and NACK it automatically).
    void triggerDropAndNack(bool duplicateNack = false) {
        dupNack_.store(duplicateNack, std::memory_order_release);
        dropOneForNack_.store(true, std::memory_order_release);
    }
    void triggerPli() { sendPli_.store(true, std::memory_order_release); }
    void triggerBye() { sendBye_.store(true, std::memory_order_release); }

    std::atomic<bool> answerParsed{false};
    std::atomic<bool> appSectionRejected{false};
    std::atomic<bool> appSectionAccepted{false};
    std::atomic<bool> iceNominated{false};
    std::atomic<bool> dtlsEstablished{false};
    std::atomic<bool> serverFingerprintMatched{false};
    std::atomic<uint32_t> videoPackets{0};
    std::atomic<uint32_t> videoFrames{0};
    std::atomic<uint32_t> idrKeyframes{0};
    std::atomic<uint32_t> keyframesWithParamSets{0};
    std::atomic<uint32_t> audioPackets{0};
    std::atomic<uint32_t> audioExtMatches{0};
    std::atomic<uint32_t> audioExtMismatches{0};
    std::atomic<uint32_t> senderReports{0};
    std::atomic<uint32_t> nackRepaired{0};
    std::atomic<uint32_t> nackDuplicateArrivals{0};
    std::atomic<uint32_t> unprotectFailures{0};
    std::atomic<uint16_t> remotePort{0};

    std::string answerSdp() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return answerSdp_;
    }

  private:
    static int acceptAnyCert(int /*ok*/, X509_STORE_CTX* /*store*/) noexcept { return 1; }

    std::string buildOfferSdp() const {
        const std::string fp = formatFingerprint(identity_.fingerprint);
        return "v=0\r\n"
               "o=- 424242 2 IN IP4 127.0.0.1\r\n"
               "s=-\r\n"
               "t=0 0\r\n"
               "a=group:BUNDLE 0 1 2\r\n"
               "a=extmap-allow-mixed\r\n"
               "a=msid-semantic: WMS\r\n"
               "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=rtcp:9 IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:peerufrag\r\n"
               "a=ice-pwd:peerpassword123456789012\r\n"
               "a=ice-options:trickle\r\n"
               "a=fingerprint:sha-256 " +
               fp +
               "\r\n"
               "a=setup:actpass\r\n"
               "a=mid:0\r\n"
               "a=extmap:5 " +
               std::string(EXT_URI_TWCC) +
               "\r\n"
               "a=extmap:6 " +
               std::string(EXT_URI_PLAYOUT_DELAY) +
               "\r\n"
               "a=extmap:3 " +
               std::string(EXT_URI_MID) +
               "\r\n"
               "a=recvonly\r\n"
               "a=rtcp-mux\r\n"
               "a=rtcp-rsize\r\n"
               "a=rtpmap:96 H264/90000\r\n"
               "a=rtcp-fb:96 nack\r\n"
               "a=rtcp-fb:96 nack pli\r\n"
               "a=rtcp-fb:96 ccm fir\r\n"
               "a=rtcp-fb:96 transport-cc\r\n"
               "a=fmtp:96 "
               "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
               "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=rtcp:9 IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:peerufrag\r\n"
               "a=ice-pwd:peerpassword123456789012\r\n"
               "a=ice-options:trickle\r\n"
               "a=fingerprint:sha-256 " +
               fp +
               "\r\n"
               "a=setup:actpass\r\n"
               "a=mid:1\r\n"
               "a=extmap:7 " +
               std::string(EXT_URI_TWCC) +
               "\r\n"
               "a=extmap:4 " +
               std::string(EXT_URI_MID) +
               "\r\n"
               "a=recvonly\r\n"
               "a=rtcp-mux\r\n"
               "a=ptime:20\r\n"
               "a=rtpmap:111 opus/48000/2\r\n"
               "a=rtcp-fb:111 transport-cc\r\n"
               "a=fmtp:111 minptime=10;useinbandfec=1;stereo=1\r\n"
               "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:peerufrag\r\n"
               "a=ice-pwd:peerpassword123456789012\r\n"
               "a=fingerprint:sha-256 " +
               fp +
               "\r\n"
               "a=setup:actpass\r\n"
               "a=mid:2\r\n"
               "a=sctp-port:5000\r\n";
    }

    bool parseAnswer(std::string_view sdp) {
        size_t pos = 0;
        std::string section;
        while (pos < sdp.size()) {
            size_t end = sdp.find('\n', pos);
            if (end == std::string_view::npos) end = sdp.size();
            std::string_view line = sdp.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            pos = end + 1;

            if (line.starts_with("m=video ")) {
                section = "video";
            } else if (line.starts_with("m=audio ")) {
                section = "audio";
            } else if (line.starts_with("m=application 0 ")) {
                appSectionRejected.store(true);
                section = "application";
            } else if (line.starts_with("m=application ")) {
                appSectionAccepted.store(true);
                section = "application";
            } else if (line.starts_with("a=ice-ufrag:")) {
                remoteUfrag_ = std::string(line.substr(12));
            } else if (line.starts_with("a=ice-pwd:")) {
                remotePwd_ = std::string(line.substr(10));
            } else if (line.starts_with("a=fingerprint:sha-256 ")) {
                remoteFp_ = parseFingerprint(line.substr(22));
            } else if (line.starts_with("a=candidate:")) {
                // a=candidate:1 1 udp <prio> <ip> <port> typ host
                std::vector<std::string_view> tok;
                size_t p = 12;
                while (p < line.size()) {
                    const size_t sp = line.find(' ', p);
                    if (sp == std::string_view::npos) {
                        tok.push_back(line.substr(p));
                        break;
                    }
                    tok.push_back(line.substr(p, sp - p));
                    p = sp + 1;
                }
                if (tok.size() >= 6) {
                    uint16_t portVal = 0;
                    const auto res =
                        std::from_chars(tok[5].data(), tok[5].data() + tok[5].size(), portVal);
                    if (res.ec == std::errc{} && portVal != 0) remotePort.store(portVal);
                }
            } else if (line.starts_with("a=ssrc:")) {
                const size_t sp = line.find(' ', 7);
                if (sp != std::string_view::npos) {
                    uint32_t ssrc = 0;
                    const auto num = line.substr(7, sp - 7);
                    const auto res = std::from_chars(num.data(), num.data() + num.size(), ssrc);
                    if (res.ec == std::errc{}) {
                        if (section == "video") remoteVideoSsrc_ = ssrc;
                        if (section == "audio") remoteAudioSsrc_ = ssrc;
                    }
                }
            }
        }
        const bool ok = !remoteUfrag_.empty() && !remotePwd_.empty() && remoteFp_.has_value() &&
                        remotePort.load() != 0 && remoteVideoSsrc_ != 0;
        answerParsed.store(ok);
        return ok;
    }

    std::vector<uint8_t> makeStunCheck(const StunTransactionId& txn, bool useCandidate) const {
        std::vector<uint8_t> out(STUN_HEADER_BYTES, 0);
        bits::storeBe16(out.data(), STUN_BINDING_REQUEST);
        bits::storeBe32(out.data() + 4, STUN_MAGIC_COOKIE);
        std::copy(txn.begin(), txn.end(), out.data() + 8);
        const auto addAttr = [&out](uint16_t type, std::span<const uint8_t> value) {
            const size_t base = out.size();
            const size_t padded = (value.size() + 3U) & ~size_t{3U};
            out.resize(base + 4 + padded, 0);
            bits::storeBe16(out.data() + base, type);
            bits::storeBe16(out.data() + base + 2, static_cast<uint16_t>(value.size()));
            std::copy(value.begin(), value.end(),
                      out.begin() + static_cast<std::ptrdiff_t>(base + 4));
        };
        static constexpr uint16_t ATTR_USERNAME = 0x0006U;
        static constexpr uint16_t ATTR_USE_CANDIDATE = 0x0025U;
        static constexpr uint16_t ATTR_MESSAGE_INTEGRITY = 0x0008U;
        static constexpr uint16_t ATTR_FINGERPRINT = 0x8028U;
        static constexpr uint32_t FINGERPRINT_XOR = 0x5354554EU;
        const std::string user = remoteUfrag_ + ":peerufrag";
        addAttr(ATTR_USERNAME, {reinterpret_cast<const uint8_t*>(user.data()), user.size()});
        if (useCandidate) addAttr(ATTR_USE_CANDIDATE, {});
        const size_t miStart = out.size();
        out.resize(miStart + 24, 0);
        bits::storeBe16(out.data() + 2, static_cast<uint16_t>(out.size() - STUN_HEADER_BYTES));
        bits::storeBe16(out.data() + miStart, ATTR_MESSAGE_INTEGRITY);
        bits::storeBe16(out.data() + miStart + 2, 20);
        const Sha1Digest mi =
            hmacSha1({reinterpret_cast<const uint8_t*>(remotePwd_.data()), remotePwd_.size()},
                     std::span(out).first(miStart));
        std::copy(mi.begin(), mi.end(), out.begin() + static_cast<std::ptrdiff_t>(miStart + 4));

        const size_t fpStart = out.size();
        out.resize(fpStart + 8, 0);
        bits::storeBe16(out.data() + 2, static_cast<uint16_t>(out.size() - STUN_HEADER_BYTES));
        bits::storeBe16(out.data() + fpStart, ATTR_FINGERPRINT);
        bits::storeBe16(out.data() + fpStart + 2, 4);
        bits::storeBe32(out.data() + fpStart + 4,
                        crc32(std::span(out).first(fpStart)) ^ FINGERPRINT_XOR);
        return out;
    }

    void startMediaLoop() {
        stopping_.store(false);
        if (thread_.joinable()) thread_.join();
        thread_ = std::thread([this] { runMedia(); });
    }

    void runMedia() {
        using Clock = std::chrono::steady_clock;
        const uint16_t dstPort = remotePort.load();
        screen::test::TestSocket& sock = sock_;

        const auto recvWait =
            [&](std::chrono::milliseconds limit) -> std::optional<screen::test::Bytes> {
            const auto end = Clock::now() + limit;
            while (!stopping_.load()) {
                if (auto pkt = sock.receive()) return pkt;
                if (Clock::now() >= end) return std::nullopt;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return std::nullopt;
        };

        // 1. ICE-lite STUN nomination check.
        const StunTransactionId txn = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        const auto check = makeStunCheck(txn, true);
        const auto iceDeadline = Clock::now() + std::chrono::seconds(5);
        while (!stopping_.load() && Clock::now() < iceDeadline) {
            sock.sendTo(dstPort, check);
            if (const auto reply = recvWait(std::chrono::milliseconds(50))) {
                if (reply->size() >= STUN_HEADER_BYTES &&
                    bits::loadBe16(reply->data()) == STUN_BINDING_SUCCESS &&
                    std::equal(txn.begin(), txn.end(), reply->begin() + 8)) {
                    iceNominated.store(true);
                    break;
                }
            }
        }
        if (!iceNominated.load() || stopping_.load()) return;

        // 2. Active OpenSSL DTLS-SRTP client handshake.
        net::SslContextHandle ctx(SSL_CTX_new(DTLS_client_method()));
        if (!ctx) return;
        SSL_CTX_set_min_proto_version(ctx.get(), DTLS1_2_VERSION);
        SSL_CTX_set_max_proto_version(ctx.get(), DTLS1_2_VERSION);
        SSL_CTX_set_read_ahead(ctx.get(), 1);
        SSL_CTX_use_certificate(ctx.get(), identity_.cert.get());
        SSL_CTX_use_PrivateKey(ctx.get(), identity_.key.get());
        SSL_CTX_set_tlsext_use_srtp(
            ctx.get(), "SRTP_AEAD_AES_128_GCM:SRTP_AEAD_AES_256_GCM:SRTP_AES128_CM_SHA1_80");
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, acceptAnyCert);

        net::SslHandle ssl(SSL_new(ctx.get()));
        BIO* rbio = BIO_new(BIO_s_mem());
        BIO* wbio = BIO_new(BIO_s_mem());
        BIO_set_mem_eof_return(rbio, -1);
        BIO_set_mem_eof_return(wbio, -1);
        SSL_set_bio(ssl.get(), rbio, wbio);
        SSL_set_connect_state(ssl.get());
        SSL_set_options(ssl.get(), SSL_OP_NO_QUERY_MTU);
        DTLS_set_link_mtu(ssl.get(), 1200);

        const auto flushClientDtls = [&] {
            while (const size_t pending = BIO_ctrl_pending(wbio)) {
                std::vector<uint8_t> buf(pending);
                const int n = BIO_read(wbio, buf.data(), static_cast<int>(pending));
                if (n <= 0) break;
                buf.resize(static_cast<size_t>(n));
                sock.sendTo(dstPort, buf);
            }
        };

        const auto dtlsDeadline = Clock::now() + std::chrono::seconds(5);
        while (!stopping_.load() && Clock::now() < dtlsDeadline) {
            ERR_clear_error();
            const int rc = SSL_do_handshake(ssl.get());
            flushClientDtls();
            if (rc == 1) break;
            if (const auto incoming = recvWait(std::chrono::milliseconds(20))) {
                if (!incoming->empty() && (*incoming)[0] >= 20U && (*incoming)[0] <= 63U) {
                    BIO_write(rbio, incoming->data(), static_cast<int>(incoming->size()));
                }
            }
        }
        if (SSL_is_init_finished(ssl.get()) != 1) return;

        // Verify Satellite's DTLS cert fingerprint matches SDP answer.
        const net::X509Handle srvCert(SSL_get1_peer_certificate(ssl.get()));
        if (!srvCert) return;
        Fingerprint actualFp{};
        unsigned int fpLen = 0;
        if (X509_digest(srvCert.get(), EVP_sha256(), actualFp.data(), &fpLen) != 1 || !remoteFp_ ||
            !constantTimeEqual(actualFp, *remoteFp_)) {
            return;
        }
        serverFingerprintMatched.store(true);

        // Export RFC 5764 SRTP keys (client_write = outbound, server_write = inbound).
        const SRTP_PROTECTION_PROFILE* prof = SSL_get_selected_srtp_profile(ssl.get());
        if (prof == nullptr) return;
        net::SrtpProfile srtpProfile = net::SrtpProfile::Aes128Gcm;
        size_t keyLen = 16;
        size_t saltLen = 12;
        if (prof->id == SRTP_AEAD_AES_256_GCM) {
            srtpProfile = net::SrtpProfile::Aes256Gcm;
            keyLen = 32;
        } else if (prof->id == SRTP_AES128_CM_SHA1_80) {
            srtpProfile = net::SrtpProfile::Aes128CmSha1_80;
            saltLen = 14;
        }
        std::array<uint8_t, 128> exported{};
        if (SSL_export_keying_material(ssl.get(), exported.data(), 2U * (keyLen + saltLen),
                                       "EXTRACTOR-dtls_srtp", 19, nullptr, 0, 0) != 1) {
            return;
        }
        auto sealer = net::SrtpSession::create(srtpProfile, std::span(exported).subspan(0, keyLen),
                                               std::span(exported).subspan(2U * keyLen, saltLen),
                                               net::SrtpSession::Direction::Protect);
        auto opener =
            net::SrtpSession::create(srtpProfile, std::span(exported).subspan(keyLen, keyLen),
                                     std::span(exported).subspan(2U * keyLen + saltLen, saltLen),
                                     net::SrtpSession::Direction::Unprotect);
        if (!sealer || !opener) return;
        dtlsEstablished.store(true);

        // 3. Receive SRTP video/audio & SRTCP SR; send periodic SRTCP RR + TWCC + NACK/PLI/BYE.
        uint32_t lastSrCompact = 0;
        Clock::time_point lastSrAt{};
        Clock::time_point lastFbAt = Clock::now();
        Clock::time_point lastConsentAt = Clock::now();
        uint8_t fbCount = 0;
        bool sawSps = false;
        bool sawPps = false;
        std::optional<uint16_t> droppedSeq;
        std::vector<std::pair<uint16_t, int64_t>> twccSeen;
        const auto startClock = Clock::now();

        const auto sendFeedback = [&](bool withPli, std::optional<uint16_t> nackSeq) {
            std::vector<uint8_t> rtcp;
            // RR block echoing LSR/DLSR if we got an SR.
            if (lastSrCompact != 0) {
                rtcp.push_back(0x81);
                rtcp.push_back(RTCP_PT_RR);
                appendBe16(rtcp, 7);
                appendBe32(rtcp, 0x01020304U);
                appendBe32(rtcp, remoteVideoSsrc_);
                rtcp.push_back(0);
                rtcp.push_back(0);
                rtcp.push_back(0);
                rtcp.push_back(0);
                appendBe32(rtcp, videoPackets.load());
                appendBe32(rtcp, 0);
                appendBe32(rtcp, lastSrCompact);
                const auto holdUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - lastSrAt)
                        .count());
                appendBe32(rtcp, static_cast<uint32_t>((holdUs << 16U) / 1'000'000ULL));
            }
            if (nackSeq) {
                rtcp.push_back(0x80U | RTCP_FMT_NACK);
                rtcp.push_back(RTCP_PT_RTPFB);
                appendBe16(rtcp, 3);
                appendBe32(rtcp, 0x01020304U);
                appendBe32(rtcp, remoteVideoSsrc_);
                appendBe16(rtcp, *nackSeq);
                appendBe16(rtcp, 0);
            }
            if (withPli) {
                rtcp.push_back(0x80U | RTCP_FMT_PLI);
                rtcp.push_back(RTCP_PT_PSFB);
                appendBe16(rtcp, 2);
                appendBe32(rtcp, 0x01020304U);
                appendBe32(rtcp, remoteVideoSsrc_);
            }
            if (!twccSeen.empty()) {
                // Build simple run-length TWCC for contiguous arrival sequence starting at first.
                const uint16_t base = twccSeen.front().first;
                const uint16_t last = twccSeen.back().first;
                const auto spanCount =
                    static_cast<uint16_t>(static_cast<uint16_t>(last - base) + 1U);
                if (spanCount > 0 && spanCount <= 200) {
                    const int64_t ref64 = twccSeen.front().second / 64'000;
                    const auto refBits = static_cast<uint32_t>(ref64);
                    std::vector<uint8_t> fci;
                    appendBe16(fci, base);
                    appendBe16(fci, spanCount);
                    fci.push_back(static_cast<uint8_t>((refBits >> 16U) & 0xFFU));
                    fci.push_back(static_cast<uint8_t>((refBits >> 8U) & 0xFFU));
                    fci.push_back(static_cast<uint8_t>(refBits & 0xFFU));
                    fci.push_back(fbCount++);

                    // Encode 2-bit status vector chunks (7 packets/chunk) so missing seqs work too.
                    std::vector<std::optional<int64_t>> arrivals(spanCount);
                    for (const auto& [s, t] : twccSeen) {
                        const auto idx = static_cast<uint16_t>(s - base);
                        if (idx < spanCount) arrivals[idx] = t;
                    }
                    std::vector<uint8_t> deltas;
                    int64_t cursor = ref64 * 64'000;
                    for (size_t i = 0; i < spanCount; i += 7) {
                        uint16_t chunk = 0xC000U; // T=1, S=1 (7 x 2-bit)
                        for (size_t j = 0; j < 7 && i + j < spanCount; ++j) {
                            if (!arrivals[i + j]) continue;
                            const int64_t dTicks = (*arrivals[i + j] - cursor) / 250;
                            cursor += dTicks * 250;
                            if (dTicks >= 0 && dTicks <= 255) {
                                chunk = static_cast<uint16_t>(chunk | (1U << (12U - 2U * j)));
                                deltas.push_back(static_cast<uint8_t>(dTicks));
                            } else {
                                const auto d16 = static_cast<int16_t>(
                                    std::clamp<int64_t>(dTicks, -32768, 32767));
                                chunk = static_cast<uint16_t>(chunk | (2U << (12U - 2U * j)));
                                appendBe16(deltas, static_cast<uint16_t>(d16));
                            }
                        }
                        appendBe16(fci, chunk);
                    }
                    fci.insert(fci.end(), deltas.begin(), deltas.end());
                    uint8_t pad = 0;
                    while ((fci.size() % 4U) != 0U) {
                        fci.push_back(0);
                        pad++;
                    }
                    if (pad > 0) fci.back() = pad;
                    rtcp.push_back(
                        static_cast<uint8_t>(0x80U | (pad > 0 ? 0x20U : 0U) | RTCP_FMT_TWCC));
                    rtcp.push_back(RTCP_PT_RTPFB);
                    appendBe16(rtcp, static_cast<uint16_t>((8U + fci.size()) / 4U));
                    appendBe32(rtcp, 0x01020304U);
                    appendBe32(rtcp, remoteVideoSsrc_);
                    rtcp.insert(rtcp.end(), fci.begin(), fci.end());
                }
                twccSeen.clear();
            }
            if (rtcp.empty()) return;
            std::vector<uint8_t> sealed(rtcp.size() + net::SrtpSession::MAX_SRTCP_OVERHEAD_BYTES,
                                        0);
            std::copy(rtcp.begin(), rtcp.end(), sealed.begin());
            const size_t n = sealer->protectRtcp(sealed, rtcp.size());
            if (n > 0) {
                sealed.resize(n);
                sock.sendTo(dstPort, sealed);
            }
        };

        while (!stopping_.load()) {
            const auto now = Clock::now();
            if (sendBye_.exchange(false)) {
                std::vector<uint8_t> bye = {0x81, RTCP_PT_BYE, 0, 1, 1, 2, 3, 4};
                std::vector<uint8_t> sealed(bye.size() +
                                            net::SrtpSession::MAX_SRTCP_OVERHEAD_BYTES);
                std::copy(bye.begin(), bye.end(), sealed.begin());
                const size_t n = sealer->protectRtcp(sealed, bye.size());
                if (n > 0) {
                    sealed.resize(n);
                    sock.sendTo(dstPort, sealed);
                }
                break;
            }
            if (now - lastConsentAt >= std::chrono::seconds(5)) {
                lastConsentAt = now;
                sock.sendTo(dstPort, check);
            }
            if (sendPli_.exchange(false)) sendFeedback(true, std::nullopt);
            if (now - lastFbAt >= std::chrono::milliseconds(25) &&
                (!twccSeen.empty() || lastSrCompact != 0)) {
                lastFbAt = now;
                sendFeedback(false, std::nullopt);
            }

            auto pkt = recvWait(std::chrono::milliseconds(15));
            if (!pkt || pkt->empty()) continue;
            const uint8_t first = (*pkt)[0];
            if (first < 128U || first > 191U) continue;

            if (isRtcpPacket(*pkt)) {
                const size_t plainLen = opener->unprotectRtcp(*pkt, pkt->size());
                if (plainLen == 0) {
                    unprotectFailures++;
                    continue;
                }
                if (plainLen >= 28 && (*pkt)[1] == RTCP_PT_SR) {
                    const uint32_t ssrc = bits::loadBe32(pkt->data() + 4);
                    if (ssrc == remoteVideoSsrc_) {
                        const uint64_t ntp = bits::loadBe64(pkt->data() + 8);
                        lastSrCompact = ntpCompact(ntp);
                        lastSrAt = Clock::now();
                    }
                    senderReports++;
                }
                continue;
            }

            // Simulate dropping one video RTP packet and sending NACK (optionally twice).
            const uint8_t ptRaw = (*pkt)[1] & 0x7FU;
            const uint16_t rtpSeq = bits::loadBe16(pkt->data() + 2);
            if (ptRaw == VIDEO_PT && dropOneForNack_.exchange(false)) {
                droppedSeq = rtpSeq;
                sendFeedback(false, droppedSeq);
                if (dupNack_.load()) sendFeedback(false, droppedSeq);
                continue;
            }

            const size_t plainLen = opener->unprotectRtp(*pkt, pkt->size());
            if (plainLen == 0) {
                unprotectFailures++;
                continue;
            }
            const size_t hLen = rtpHeaderLength(std::span(*pkt).first(plainLen));
            if (hLen == 0 || hLen >= plainLen) continue;

            // Extract TWCC sequence number from RFC 8285 1-byte header extension if present.
            const uint8_t expectedTwccId = ptRaw == AUDIO_PT ? AUDIO_TWCC_EXT_ID : TWCC_EXT_ID;
            if (const auto twcc = extractTwccSeq(std::span(*pkt).first(hLen), expectedTwccId)) {
                const int64_t arrivalUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - startClock)
                        .count();
                twccSeen.emplace_back(*twcc, arrivalUs);
            }

            if (ptRaw == VIDEO_PT) {
                if (droppedSeq && rtpSeq == *droppedSeq) {
                    if (nackRepaired.load() == 0) {
                        nackRepaired++;
                    } else {
                        nackDuplicateArrivals++;
                    }
                }
                videoPackets++;
                const uint8_t nal0 = (*pkt)[hLen];
                const uint8_t nalType = nal0 & 0x1FU;
                if (nalType == 7) sawSps = true;
                if (nalType == 8) sawPps = true;
                const bool isIdr = nalType == 5 || (nalType == 28 && plainLen > hLen + 1 &&
                                                    ((*pkt)[hLen + 1] & 0x80U) != 0U &&
                                                    ((*pkt)[hLen + 1] & 0x1FU) == 5U);
                if (isIdr) {
                    idrKeyframes++;
                    if (sawSps && sawPps) {
                        keyframesWithParamSets++;
                        sawSps = false;
                        sawPps = false;
                    }
                }
                if (((*pkt)[1] & 0x80U) != 0U) videoFrames++;
            } else if (ptRaw == AUDIO_PT) {
                if (hasExactAudioExtensions(std::span(*pkt).first(hLen))) {
                    audioExtMatches++;
                } else {
                    audioExtMismatches++;
                }
                audioPackets++;
            }
        }
    }

    static bool hasExactAudioExtensions(std::span<const uint8_t> hdr) noexcept {
        if (hdr.size() < 16 || (hdr[0] & 0x10U) == 0U) return false;
        const size_t csrcBytes = (static_cast<size_t>(hdr[0]) & 0x0FU) * 4U;
        size_t pos = 12 + csrcBytes;
        if (pos + 4 > hdr.size()) return false;
        if (bits::loadBe16(hdr.data() + pos) != 0xBEDEU) return false;
        const size_t extEnd =
            pos + 4 + static_cast<size_t>(bits::loadBe16(hdr.data() + pos + 2)) * 4U;
        pos += 4;
        bool sawTwcc = false;
        bool sawMid = false;
        while (pos < extEnd && pos < hdr.size()) {
            const uint8_t b = hdr[pos++];
            if (b == 0) continue;
            const auto id = static_cast<uint8_t>(b >> 4U);
            const size_t len = (static_cast<size_t>(b) & 0x0FU) + 1U;
            if (pos + len > hdr.size()) return false;
            if (id == AUDIO_TWCC_EXT_ID && len == 2) {
                sawTwcc = true;
            } else if (id == AUDIO_MID_EXT_ID) {
                sawMid = true;
            } else {
                return false;
            }
            pos += len;
        }
        return sawTwcc && sawMid;
    }

    static std::optional<uint16_t> extractTwccSeq(std::span<const uint8_t> hdr,
                                                  uint8_t twccExtId) noexcept {
        if (hdr.size() < 16 || (hdr[0] & 0x10U) == 0U) return std::nullopt;
        const size_t csrcBytes = (static_cast<size_t>(hdr[0]) & 0x0FU) * 4U;
        size_t pos = 12 + csrcBytes;
        if (pos + 4 > hdr.size()) return std::nullopt;
        if (bits::loadBe16(hdr.data() + pos) != 0xBEDEU) return std::nullopt;
        const size_t extEnd =
            pos + 4 + static_cast<size_t>(bits::loadBe16(hdr.data() + pos + 2)) * 4U;
        pos += 4;
        while (pos < extEnd && pos < hdr.size()) {
            const uint8_t b = hdr[pos++];
            if (b == 0) continue;
            const auto id = static_cast<uint8_t>(b >> 4U);
            const size_t len = (static_cast<size_t>(b) & 0x0FU) + 1U;
            if (pos + len > hdr.size()) break;
            if (id == twccExtId && len == 2) return bits::loadBe16(hdr.data() + pos);
            pos += len;
        }
        return std::nullopt;
    }

    static void appendBe16(std::vector<uint8_t>& out, uint16_t v) {
        out.push_back(static_cast<uint8_t>(v >> 8U));
        out.push_back(static_cast<uint8_t>(v & 0xFFU));
    }
    static void appendBe32(std::vector<uint8_t>& out, uint32_t v) {
        out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
        out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
        out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
        out.push_back(static_cast<uint8_t>(v & 0xFFU));
    }

    screen::test::TestSocket sock_;
    net::EphemeralDtlsIdentity identity_;
    std::string offerSdp_;
    mutable std::mutex mutex_;
    std::string answerSdp_;
    std::string remoteUfrag_;
    std::string remotePwd_;
    std::optional<Fingerprint> remoteFp_;
    uint32_t remoteVideoSsrc_ = 0;
    uint32_t remoteAudioSsrc_ = 0;

    std::atomic<bool> stopping_{false};
    std::atomic<bool> dropOneForNack_{false};
    std::atomic<bool> dupNack_{false};
    std::atomic<bool> sendPli_{false};
    std::atomic<bool> sendBye_{false};
    std::thread thread_;
};

} // namespace satellite::cast::test
