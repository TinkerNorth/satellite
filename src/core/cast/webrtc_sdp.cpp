// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/webrtc_sdp.h"

#include "core/bits.h"
#include "core/ipv4_util.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <map>
#include <utility>

namespace satellite::cast {

namespace {

constexpr size_t MAX_SDP_BYTES = 65'536;
constexpr size_t MAX_SECTIONS = 16;
constexpr size_t MAX_PAYLOAD_TYPES = 64;
constexpr uint32_t HOST_TYPE_PREF = 126;
constexpr uint32_t MAX_LOCAL_PREF = 65535;
constexpr uint32_t COMPONENT_RTP = 1;

char toLowerAscii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (toLowerAscii(a[i]) != toLowerAscii(b[i])) return false;
    }
    return true;
}

std::string_view trimSpaces(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

std::string_view nextToken(std::string_view& rest, char delimiter = ' ') {
    while (!rest.empty() && rest.front() == delimiter) rest.remove_prefix(1);
    const size_t pos = rest.find(delimiter);
    if (pos == std::string_view::npos) {
        const std::string_view token = rest;
        rest = {};
        return token;
    }
    const std::string_view token = rest.substr(0, pos);
    rest.remove_prefix(pos + 1);
    return token;
}

std::optional<uint32_t> parseUint(std::string_view text) noexcept {
    if (text.empty()) return std::nullopt;
    uint32_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

std::optional<uint8_t> parseHexByte(std::string_view twoChars) noexcept {
    if (twoChars.size() != 2) return std::nullopt;
    const auto nibble = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    const int hi = nibble(twoChars[0]);
    const int lo = nibble(twoChars[1]);
    if (hi < 0 || lo < 0) return std::nullopt;
    return bits::fromNibbles(static_cast<uint8_t>(hi), static_cast<uint8_t>(lo));
}

bool validIceToken(std::string_view token, size_t minLen, size_t maxLen) noexcept {
    if (token.size() < minLen || token.size() > maxLen) return false;
    return std::all_of(token.begin(), token.end(), [](char c) {
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        return alpha || digit || c == '+' || c == '/';
    });
}

bool validSdpToken(std::string_view token) noexcept {
    if (token.empty() || token.size() > 256) return false;
    return std::all_of(token.begin(), token.end(),
                       [](unsigned char c) { return c >= 0x21U && c <= 0x7EU; });
}

struct SessionDefaults {
    std::string iceUfrag;
    std::string icePwd;
    std::optional<Fingerprint> fingerprint;
    SdpSetup setup = SdpSetup::None;
};

struct RawMediaBuilder {
    MediaSectionOffer section;
    std::vector<uint8_t> payloadTypes;
    std::map<uint8_t, std::string> rtpmap;
    std::map<uint8_t, std::string> fmtp;
    std::map<uint8_t, RtcpFeedbackFlags> fb;
    RtcpFeedbackFlags wildcardFb;
};

void applyRtcpFb(std::string_view fbText, RtcpFeedbackFlags& out) noexcept {
    const std::string_view trimmed = trimSpaces(fbText);
    if (trimmed == "nack") {
        out.nack = true;
    } else if (trimmed == "nack pli") {
        out.pli = true;
    } else if (trimmed == "ccm fir") {
        out.fir = true;
    } else if (trimmed == "transport-cc") {
        out.transportCc = true;
    }
}

RtcpFeedbackFlags mergeFeedback(const RtcpFeedbackFlags& a, const RtcpFeedbackFlags& b) noexcept {
    return {a.nack || b.nack, a.pli || b.pli, a.fir || b.fir, a.transportCc || b.transportCc};
}

void parseExtmap(std::string_view value, RtpExtensionIds& ext) {
    std::string_view rest = value;
    std::string_view idField = nextToken(rest);
    const std::string_view uri = nextToken(rest);
    const size_t slash = idField.find('/');
    if (slash != std::string_view::npos) idField = idField.substr(0, slash);
    const std::optional<uint32_t> id = parseUint(idField);
    if (!id || *id < 1 || *id > 14) return;
    if (uri == EXT_URI_TWCC) {
        ext.twcc = static_cast<uint8_t>(*id);
    } else if (uri == EXT_URI_PLAYOUT_DELAY) {
        ext.playoutDelay = static_cast<uint8_t>(*id);
    } else if (uri == EXT_URI_MID) {
        ext.mid = static_cast<uint8_t>(*id);
    }
}

void parseH264Fmtp(std::string_view params, H264Offer& out) {
    while (!params.empty()) {
        const size_t semi = params.find(';');
        const std::string_view item =
            trimSpaces(semi == std::string_view::npos ? params : params.substr(0, semi));
        params = semi == std::string_view::npos ? std::string_view{} : params.substr(semi + 1);
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trimSpaces(item.substr(0, eq));
        const std::string_view val = trimSpaces(item.substr(eq + 1));
        if (equalsIgnoreCase(key, "packetization-mode")) {
            if (const auto mode = parseUint(val); mode && *mode <= 2) {
                out.packetizationMode = static_cast<uint8_t>(*mode);
            }
        } else if (equalsIgnoreCase(key, "level-asymmetry-allowed")) {
            out.levelAsymmetryAllowed = val == "1";
        } else if (equalsIgnoreCase(key, "profile-level-id") && val.size() == 6) {
            const auto b0 = parseHexByte(val.substr(0, 2));
            const auto b1 = parseHexByte(val.substr(2, 2));
            const auto b2 = parseHexByte(val.substr(4, 2));
            if (b0 && b1 && b2) {
                out.profileIdc = *b0;
                out.profileIop = *b1;
                out.levelIdc = *b2;
                out.profileLevelId.assign(val.data(), val.size());
            }
        }
    }
}

void parseOpusFmtp(std::string_view params, OpusOffer& out) {
    while (!params.empty()) {
        const size_t semi = params.find(';');
        const std::string_view item =
            trimSpaces(semi == std::string_view::npos ? params : params.substr(0, semi));
        params = semi == std::string_view::npos ? std::string_view{} : params.substr(semi + 1);
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trimSpaces(item.substr(0, eq));
        const std::string_view val = trimSpaces(item.substr(eq + 1));
        if (equalsIgnoreCase(key, "minptime")) {
            if (const auto v = parseUint(val); v && *v >= 5 && *v <= 120) out.minPtimeMs = *v;
        } else if (equalsIgnoreCase(key, "maxptime")) {
            if (const auto v = parseUint(val); v && *v >= 5 && *v <= 120) out.maxPtimeMs = *v;
        } else if (equalsIgnoreCase(key, "useinbandfec")) {
            out.useInbandFec = val == "1";
        } else if (equalsIgnoreCase(key, "stereo") || equalsIgnoreCase(key, "sprop-stereo")) {
            if (val == "1") out.stereo = true;
        }
    }
}

void finalizeMediaBuilder(RawMediaBuilder& builder, const SessionDefaults& defaults) {
    MediaSectionOffer& sec = builder.section;
    if (sec.iceUfrag.empty()) sec.iceUfrag = defaults.iceUfrag;
    if (sec.icePwd.empty()) sec.icePwd = defaults.icePwd;
    if (!sec.fingerprint) sec.fingerprint = defaults.fingerprint;
    if (sec.setup == SdpSetup::None) sec.setup = defaults.setup;

    for (const uint8_t pt : builder.payloadTypes) {
        const auto rtpmapIt = builder.rtpmap.find(pt);
        if (rtpmapIt == builder.rtpmap.end()) continue;
        const std::string_view mapVal = rtpmapIt->second;
        const RtcpFeedbackFlags fb = mergeFeedback(builder.wildcardFb, builder.fb[pt]);
        if (sec.kind == SdpMediaKind::Video && equalsIgnoreCase(mapVal, "H264/90000")) {
            H264Offer h264;
            h264.payloadType = pt;
            h264.feedback = fb;
            if (const auto fmtpIt = builder.fmtp.find(pt); fmtpIt != builder.fmtp.end()) {
                parseH264Fmtp(fmtpIt->second, h264);
            }
            sec.h264.push_back(std::move(h264));
        } else if (sec.kind == SdpMediaKind::Audio && !sec.opus &&
                   equalsIgnoreCase(mapVal, "opus/48000/2")) {
            OpusOffer opus;
            opus.payloadType = pt;
            opus.feedback = fb;
            if (const auto fmtpIt = builder.fmtp.find(pt); fmtpIt != builder.fmtp.end()) {
                parseOpusFmtp(fmtpIt->second, opus);
            }
            sec.opus = opus;
        }
    }
}

bool parseCommonAttr(std::string_view attr, std::string& iceUfrag, std::string& icePwd,
                     std::optional<Fingerprint>& fingerprint, SdpSetup& setup) {
    if (attr.starts_with("ice-ufrag:")) {
        const std::string_view val = attr.substr(10);
        if (!validIceToken(val, 4, 256)) return false;
        iceUfrag.assign(val.data(), val.size());
        return true;
    }
    if (attr.starts_with("ice-pwd:")) {
        const std::string_view val = attr.substr(8);
        if (!validIceToken(val, 22, 256)) return false;
        icePwd.assign(val.data(), val.size());
        return true;
    }
    if (attr.starts_with("fingerprint:")) {
        std::string_view rest = attr.substr(12);
        const std::string_view algo = nextToken(rest);
        if (equalsIgnoreCase(algo, "sha-256")) {
            const std::optional<Fingerprint> fp = parseFingerprint(trimSpaces(rest));
            if (!fp) return false;
            fingerprint = *fp;
        }
        return true;
    }
    if (attr.starts_with("setup:")) {
        const std::string_view role = attr.substr(6);
        if (role == "actpass") {
            setup = SdpSetup::Actpass;
        } else if (role == "active") {
            setup = SdpSetup::Active;
        } else if (role == "passive") {
            setup = SdpSetup::Passive;
        }
        return true;
    }
    return true;
}

bool parseMediaLine(std::string_view value, RawMediaBuilder& builder) {
    std::string_view rest = value;
    const std::string_view kindStr = nextToken(rest);
    const std::string_view portStr = nextToken(rest);
    const std::string_view proto = nextToken(rest);
    if (!validSdpToken(kindStr) || !parseUint(portStr) || !validSdpToken(proto)) return false;

    builder.section.rawKind.assign(kindStr.data(), kindStr.size());
    builder.section.proto.assign(proto.data(), proto.size());
    if (kindStr == "video") {
        builder.section.kind = SdpMediaKind::Video;
    } else if (kindStr == "audio") {
        builder.section.kind = SdpMediaKind::Audio;
    } else if (kindStr == "application") {
        builder.section.kind = SdpMediaKind::Application;
    } else {
        builder.section.kind = SdpMediaKind::Other;
    }

    while (!rest.empty()) {
        const std::string_view fmt = nextToken(rest);
        if (fmt.empty()) break;
        if (!validSdpToken(fmt)) return false;
        if (builder.section.firstFmt.empty()) {
            builder.section.firstFmt.assign(fmt.data(), fmt.size());
        }
        if (builder.section.kind == SdpMediaKind::Video ||
            builder.section.kind == SdpMediaKind::Audio) {
            const std::optional<uint32_t> pt = parseUint(fmt);
            if (!pt || *pt > 127) return false;
            if (builder.payloadTypes.size() < MAX_PAYLOAD_TYPES) {
                builder.payloadTypes.push_back(static_cast<uint8_t>(*pt));
            }
        }
    }
    return !builder.section.firstFmt.empty();
}

void parseMediaAttribute(std::string_view attr, RawMediaBuilder& builder) {
    if (attr.starts_with("mid:")) {
        const std::string_view mid = attr.substr(4);
        if (validSdpToken(mid)) builder.section.mid.assign(mid.data(), mid.size());
    } else if (attr == "rtcp-mux") {
        builder.section.rtcpMux = true;
    } else if (attr == "rtcp-rsize") {
        builder.section.rtcpRsize = true;
    } else if (attr == "recvonly") {
        builder.section.direction = SdpDirection::RecvOnly;
    } else if (attr == "sendrecv") {
        builder.section.direction = SdpDirection::SendRecv;
    } else if (attr == "sendonly") {
        builder.section.direction = SdpDirection::SendOnly;
    } else if (attr == "inactive") {
        builder.section.direction = SdpDirection::Inactive;
    } else if (attr.starts_with("extmap:")) {
        parseExtmap(attr.substr(7), builder.section.extensions);
    } else if (attr.starts_with("ptime:")) {
        if (const auto v = parseUint(attr.substr(6)); v && *v >= 5 && *v <= 120) {
            builder.section.ptimeMs = *v;
        }
    } else if (attr.starts_with("maxptime:")) {
        if (const auto v = parseUint(attr.substr(9)); v && *v >= 5 && *v <= 120) {
            builder.section.maxPtimeMs = *v;
        }
    } else if (attr.starts_with("sctp-port:")) {
        if (const auto v = parseUint(attr.substr(10)); v && *v >= 1 && *v <= 65535) {
            builder.section.sctpPort = static_cast<uint16_t>(*v);
        }
    } else if (attr.starts_with("max-message-size:")) {
        if (const auto v = parseUint(attr.substr(17)); v && *v > 0) {
            builder.section.maxMessageSize = *v;
        }
    } else if (attr.starts_with("rtpmap:")) {
        std::string_view rest = attr.substr(7);
        const std::optional<uint32_t> pt = parseUint(nextToken(rest));
        const std::string_view codec = trimSpaces(rest);
        if (pt && *pt <= 127 && !codec.empty()) {
            builder.rtpmap[static_cast<uint8_t>(*pt)].assign(codec.data(), codec.size());
        }
    } else if (attr.starts_with("fmtp:")) {
        std::string_view rest = attr.substr(5);
        const std::optional<uint32_t> pt = parseUint(nextToken(rest));
        const std::string_view params = trimSpaces(rest);
        if (pt && *pt <= 127 && !params.empty()) {
            builder.fmtp[static_cast<uint8_t>(*pt)].assign(params.data(), params.size());
        }
    } else if (attr.starts_with("rtcp-fb:")) {
        std::string_view rest = attr.substr(8);
        const std::string_view ptStr = nextToken(rest);
        if (ptStr == "*") {
            applyRtcpFb(rest, builder.wildcardFb);
        } else if (const auto pt = parseUint(ptStr); pt && *pt <= 127) {
            applyRtcpFb(rest, builder.fb[static_cast<uint8_t>(*pt)]);
        }
    }
}

int scoreH264Profile(const H264Offer& fmt, uint8_t preferredProfileIdc) noexcept {
    if (fmt.packetizationMode != 1) return -1;
    if (fmt.profileIdc == preferredProfileIdc) return 100;
    // Prefer standard profiles in order: High, Main, Constrained Baseline, Baseline, other.
    if (fmt.profileIdc == 0x64) return 80;
    if (fmt.profileIdc == 0x4D) return 70;
    if (fmt.profileIdc == 0x42 && bits::anySet(fmt.profileIop, 0x40U)) return 60;
    if (fmt.profileIdc == 0x42) return 50;
    return fmt.profileIdc == 0 ? 40 : 10;
}

const H264Offer* pickH264(const MediaSectionOffer& video, uint8_t preferredProfileIdc) noexcept {
    const H264Offer* best = nullptr;
    int bestScore = -1;
    for (const H264Offer& fmt : video.h264) {
        const int score = scoreH264Profile(fmt, preferredProfileIdc);
        if (score > bestScore) {
            bestScore = score;
            best = &fmt;
        }
    }
    return best;
}

uint32_t pickOpusPtimeMs(const MediaSectionOffer& audio) noexcept {
    constexpr std::array<uint32_t, 4> VALID_PTIMES = {10, 20, 40, 60};
    uint32_t minMs = audio.opus ? audio.opus->minPtimeMs : 10U;
    uint32_t maxMs = audio.opus ? audio.opus->maxPtimeMs : 60U;
    if (audio.maxPtimeMs > 0) maxMs = std::min(maxMs, audio.maxPtimeMs);
    minMs = std::clamp(minMs, 10U, 60U);
    maxMs = std::clamp(maxMs, minMs, 60U);
    // RFC 7587 §6.1: default packet time is 20 ms when the offer names none.
    const uint32_t wanted = std::clamp(audio.ptimeMs > 0 ? audio.ptimeMs : 20U, minMs, maxMs);
    uint32_t chosen = 20;
    uint32_t bestDist = UINT32_MAX;
    for (const uint32_t candidate : VALID_PTIMES) {
        if (candidate < minMs || candidate > maxMs) continue;
        const uint32_t dist = candidate > wanted ? candidate - wanted : wanted - candidate;
        if (dist < bestDist) {
            bestDist = dist;
            chosen = candidate;
        }
    }
    return chosen;
}

bool directionAllowsSend(SdpDirection direction) noexcept {
    return direction == SdpDirection::RecvOnly || direction == SdpDirection::SendRecv;
}

bool canAcceptTransport(const MediaSectionOffer& section) noexcept {
    return section.rtcpMux && !section.iceUfrag.empty() && !section.icePwd.empty() &&
           section.fingerprint.has_value() &&
           (section.setup == SdpSetup::Actpass || section.setup == SdpSetup::Active) &&
           directionAllowsSend(section.direction);
}

bool canAcceptDataChannel(const MediaSectionOffer& section) noexcept {
    return section.kind == SdpMediaKind::Application && !section.iceUfrag.empty() &&
           !section.icePwd.empty() && section.fingerprint.has_value() &&
           (section.setup == SdpSetup::Actpass || section.setup == SdpSetup::Active) &&
           equalsIgnoreCase(section.proto, "UDP/DTLS/SCTP") &&
           equalsIgnoreCase(section.firstFmt, "webrtc-datachannel");
}

uint32_t hostCandidatePriority(size_t index) noexcept {
    const uint32_t localPref =
        index < MAX_LOCAL_PREF ? MAX_LOCAL_PREF - static_cast<uint32_t>(index) : 0U;
    return (HOST_TYPE_PREF << 24U) | (localPref << 8U) | (256U - COMPONENT_RTP);
}

void appendLine(std::string& out, std::string_view line) {
    out.append(line);
    out.append("\r\n");
}

void appendCandidates(std::string& out, const SdpAnswerConfig& config) {
    for (size_t i = 0; i < config.candidateIpv4s.size(); ++i) {
        const std::string ip = formatIPv4Nbo(config.candidateIpv4s[i]);
        appendLine(out, "a=candidate:" + std::to_string(i + 1) + " 1 udp " +
                            std::to_string(hostCandidatePriority(i)) + " " + ip + " " +
                            std::to_string(config.port) + " typ host");
    }
    appendLine(out, "a=end-of-candidates");
}

void appendExtensions(std::string& out, const RtpExtensionIds& ext, bool includePlayoutDelay) {
    if (ext.twcc != 0) {
        appendLine(out, "a=extmap:" + std::to_string(ext.twcc) + " " + std::string(EXT_URI_TWCC));
    }
    if (includePlayoutDelay && ext.playoutDelay != 0) {
        appendLine(out, "a=extmap:" + std::to_string(ext.playoutDelay) + " " +
                            std::string(EXT_URI_PLAYOUT_DELAY));
    }
    if (ext.mid != 0) {
        appendLine(out, "a=extmap:" + std::to_string(ext.mid) + " " + std::string(EXT_URI_MID));
    }
}

void appendRejectedSection(std::string& out, const MediaSectionOffer& section) {
    appendLine(out, "m=" + section.rawKind + " 0 " + section.proto + " " + section.firstFmt);
    appendLine(out, "c=IN IP4 0.0.0.0");
    if (!section.mid.empty()) appendLine(out, "a=mid:" + section.mid);
}

void appendTransportHeader(std::string& out, const MediaSectionOffer& section,
                           const SdpAnswerConfig& config, std::string_view connIp,
                           std::string_view fpText) {
    appendLine(out, "c=IN IP4 " + std::string(connIp));
    appendLine(out, "a=rtcp:" + std::to_string(config.port) + " IN IP4 " + std::string(connIp));
    appendLine(out, "a=ice-ufrag:" + config.localUfrag);
    appendLine(out, "a=ice-pwd:" + config.localPwd);
    appendLine(out, "a=ice-options:trickle");
    appendLine(out, "a=fingerprint:sha-256 " + std::string(fpText));
    appendLine(out, "a=setup:passive");
    if (!section.mid.empty()) appendLine(out, "a=mid:" + section.mid);
}

} // namespace

std::string formatFingerprint(const Fingerprint& digest) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(FINGERPRINT_BYTES * 3 - 1);
    for (size_t i = 0; i < FINGERPRINT_BYTES; ++i) {
        if (i != 0) out.push_back(':');
        out.push_back(HEX[bits::highNibble(digest[i])]);
        out.push_back(HEX[bits::lowNibble(digest[i])]);
    }
    return out;
}

std::optional<Fingerprint> parseFingerprint(std::string_view text) {
    if (text.size() != FINGERPRINT_BYTES * 3 - 1) return std::nullopt;
    Fingerprint out{};
    for (size_t i = 0; i < FINGERPRINT_BYTES; ++i) {
        if (i != 0 && text[i * 3 - 1] != ':') return std::nullopt;
        const std::optional<uint8_t> byte = parseHexByte(text.substr(i * 3, 2));
        if (!byte) return std::nullopt;
        out[i] = *byte;
    }
    return out;
}

std::optional<ParsedSdpOffer> parseOfferSdp(std::string_view sdp) {
    if (sdp.empty() || sdp.size() > MAX_SDP_BYTES) return std::nullopt;

    ParsedSdpOffer out;
    SessionDefaults defaults;
    std::vector<RawMediaBuilder> builders;
    bool sawVersion = false;

    size_t pos = 0;
    while (pos < sdp.size()) {
        size_t nl = sdp.find('\n', pos);
        const size_t lineEnd = nl == std::string_view::npos ? sdp.size() : nl;
        std::string_view line = sdp.substr(pos, lineEnd - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = nl == std::string_view::npos ? sdp.size() : nl + 1;
        if (line.empty()) continue;

        if (line.size() < 2 || line[1] != '=') return std::nullopt;
        const char type = line[0];
        const std::string_view val = line.substr(2);

        if (type == 'v') {
            if (val != "0") return std::nullopt;
            sawVersion = true;
            continue;
        }
        if (type == 'm') {
            if (builders.size() >= MAX_SECTIONS) return std::nullopt;
            RawMediaBuilder builder;
            if (!parseMediaLine(val, builder)) return std::nullopt;
            builders.push_back(std::move(builder));
            continue;
        }
        if (type != 'a') continue;

        if (builders.empty()) {
            if (val.starts_with("group:BUNDLE ")) {
                std::string_view rest = val.substr(13);
                while (!rest.empty()) {
                    const std::string_view mid = nextToken(rest);
                    if (!mid.empty() && validSdpToken(mid)) {
                        out.bundleMids.emplace_back(mid.data(), mid.size());
                    }
                }
            } else if (!parseCommonAttr(val, defaults.iceUfrag, defaults.icePwd,
                                        defaults.fingerprint, defaults.setup)) {
                return std::nullopt;
            }
        } else {
            RawMediaBuilder& current = builders.back();
            if (!parseCommonAttr(val, current.section.iceUfrag, current.section.icePwd,
                                 current.section.fingerprint, current.section.setup)) {
                return std::nullopt;
            }
            parseMediaAttribute(val, current);
        }
    }

    if (!sawVersion || builders.empty()) return std::nullopt;
    for (RawMediaBuilder& builder : builders) {
        finalizeMediaBuilder(builder, defaults);
        out.sections.push_back(std::move(builder.section));
    }
    return out;
}

std::optional<BuiltSdpAnswer> buildAnswerSdp(const ParsedSdpOffer& offer,
                                             const SdpAnswerConfig& config) {
    if (!validIceToken(config.localUfrag, 4, 256) || !validIceToken(config.localPwd, 22, 256) ||
        !validSdpToken(config.cname) || !validSdpToken(config.videoStreamId) ||
        config.videoSsrc == 0 || config.port == 0 || config.candidateIpv4s.empty()) {
        return std::nullopt;
    }
    // WRT-08 invariant: refuse to emit identical video/audio stream IDs unless A/V sync is
    // explicitly requested.
    if (config.wantAudio && !config.syncAudioVideo) {
        if (!validSdpToken(config.audioStreamId) || config.videoStreamId == config.audioStreamId) {
            return std::nullopt;
        }
    }

    int videoIdx = -1;
    const H264Offer* chosenH264 = nullptr;
    int audioIdx = -1;
    int appIdx = -1;
    for (size_t i = 0; i < offer.sections.size(); ++i) {
        const MediaSectionOffer& sec = offer.sections[i];
        if (sec.kind == SdpMediaKind::Video && videoIdx < 0 && canAcceptTransport(sec)) {
            if (const H264Offer* fmt = pickH264(sec, config.preferredProfileIdc)) {
                videoIdx = static_cast<int>(i);
                chosenH264 = fmt;
            }
        } else if (sec.kind == SdpMediaKind::Audio && audioIdx < 0 && config.wantAudio &&
                   config.audioSsrc != 0 && sec.opus && canAcceptTransport(sec)) {
            audioIdx = static_cast<int>(i);
        } else if (sec.kind == SdpMediaKind::Application && appIdx < 0 &&
                   config.enableDataChannel && canAcceptDataChannel(sec)) {
            appIdx = static_cast<int>(i);
        }
    }
    if (videoIdx < 0 || chosenH264 == nullptr) return std::nullopt;

    const MediaSectionOffer& videoSec = offer.sections[static_cast<size_t>(videoIdx)];
    if (!videoSec.fingerprint) return std::nullopt;
    BuiltSdpAnswer out;
    out.remoteUfrag = videoSec.iceUfrag;
    out.remotePwd = videoSec.icePwd;
    out.remoteFingerprint = *videoSec.fingerprint;
    out.videoMid = videoSec.mid;
    out.videoPayloadType = chosenH264->payloadType;
    out.videoFeedback = chosenH264->feedback;
    out.videoExtensions = videoSec.extensions;
    out.videoCname = config.syncAudioVideo ? config.cname : (config.cname + "-v");
    out.audioCname = config.syncAudioVideo ? config.cname : (config.cname + "-a");

    uint32_t audioMinPtimeMs = 10;
    if (audioIdx >= 0) {
        const MediaSectionOffer& audioSec = offer.sections[static_cast<size_t>(audioIdx)];
        if (audioSec.opus) {
            out.audioAccepted = true;
            out.audioMid = audioSec.mid;
            out.audioPayloadType = audioSec.opus->payloadType;
            out.audioPtimeMs = pickOpusPtimeMs(audioSec);
            out.audioInbandFec = audioSec.opus->useInbandFec;
            out.audioFeedback = audioSec.opus->feedback;
            out.audioExtensions = audioSec.extensions;
            audioMinPtimeMs = audioSec.opus->minPtimeMs;
        }
    }
    if (appIdx >= 0) {
        const MediaSectionOffer& appSec = offer.sections[static_cast<size_t>(appIdx)];
        out.dataChannelAccepted = true;
        out.appMid = appSec.mid;
        out.sctpPort = appSec.sctpPort != 0 ? appSec.sctpPort : 5000U;
        out.maxMessageSize =
            appSec.maxMessageSize != 0 ? std::min<uint32_t>(appSec.maxMessageSize, 65536U) : 65536U;
    }

    const std::string connIp = formatIPv4Nbo(config.candidateIpv4s.front());
    const std::string fpText = formatFingerprint(config.localFingerprint);

    std::string& sdp = out.sdp;
    appendLine(sdp, "v=0");
    appendLine(sdp, "o=- 1 2 IN IP4 " + connIp);
    appendLine(sdp, "s=-");
    appendLine(sdp, "t=0 0");
    appendLine(sdp, "a=ice-lite");
    if (!out.videoMid.empty()) {
        std::string bundle = "a=group:BUNDLE " + out.videoMid;
        if (out.audioAccepted && !out.audioMid.empty()) bundle += " " + out.audioMid;
        if (out.dataChannelAccepted && !out.appMid.empty()) bundle += " " + out.appMid;
        appendLine(sdp, bundle);
    }
    if (out.audioAccepted && config.audioStreamId != config.videoStreamId) {
        appendLine(sdp,
                   "a=msid-semantic: WMS " + config.videoStreamId + " " + config.audioStreamId);
    } else {
        appendLine(sdp, "a=msid-semantic: WMS " + config.videoStreamId);
    }

    bool wroteCandidates = false;
    for (size_t i = 0; i < offer.sections.size(); ++i) {
        const MediaSectionOffer& sec = offer.sections[i];
        const int idx = static_cast<int>(i);
        if (idx == videoIdx) {
            const std::string pt = std::to_string(out.videoPayloadType);
            appendLine(sdp, "m=video " + std::to_string(config.port) + " " + sec.proto + " " + pt);
            appendTransportHeader(sdp, sec, config, connIp, fpText);
            appendExtensions(sdp, out.videoExtensions, true);
            appendLine(sdp, "a=sendonly");
            appendLine(sdp, "a=rtcp-mux");
            if (sec.rtcpRsize) appendLine(sdp, "a=rtcp-rsize");
            appendLine(sdp, "a=rtpmap:" + pt + " H264/90000");
            std::string fmtp = "a=fmtp:" + pt + " ";
            if (chosenH264->levelAsymmetryAllowed) fmtp += "level-asymmetry-allowed=1;";
            fmtp += "packetization-mode=1";
            if (!chosenH264->profileLevelId.empty()) {
                fmtp += ";profile-level-id=" + chosenH264->profileLevelId;
            }
            appendLine(sdp, fmtp);
            if (out.videoFeedback.nack) appendLine(sdp, "a=rtcp-fb:" + pt + " nack");
            if (out.videoFeedback.pli) appendLine(sdp, "a=rtcp-fb:" + pt + " nack pli");
            if (out.videoFeedback.fir) appendLine(sdp, "a=rtcp-fb:" + pt + " ccm fir");
            if (out.videoFeedback.transportCc) appendLine(sdp, "a=rtcp-fb:" + pt + " transport-cc");
            appendLine(sdp, "a=msid:" + config.videoStreamId + " video");
            appendLine(sdp,
                       "a=ssrc:" + std::to_string(config.videoSsrc) + " cname:" + out.videoCname);
            appendLine(sdp, "a=ssrc:" + std::to_string(config.videoSsrc) +
                                " msid:" + config.videoStreamId + " video");
            if (!wroteCandidates) {
                appendCandidates(sdp, config);
                wroteCandidates = true;
            }
        } else if (idx == audioIdx) {
            const std::string pt = std::to_string(out.audioPayloadType);
            appendLine(sdp, "m=audio " + std::to_string(config.port) + " " + sec.proto + " " + pt);
            appendTransportHeader(sdp, sec, config, connIp, fpText);
            appendExtensions(sdp, out.audioExtensions, false);
            appendLine(sdp, "a=sendonly");
            appendLine(sdp, "a=rtcp-mux");
            if (sec.rtcpRsize) appendLine(sdp, "a=rtcp-rsize");
            appendLine(sdp, "a=rtpmap:" + pt + " opus/48000/2");
            std::string fmtp = "a=fmtp:" + pt + " minptime=" + std::to_string(audioMinPtimeMs) +
                               ";stereo=1;sprop-stereo=1";
            if (out.audioInbandFec) fmtp += ";useinbandfec=1";
            appendLine(sdp, fmtp);
            appendLine(sdp, "a=ptime:" + std::to_string(out.audioPtimeMs));
            if (out.audioFeedback.transportCc) appendLine(sdp, "a=rtcp-fb:" + pt + " transport-cc");
            const std::string& aStream =
                config.syncAudioVideo ? config.videoStreamId : config.audioStreamId;
            appendLine(sdp, "a=msid:" + aStream + " audio");
            appendLine(sdp,
                       "a=ssrc:" + std::to_string(config.audioSsrc) + " cname:" + out.audioCname);
            appendLine(sdp, "a=ssrc:" + std::to_string(config.audioSsrc) + " msid:" + aStream +
                                " audio");
            if (!wroteCandidates) {
                appendCandidates(sdp, config);
                wroteCandidates = true;
            }
        } else if (idx == appIdx) {
            appendLine(sdp, "m=application " + std::to_string(config.port) + " " + sec.proto + " " +
                                sec.firstFmt);
            appendTransportHeader(sdp, sec, config, connIp, fpText);
            appendLine(sdp, "a=sctp-port:" + std::to_string(out.sctpPort));
            appendLine(sdp, "a=max-message-size:" + std::to_string(out.maxMessageSize));
            if (!wroteCandidates) {
                appendCandidates(sdp, config);
                wroteCandidates = true;
            }
        } else {
            appendRejectedSection(sdp, sec);
        }
    }
    return out;
}

} // namespace satellite::cast
