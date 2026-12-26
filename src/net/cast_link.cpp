// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_link.h"

#include <openssl/err.h>

#ifndef _WIN32
#include <netinet/tcp.h>
#endif

#include <array>
#include <utility>

namespace satellite::cast {

namespace {

constexpr TimeMs EACH_ADDRESS = 3 * SECOND;
constexpr size_t TLS_RECORD = 16384;
// Whoever sends without end does not keep this thread from everything else. Each read takes
// a record whole, so what is left waits in the socket, which is ready again at once.
constexpr int RECORDS_PER_TURN = 16;

template <typename T> void setOption(SOCKET socket, int level, int name, const T& value) {
    ::setsockopt(socket, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
}

net::SslContextHandle makeContext() {
    net::SslContextHandle context(SSL_CTX_new(TLS_client_method()));
    if (!context) return context;
    // Nobody signs the TLS certificate of a Cast device: each one makes its own, every day or
    // two, so there is nothing to verify here. The device then signs this very certificate
    // with the key Google certified, which binds that proof to this connection.
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
    // So the certificate that was judged is the one of the whole connection, and of no other.
    SSL_CTX_set_options(context.get(), SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_OFF);
    SSL_CTX_set_mode(context.get(),
                     SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1) context.reset();
    return context;
}

bool connectIsUnderWay() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EINPROGRESS;
#endif
}

Bytes derOf(const X509* certificate) {
    if (certificate == nullptr) return {};
    const int size = i2d_X509(certificate, nullptr);
    if (size <= 0) return {};
    Bytes der(static_cast<size_t>(size));
    unsigned char* at = der.data();
    if (i2d_X509(certificate, &at) != size) der.clear();
    return der;
}

} // namespace

CastLink::CastLink() : context_(makeContext()) {}

CastLink::~CastLink() { close(); }

void CastLink::open(std::vector<uint32_t> addresses, uint16_t port, TimeMs now) {
    close();
    addresses_ = std::move(addresses);
    next_ = 0;
    port_ = port;
    tryNext(now);
}

void CastLink::close() {
    if (isOpen()) flush();
    // One word that this is the end, and no wait for the other side's.
    if (isOpen()) SSL_shutdown(tls_.get());
    ERR_clear_error();
    drop();
    stage_ = Stage::Closed;
}

void CastLink::drop() {
    tls_.reset();
    if (socket_ != INVALID_SOCKET) closesocket(socket_);
    socket_ = INVALID_SOCKET;
    certificate_.clear();
    ownAddress_ = 0;
    out_.clear();
    frames_ = {};
    nextAt_ = NEVER;
    wantsRoom_ = false;
}

void CastLink::tryNext(TimeMs now) {
    drop();
    stage_ = Stage::Lost;
    while (next_ < addresses_.size() && isLost()) {
        if (connectTo(addresses_[next_])) stage_ = Stage::Connecting;
        next_++;
    }
    if (next_ < addresses_.size()) nextAt_ = now + EACH_ADDRESS;
}

bool CastLink::connectTo(uint32_t address) {
    socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET || !netSetNonBlocking(socket_, true)) return false;
    setOption(socket_, IPPROTO_TCP, TCP_NODELAY, int{1});
#ifdef SO_NOSIGPIPE
    setOption(socket_, SOL_SOCKET, SO_NOSIGPIPE, int{1}); // elsewhere the program ignores it
#endif
    sockaddr_in device{};
    device.sin_family = AF_INET;
    device.sin_addr.s_addr = address;
    device.sin_port = htons(port_);
    if (::connect(socket_, reinterpret_cast<const sockaddr*>(&device), sizeof(device)) == 0) {
        return true;
    }
    if (connectIsUnderWay()) return true;
    drop();
    return false;
}

// False when this address leads nowhere.
bool CastLink::finishConnecting() {
#ifdef _WIN32
    // On Windows, getpeername() can succeed before a non-blocking connect() finishes,
    // and WSAPoll() never signals failed connects; select() reports completion in
    // writefds and refusal/failure in exceptfds.
    fd_set writeSet{};
    fd_set exceptSet{};
    FD_ZERO(&writeSet);
    FD_ZERO(&exceptSet);
    FD_SET(socket_, &writeSet);
    FD_SET(socket_, &exceptSet);
    timeval immediate{0, 0};
    const int ready = ::select(0, nullptr, &writeSet, &exceptSet, &immediate);
    if (ready < 0) return false;
    if (ready == 0) return true;
    int error = 0;
    socklen_t size = sizeof(error);
    if (::getsockopt(socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) != 0 ||
        error != 0) {
        return false;
    }
    if (FD_ISSET(socket_, &exceptSet) != 0 && FD_ISSET(socket_, &writeSet) == 0) return false;
#else
    int error = 0;
    socklen_t size = sizeof(error);
    if (::getsockopt(socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) != 0 ||
        error != 0) {
        return false;
    }
    sockaddr_in device{};
    socklen_t length = sizeof(device);
    if (::getpeername(socket_, reinterpret_cast<sockaddr*>(&device), &length) != 0) return true;
#endif
    sockaddr_in own{};
    socklen_t ownLength = sizeof(own);
    if (::getsockname(socket_, reinterpret_cast<sockaddr*>(&own), &ownLength) != 0) return false;
    ownAddress_ = own.sin_addr.s_addr;
    if (context_) tls_.reset(SSL_new(context_.get()));
    // OpenSSL takes a socket as an int, on Windows too, where every handle fits one.
    if (!tls_ || SSL_set_fd(tls_.get(), static_cast<int>(socket_)) != 1) return false;
    stage_ = Stage::Securing;
    return true;
}

bool CastLink::secure() {
    ERR_clear_error();
    const int done = SSL_connect(tls_.get());
    if (done != 1) return hasToWait(done);
    const net::X509Handle shown(SSL_get1_peer_certificate(tls_.get()));
    certificate_ = derOf(shown.get());
    if (certificate_.empty()) return false;
    stage_ = Stage::Open;
    nextAt_ = NEVER;
    return true;
}

// Whether TLS only waits for the network, after a call that did not succeed.
bool CastLink::hasToWait(int result) {
    const int why = SSL_get_error(tls_.get(), result);
    wantsRoom_ = why == SSL_ERROR_WANT_WRITE;
    return wantsRoom_ || why == SSL_ERROR_WANT_READ;
}

std::optional<net::SocketWatch> CastLink::watch() const {
    if (socket_ == INVALID_SOCKET || isLost()) return std::nullopt;
    const bool securing = stage_ == Stage::Securing && wantsRoom_;
    return net::SocketWatch{socket_, stage_ == Stage::Connecting || securing || !out_.empty()};
}

std::vector<CastMessage> CastLink::goOn(TimeMs now) {
    if (trying() && now >= nextAt_) tryNext(now);
    if (stage_ == Stage::Connecting && !finishConnecting()) tryNext(now);
    if (stage_ == Stage::Securing && !secure()) tryNext(now);
    if (!isOpen()) return {};
    flush();
    return isOpen() ? receive() : std::vector<CastMessage>{};
}

void CastLink::say(const CastMessage& message) {
    if (!isOpen()) return;
    const Bytes frame = encodeFrame(message);
    out_.insert(out_.end(), frame.begin(), frame.end());
    flush();
}

void CastLink::flush() {
    while (!out_.empty()) {
        size_t written = 0;
        ERR_clear_error();
        const int done = SSL_write_ex(tls_.get(), out_.data(), out_.size(), &written);
        if (done != 1) {
            if (!hasToWait(done)) stage_ = Stage::Lost;
            return;
        }
        out_.erase(out_.begin(), out_.begin() + static_cast<ptrdiff_t>(written));
    }
}

std::vector<CastMessage> CastLink::receive() {
    std::vector<CastMessage> heard;
    std::array<uint8_t, TLS_RECORD> record{};
    for (int i = 0; i < RECORDS_PER_TURN; i++) {
        size_t size = 0;
        ERR_clear_error();
        const int done = SSL_read_ex(tls_.get(), record.data(), record.size(), &size);
        if (done != 1) {
            if (!hasToWait(done)) stage_ = Stage::Lost;
            return heard;
        }
        ByteView left = ByteView(record).first(size);
        while (auto message = frames_.next(left)) heard.push_back(std::move(*message));
        if (frames_.broken()) {
            stage_ = Stage::Lost;
            return heard;
        }
    }
    return heard;
}

} // namespace satellite::cast
