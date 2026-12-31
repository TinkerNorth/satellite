// SPDX-License-Identifier: LGPL-3.0-or-later
#include "fake_cast_device.h"

#include "mdns_test_packets.h"

#include "core/bits.h"
#include "core/cast/platform_messages.h"
#include "core/ipv4_util.h"
#include "core/json.h"

#include <openssl/err.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <string_view>
#include <utility>

namespace satellite::cast::test {

using satellite::test::DNS_A;
using satellite::test::DNS_PTR;
using satellite::test::DNS_SRV;
using satellite::test::DNS_TXT;
using satellite::test::dnsName;
using satellite::test::dnsPacket;
using satellite::test::srvData;
using satellite::test::txtData;

namespace {

uint32_t thisPc() { return parseIPv4Nbo("127.0.0.1"); }

// A link can end while the other side still speaks. The program ignores the signal that a
// system has for that, and so do both ends here.
void ignoreBrokenPipes() {
#ifndef _WIN32
    must(std::signal(SIGPIPE, SIG_IGN) != SIG_ERR);
#endif
}

sockaddr_in onThisPc(uint16_t port) {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_addr.s_addr = thisPc();
    out.sin_port = htons(port);
    return out;
}

uint16_t portOf(SOCKET socket) {
    sockaddr_in at{};
    socklen_t size = sizeof(at);
    must(::getsockname(socket, reinterpret_cast<sockaddr*>(&at), &size) == 0);
    return ntohs(at.sin_port);
}

net::SslContextHandle serverContext(const Bytes& certificate, EVP_PKEY* key, bool old) {
    net::SslContextHandle out(SSL_CTX_new(TLS_server_method()));
    must(SSL_CTX_use_certificate_ASN1(out.get(), static_cast<int>(certificate.size()),
                                      certificate.data()) == 1);
    must(SSL_CTX_use_PrivateKey(out.get(), key) == 1);
    SSL_CTX_set_mode(out.get(),
                     SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (old) must(SSL_CTX_set_max_proto_version(out.get(), TLS1_2_VERSION) == 1);
    return out;
}

int countHello(SSL*, int*, void* count) {
    (*static_cast<std::atomic<int>*>(count))++;
    return SSL_CLIENT_HELLO_SUCCESS;
}

AuthNonce nonceIn(ByteView challenge) {
    AuthNonce out{};
    ProtoReader reader(challenge);
    while (const auto field = reader.next()) {
        ByteView inner;
        if (field->number != 1 || !field->read(inner)) continue;
        ProtoReader parts(inner);
        while (const auto part = parts.next()) {
            ByteView nonce;
            if (part->number == 2 && part->read(nonce) && nonce.size() == out.size()) {
                std::copy(nonce.begin(), nonce.end(), out.begin());
            }
        }
    }
    return out;
}

const std::pair<std::string_view, const char*> SPACES[] = {
    {AUTH_NAMESPACE, "auth"},       {CONNECTION_NAMESPACE, "connection"},
    {HEARTBEAT_NAMESPACE, "heart"}, {PLATFORM_NAMESPACE, "platform"},
    {DISH_NAMESPACE, "dish"},
};

} // namespace

uint16_t quietPort() {
    const SOCKET probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const sockaddr_in at = onThisPc(0);
    must(::bind(probe, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0);
    const uint16_t port = portOf(probe);
    closesocket(probe);
    return port;
}

FakeTv::Link::~Link() {
    tls.reset();
    if (socket != INVALID_SOCKET) closesocket(socket);
}

FakeTv::FakeTv(const Keys& keys, uint16_t mdnsPort, Habits habits)
    : keys_(keys), habits_(std::move(habits)), group_(mdnsPort),
      context_(serverContext(certificate(), keys.link.get(), habits_.oldTls)) {
    ignoreBrokenPipes();
    SSL_CTX_set_client_hello_cb(context_.get(), countHello, &hellos_);
    running_ = habits_.runsReceiver;
    must(group_.open({thisPc()}));
    listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in at = onThisPc(0);
    must(::bind(listener_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0);
    must(::listen(listener_, 4) == 0 && netSetNonBlocking(listener_, true));
    port_ = portOf(listener_);
    thread_ = std::thread([this] { run(); });
}

FakeTv::~FakeTv() {
    over_.store(true);
    wait_.wake();
    thread_.join();
    link_.reset();
    closesocket(listener_);
}

// ---- The test's thread --------------------------------------------------------------

void FakeTv::post(std::function<void()> job) {
    {
        const std::lock_guard lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    wait_.wake();
}

void FakeTv::closeReceiver() {
    post([this] { closeApp(); });
}
void FakeTv::failStream(std::string reason) {
    post([this, reason = std::move(reason)] { endStream(reason); });
}
void FakeTv::stallStream() {
    post([this] {
        stage_ = "stalled";
        sayReceiverStatus();
    });
}
void FakeTv::cutLink() {
    post([this] { cutting_ = true; });
}
void FakeTv::goSilent() {
    silent_.store(true);
    wait_.wake();
}
void FakeTv::say(Bytes raw) {
    post([this, raw = std::move(raw)] {
        if (!link_) return;
        link_->out.insert(link_->out.end(), raw.begin(), raw.end());
        send();
    });
}
void FakeTv::sendMetrics(std::string metricsJson) {
    post([this, body = std::move(metricsJson)] { sayToAll(transport(), DISH_NAMESPACE, body); });
}
void FakeTv::renegotiate() {
    post([this] {
        if (!link_) return;
        must(SSL_renegotiate(link_->tls.get()) == 1);
        SSL_do_handshake(link_->tls.get());
    });
}

std::vector<std::string> FakeTv::told() const {
    const std::lock_guard lock(mutex_);
    return told_;
}

std::string FakeTv::lastStopReason() const {
    const std::lock_guard lock(mutex_);
    return lastStopReason_;
}

std::string FakeTv::lastStartOverlay() const {
    const std::lock_guard lock(mutex_);
    return lastStartOverlay_;
}

std::string FakeTv::lastStartCaptureStrategy() const {
    const std::lock_guard lock(mutex_);
    return lastStartCaptureStrategy_;
}

std::string FakeTv::lastOverlayMode() const {
    const std::lock_guard lock(mutex_);
    return lastOverlayMode_;
}

// ---- Its own thread -----------------------------------------------------------------

void FakeTv::run() {
    while (!over_.load()) {
        std::vector<net::SocketWatch> watched = {{listener_}, {group_.socket()}};
        if (link_ && !silent_.load()) watched.push_back({link_->socket, !link_->out.empty()});
        wait_.wait(watched, std::nullopt);
        runJobs();
        answerQuestions();
        if (!link_) accept();
        if (link_ && !silent_.load()) goOn();
        if (cutting_ && link_ && link_->secured && link_->out.empty()) {
            link_.reset();
            cutting_ = false;
        }
        ERR_clear_error();
    }
}

void FakeTv::runJobs() {
    std::vector<std::function<void()>> jobs;
    {
        const std::lock_guard lock(mutex_);
        jobs.swap(jobs_);
    }
    for (const auto& job : jobs) job();
}

void FakeTv::answerQuestions() {
    constexpr std::string_view SERVICE = "_googlecast";
    constexpr uint8_t RESPONSE = 0x80;
    while (const auto packet = group_.hear()) {
        if (packet->size() < 3 || bits::anySet((*packet)[2], RESPONSE)) continue;
        const auto at = std::search(packet->begin(), packet->end(), SERVICE.begin(), SERVICE.end());
        if (at == packet->end()) continue;
        questions_++;
        announce();
    }
}

void FakeTv::announce() {
    const auto service = dnsName({"_googlecast", "_tcp", "local"});
    const auto instance = dnsName({habits_.name, "_googlecast", "_tcp", "local"});
    const auto host = dnsName({"test-tv", "local"});
    const std::vector<std::string> facts = {"id=" + habits_.id, "fn=" + habits_.name,
                                            "md=Chromecast", "ca=4101"};
    group_.ask(dnsPacket({{service, DNS_PTR, 120, instance, false}},
                         {{instance, DNS_TXT, 4500, txtData(facts)},
                          {instance, DNS_SRV, 120, srvData(port_, host)},
                          {host, DNS_A, 120, {127, 0, 0, 1}}}));
}

void FakeTv::accept() {
    const SOCKET taken = ::accept(listener_, nullptr, nullptr);
    if (taken == INVALID_SOCKET) return;
    must(netSetNonBlocking(taken, true));
    link_ = std::make_unique<Link>();
    link_->socket = taken;
    link_->tls.reset(SSL_new(context_.get()));
    must(SSL_set_fd(link_->tls.get(), static_cast<int>(taken)) == 1);
    silent_.store(false);
    links_++;
}

bool FakeTv::waits(int result) const {
    const int why = SSL_get_error(link_->tls.get(), result);
    return why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE;
}

void FakeTv::goOn() {
    if (!link_->secured) {
        const int done = SSL_accept(link_->tls.get());
        if (done != 1) {
            if (!waits(done)) link_.reset();
            return;
        }
        link_->secured = true;
    }
    send();
    std::array<uint8_t, 16384> bytes{};
    while (link_ && !silent_.load()) {
        size_t size = 0;
        const int done = SSL_read_ex(link_->tls.get(), bytes.data(), bytes.size(), &size);
        if (done != 1) {
            if (!waits(done)) link_.reset();
            return;
        }
        ByteView left = ByteView(bytes).first(size);
        while (link_ && !silent_.load()) {
            const auto message = link_->frames.next(left);
            if (!message) break;
            hear(*message);
        }
    }
}

void FakeTv::send() {
    while (link_ && link_->secured && !link_->out.empty()) {
        size_t size = 0;
        const int done =
            SSL_write_ex(link_->tls.get(), link_->out.data(), link_->out.size(), &size);
        if (done != 1) {
            if (!waits(done)) link_.reset();
            return;
        }
        link_->out.erase(link_->out.begin(), link_->out.begin() + static_cast<ptrdiff_t>(size));
    }
}

// ---- What it is told ----------------------------------------------------------------

void FakeTv::hear(const CastMessage& message) {
    const auto* const space =
        std::find_if(std::begin(SPACES), std::end(SPACES),
                     [&](const auto& one) { return one.first == message.nameSpace; });
    must(space != std::end(SPACES)); // it speaks where a sender has something to say
    const Json body =
        message.text() != nullptr ? Json::parse(*message.text(), nullptr, false) : Json::object();
    const std::string type = jsonStr(body, "type");
    const bool toReceiver =
        message.nameSpace == DISH_NAMESPACE && message.destination == transport();
    if (message.nameSpace != HEARTBEAT_NAMESPACE) {
        // One lock for both: who finds a message among told() finds what came with it.
        const std::lock_guard lock(mutex_);
        told_.push_back(std::string(space->second) + (type.empty() ? "" : ":" + type));
        if (toReceiver) keep(type, body);
    }
    const Json id = body.contains("requestId") ? body["requestId"] : Json();
    if (message.nameSpace == AUTH_NAMESPACE) {
        must(message.binary() != nullptr);
        if (habits_.answersChallenge) prove(*message.binary());
    } else if (message.nameSpace == HEARTBEAT_NAMESPACE) {
        if (type == "PING") {
            sayToAll(std::string(PLATFORM), HEARTBEAT_NAMESPACE, std::string(PONG));
        }
    } else if (message.nameSpace == PLATFORM_NAMESPACE) {
        hearPlatform(type, id.dump());
    } else if (toReceiver) {
        hearReceiver(type, id.dump(), jsonStr(body, "sdp"), jsonStr(body, "reason"));
    }
}

void FakeTv::keep(const std::string& type, const Json& body) {
    if (type == "STREAM_START") {
        lastStartOverlay_ = jsonStr(body, "overlay");
        lastStartCaptureStrategy_ = jsonStr(body, "captureStrategy");
    } else if (type == "STREAM_OVERLAY") {
        lastOverlayMode_ = jsonStr(body, "overlay");
    } else if (type == "STOP") {
        lastStopReason_ = jsonStr(body, "reason");
        if (lastStopReason_ == "failed") sawFailedStop_.store(true);
    }
}

void FakeTv::prove(ByteView challenge) {
    Proof proof(keys_);
    proof.nonce = nonceIn(challenge);
    proof.nonceSigned.assign(proof.nonce.begin(), proof.nonce.end());
    proof.nonceSaid = proof.nonceSigned;
    if (habits_.changeProof) habits_.changeProof(proof);
    const Bytes frame = encodeFrame({std::string(PLATFORM), std::string(FIRST_SENDER),
                                     std::string(AUTH_NAMESPACE), proof.answer()});
    link_->out.insert(link_->out.end(), frame.begin(), frame.end());
    send();
}

void FakeTv::hearPlatform(const std::string& type, const std::string& request) {
    const auto refuse = [&](const char* how, const char* why) {
        sayToAll(std::string(PLATFORM), PLATFORM_NAMESPACE,
                 std::string(R"({"type":")") + how + R"(","requestId":)" + request +
                     R"(,"reason":")" + why + R"("})");
    };
    if (type == "GET_STATUS") {
        sayPlatformStatus();
    } else if (type == "LAUNCH" && !habits_.launches) {
        refuse("LAUNCH_ERROR", "NOT_FOUND");
    } else if (type == "LAUNCH") {
        running_ = true;
        sayPlatformStatus();
    } else if (type == "STOP" && running_) {
        closeApp();
    } else if (type == "STOP") {
        refuse("INVALID_REQUEST", "INVALID_SESSION_ID");
    }
}

void FakeTv::hearReceiver(const std::string& type, const std::string& request,
                          const std::string& sdp, const std::string& reason) {
    if (type == "PING") {
        sayReceiverStatus();
    } else if (type == "STREAM_START") {
        start(request);
    } else if (type == "STREAM_OVERLAY") {
        sayToAll(transport(), DISH_NAMESPACE,
                 jsonDump({{"type", "STREAM_ACK"},
                           {"sessionId", stream_},
                           {"requestId", Json::parse(request, nullptr, false)}}));
    } else if (type == "STREAM_ANSWER") {
        if (habits_.onAnswer) habits_.onAnswer(sdp);
        stage_ = "live";
        sayReceiverStatus();
    } else if (type == "STREAM_STATS") {
        sayToAll(transport(), DISH_NAMESPACE,
                 R"({"type":"STREAM_METRICS","requestId":)" + request +
                     R"(,"metrics":{"fps":59.9,"width":1920,"height":1080,"codec":"video/H264"}})");
    } else if (type == "STOP" && reason == "failed") {
        endStream("sender-failed");
    } else if (type == "STOP") {
        closeApp();
    }
}

void FakeTv::start(const std::string& request) {
    failure_.clear();
    stream_ = "s-" + std::to_string(++generation_);
    stage_ = "starting";
    sayReceiverStatus();
    if (!habits_.offers) return;
    sayToAll(transport(), DISH_NAMESPACE,
             jsonDump({{"type", "STREAM_OFFER"},
                       {"sdp", habits_.offerSdp},
                       {"sessionId", stream_},
                       {"requestId", Json::parse(request, nullptr, false)}}));
    sayToAll(transport(), DISH_NAMESPACE,
             R"({"type":"STREAM_ICE","candidate":"candidate:1","sdpMid":"0","sessionId":")" +
                 stream_ + R"("})");
}

void FakeTv::endStream(const std::string& reason) {
    failure_ = R"({"sessionId":")" + stream_ + R"(","reason":")" + reason + R"(","message":null})";
    generation_++;
    stream_.clear();
    sayReceiverStatus();
}

void FakeTv::closeApp() {
    if (!running_) return;
    sayToAll(transport(), CONNECTION_NAMESPACE, std::string(CLOSE));
    running_ = false;
    app_++;
    generation_ = 0;
    stream_.clear();
    failure_.clear();
    sayPlatformStatus();
}

// ---- What it says -------------------------------------------------------------------

void FakeTv::sayToAll(const std::string& from, std::string_view nameSpace,
                      const std::string& text) {
    if (!link_) return;
    const Bytes frame = encodeFrame({from, "*", std::string(nameSpace), text});
    link_->out.insert(link_->out.end(), frame.begin(), frame.end());
    send();
}

void FakeTv::sayPlatformStatus() {
    const std::string app = R"({"appId":"504F4E7F","isIdleScreen":false,"sessionId":"app-)" +
                            std::to_string(app_) + R"(","transportId":")" + transport() +
                            R"(","namespaces":[{"name":"urn:x-cast:com.tinkernorth.dish"}]})";
    sayToAll(std::string(PLATFORM), PLATFORM_NAMESPACE,
             R"({"type":"RECEIVER_STATUS","requestId":0,"status":{)" +
                 (running_ ? R"("applications":[)" + app + "]" : std::string()) + "}}");
}

void FakeTv::sayReceiverStatus() {
    const std::string on =
        R"({"mode":"webrtc-media","sessionId":")" + stream_ + R"(","stage":")" + stage_ + R"("})";
    sayToAll(transport(), DISH_NAMESPACE,
             R"({"type":"STATUS","protocol":1,"requestId":null,"phase":"ready","version":"0.0.0",)"
             R"("display":{"width":1920,"height":1080},"stream":)" +
                 (stream_.empty() ? "null" : on) + R"(,"streamFailure":)" +
                 (failure_.empty() ? "null" : failure_) + "}");
}

} // namespace satellite::cast::test
