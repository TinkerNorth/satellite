// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif

#include "gamestream/gs_http_server.h"

#include "core/screen/steam_vdf.h"
#include "net/openssl_handles.h"

#include <httplib.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <mutex>
#include <span>
#include <sstream>

namespace satellite::gamestream {
namespace {

std::optional<uint32_t> parseU32(std::string_view s) {
    if (s.empty()) { return std::nullopt; }
    uint32_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) { return std::nullopt; }
    return v;
}

bool parseBoolFlag(std::string_view s, bool defaultValue = false) {
    if (s.empty()) { return defaultValue; }
    return s == "1" || s == "true" || s == "TRUE" || s == "yes";
}

// Parses "WxHxFPS" (e.g. "2560x1440x120") into width, height, fps.
void parseModeString(std::string_view mode, uint32_t& width, uint32_t& height, uint32_t& fps) {
    const size_t x1 = mode.find('x');
    if (x1 == std::string_view::npos) { return; }
    const size_t x2 = mode.find('x', x1 + 1U);
    if (x2 == std::string_view::npos) { return; }
    const auto w = parseU32(mode.substr(0, x1));
    const auto h = parseU32(mode.substr(x1 + 1U, x2 - x1 - 1U));
    const auto f = parseU32(mode.substr(x2 + 1U));
    if (w && h && f && *w >= 320U && *h >= 240U && *f >= 10U) {
        width = *w;
        height = *h;
        fps = *f;
    }
}

GsHttpResponse xmlError(int statusCode, std::string_view message, uint32_t retryAfterSec = 0U) {
    GsHttpResponse resp;
    resp.statusCode = statusCode;
    resp.contentType = "application/xml";
    std::ostringstream os;
    os << R"(<?xml version="1.0" encoding="utf-8"?>)"
       << R"(<root status_code=")" << statusCode << R"(" status_message=")"
       << GameStreamHttpRouter::xmlEscape(message) << R"(">)"
       << "<paired>0</paired>";
    if (retryAfterSec > 0U) {
        os << "<retryAfterSec>" << retryAfterSec << "</retryAfterSec>";
        resp.headers["Retry-After"] = std::to_string(retryAfterSec);
    }
    os << "</root>";
    resp.body = os.str();
    return resp;
}

GsHttpResponse formatPairReplyXml(const PairReply& reply) {
    if (reply.status == PairStatus::LockedOut || reply.status == PairStatus::PinBurned) {
        return xmlError(429,
                        reply.status == PairStatus::PinBurned ? "PIN burned after invalid attempt"
                                                              : "Too many pairing attempts",
                        reply.retryAfterSec);
    }
    if (reply.status == PairStatus::WindowClosed) {
        return xmlError(403, "Pairing window is not open");
    }
    if (reply.status != PairStatus::Ok) { return xmlError(400, "Invalid pairing request"); }

    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = "application/xml";
    std::ostringstream os;
    os << R"(<?xml version="1.0" encoding="utf-8"?>)"
       << R"(<root status_code="200">)"
       << "<paired>" << (reply.paired ? 1 : 0) << "</paired>";
    if (!reply.fieldName.empty()) {
        os << "<" << reply.fieldName << ">" << GameStreamHttpRouter::xmlEscape(reply.fieldValue)
           << "</" << reply.fieldName << ">";
    }
    if (reply.permissions != 0U) { os << "<Permission>" << reply.permissions << "</Permission>"; }
    os << "</root>";
    resp.body = os.str();
    return resp;
}

GsHttpRequest fromHttplibRequest(const httplib::Request& req) {
    GsHttpRequest out;
    out.path = req.path;
    out.remoteIp = req.remote_addr;
    for (const auto& [k, v] : req.params) { out.query[k] = v; }
    return out;
}

void writeHttplibResponse(const GsHttpResponse& src, httplib::Response& dst) {
    dst.status = src.statusCode;
    for (const auto& [k, v] : src.headers) { dst.set_header(k, v); }
    dst.set_content(src.body, src.contentType);
}

std::string extractPeerFingerprintHex(const httplib::Request& req) {
    if (req.ssl == nullptr) { return {}; }
    auto* ssl = static_cast<SSL*>(const_cast<void*>(req.ssl));
    net::X509Handle peer(SSL_get1_peer_certificate(ssl));
    if (!peer) { return {}; }
    std::array<uint8_t, 32> digest{};
    unsigned int len = 0;
    if (X509_digest(peer.get(), EVP_sha256(), digest.data(), &len) != 1 || len != 32U) {
        return {};
    }
    return toHexLower(digest);
}

int allowSelfSignedPeerVerify(int /*preverifyOk*/, X509_STORE_CTX* /*ctx*/) {
    // Moonlight/Sunshine clients present self-signed certificates with no CA.
    // TLS verifies private-key possession in CertificateVerify; route handlers
    // enforce strict SHA-256 fingerprint pinning against GameStreamTrustStore.
    return 1;
}

} // namespace

std::string GameStreamHttpRouter::xmlEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20U && c != '\t' && c != '\n' && c != '\r') continue;
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&apos;";
            break;
        default:
            out.push_back(c);
            break;
        }
    }
    return out;
}

GameStreamHttpRouter::GameStreamHttpRouter(HostIdentity identity, GameStreamTrustStore& trustStore,
                                           GameStreamPairing& pairing,
                                           IGameStreamAppCatalog* catalog,
                                           IGameStreamMediaBridge* mediaBridge)
    : identity_(std::move(identity)), trustStore_(trustStore), pairing_(pairing), catalog_(catalog),
      mediaBridge_(mediaBridge) {}

void GameStreamHttpRouter::updateIdentity(HostIdentity identity) {
    std::lock_guard<TrackedMutex> lock(identityMutex_);
    identity_ = std::move(identity);
}

GsHttpResponse GameStreamHttpRouter::buildServerInfoXml(bool paired, uint32_t permissions) const {
    HostIdentity id;
    {
        std::lock_guard<TrackedMutex> lock(identityMutex_);
        id = identity_;
    }

    const uint32_t currentGame = mediaBridge_ != nullptr ? mediaBridge_->currentAppId() : 0U;
    const char* stateStr = currentGame != 0U ? "APOLLO_SERVER_BUSY" : "APOLLO_SERVER_FREE";

    std::ostringstream os;
    os << R"(<?xml version="1.0" encoding="utf-8"?>)"
       << R"(<root status_code="200">)"
       << "<hostname>" << xmlEscape(id.hostName) << "</hostname>"
       << "<appversion>" << APP_VERSION << "</appversion>"
       << "<GfeVersion>" << GFE_VERSION << "</GfeVersion>"
       << "<uniqueid>" << xmlEscape(id.uniqueId) << "</uniqueid>"
       << "<HttpsPort>" << id.httpsPort << "</HttpsPort>"
       << "<ExternalPort>" << id.httpPort << "</ExternalPort>"
       << "<MaxLumaPixelsHEVC>" << id.maxLumaPixelsHevc << "</MaxLumaPixelsHEVC>"
       << "<mac>" << xmlEscape(id.macAddress) << "</mac>"
       << "<LocalIP>" << xmlEscape(id.localIp) << "</LocalIP>"
       << "<ServerCodecModeSupport>" << id.codecModeSupport << "</ServerCodecModeSupport>"
       << "<PairStatus>" << (paired ? 1 : 0) << "</PairStatus>"
       << "<currentgame>" << currentGame << "</currentgame>"
       << "<state>" << stateStr << "</state>"
       << "<HdrSupport>" << (id.hdrSupported ? 1 : 0) << "</HdrSupport>"
       << "<VirtualDisplaySupport>" << (id.virtualDisplaySupported ? 1 : 0)
       << "</VirtualDisplaySupport>"
       << "<DoubleRefreshSupport>" << (id.doubleRefreshSupported ? 1 : 0)
       << "</DoubleRefreshSupport>"
       << "<OtpPair>" << (id.otpPairSupported ? 1 : 0) << "</OtpPair>"
       << "<PermissionSupport>1</PermissionSupport>"
       << "<MaxControllers>" << id.maxControllerSlots << "</MaxControllers>";
    if (paired) { os << "<Permission>" << permissions << "</Permission>"; }

    os << "<SupportedDisplayMode>";
    for (const auto& m : id.displayModes) {
        os << "<DisplayMode>"
           << "<Width>" << m.width << "</Width>"
           << "<Height>" << m.height << "</Height>"
           << "<RefreshRate>" << m.refreshRate << "</RefreshRate>"
           << "</DisplayMode>";
    }
    os << "</SupportedDisplayMode></root>";

    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = "application/xml";
    resp.body = os.str();
    return resp;
}

GsHttpResponse GameStreamHttpRouter::handlePairHttp(const GsHttpRequest& req) {
    const std::string uniqueId = req.param("uniqueid");
    const std::string phrase = req.param("phrase");

    if (phrase == "otppair") {
        const auto reply = pairing_.handleApolloOtpPair(
            req.remoteIp, uniqueId, req.param("clientName"), req.param("salt"),
            req.param("clientcert"), req.param("otpproof"), req.param("clientsig"));
        return formatPairReplyXml(reply);
    }
    if (phrase == "getservercert") {
        const auto reply =
            pairing_.handleGetServerCert(req.remoteIp, uniqueId, req.param("clientName"),
                                         req.param("salt"), req.param("clientcert"));
        return formatPairReplyXml(reply);
    }
    if (const std::string challenge = req.param("clientchallenge"); !challenge.empty()) {
        return formatPairReplyXml(
            pairing_.handleClientChallenge(req.remoteIp, uniqueId, challenge));
    }
    if (const std::string resp = req.param("serverchallengeresp"); !resp.empty()) {
        return formatPairReplyXml(pairing_.handleServerChallengeResp(req.remoteIp, uniqueId, resp));
    }
    if (const std::string secret = req.param("clientpairingsecret"); !secret.empty()) {
        return formatPairReplyXml(
            pairing_.handleClientPairingSecret(req.remoteIp, uniqueId, secret));
    }
    return xmlError(400, "Unsupported /pair parameters");
}

GsHttpResponse GameStreamHttpRouter::handlePairHttps(const GsHttpRequest& req,
                                                     std::string_view peerCertFingerprintHex) {
    if (req.param("phrase") != "pairchallenge") {
        return xmlError(400, "Expected phrase=pairchallenge on HTTPS");
    }
    const auto reply =
        pairing_.handlePairChallengeMtls(peerCertFingerprintHex, req.param("uniqueid"));
    return formatPairReplyXml(reply);
}

GsHttpResponse GameStreamHttpRouter::handleHttp(const GsHttpRequest& req) {
    if (req.path == "/serverinfo") {
        // Security law: plaintext HTTP ALWAYS reports PairStatus=0.
        return buildServerInfoXml(false, 0U);
    }
    if (req.path == "/pair") { return handlePairHttp(req); }
    if (req.path == "/unpair") { return xmlError(401, "HTTPS client authentication required"); }
    return xmlError(404, "Not found");
}

GsHttpResponse GameStreamHttpRouter::handleUnpairHttps(const GsHttpRequest& req,
                                                       const PairedClient& caller) {
    const std::string targetUuid = req.param("uniqueid");
    const std::string uuidToRemove = targetUuid.empty() ? caller.uuid : targetUuid;
    if (uuidToRemove != caller.uuid && !hasPermission(caller.permissions, PERM_SERVER_COMMANDS)) {
        return xmlError(403, "Permission denied");
    }
    const bool removed = trustStore_.removeClient(uuidToRemove);
    if (onUnpair_) { onUnpair_(uuidToRemove); }
    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = "application/xml";
    resp.body = std::string(R"(<?xml version="1.0" encoding="utf-8"?><root status_code="200">)") +
                "<unpaired>" + (removed ? "1" : "0") + "</unpaired></root>";
    return resp;
}

GsHttpResponse GameStreamHttpRouter::handleAppList(const PairedClient& caller) {
    if (!hasPermission(caller.permissions, PERM_LIST_APPS)) {
        return xmlError(403, "Permission denied: list apps");
    }
    std::ostringstream os;
    os << R"(<?xml version="1.0" encoding="utf-8"?>)"
       << R"(<root status_code="200">)";
    if (catalog_ != nullptr) {
        for (const auto& app : catalog_->listApps()) {
            os << "<App>"
               << "<IsHdrSupported>" << (app.hdrSupported ? 1 : 0) << "</IsHdrSupported>"
               << "<AppTitle>" << xmlEscape(app.title) << "</AppTitle>"
               << "<ID>" << app.id << "</ID>"
               << "<VirtualDisplay>" << (app.virtualDisplayDefault ? 1 : 0) << "</VirtualDisplay>"
               << "</App>";
        }
    }
    os << "</root>";
    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = "application/xml";
    resp.body = os.str();
    return resp;
}

GsHttpResponse GameStreamHttpRouter::handleAppAsset(const GsHttpRequest& req,
                                                    const PairedClient& caller) {
    if (!hasPermission(caller.permissions, PERM_LIST_APPS)) {
        return xmlError(403, "Permission denied: app asset");
    }
    const auto appId = parseU32(req.param("appid"));
    if (!appId || catalog_ == nullptr) { return xmlError(404, "App asset not found"); }
    const auto bytes = catalog_->getAppAssetPng(*appId);
    if (bytes.empty()) { return xmlError(404, "App asset not found"); }

    const std::string_view contentType =
        screen::sniffImageContentType(std::span<const uint8_t>(bytes.data(), bytes.size()));
    if (contentType.empty()) { return xmlError(404, "App asset not found"); }

    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = std::string(contentType);
    resp.headers["X-Content-Type-Options"] = "nosniff";
    resp.body.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return resp;
}

GsHttpResponse GameStreamHttpRouter::handleLaunchOrResume(const GsHttpRequest& req,
                                                          const PairedClient& caller,
                                                          bool isResume) {
    const uint32_t neededPerm = isResume ? PERM_VIEW_STREAMS : PERM_LAUNCH_APPS;
    if (!hasPermission(caller.permissions, neededPerm)) {
        return xmlError(403, isResume ? "Permission denied: view streams"
                                      : "Permission denied: launch apps");
    }

    auto riKeyBytes = fromHex(req.param("rikey"));
    if (!riKeyBytes || riKeyBytes->size() != 16U) {
        if (riKeyBytes && !riKeyBytes->empty()) {
            secureWipe(riKeyBytes->data(), riKeyBytes->size());
        }
        return xmlError(400, "Missing or bad rikey");
    }

    LaunchRequest launch;
    launch.resume = isResume;
    launch.appId = parseU32(req.param("appid")).value_or(0U);
    if (!isResume && launch.appId == 0U) {
        secureWipe(riKeyBytes->data(), riKeyBytes->size());
        return xmlError(400, "Missing appid");
    }
    launch.clientUuid = caller.uuid;
    launch.clientName = req.param("clientName").empty() ? caller.name : req.param("clientName");
    launch.clientPermissions = caller.permissions;
    std::memcpy(launch.riKey.data(), riKeyBytes->data(), 16U);
    secureWipe(riKeyBytes->data(), riKeyBytes->size());
    launch.riKeyId = parseU32(req.param("rikeyid")).value_or(0U);
    parseModeString(req.param("mode"), launch.width, launch.height, launch.fps);
    launch.refreshRateX100 = parseU32(req.param("refreshRateX100")).value_or(launch.fps * 100U);
    launch.hdrMode = parseBoolFlag(req.param("hdrMode"), false);
    launch.sops = parseBoolFlag(req.param("sops"), true);
    launch.localAudioPlayMode = parseBoolFlag(req.param("localAudioPlayMode"), false);
    launch.surroundAudioInfo =
        parseU32(req.param("surroundAudioInfo")).value_or(SURROUND_INFO_STEREO);
    launch.remoteControllersBitmap = parseU32(req.param("remoteControllersBitmap")).value_or(0U);
    launch.virtualDisplay = parseBoolFlag(req.param("virtualDisplay"), false) ||
                            parseBoolFlag(req.param("alwaysUseVirtualDisplay"), false);
    launch.doubleRefresh = parseBoolFlag(req.param("double_refresh"), false);
    launch.scaleFactor = parseU32(req.param("scaleFactor")).value_or(100U);

    if (onLaunch_) {
        const LaunchCallbackResult decision = onLaunch_(ActiveSessionLaunchEvent{launch, caller});
        if (decision == LaunchCallbackResult::Unauthorized) {
            return xmlError(401, "Client certificate not paired");
        }
        if (decision != LaunchCallbackResult::Ok) {
            return xmlError(500, "Failed to start streaming session");
        }
    } else {
        if (!trustStore_.findByUuid(caller.uuid).has_value()) {
            return xmlError(401, "Client certificate not paired");
        }
        if (mediaBridge_ != nullptr && !mediaBridge_->startSession(launch)) {
            return xmlError(500, "Failed to start streaming session");
        }
    }

    HostIdentity id;
    {
        std::lock_guard<TrackedMutex> lock(identityMutex_);
        id = identity_;
    }

    const std::string scheme = id.allowEncryptedRtsp ? "rtspenc" : "rtsp";
    const std::string sessionUrl = scheme + "://" + id.localIp + ":" + std::to_string(id.rtspPort);

    std::ostringstream os;
    os << R"(<?xml version="1.0" encoding="utf-8"?>)"
       << R"(<root status_code="200">)"
       << "<sessionUrl0>" << xmlEscape(sessionUrl) << "</sessionUrl0>";
    if (isResume) {
        os << "<resume>1</resume>";
    } else {
        os << "<gamesession>1</gamesession>";
    }
    os << "</root>";

    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = "application/xml";
    resp.body = os.str();
    return resp;
}

GsHttpResponse GameStreamHttpRouter::handleCancel(const PairedClient& caller) {
    const bool allowed = hasPermission(caller.permissions, PERM_LAUNCH_APPS) ||
                         hasPermission(caller.permissions, PERM_SERVER_COMMANDS);
    if (!allowed) { return xmlError(403, "Permission denied: cancel"); }

    if (mediaBridge_ != nullptr) { mediaBridge_->stopSession(); }
    if (onCancel_) { onCancel_(); }

    GsHttpResponse resp;
    resp.statusCode = 200;
    resp.contentType = "application/xml";
    resp.body =
        R"(<?xml version="1.0" encoding="utf-8"?><root status_code="200"><cancel>1</cancel></root>)";
    return resp;
}

GsHttpResponse GameStreamHttpRouter::handleHttps(const GsHttpRequest& req,
                                                 std::string_view peerCertFingerprintHex) {
    if (req.path == "/pair") { return handlePairHttps(req, peerCertFingerprintHex); }

    const auto caller = trustStore_.findByFingerprint(peerCertFingerprintHex);
    if (!caller.has_value()) { return xmlError(401, "Client certificate not paired"); }

    if (req.path == "/serverinfo") { return buildServerInfoXml(true, caller->permissions); }
    if (req.path == "/unpair") { return handleUnpairHttps(req, *caller); }
    if (req.path == "/applist") { return handleAppList(*caller); }
    if (req.path == "/appasset") { return handleAppAsset(req, *caller); }
    if (req.path == "/launch") { return handleLaunchOrResume(req, *caller, false); }
    if (req.path == "/resume") { return handleLaunchOrResume(req, *caller, true); }
    if (req.path == "/cancel") { return handleCancel(*caller); }
    return xmlError(404, "Not found");
}

// ── Live GameStreamHttpServer ────────────────────────────────────────────────
struct GameStreamHttpServer::Impl {
    std::unique_ptr<httplib::Server> http;
    std::unique_ptr<httplib::SSLServer> https;
};

GameStreamHttpServer::GameStreamHttpServer(GameStreamHttpRouter& router,
                                           GameStreamTrustStore& trustStore)
    : router_(router), trustStore_(trustStore), impl_(std::make_unique<Impl>()) {}

GameStreamHttpServer::~GameStreamHttpServer() { stop(); }

bool GameStreamHttpServer::start(const std::string& bindHost, uint16_t httpPort,
                                 uint16_t httpsPort) {
    stop();

    const auto serverId = trustStore_.serverIdentity();
    if (serverId.certPem.empty() || serverId.keyPem.empty()) { return false; }

    impl_->http = std::make_unique<httplib::Server>();
    impl_->https = std::make_unique<httplib::SSLServer>([&](httplib::tls::ctx_t ctx) -> bool {
        auto* sslCtx = static_cast<SSL_CTX*>(ctx);
        if (sslCtx == nullptr) { return false; }
        if (!httplib::tls::set_server_cert_pem(ctx, serverId.certPem.c_str(),
                                               serverId.keyPem.c_str(), nullptr)) {
            return false;
        }
        SSL_CTX_set_verify(sslCtx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                           allowSelfSignedPeerVerify);
        return true;
    });

    if (!impl_->https->is_valid()) {
        impl_->http.reset();
        impl_->https.reset();
        return false;
    }

    const auto dispatchHttp = [this](const httplib::Request& req, httplib::Response& res) {
        writeHttplibResponse(router_.handleHttp(fromHttplibRequest(req)), res);
    };
    const auto dispatchHttps = [this](const httplib::Request& req, httplib::Response& res) {
        const std::string fp = extractPeerFingerprintHex(req);
        writeHttplibResponse(router_.handleHttps(fromHttplibRequest(req), fp), res);
    };

    for (const char* route : {"/serverinfo", "/pair", "/unpair"}) {
        impl_->http->Get(route, dispatchHttp);
    }
    for (const char* route : {"/serverinfo", "/pair", "/unpair", "/applist", "/appasset", "/launch",
                              "/resume", "/cancel"}) {
        impl_->https->Get(route, dispatchHttps);
    }

    const int boundHttp =
        httpPort == 0U
            ? impl_->http->bind_to_any_port(bindHost)
            : (impl_->http->bind_to_port(bindHost, static_cast<int>(httpPort)) ? httpPort : -1);
    if (boundHttp <= 0) {
        impl_->http.reset();
        impl_->https.reset();
        return false;
    }

    const int boundHttps =
        httpsPort == 0U
            ? impl_->https->bind_to_any_port(bindHost)
            : (impl_->https->bind_to_port(bindHost, static_cast<int>(httpsPort)) ? httpsPort : -1);
    if (boundHttps <= 0) {
        impl_->http->stop();
        impl_->http.reset();
        impl_->https.reset();
        return false;
    }

    boundHttpPort_.store(static_cast<uint16_t>(boundHttp), std::memory_order_release);
    boundHttpsPort_.store(static_cast<uint16_t>(boundHttps), std::memory_order_release);
    running_.store(true, std::memory_order_release);

    httpThread_ = std::thread([this] { impl_->http->listen_after_bind(); });
    httpsThread_ = std::thread([this] { impl_->https->listen_after_bind(); });
    return true;
}

void GameStreamHttpServer::stop() {
    if (impl_->http) { impl_->http->stop(); }
    if (impl_->https) { impl_->https->stop(); }
    if (httpThread_.joinable()) { httpThread_.join(); }
    if (httpsThread_.joinable()) { httpsThread_.join(); }
    impl_->http.reset();
    impl_->https.reset();
    running_.store(false, std::memory_order_release);
    boundHttpPort_.store(0U, std::memory_order_release);
    boundHttpsPort_.store(0U, std::memory_order_release);
}

} // namespace satellite::gamestream
