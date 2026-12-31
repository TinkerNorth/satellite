// SPDX-License-Identifier: LGPL-3.0-or-later

// A Cast device inside a test, on this PC alone: it answers questions on an mDNS port of
// the test's own, takes a TLS connection, proves itself with certificates made on the spot,
// and has the Dish receiver on it. Its words are those of the stand-in device in the
// receiver's repository, as recorded.
#pragma once

#include "cast_test_chain.h"

#include "core/cast/cast_message.h"
#include "core/json.h"
#include "net/cast_querier.h"
#include "net/openssl_handles.h"
#include "net/socket_wait.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace satellite::cast::test {

struct Habits {
    std::string name = "Test TV";
    std::string id = "0011223344556677";
    std::function<void(Proof&)> changeProof; // once it holds the nonce that was sent
    bool answersChallenge = true;
    bool runsReceiver = false; // from the start
    bool launches = true;
    bool offers = true;
    bool oldTls = false; // 1.2, which can change certificates on a link that is up
    std::string offerSdp = "v=0 from the TV";
    std::function<void(const std::string&)> onAnswer;
};

class FakeTv {
  public:
    FakeTv(const Keys& keys, uint16_t mdnsPort, Habits habits = {});
    ~FakeTv();
    FakeTv(const FakeTv&) = delete;
    FakeTv& operator=(const FakeTv&) = delete;

    uint16_t port() const noexcept { return port_; }
    CastAnchors anchors() const { return Proof(keys_).anchors(); }
    Bytes certificate() const { return Proof(keys_).linkDer(); }

    // Somebody at the TV, or the TV itself, does this. From the test's thread.
    void closeReceiver();
    void failStream(std::string reason);
    void stallStream();
    void cutLink();  // once what it says is out
    void goSilent(); // the link stays, and nothing more is heard or said
    void say(Bytes raw);
    void sendMetrics(std::string metricsJson);
    void renegotiate();

    // What it was told, in order: "platform:LAUNCH", "dish:STREAM_START".
    std::vector<std::string> told() const;
    std::string lastStopReason() const;
    std::string lastStartOverlay() const;
    std::string lastStartCaptureStrategy() const;
    std::string lastOverlayMode() const;
    bool sawFailedStop() const noexcept { return sawFailedStop_.load(); }
    int questions() const noexcept { return questions_.load(); } // who is there, on mDNS
    int links() const noexcept { return links_.load(); }
    int hellos() const noexcept { return hellos_.load(); } // handshakes a link began

  private:
    struct Link {
        ~Link();
        SOCKET socket = INVALID_SOCKET;
        net::SslHandle tls;
        FrameReader frames;
        Bytes out;
        bool secured = false;
    };

    void run();
    void post(std::function<void()> job);
    void runJobs();
    void answerQuestions();
    void announce();
    void accept();
    void goOn();
    void send();
    bool waits(int result) const;

    void hear(const CastMessage& message);
    void hearPlatform(const std::string& type, const std::string& request);
    void hearReceiver(const std::string& type, const std::string& request, const std::string& sdp,
                      const std::string& reason);
    void keep(const std::string& type, const Json& body); // with the lock held
    void prove(ByteView challenge);
    void start(const std::string& request);
    void endStream(const std::string& reason);
    void closeApp();

    void sayToAll(const std::string& from, std::string_view nameSpace, const std::string& text);
    void sayPlatformStatus();
    void sayReceiverStatus();
    std::string transport() const { return "web-" + std::to_string(app_); }

    const Keys& keys_;
    Habits habits_;
    net::SocketWait wait_;
    CastQuerier group_;
    net::SslContextHandle context_;
    SOCKET listener_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::unique_ptr<Link> link_;

    bool running_ = false;
    int app_ = 1; // counts launches
    int generation_ = 0;
    std::string stream_;
    std::string stage_;
    std::string failure_;
    std::atomic<bool> silent_{false};
    bool cutting_ = false;

    std::atomic<bool> over_{false};
    std::atomic<int> questions_{0};
    std::atomic<int> links_{0};
    std::atomic<int> hellos_{0};
    std::atomic<bool> sawFailedStop_{false};
    mutable std::mutex mutex_;
    std::vector<std::function<void()>> jobs_;
    std::vector<std::string> told_;
    std::string lastStopReason_;
    std::string lastStartOverlay_;
    std::string lastStartCaptureStrategy_;
    std::string lastOverlayMode_;
    std::thread thread_;
};

// A port nobody uses for mDNS, so that a test hears only itself.
uint16_t quietPort();

} // namespace satellite::cast::test
