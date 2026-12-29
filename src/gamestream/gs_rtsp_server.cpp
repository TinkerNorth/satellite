// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_rtsp_server.h"

#include "core/byte_order.h"
#include "net/openssl_handles.h"
#include "net/net_compat.h"

#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <limits>
#include <mutex>
#include <sstream>

namespace satellite::gamestream {
namespace {

constexpr size_t MAX_RTSP_HEADER_BYTES = 16384U;
constexpr size_t MAX_RTSP_CONTENT_BYTES = 65536U;

std::string stripHeaderCrlf(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) { return false; }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string_view trimView(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1U);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1U);
    }
    return s;
}

std::optional<uint32_t> parseU32(std::string_view s) noexcept {
    s = trimView(s);
    if (s.empty()) { return std::nullopt; }
    uint32_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) { return std::nullopt; }
    return v;
}

void buildRtspEncIv(uint32_t seq, char direction, std::array<uint8_t, 12>& iv) noexcept {
    iv.fill(0U);
    writeLE32(iv.data(), seq);
    iv[4] = static_cast<uint8_t>(direction);
    iv[5] = static_cast<uint8_t>('R');
    iv[6] = static_cast<uint8_t>('T');
    iv[7] = static_cast<uint8_t>('S');
    iv[8] = static_cast<uint8_t>('P');
}

bool sendAll(SOCKET sock, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const int n = ::send(sock, reinterpret_cast<const char*>(data + sent),
                             static_cast<int>(len - sent), 0);
        if (n <= 0) { return false; }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recvExact(SOCKET sock, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        const int n =
            ::recv(sock, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (n <= 0) { return false; }
        got += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

std::optional<std::string> ParsedRtspRequest::header(std::string_view name) const {
    for (const auto& [k, v] : headers) {
        if (iequals(k, name)) { return v; }
    }
    return std::nullopt;
}

// ── RtspEncCodec ─────────────────────────────────────────────────────────────
std::optional<std::vector<uint8_t>> RtspEncCodec::seal(const std::array<uint8_t, 16>& riKey,
                                                       uint32_t seq, char direction,
                                                       std::string_view plaintext) {
    net::OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) { return std::nullopt; }

    std::array<uint8_t, 12> iv{};
    buildRtspEncIv(seq, direction, iv);

    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()),
                            nullptr) != 1 ||
        EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, riKey.data(), iv.data()) != 1) {
        return std::nullopt;
    }

    std::vector<uint8_t> out(HEADER_BYTES + TAG_BYTES + plaintext.size());
    int ctLen = 0;
    if (!plaintext.empty() &&
        EVP_EncryptUpdate(ctx.get(), out.data() + HEADER_BYTES + TAG_BYTES, &ctLen,
                          reinterpret_cast<const uint8_t*>(plaintext.data()),
                          static_cast<int>(plaintext.size())) != 1) {
        return std::nullopt;
    }
    int finalLen = 0;
    if (EVP_EncryptFinal_ex(ctx.get(), out.data() + HEADER_BYTES + TAG_BYTES + ctLen, &finalLen) !=
        1) {
        return std::nullopt;
    }
    const auto totalCt = static_cast<size_t>(ctLen) + static_cast<size_t>(finalLen);
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(TAG_BYTES),
                            out.data() + HEADER_BYTES) != 1) {
        return std::nullopt;
    }

    writeBE32(out.data() + 0, ENCRYPTED_FLAG | (seq & 0x7FFFFFFFU));
    writeBE32(out.data() + 4, static_cast<uint32_t>(TAG_BYTES + totalCt));
    out.resize(HEADER_BYTES + TAG_BYTES + totalCt);
    return out;
}

std::optional<RtspEncCodec::OpenedMessage> RtspEncCodec::open(const std::array<uint8_t, 16>& riKey,
                                                              char direction,
                                                              std::span<const uint8_t> frame) {
    if (frame.size() < HEADER_BYTES + TAG_BYTES) { return std::nullopt; }
    const uint32_t typeAndSeq = readBE32(frame.data() + 0);
    if ((typeAndSeq & ENCRYPTED_FLAG) == 0U) { return std::nullopt; }
    const uint32_t seq = typeAndSeq & 0x7FFFFFFFU;
    const uint32_t payloadLen = readBE32(frame.data() + 4);
    if (payloadLen < TAG_BYTES || HEADER_BYTES + payloadLen > frame.size()) { return std::nullopt; }
    const size_t ctLen = payloadLen - TAG_BYTES;

    net::OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) { return std::nullopt; }

    std::array<uint8_t, 12> iv{};
    buildRtspEncIv(seq, direction, iv);
    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()),
                            nullptr) != 1 ||
        EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, riKey.data(), iv.data()) != 1) {
        return std::nullopt;
    }

    std::string plaintext(ctLen, '\0');
    int ptLen = 0;
    if (ctLen > 0U &&
        EVP_DecryptUpdate(ctx.get(), reinterpret_cast<uint8_t*>(plaintext.data()), &ptLen,
                          frame.data() + HEADER_BYTES + TAG_BYTES, static_cast<int>(ctLen)) != 1) {
        return std::nullopt;
    }
    std::array<uint8_t, TAG_BYTES> tag{};
    std::memcpy(tag.data(), frame.data() + HEADER_BYTES, TAG_BYTES);
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(TAG_BYTES),
                            tag.data()) != 1) {
        return std::nullopt;
    }
    int finalLen = 0;
    if (EVP_DecryptFinal_ex(ctx.get(), reinterpret_cast<uint8_t*>(plaintext.data()) + ptLen,
                            &finalLen) != 1) {
        return std::nullopt;
    }
    plaintext.resize(static_cast<size_t>(ptLen) + static_cast<size_t>(finalLen));
    return OpenedMessage{seq, std::move(plaintext)};
}

// ── RtspSessionHandler ───────────────────────────────────────────────────────
RtspSessionHandler::RtspSessionHandler(HostIdentity identity, IGameStreamMediaBridge* mediaBridge)
    : identity_(std::move(identity)), mediaBridge_(mediaBridge) {}

void RtspSessionHandler::resetSession(const LaunchRequest& launch, RtspSetupTokens tokens) {
    std::lock_guard<TrackedMutex> lock(mutex_);
    riKey_ = launch.riKey;
    tokens_ = std::move(tokens);
    txEncSeq_ = 0U;

    params_ = RtspSessionParams{};
    params_.clientViewportWd = launch.width;
    params_.clientViewportHt = launch.height;
    params_.maxFps = launch.fps;
    params_.clientRefreshRateX100 = launch.refreshRateX100;
    params_.dynamicRangeMode = launch.hdrMode ? 1U : 0U;
    params_.virtualDisplay = launch.virtualDisplay;
    params_.doubleRefresh = launch.doubleRefresh;
    params_.scaleFactor = launch.scaleFactor;

    const uint32_t channels = launch.surroundAudioInfo & 0xFFU;
    const uint32_t mask = (launch.surroundAudioInfo >> 16U) & 0xFFFFU;
    if (channels == 2U || channels == 6U || channels == 8U) {
        params_.audioNumChannels = channels;
        params_.audioChannelMask = mask != 0U ? mask : 0x0003U;
        params_.audioSurroundEnable = channels > 2U;
    }
}

void RtspSessionHandler::updateIdentity(HostIdentity identity) {
    std::lock_guard<TrackedMutex> lock(mutex_);
    identity_ = std::move(identity);
}

std::array<uint8_t, 16> RtspSessionHandler::activeRiKey() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return riKey_;
}

RtspSessionParams RtspSessionHandler::negotiatedParams() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return params_;
}

RtspSetupTokens RtspSessionHandler::setupTokens() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return tokens_;
}

std::optional<ParsedRtspRequest> RtspSessionHandler::parseRequest(std::string_view raw) {
    const size_t firstNl = raw.find('\n');
    const std::string_view firstLine =
        trimView(raw.substr(0, firstNl == std::string_view::npos ? raw.size() : firstNl));
    const size_t sp1 = firstLine.find(' ');
    if (sp1 == std::string_view::npos) { return std::nullopt; }
    const size_t sp2 = firstLine.find(' ', sp1 + 1U);
    if (sp2 == std::string_view::npos) { return std::nullopt; }
    const std::string_view version = trimView(firstLine.substr(sp2 + 1U));
    if (version.rfind("RTSP/", 0U) != 0U) { return std::nullopt; }

    ParsedRtspRequest req;
    req.method = std::string(firstLine.substr(0, sp1));
    req.target = std::string(firstLine.substr(sp1 + 1U, sp2 - sp1 - 1U));

    if (firstNl == std::string_view::npos) { return req; }

    size_t pos = firstNl + 1U;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string_view::npos) { nl = raw.size(); }
        const std::string_view line = trimView(raw.substr(pos, nl - pos));
        pos = nl + 1U;
        if (line.empty()) { break; }
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) { return std::nullopt; }
        const std::string_view key = trimView(line.substr(0, colon));
        if (key.empty()) { return std::nullopt; }
        const std::string_view val = trimView(line.substr(colon + 1U));
        if (iequals(key, "CSeq")) {
            const auto parsedCseq = parseU32(val);
            if (!parsedCseq ||
                *parsedCseq > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                return std::nullopt;
            }
            req.cseq = static_cast<int>(*parsedCseq);
        } else {
            req.headers.emplace_back(std::string(key), std::string(val));
        }
    }
    if (pos < raw.size()) { req.body = std::string(raw.substr(pos)); }
    return req;
}

bool RtspSessionHandler::parseAnnounceSdp(std::string_view sdp, RtspSessionParams& params) {
    bool sawAnyAttr = false;
    size_t pos = 0;
    while (pos < sdp.size()) {
        size_t nl = sdp.find('\n', pos);
        if (nl == std::string_view::npos) { nl = sdp.size(); }
        const std::string_view line = trimView(sdp.substr(pos, nl - pos));
        pos = nl + 1U;
        if (line.size() < 3U || line[0] != 'a' || line[1] != '=') { continue; }

        const std::string_view attr = line.substr(2U);
        const size_t colon = attr.find(':');
        if (colon == std::string_view::npos) { continue; }
        const std::string_view key = trimView(attr.substr(0, colon));
        const auto val = parseU32(attr.substr(colon + 1U));
        if (!val.has_value()) { continue; }
        sawAnyAttr = true;

        if (key == "x-nv-video[0].clientViewportWd") {
            params.clientViewportWd = *val;
        } else if (key == "x-nv-video[0].clientViewportHt") {
            params.clientViewportHt = *val;
        } else if (key == "x-nv-video[0].maxFPS") {
            params.maxFps = *val;
        } else if (key == "x-nv-video[0].clientRefreshRateX100") {
            params.clientRefreshRateX100 = *val;
        } else if (key == "x-nv-video[0].packetSize") {
            params.packetSize = std::clamp<uint32_t>(*val, 512U, 1440U);
        } else if (key == "x-nv-video[0].encoderCscMode") {
            params.encoderCscMode = *val;
        } else if (key == "x-nv-video[0].dynamicRangeMode") {
            params.dynamicRangeMode = *val;
        } else if (key == "x-nv-video[0].maxNumReferenceFrames") {
            params.maxNumReferenceFrames = *val;
        } else if (key == "x-nv-video[0].videoEncoderSlicesPerFrame") {
            params.videoEncoderSlicesPerFrame = *val;
        } else if (key == "x-nv-video[0].refPicInvalidation") {
            params.refPicInvalidation = *val != 0U;
        } else if (key == "x-nv-video[0].chromaSamplingType" ||
                   key == "x-ss-video[0].chromaSamplingType") {
            params.chromaSamplingType = *val;
        } else if (key == "x-ss-video[0].intraRefresh") {
            params.intraRefresh = *val != 0U;
        } else if (key == "x-ss-video[0].virtualDisplay" || key == "x-apollo.virtualDisplay") {
            params.virtualDisplay = *val != 0U;
        } else if (key == "x-ss-video[0].doubleRefresh" || key == "x-apollo.doubleRefresh") {
            params.doubleRefresh = *val != 0U;
        } else if (key == "x-ss-video[0].scaleFactor" || key == "x-apollo.scaleFactor") {
            params.scaleFactor = *val;
        } else if (key == "x-nv-vqos[0].bitStreamFormat") {
            if (*val == 0U) {
                params.bitStreamFormat = BitStreamFormat::H264;
            } else if (*val == 1U) {
                params.bitStreamFormat = BitStreamFormat::Hevc;
            } else if (*val == 2U) {
                params.bitStreamFormat = BitStreamFormat::Av1;
            } else if (*val == 100U) {
                params.bitStreamFormat = BitStreamFormat::PyroWave;
            }
        } else if (key == "x-nv-vqos[0].bw.minimumBitrateKbps") {
            params.minBitrateKbps = *val;
        } else if (key == "x-nv-vqos[0].bw.maximumBitrateKbps") {
            params.maxBitrateKbps = *val;
        } else if (key == "x-ml-video.configuredBitrateKbps") {
            params.configuredBitrateKbps = *val;
        } else if (key == "x-nv-vqos[0].fec.enable") {
            params.fecEnable = *val != 0U;
        } else if (key == "x-nv-vqos[0].fec.minRequiredFecPackets") {
            params.minRequiredFecPackets = *val;
        } else if (key == "x-nv-vqos[0].fec.repairPercent") {
            params.fecRepairPercent = std::clamp<uint32_t>(*val, 1U, 75U);
        } else if (key == "x-ss-general.encryptionEnabled") {
            params.encryptionEnabled = *val;
        } else if (key == "x-ml-general.featureFlags" || key == "x-ss-general.featureFlags") {
            params.featureFlags = *val;
        } else if (key == "x-nv-audio.surround.numChannels") {
            params.audioNumChannels = *val;
        } else if (key == "x-nv-audio.surround.channelMask") {
            params.audioChannelMask = *val;
        } else if (key == "x-nv-audio.surround.enable") {
            params.audioSurroundEnable = *val != 0U;
        } else if (key == "x-nv-audio.surround.AudioQuality") {
            params.audioQuality = *val;
        } else if (key == "x-nv-aqos.packetDuration") {
            params.audioPacketDurationMs = *val;
        }
    }

    // Detect Apollo double-refresh when advertised clientRefreshRateX100 == 2 * maxFPS * 100.
    if (params.maxFps > 0U && params.clientRefreshRateX100 >= (params.maxFps * 200U)) {
        params.doubleRefresh = true;
    }
    return sawAnyAttr;
}

std::string
RtspSessionHandler::buildResponse(int code, std::string_view reason, int cseq,
                                  const std::vector<std::pair<std::string, std::string>>& headers,
                                  std::string_view body) {
    std::ostringstream os;
    os << "RTSP/1.0 " << code << " " << stripHeaderCrlf(reason) << "\r\n";
    os << "CSeq: " << cseq << "\r\n";
    for (const auto& [k, v] : headers) {
        os << stripHeaderCrlf(k) << ": " << stripHeaderCrlf(v) << "\r\n";
    }
    if (!body.empty()) { os << "Content-length: " << body.size() << "\r\n"; }
    os << "\r\n";
    if (!body.empty()) { os << body; }
    return os.str();
}

std::string RtspSessionHandler::handleDescribe(const ParsedRtspRequest& req) const {
    std::ostringstream sdp;
    sdp << "v=0\r\n"
        << "s=Satellite GameStream Host\r\n";
    if ((identity_.codecModeSupport & SCM_HEVC) != 0U) {
        sdp << "sprop-parameter-sets=AAAAAU\r\n"
            << "a=fmtp:97 profile-level-id=1;codec=H265\r\n";
    }
    if ((identity_.codecModeSupport & SCM_AV1_MAIN8) != 0U) { sdp << "a=fmtp:98 codec=AV1\r\n"; }
    if ((identity_.codecModeSupport & (SCM_PYROWAVE_8 | SCM_PYROWAVE_10)) != 0U) {
        sdp << "a=fmtp:99 codec=PYROWAVE\r\n";
    }
    const uint32_t featureFlags = LI_FF_PEN_TOUCH_EVENTS | LI_FF_CONTROLLER_TOUCH_EVENTS;
    const uint32_t encSupported = SS_ENC_CONTROL_V2 | SS_ENC_VIDEO | SS_ENC_AUDIO;
    const uint32_t encRequested = SS_ENC_CONTROL_V2;
    sdp << "a=x-ss-general.featureFlags:" << featureFlags << "\r\n"
        << "a=x-ml-general.encryptionSupported:" << encSupported << "\r\n"
        << "a=x-ml-general.encryptionRequested:" << encRequested << "\r\n"
        << "a=x-ss-general.encryptionSupported:" << encSupported << "\r\n"
        << "a=x-ss-general.encryptionRequested:" << encRequested << "\r\n"
        << "a=x-nv-video[0].refPicInvalidation:1\r\n";
    return buildResponse(200, "OK", req.cseq, {{"Content-type", "application/sdp"}}, sdp.str());
}

std::string RtspSessionHandler::handleSetup(const ParsedRtspRequest& req) const {
    uint16_t port = 0U;
    std::vector<std::pair<std::string, std::string>> headers;
    headers.emplace_back("Session", tokens_.sessionId);

    if (req.target.find("audio") != std::string::npos) {
        port = identity_.audioPort;
        headers.emplace_back("X-SS-Ping-Payload", tokens_.audioPingPayload);
    } else if (req.target.find("video") != std::string::npos) {
        port = identity_.videoPort;
        headers.emplace_back("X-SS-Ping-Payload", tokens_.videoPingPayload);
    } else if (req.target.find("control") != std::string::npos) {
        port = identity_.controlPort;
        headers.emplace_back("X-SS-Connect-Data", std::to_string(tokens_.controlConnectData));
    } else {
        return buildResponse(404, "Not Found", req.cseq, {});
    }

    headers.emplace_back("Transport", "unicast;server_port=" + std::to_string(port));
    return buildResponse(200, "OK", req.cseq, headers);
}

std::string RtspSessionHandler::handleAnnounce(const ParsedRtspRequest& req) {
    RtspSessionParams next;
    std::string sessionId;
    {
        std::lock_guard<TrackedMutex> lock(mutex_);
        next = params_;
        if (!parseAnnounceSdp(req.body, next)) {
            return buildResponse(400, "Bad Request", req.cseq, {});
        }
        params_ = next;
        sessionId = tokens_.sessionId;
    }
    // Invoke media bridge completely outside mutex_ to prevent AB-BA lock inversion.
    if (mediaBridge_ != nullptr && !mediaBridge_->applyStreamParams(next)) {
        return buildResponse(500, "Internal Server Error", req.cseq, {});
    }
    return buildResponse(200, "OK", req.cseq, {{"Session", sessionId}});
}

std::string RtspSessionHandler::handlePlay(const ParsedRtspRequest& req) {
    RtspSessionParams paramsCopy;
    RtspSetupTokens tokensCopy;
    StreamReadyCallback readyCb;
    {
        std::lock_guard<TrackedMutex> lock(mutex_);
        paramsCopy = params_;
        tokensCopy = tokens_;
        readyCb = onStreamReady_;
    }
    // Invoke onStreamReady_ completely outside mutex_ to prevent AB-BA lock inversion.
    if (readyCb) { readyCb(paramsCopy, tokensCopy); }
    return buildResponse(200, "OK", req.cseq, {{"Session", tokensCopy.sessionId}});
}

std::string RtspSessionHandler::handleRequest(std::string_view rawRequest) {
    const auto parsed = parseRequest(rawRequest);
    if (!parsed) { return buildResponse(400, "Bad Request", 0, {}); }
    if (const auto cl = parsed->header("Content-length")) {
        const auto len = parseU32(*cl);
        if (!len) { return buildResponse(400, "Bad Request", parsed->cseq, {}); }
        if (*len > MAX_RTSP_CONTENT_BYTES) {
            return buildResponse(413, "Request Entity Too Large", parsed->cseq, {});
        }
    }

    if (parsed->method == "ANNOUNCE") { return handleAnnounce(*parsed); }
    if (parsed->method == "PLAY") { return handlePlay(*parsed); }

    std::lock_guard<TrackedMutex> lock(mutex_);
    if (parsed->method == "OPTIONS") {
        return buildResponse(200, "OK", parsed->cseq,
                             {{"Public", "OPTIONS, DESCRIBE, SETUP, ANNOUNCE, PLAY"}});
    }
    if (parsed->method == "DESCRIBE") { return handleDescribe(*parsed); }
    if (parsed->method == "SETUP") { return handleSetup(*parsed); }
    return buildResponse(405, "Method Not Allowed", parsed->cseq, {});
}

std::optional<std::vector<uint8_t>>
RtspSessionHandler::handleEncryptedFrame(std::span<const uint8_t> frame) {
    std::array<uint8_t, 16> key{};
    uint32_t replySeq = 0;
    {
        std::lock_guard<TrackedMutex> lock(mutex_);
        key = riKey_;
    }
    const auto opened = RtspEncCodec::open(key, 'C', frame);
    if (!opened) { return std::nullopt; }
    const std::string replyPlain = handleRequest(opened->plaintext);
    {
        std::lock_guard<TrackedMutex> lock(mutex_);
        replySeq = ++txEncSeq_;
    }
    return RtspEncCodec::seal(key, replySeq, 'H', replyPlain);
}

// ── Live GameStreamRtspServer ────────────────────────────────────────────────
GameStreamRtspServer::GameStreamRtspServer(RtspSessionHandler& handler) : handler_(handler) {}

GameStreamRtspServer::~GameStreamRtspServer() { stop(); }

bool GameStreamRtspServer::start(const std::string& bindHost, uint16_t port) {
    stop();
    netInit();
    SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) { return false; }

    const int yes = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bindHost.empty() || bindHost == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, bindHost.c_str(), &addr.sin_addr) != 1) {
        closesocket(sock);
        return false;
    }

    if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(sock, 16) != 0) {
        closesocket(sock);
        return false;
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0) {
        closesocket(sock);
        return false;
    }

    netSetRecvTimeoutMs(sock, 100U);
    listenSock_.store(static_cast<intptr_t>(sock), std::memory_order_release);
    boundPort_.store(ntohs(bound.sin_port), std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    acceptThread_ = std::thread([this] { acceptLoop(); });
    return true;
}

void GameStreamRtspServer::stop() {
    stopRequested_.store(true, std::memory_order_release);
    const auto fd = listenSock_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) { closesocket(static_cast<SOCKET>(fd)); }
    if (acceptThread_.joinable()) { acceptThread_.join(); }
    running_.store(false, std::memory_order_release);
    boundPort_.store(0U, std::memory_order_release);
}

void GameStreamRtspServer::acceptLoop() {
    while (!stopRequested_.load(std::memory_order_acquire)) {
        const auto fd = listenSock_.load(std::memory_order_acquire);
        if (fd < 0) { break; }
        sockaddr_in peer{};
        socklen_t peerLen = sizeof(peer);
        const SOCKET client =
            ::accept(static_cast<SOCKET>(fd), reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client == INVALID_SOCKET) { continue; }
        serveClient(static_cast<intptr_t>(client));
    }
}

void GameStreamRtspServer::serveClient(intptr_t clientSock) {
    const auto sock = static_cast<SOCKET>(clientSock);
    netSetRecvTimeoutMs(sock, 2000U);

    // Peek first byte to distinguish encrypted `rtspenc://` (0x80) from plaintext `rtsp://`.
    uint8_t firstByte = 0U;
    const int peeked = ::recv(sock, reinterpret_cast<char*>(&firstByte), 1, MSG_PEEK);
    if (peeked != 1) {
        closesocket(sock);
        return;
    }

    if ((firstByte & 0x80U) != 0U) {
        std::array<uint8_t, RtspEncCodec::HEADER_BYTES> hdr{};
        if (!recvExact(sock, hdr.data(), hdr.size())) {
            closesocket(sock);
            return;
        }
        const uint32_t payloadLen = readBE32(hdr.data() + 4);
        if (payloadLen < RtspEncCodec::TAG_BYTES || payloadLen > 65536U) {
            closesocket(sock);
            return;
        }
        std::vector<uint8_t> frame(RtspEncCodec::HEADER_BYTES + payloadLen);
        std::memcpy(frame.data(), hdr.data(), hdr.size());
        if (!recvExact(sock, frame.data() + hdr.size(), payloadLen)) {
            closesocket(sock);
            return;
        }
        const auto reply = handler_.handleEncryptedFrame(frame);
        if (reply && !reply->empty()) { sendAll(sock, reply->data(), reply->size()); }
        closesocket(sock);
        return;
    }

    // Plaintext RTSP/1.0: read header + optional Content-length body.
    std::string buf;
    buf.reserve(2048U);
    std::array<char, 1024> tmp{};
    size_t headerEnd = std::string::npos;
    size_t contentLen = 0U;

    while (buf.size() < MAX_RTSP_HEADER_BYTES + MAX_RTSP_CONTENT_BYTES) {
        const int n = ::recv(sock, tmp.data(), static_cast<int>(tmp.size()), 0);
        if (n <= 0) { break; }
        buf.append(tmp.data(), static_cast<size_t>(n));
        if (headerEnd == std::string::npos) {
            if (const size_t crlf = buf.find("\r\n\r\n"); crlf != std::string::npos) {
                headerEnd = crlf + 4U;
            } else if (const size_t lf = buf.find("\n\n"); lf != std::string::npos) {
                headerEnd = lf + 2U;
            }
            if (headerEnd != std::string::npos) {
                const auto parsed =
                    RtspSessionHandler::parseRequest(std::string_view(buf.data(), headerEnd));
                if (!parsed) {
                    const std::string reply =
                        RtspSessionHandler::buildResponse(400, "Bad Request", 0, {});
                    sendAll(sock, reinterpret_cast<const uint8_t*>(reply.data()), reply.size());
                    closesocket(sock);
                    return;
                }
                if (const auto cl = parsed->header("Content-length")) {
                    const auto len = parseU32(*cl);
                    if (!len) {
                        const std::string reply =
                            RtspSessionHandler::buildResponse(400, "Bad Request", parsed->cseq, {});
                        sendAll(sock, reinterpret_cast<const uint8_t*>(reply.data()), reply.size());
                        closesocket(sock);
                        return;
                    }
                    if (*len > MAX_RTSP_CONTENT_BYTES) {
                        const std::string reply = RtspSessionHandler::buildResponse(
                            413, "Request Entity Too Large", parsed->cseq, {});
                        sendAll(sock, reinterpret_cast<const uint8_t*>(reply.data()), reply.size());
                        closesocket(sock);
                        return;
                    }
                    contentLen = *len;
                }
            } else if (buf.size() >= MAX_RTSP_HEADER_BYTES) {
                const std::string reply =
                    RtspSessionHandler::buildResponse(413, "Request Entity Too Large", 0, {});
                sendAll(sock, reinterpret_cast<const uint8_t*>(reply.data()), reply.size());
                closesocket(sock);
                return;
            }
        }
        if (headerEnd != std::string::npos && buf.size() >= headerEnd + contentLen) { break; }
    }

    if (!buf.empty()) {
        const std::string reply = handler_.handleRequest(buf);
        sendAll(sock, reinterpret_cast<const uint8_t*>(reply.data()), reply.size());
    }
    closesocket(sock);
}

} // namespace satellite::gamestream
