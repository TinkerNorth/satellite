// SPDX-License-Identifier: LGPL-3.0-or-later

// Clean-room HTTP (47989) & mTLS HTTPS (47984) GameStream / Sunshine / Apollo
// XML control server. Separates pure request routing (`GameStreamHttpRouter`)
// from live `httplib::Server` / `httplib::SSLServer` socket threads.
#pragma once

#include "gamestream/gs_pairing.h"
#include "gamestream/gs_trust_store.h"
#include "gamestream/gs_types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace satellite::gamestream {

struct GsHttpRequest {
    std::string path;
    std::string remoteIp;
    std::unordered_map<std::string, std::string> query;

    std::string param(const std::string& key) const {
        const auto it = query.find(key);
        return it == query.end() ? std::string{} : it->second;
    }
};

struct GsHttpResponse {
    int statusCode = 200;
    std::string contentType = "application/xml";
    std::string body;
    std::unordered_map<std::string, std::string> headers;
};

enum class LaunchCallbackResult : uint8_t {
    Ok = 0,
    Unauthorized = 1,
    Failed = 2,
};

struct ActiveSessionLaunchEvent {
    LaunchRequest request;
    PairedClient client;
};

// Pure testable XML router for both plaintext HTTP (47989) and mTLS HTTPS (47984).
class GameStreamHttpRouter {
  public:
    using LaunchCallback = std::function<LaunchCallbackResult(const ActiveSessionLaunchEvent&)>;
    using CancelCallback = std::function<void()>;
    using UnpairCallback = std::function<void(std::string_view uuid)>;

    GameStreamHttpRouter(HostIdentity identity, GameStreamTrustStore& trustStore,
                         GameStreamPairing& pairing, IGameStreamAppCatalog* catalog,
                         IGameStreamMediaBridge* mediaBridge);

    void setLaunchCallback(LaunchCallback cb) { onLaunch_ = std::move(cb); }
    void setCancelCallback(CancelCallback cb) { onCancel_ = std::move(cb); }
    void setUnpairCallback(UnpairCallback cb) { onUnpair_ = std::move(cb); }
    void updateIdentity(HostIdentity identity);

    // Plaintext HTTP (47989): PairStatus is ALWAYS 0; serves /serverinfo and
    // /pair phases 1..4 + Apollo OTP. Rejects privileged endpoints.
    GsHttpResponse handleHttp(const GsHttpRequest& req);

    // mTLS HTTPS (47984): authenticates `peerCertFingerprintHex` against the
    // isolated GameStream trust store (or Phase-4 pending list for pairchallenge).
    GsHttpResponse handleHttps(const GsHttpRequest& req, std::string_view peerCertFingerprintHex);

    static std::string xmlEscape(std::string_view text);

  private:
    GsHttpResponse buildServerInfoXml(bool paired, uint32_t permissions) const;
    GsHttpResponse handlePairHttp(const GsHttpRequest& req);
    GsHttpResponse handlePairHttps(const GsHttpRequest& req,
                                   std::string_view peerCertFingerprintHex);
    GsHttpResponse handleUnpairHttps(const GsHttpRequest& req, const PairedClient& caller);
    GsHttpResponse handleAppList(const PairedClient& caller);
    GsHttpResponse handleAppAsset(const GsHttpRequest& req, const PairedClient& caller);
    GsHttpResponse handleLaunchOrResume(const GsHttpRequest& req, const PairedClient& caller,
                                        bool isResume);
    GsHttpResponse handleCancel(const PairedClient& caller);

    mutable TrackedMutex identityMutex_{"gamestream.httpIdentity"};
    HostIdentity identity_;
    GameStreamTrustStore& trustStore_;
    GameStreamPairing& pairing_;
    IGameStreamAppCatalog* catalog_ = nullptr;
    IGameStreamMediaBridge* mediaBridge_ = nullptr;
    LaunchCallback onLaunch_;
    CancelCallback onCancel_;
    UnpairCallback onUnpair_;
};

// Live dual-port HTTP (47989) + mTLS HTTPS (47984) server backed by cpp-httplib.
class GameStreamHttpServer {
  public:
    GameStreamHttpServer(GameStreamHttpRouter& router, GameStreamTrustStore& trustStore);
    ~GameStreamHttpServer();
    GameStreamHttpServer(const GameStreamHttpServer&) = delete;
    GameStreamHttpServer& operator=(const GameStreamHttpServer&) = delete;

    // Pass port 0 for OS-assigned ephemeral ports (ideal for loopback tests).
    bool start(const std::string& bindHost, uint16_t httpPort, uint16_t httpsPort);
    void stop();

    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    uint16_t boundHttpPort() const noexcept {
        return boundHttpPort_.load(std::memory_order_acquire);
    }
    uint16_t boundHttpsPort() const noexcept {
        return boundHttpsPort_.load(std::memory_order_acquire);
    }

  private:
    struct Impl;
    GameStreamHttpRouter& router_;
    GameStreamTrustStore& trustStore_;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::atomic<uint16_t> boundHttpPort_{0};
    std::atomic<uint16_t> boundHttpsPort_{0};
    std::thread httpThread_;
    std::thread httpsThread_;
};

} // namespace satellite::gamestream
