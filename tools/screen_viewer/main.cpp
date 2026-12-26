// SPDX-License-Identifier: LGPL-3.0-or-later

// Command-line reference viewer for Satellite's screen media lane (development
// builds only). Pairs with a running Satellite, settles a protocol 6 session
// requesting hostFeatures.screen, starts a stream via POST /api/screen,
// reassembles video frames with Reed-Solomon parity, validates Annex B access
// units and no-reordering parameter sets, answers with 40-byte+ REPORTs, and
// supports loss/burst injection and Annex B stream dumping.

#include "net/net_compat.h"

#include "adapters/screen/gf_kernel.h"
#include "adapters/screen/mac_bitstream.h"
#include "adapters/screen/mac_pattern.h"
#include "core/bits.h"
#include "core/byte_order.h"
#include "core/hex.h"
#include "core/json.h"
#include "core/screen/apps_port.h"
#include "core/screen/frame_parity.h"
#include "core/screen/media_wire.h"
#include "core/screen/stream_headers.h"
#include "core/types.h"
#include "net/media_crypto.h"
#include "net/session_crypto.h"

#include <httplib.h>
#include <sodium.h>

#ifndef _WIN32
#include <poll.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
using namespace satellite::screen;

std::atomic<bool> gStopSignal{false};

void handleSignal(int /*sig*/) { gStopSignal.store(true, std::memory_order_relaxed); }

struct SplitMix64 {
    uint64_t state = 0x5A7E1117E0001ULL;
    uint64_t next() noexcept {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }
    double unit() noexcept {
        return static_cast<double>(next() >> 11U) * (1.0 / 9007199254740992.0);
    }
};

bool decodeHexBytes(std::string_view hex, uint8_t* out, size_t len) noexcept {
    if (hex.size() != len * 2U) return false;
    for (size_t i = 0U; i < len; ++i) {
        const char* const pair = hex.data() + i * 2U;
        const auto [end, ec] = std::from_chars(pair, pair + 2, out[i], 16);
        if (ec != std::errc{} || end != pair + 2) return false;
    }
    return true;
}

struct Options {
    std::string host = "127.0.0.1";
    int clientPort = DEFAULT_CLIENT_PORT;
    uint16_t udpPort = static_cast<uint16_t>(DEFAULT_UDP_PORT);
    std::string deviceId = "screen-viewer-1";
    std::string deviceName = "Screen Reference Viewer";
    std::string pin;
    std::string pairingKeyHex;
    std::string appId = std::string(DESKTOP_APP_ID);
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 1920U;
    uint32_t height = 1080U;
    uint32_t fps = 60U;
    bool audio = true;
    double durationSec = 20.0;
    double lossPct = 0.0;
    double burstLossPct = 0.0;
    uint32_t burstLen = 4U;
    std::string dumpPath;
    double dumpSecs = 2.0;
    bool stopOnExit = false;
    bool printState = false;
    std::string verifyLumaPath;
    uint32_t verifyWidth = 0U;
    uint32_t verifyHeight = 0U;
};

void printUsage(const char* argv0) {
    std::cerr
        << "Usage: " << argv0 << " [options]\n"
        << "  --host <ip>              Satellite host (default 127.0.0.1)\n"
        << "  --client-port <port>     Satellite HTTPS client port (default 9443)\n"
        << "  --udp-port <port>        Satellite UDP control port (default 9876)\n"
        << "  --device-id <id>         Device ID (default screen-viewer-1)\n"
        << "  --device-name <name>     Device display name\n"
        << "  --pin <4-digit>          Pair using Satellite PIN before starting\n"
        << "  --key <64-hex>           Existing pairing key (skip pairing)\n"
        << "  --app <id>               App ID to play (default desktop)\n"
        << "  --codec <h264|hevc>      Preferred codec (default h264)\n"
        << "  --width <px>             Viewer max/display width (default 1920)\n"
        << "  --height <px>            Viewer max/display height (default 1080)\n"
        << "  --fps <hz>               Viewer max/display fps (default 60)\n"
        << "  --no-audio               Request audio=none instead of audio=picture\n"
        << "  --duration <sec>         Run duration in seconds (0 = until END, default 20)\n"
        << "  --loss <pct>             Inject uniform random incoming loss %\n"
        << "  --burst-loss <pct>       Inject burst incoming loss %\n"
        << "  --burst-len <n>          Datagrams per burst drop (default 4)\n"
        << "  --dump <path>            Write Annex B stream starting at first keyframe\n"
        << "  --dump-secs <sec>        Seconds of stream to dump (default 2.0)\n"
        << "  --stop-on-exit           POST video=none,audio=none before closing session\n"
        << "  --print-state            Print GET /api/screen before and after streaming\n"
        << "  --verify-luma <file> <w> <h>  Verify consecutive barcode frame numbers in raw gray\n";
}

bool parseArgs(int argc, char** argv, Options& opt) {
    auto nextArg = [&](int& i) -> const char* {
        if (i + 1 >= argc) return nullptr;
        return argv[++i];
    };
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return false;
        }
        if (arg == "--no-audio") {
            opt.audio = false;
            continue;
        }
        if (arg == "--stop-on-exit") {
            opt.stopOnExit = true;
            continue;
        }
        if (arg == "--print-state") {
            opt.printState = true;
            continue;
        }
        if (arg == "--verify-luma") {
            const char* const p = nextArg(i);
            const char* const w = nextArg(i);
            const char* const h = nextArg(i);
            if (p == nullptr || w == nullptr || h == nullptr) return false;
            opt.verifyLumaPath = p;
            opt.verifyWidth = static_cast<uint32_t>(std::strtoul(w, nullptr, 10));
            opt.verifyHeight = static_cast<uint32_t>(std::strtoul(h, nullptr, 10));
            continue;
        }
        const char* const val = nextArg(i);
        if (val == nullptr) {
            std::cerr << "Missing value for " << arg << "\n";
            return false;
        }
        if (arg == "--host") {
            opt.host = val;
        } else if (arg == "--client-port") {
            opt.clientPort = static_cast<int>(std::strtol(val, nullptr, 10));
        } else if (arg == "--udp-port") {
            opt.udpPort = static_cast<uint16_t>(std::strtoul(val, nullptr, 10));
        } else if (arg == "--device-id") {
            opt.deviceId = val;
        } else if (arg == "--device-name") {
            opt.deviceName = val;
        } else if (arg == "--pin") {
            opt.pin = val;
        } else if (arg == "--key") {
            opt.pairingKeyHex = val;
        } else if (arg == "--app") {
            opt.appId = val;
        } else if (arg == "--codec") {
            const std::string_view c(val);
            if (c == "h264") {
                opt.codec = VideoCodec::H264;
            } else if (c == "hevc") {
                opt.codec = VideoCodec::Hevc;
            } else {
                std::cerr << "Unknown codec: " << c << "\n";
                return false;
            }
        } else if (arg == "--width") {
            opt.width = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (arg == "--height") {
            opt.height = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (arg == "--fps") {
            opt.fps = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (arg == "--duration") {
            opt.durationSec = std::strtod(val, nullptr);
        } else if (arg == "--loss") {
            opt.lossPct = std::strtod(val, nullptr);
        } else if (arg == "--burst-loss") {
            opt.burstLossPct = std::strtod(val, nullptr);
        } else if (arg == "--burst-len") {
            opt.burstLen = std::max(1U, static_cast<uint32_t>(std::strtoul(val, nullptr, 10)));
        } else if (arg == "--dump") {
            opt.dumpPath = val;
        } else if (arg == "--dump-secs") {
            opt.dumpSecs = std::strtod(val, nullptr);
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return false;
        }
    }
    return true;
}

int runVerifyLuma(const std::string& path, uint32_t width, uint32_t height) {
    if (width < 64U || height < 64U) {
        std::cerr << "Invalid dimensions for --verify-luma\n";
        return 2;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::cerr << "Failed to open luma file: " << path << "\n";
        return 2;
    }
    const size_t frameBytes = size_t{width} * size_t{height};
    std::vector<uint8_t> frame(frameBytes);
    std::vector<uint32_t> numbers;
    while (in.read(reinterpret_cast<char*>(frame.data()), static_cast<std::streamsize>(frameBytes))) {
        uint32_t frameId = 0U;
        if (!decodePatternBarcodeFromY(frame.data(), width, height, width, frameId)) {
            std::cerr << "Failed to decode barcode at frame " << numbers.size() << "\n";
            return 1;
        }
        numbers.push_back(frameId);
    }
    if (numbers.size() < 2U) {
        std::cerr << "Decoded fewer than 2 frames (" << numbers.size() << ")\n";
        return 1;
    }

    uint32_t nonConsecutive = 0U;
    uint32_t duplicates = 0U;
    uint32_t gaps = 0U;
    for (size_t i = 1U; i < numbers.size(); ++i) {
        if (numbers[i] == numbers[i - 1U]) {
            ++duplicates;
        } else if (numbers[i] != numbers[i - 1U] + 1U) {
            ++nonConsecutive;
            if (numbers[i] > numbers[i - 1U]) {
                gaps += (numbers[i] - numbers[i - 1U] - 1U);
            }
        }
    }
    std::cout << "Barcode verification: frames=" << numbers.size() << " first=" << numbers.front()
              << " last=" << numbers.back() << " duplicates=" << duplicates << " gaps=" << gaps
              << " nonConsecutive=" << nonConsecutive << "\n";
    std::cout << "Sample sequence: ";
    const size_t show = std::min<size_t>(numbers.size(), 20U);
    for (size_t i = 0U; i < show; ++i) {
        if (i > 0U) std::cout << ",";
        std::cout << numbers[i];
    }
    if (numbers.size() > show) std::cout << ",...," << numbers.back();
    std::cout << "\n";
    return (nonConsecutive == 0U && numbers.back() > numbers.front()) ? 0 : 1;
}

std::optional<std::vector<Bytes>> rebuildBlock(uint32_t dataShards, uint32_t shardBytes,
                                               const std::map<uint32_t, Bytes>& data,
                                               const std::map<uint32_t, Bytes>& parity) {
    std::vector<uint32_t> missing;
    for (uint32_t p = 0U; p < dataShards; ++p) {
        if (!data.contains(p)) missing.push_back(p);
    }
    if (parity.size() < missing.size()) return std::nullopt;

    std::vector<std::pair<Bytes, Bytes>> rows;
    rows.reserve(missing.size());
    for (const auto& [row, shard] : parity) {
        if (rows.size() == missing.size()) break;
        Bytes right = shard;
        for (const auto& [pos, known] : data) {
            gfMultiplyAddScalar(right.data(), known.data(), shardBytes,
                                parityCoefficient(row, pos));
        }
        Bytes left;
        left.reserve(missing.size());
        for (const uint32_t p : missing) left.push_back(parityCoefficient(row, p));
        rows.emplace_back(std::move(left), std::move(right));
    }

    const auto scale = [](Bytes& buf, uint8_t factor) {
        for (uint8_t& b : buf) b = gfMultiply(b, factor);
    };
    for (size_t pivot = 0U; pivot < rows.size(); ++pivot) {
        size_t from = pivot;
        while (from < rows.size() && rows[from].first[pivot] == 0U) ++from;
        if (from == rows.size()) return std::nullopt;
        std::swap(rows[pivot], rows[from]);
        const uint8_t inv = gfInverse(rows[pivot].first[pivot]);
        scale(rows[pivot].first, inv);
        scale(rows[pivot].second, inv);
        for (size_t other = 0U; other < rows.size(); ++other) {
            const uint8_t factor = rows[other].first[pivot];
            if (other == pivot || factor == 0U) continue;
            gfMultiplyAddScalar(rows[other].first.data(), rows[pivot].first.data(), missing.size(),
                                factor);
            gfMultiplyAddScalar(rows[other].second.data(), rows[pivot].second.data(), shardBytes,
                                factor);
        }
    }

    std::vector<Bytes> out(dataShards);
    for (const auto& [pos, shard] : data) out[pos] = shard;
    for (size_t i = 0U; i < missing.size(); ++i) out[missing[i]] = std::move(rows[i].second);
    return out;
}

class UdpSocket {
  public:
    UdpSocket() = default;
    ~UdpSocket() { close(); }
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    bool open(const std::string& bindIp) {
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ == INVALID_SOCKET) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
        }
        if (bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            close();
            return false;
        }
        socklen_t len = sizeof(addr);
        if (getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            close();
            return false;
        }
        port_ = ntohs(addr.sin_port);
        const int rcvBuf = 4 * 1024 * 1024;
        if (setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf),
                       sizeof(rcvBuf)) != 0) {
            // Best-effort larger receive buffer.
        }
        netDisableUdpConnReset(sock_);
        netSetNonBlocking(sock_, true);
        return true;
    }

    void close() {
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }

    uint16_t port() const noexcept { return port_; }

    bool sendTo(const std::string& ip, uint16_t port, std::span<const uint8_t> bytes) const {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        if (inet_pton(AF_INET, ip.c_str(), &to.sin_addr) != 1) return false;
        const auto sent =
            sendto(sock_, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()),
                   0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        return sent >= 0 && static_cast<size_t>(sent) == bytes.size();
    }

    std::optional<Bytes> receive(int waitMs) const {
#ifdef _WIN32
        WSAPOLLFD pfd{sock_, POLLRDNORM, 0};
        if (WSAPoll(&pfd, 1, waitMs) <= 0) return std::nullopt;
#else
        pollfd pfd{sock_, POLLIN, 0};
        if (poll(&pfd, 1, waitMs) <= 0) return std::nullopt;
#endif
        Bytes buf(2048U);
        const auto got = recvfrom(sock_, reinterpret_cast<char*>(buf.data()),
                                  static_cast<int>(buf.size()), 0, nullptr, nullptr);
        if (got <= 0) return std::nullopt;
        buf.resize(static_cast<size_t>(got));
        return buf;
    }

  private:
    SOCKET sock_ = INVALID_SOCKET;
    uint16_t port_ = 0U;
};

struct StreamInfo {
    uint32_t id = 0U;
    uint16_t hostPort = 0U;
    StreamSalt salt{};
    MediaCipher cipher = MediaCipher::ChaCha20Poly1305;
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t fps = 60U;
    uint32_t reportEveryFrames = 1U;
    bool hasAudio = false;
};

class ReferenceReceiver {
  public:
    ReferenceReceiver(VideoCodec codec, uint32_t reportEveryFrames,
                      const std::string& dumpPath, double dumpSecs)
        : codec_(codec), reportEveryFrames_(std::max(1U, reportEveryFrames)), dumpSecs_(dumpSecs) {
        if (!dumpPath.empty()) {
            dump_.open(dumpPath, std::ios::binary | std::ios::trunc);
        }
    }

    static constexpr uint64_t LATE_AFTER_US = 1'000ULL;
    static constexpr uint64_t REPORT_AT_LEAST_US = 100'000ULL;
    static constexpr uint64_t SIMULATED_DECODE_US = 2'000ULL;

    struct Stats {
        uint64_t framesDecoded = 0ULL;
        uint64_t keyframes = 0ULL;
        uint64_t repairedFrames = 0ULL;
        uint64_t repairShards = 0ULL;
        uint64_t invalidAccessUnits = 0ULL;
        uint64_t reorderingFailures = 0ULL;
        uint64_t audioPackets = 0ULL;
        uint64_t audioGaps = 0ULL;
        uint64_t bytesReceived = 0ULL;
        uint64_t packetsAccepted = 0ULL;
        uint64_t packetsLostBySeq = 0ULL;
        uint64_t packetsInjectedDrop = 0ULL;
        uint64_t reportsSent = 0ULL;
        uint64_t dumpFrames = 0ULL;
        uint64_t dumpBytes = 0ULL;
        double lastRttMs = 0.0;
        bool hasFirstFrame = false;
        double firstDecodableMs = 0.0;
        bool ended = false;
        EndReason endReason = EndReason::None;
    };

    void onDatagram(uint64_t nowUs, uint64_t packetNumber, std::span<const uint8_t> inner,
                    size_t wireBytes, Clock::time_point postStart) {
        stats_.bytesReceived += wireBytes;
        countPacket(nowUs, packetNumber);

        if (const auto idle = decodeIdle(inner)) {
            echo(nowUs, idle->sendTimeUs);
            sawFrame(nowUs, idle->newestFrame);
            newerSeenUs_.try_emplace(idle->newestFrame, nowUs);
            return;
        }
        if (const auto audio = decodeAudio(inner)) {
            if (lastAudioSeq_ != 0U && audio->header.seq != lastAudioSeq_ + 1U) {
                ++stats_.audioGaps;
            }
            lastAudioSeq_ = audio->header.seq;
            ++stats_.audioPackets;
            return;
        }
        if (const auto pong = decodePong(inner)) {
            if (nowUs >= pong->clientTimeUs) {
                const uint64_t totalUs = nowUs - pong->clientTimeUs;
                const uint64_t hostHoldUs = (pong->hostSendUs >= pong->hostReceiveUs)
                                                ? (pong->hostSendUs - pong->hostReceiveUs)
                                                : 0ULL;
                const uint64_t rttUs = (totalUs > hostHoldUs) ? (totalUs - hostHoldUs) : 0ULL;
                stats_.lastRttMs = static_cast<double>(rttUs) / 1000.0;
            }
            return;
        }
        if (const auto end = decodeEnd(inner)) {
            stats_.ended = true;
            stats_.endReason = static_cast<EndReason>(end->reason);
            return;
        }

        const auto video = decodeVideo(inner);
        if (!video) return;

        echo(nowUs, video->header.sendTimeUs);
        const uint32_t frameNo = video->header.frame;
        sawFrame(nowUs, frameNo);
        if ((video->header.flags & VIDEO_FLAG_REPAIR) != 0U) {
            ++stats_.repairShards;
        }
        if (frameNo <= droppedThrough_ || decoded_.contains(frameNo)) return;

        Frame& frame = frames_[frameNo];
        if (frame.packets == 0U) {
            frame.header = video->header;
            frame.plan = video->plan;
            frame.firstArrivalUs = nowUs;
            frame.data.resize(video->plan.blocks);
            frame.parity.resize(video->plan.blocks);
        }
        ++frame.packets;
        const uint32_t shard = video->header.shard;
        const uint32_t block = frame.plan.blockOf(shard);
        Bytes bytes(video->shard.begin(), video->shard.end());
        bytes.resize(frame.plan.shardBytes, 0U);
        if (shard < frame.plan.dataShards) {
            frame.data[block][frame.plan.positionOf(shard)] = std::move(bytes);
        } else {
            frame.parity[block][frame.plan.rowOf(shard)] = std::move(bytes);
        }

        if (!frame.complete && missing(frame).second == 0U) {
            frame.complete = true;
            ++completedSinceReport_;
            timing_.insert(timing_.begin(),
                           {frameNo, static_cast<uint32_t>(nowUs & UINT32_MAX),
                            saturated(nowUs - frame.firstArrivalUs),
                            static_cast<uint16_t>(std::min<uint32_t>(frame.packets, UINT16_MAX))});
            if (timing_.size() > REPORT_MAX_TIMINGS) timing_.pop_back();
            decodeWhatCan(nowUs, postStart);
            if (completedSinceReport_ >= reportEveryFrames_) reportDue_ = true;
        }
    }

    std::optional<ReportMessage> tickReport(uint64_t nowUs) {
        if (stats_.ended) return std::nullopt;
        const std::optional<uint32_t> late = oldestLate(nowUs);
        if (late && *late != lastGap_) reportDue_ = true;
        lastGap_ = late.value_or(0U);
        if (needKeyframe_ && !toldNeedKeyframe_) reportDue_ = true;
        toldNeedKeyframe_ = needKeyframe_;
        if (nowUs - lastReportUs_ >= REPORT_AT_LEAST_US) reportDue_ = true;
        if (!reportDue_ || stats_.packetsAccepted == 0ULL) return std::nullopt;
        reportDue_ = false;
        lastReportUs_ = nowUs;
        completedSinceReport_ = 0U;
        ++stats_.reportsSent;
        return buildReport(nowUs, late);
    }

    void noteInjectedDrop() noexcept { ++stats_.packetsInjectedDrop; }
    const Stats& stats() const noexcept { return stats_; }

  private:
    struct Frame {
        VideoHeader header;
        ShardPlan plan;
        uint64_t firstArrivalUs = 0ULL;
        uint32_t packets = 0U;
        bool complete = false;
        std::vector<std::map<uint32_t, Bytes>> data;
        std::vector<std::map<uint32_t, Bytes>> parity;
    };

    static uint16_t saturated(uint64_t value) noexcept {
        return static_cast<uint16_t>(std::min<uint64_t>(value, UINT16_MAX));
    }

    static std::pair<std::vector<uint8_t>, uint32_t> missing(const Frame& frame) {
        std::vector<uint8_t> perBlock;
        perBlock.reserve(frame.plan.blocks);
        uint32_t total = 0U;
        for (uint32_t b = 0U; b < frame.plan.blocks; ++b) {
            const size_t have = frame.data[b].size() + frame.parity[b].size();
            const uint32_t need = frame.plan.blockDataShards(b);
            const auto miss = static_cast<uint8_t>(have < need ? need - have : 0U);
            perBlock.push_back(miss);
            total += miss;
        }
        return {perBlock, total};
    }

    void countPacket(uint64_t nowUs, uint64_t number) {
        ++stats_.packetsAccepted;
        if (stats_.packetsAccepted == 1ULL || number > highestPacket_) {
            if (stats_.packetsAccepted > 1ULL && number > highestPacket_ + 1ULL) {
                const uint64_t gap = number - highestPacket_ - 1ULL;
                stats_.packetsLostBySeq += gap;
                runs_.push_back({nowUs, gap});
            }
            highestPacket_ = number;
        }
        while (!runs_.empty() && nowUs - runs_.front().first > 1'000'000ULL) {
            runs_.pop_front();
        }
    }

    void echo(uint64_t nowUs, uint32_t sendTimeUs) noexcept {
        echoSendTimeUs_ = sendTimeUs;
        echoAtUs_ = nowUs;
        echoed_ = true;
    }

    void sawFrame(uint64_t nowUs, uint32_t frame) {
        for (; highestFrame_ < frame; ++highestFrame_) {
            if (highestFrame_ != 0U) newerSeenUs_[highestFrame_] = nowUs;
        }
    }

    std::optional<uint32_t> oldestLate(uint64_t nowUs) const {
        for (uint32_t f = std::max(droppedThrough_, newestDecoded_) + 1U; f <= highestFrame_; ++f) {
            const auto it = frames_.find(f);
            if (it != frames_.end() && it->second.complete) continue;
            const auto seen = newerSeenUs_.find(f);
            if (seen != newerSeenUs_.end() && nowUs - seen->second >= LATE_AFTER_US) return f;
        }
        return std::nullopt;
    }

    void decodeWhatCan(uint64_t nowUs, Clock::time_point postStart) {
        for (auto it = frames_.begin(); it != frames_.end();) {
            const uint32_t frameNo = it->first;
            const Frame& frame = it->second;
            const bool isKeyframe = (frame.header.flags & VIDEO_FLAG_KEYFRAME) != 0U;
            const bool canPredict = !needKeyframe_ && decoded_.contains(frame.header.refFrame);
            if (!frame.complete || !(isKeyframe || canPredict)) {
                ++it;
                continue;
            }

            bool usedParity = false;
            Bytes assembled(size_t{frame.plan.dataShards} * size_t{frame.plan.shardBytes});
            bool rebuiltOk = true;
            for (uint32_t b = 0U; b < frame.plan.blocks; ++b) {
                if (frame.data[b].size() < frame.plan.blockDataShards(b)) usedParity = true;
                const auto block = rebuildBlock(frame.plan.blockDataShards(b),
                                                frame.plan.shardBytes, frame.data[b],
                                                frame.parity[b]);
                if (!block) {
                    rebuiltOk = false;
                    break;
                }
                for (uint32_t p = 0U; p < block->size(); ++p) {
                    std::copy((*block)[p].begin(), (*block)[p].end(),
                              assembled.begin() +
                                  static_cast<std::ptrdiff_t>(
                                      frame.plan.offsetOf(frame.plan.dataShardAt(b, p))));
                }
            }
            assembled.resize(frame.plan.frameBytes);

            if (!rebuiltOk || !isValidAnnexBAccessUnit(codec_, assembled, isKeyframe)) {
                ++stats_.invalidAccessUnits;
            }
            if (rebuiltOk && isKeyframe) {
                ++stats_.keyframes;
                if (whatReordering(codec_, assembled) != Reordering::SaysNone) {
                    ++stats_.reorderingFailures;
                }
                if (!stats_.hasFirstFrame) {
                    stats_.hasFirstFrame = true;
                    stats_.firstDecodableMs =
                        static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                Clock::now() - postStart)
                                                .count()) /
                        1000.0;
                    std::cout << "First decodable keyframe (frame=" << frameNo
                              << ", bytes=" << assembled.size() << ") arrived in " << std::fixed
                              << std::setprecision(2) << stats_.firstDecodableMs << " ms\n"
                              << std::flush;
                }
            }
            if (usedParity && rebuiltOk) ++stats_.repairedFrames;

            if (rebuiltOk && dump_.is_open()) {
                if (!dumpStarted_ && isKeyframe) {
                    dumpStarted_ = true;
                    dumpEndUs_ =
                        nowUs + static_cast<uint64_t>(std::max(0.0, dumpSecs_) * 1'000'000.0);
                }
                if (dumpStarted_ && nowUs <= dumpEndUs_) {
                    dump_.write(reinterpret_cast<const char*>(assembled.data()),
                                static_cast<std::streamsize>(assembled.size()));
                    ++stats_.dumpFrames;
                    stats_.dumpBytes += assembled.size();
                } else if (dumpStarted_ && nowUs > dumpEndUs_) {
                    dump_.flush();
                    dump_.close();
                }
            }

            if (isKeyframe) needKeyframe_ = false;
            decoded_.insert(frameNo);
            recentDecoded_.push_back(frameNo);
            while (recentDecoded_.size() > 64U) recentDecoded_.pop_front();
            ++stats_.framesDecoded;
            newestDecoded_ = frameNo;
            droppedThrough_ = frameNo;
            frames_.erase(frames_.begin(), std::next(it));
            it = frames_.begin();
        }
    }

    ReportMessage buildReport(uint64_t nowUs, const std::optional<uint32_t>& late) const {
        ReportMessage out;
        out.ackFrame = newestDecoded_;
        for (const uint32_t f : recentDecoded_) {
            if (f < out.ackFrame) {
                const uint32_t back = out.ackFrame - f;
                if (back >= 1U && back <= 32U) out.ackMask |= (1U << (back - 1U));
            }
        }
        out.behind = false;
        out.highestFrame = highestFrame_;
        out.highestPacket = static_cast<uint32_t>(highestPacket_ & UINT32_MAX);
        out.receivedPackets = static_cast<uint32_t>(stats_.packetsAccepted & UINT32_MAX);
        out.echoSendTimeUs = echoSendTimeUs_;
        out.echoArrivalUs = echoed_ ? static_cast<uint32_t>(echoAtUs_ & UINT32_MAX) : 0U;
        out.holdUs = echoed_ ? saturated(nowUs - echoAtUs_) : REPORT_FIELD_SATURATED;
        uint64_t longest = 0ULL;
        for (const auto& [atUs, len] : runs_) longest = std::max(longest, len);
        out.maxLossRun = saturated(longest);
        out.pipelineUs = saturated(SIMULATED_DECODE_US);
        out.decode10us = static_cast<uint16_t>(SIMULATED_DECODE_US / 10ULL);
        out.timingCount = static_cast<uint8_t>(timing_.size());
        std::copy(timing_.begin(), timing_.end(), out.timing.begin());
        out.needKeyframe = needKeyframe_;
        if (late) {
            out.gap = true;
            out.gapFrame = *late;
            const auto it = frames_.find(*late);
            if (it != frames_.end()) {
                const std::vector<uint8_t> need = missing(it->second).first;
                out.neededCount =
                    static_cast<uint8_t>(std::min<size_t>(need.size(), REPORT_MAX_NEEDED));
                std::copy_n(need.begin(), out.neededCount, out.needed.begin());
            }
        }
        return out;
    }

    VideoCodec codec_;
    uint32_t reportEveryFrames_;
    double dumpSecs_ = 0.0;
    std::ofstream dump_;
    bool dumpStarted_ = false;
    uint64_t dumpEndUs_ = 0ULL;

    std::map<uint32_t, Frame> frames_;
    std::set<uint32_t> decoded_;
    std::deque<uint32_t> recentDecoded_;
    std::map<uint32_t, uint64_t> newerSeenUs_;
    std::vector<FrameTiming> timing_;
    std::deque<std::pair<uint64_t, uint64_t>> runs_;
    uint64_t highestPacket_ = 0ULL;
    uint64_t lastReportUs_ = 0ULL;
    uint64_t echoAtUs_ = 0ULL;
    uint32_t echoSendTimeUs_ = 0U;
    uint32_t highestFrame_ = 0U;
    uint32_t droppedThrough_ = 0U;
    uint32_t newestDecoded_ = 0U;
    uint32_t completedSinceReport_ = 0U;
    uint32_t lastGap_ = 0U;
    uint32_t lastAudioSeq_ = 0U;
    bool needKeyframe_ = true;
    bool toldNeedKeyframe_ = false;
    bool reportDue_ = false;
    bool echoed_ = false;
    Stats stats_;
};

httplib::Headers authHeaders(const std::string& deviceId, const MediaKeyBytes& pairingKey) {
    return {
        {"X-Device-Id", deviceId},
        {"X-Hmac-Proof", computeHmacProof(pairingKey.data(), deviceId)},
    };
}

bool pairWithSatellite(httplib::SSLClient& client, const Options& opt, MediaKeyBytes& outKey) {
    satellite::JsonOut req;
    req["deviceId"] = opt.deviceId;
    req["deviceName"] = opt.deviceName;
    req["pin"] = opt.pin;
    req["protocolVersion"] = PROTOCOL_VERSION;
    const auto res = client.Post("/api/pair", satellite::jsonDump(req), "application/json");
    if (!res || res->status != 200) {
        std::cerr << "POST /api/pair failed (status=" << (res ? res->status : -1) << ")\n";
        return false;
    }
    satellite::Json body;
    if (!satellite::jsonParse(res->body, body) || !satellite::jsonBool(body, "ok")) {
        std::cerr << "Pairing rejected: " << res->body << "\n";
        return false;
    }
    const std::string keyHex = satellite::jsonStr(body, "sharedKey");
    if (!decodeHexBytes(keyHex, outKey.data(), outKey.size())) {
        std::cerr << "Pairing response missing valid sharedKey\n";
        return false;
    }
    std::cout << "Paired deviceId=" << opt.deviceId << "\n";
    return true;
}

struct SessionInfo {
    std::string connectionId;
    uint32_t token = 0U;
    std::array<uint8_t, CRYPTO_KEY_SIZE> sessionKey{};
};

bool openProtocol6Session(httplib::SSLClient& client, const Options& opt,
                          const MediaKeyBytes& pairingKey, SessionInfo& outSession) {
    satellite::JsonOut req;
    req["deviceName"] = opt.deviceName;
    req["protocolVersion"] = PROTOCOL_VERSION;
    req["controllers"] = satellite::JsonOut::array();
    satellite::JsonOut features;
    features["mouseControl"] = false;
    features["screen"] = true;
    req["hostFeatures"] = std::move(features);

    const auto res = client.Put("/api/connections", authHeaders(opt.deviceId, pairingKey),
                                satellite::jsonDump(req), "application/json");
    if (!res || res->status != 200) {
        std::cerr << "PUT /api/connections failed (status=" << (res ? res->status : -1)
                  << " body=" << (res ? res->body : "") << ")\n";
        return false;
    }
    satellite::Json body;
    if (!satellite::jsonParse(res->body, body)) {
        std::cerr << "PUT /api/connections invalid JSON\n";
        return false;
    }
    outSession.connectionId = satellite::jsonStr(body, "connectionId");
    const std::string tokenHex = satellite::jsonStr(body, "token");
    const std::string saltHex = satellite::jsonStr(body, "sessionSalt");
    std::array<uint8_t, 4> tokenBytes{};
    std::array<uint8_t, SESSION_SALT_SIZE> sessionSalt{};
    if (!decodeHexBytes(tokenHex, tokenBytes.data(), tokenBytes.size()) ||
        !decodeHexBytes(saltHex, sessionSalt.data(), sessionSalt.size())) {
        std::cerr << "PUT /api/connections missing token/sessionSalt\n";
        return false;
    }
    outSession.token = satellite::readBE32(tokenBytes.data());
    deriveSessionKey(pairingKey.data(), sessionSalt.data(), outSession.token,
                     outSession.sessionKey.data());

    const satellite::Json hf = satellite::jsonObject(body, "hostFeatures");
    const satellite::Json scr = satellite::jsonObject(hf, "screen");
    if (!satellite::jsonBool(scr, "granted")) {
        std::cerr << "Screen grant denied: " << satellite::jsonStr(scr, "reason") << "\n";
        return false;
    }
    std::cout << "Session opened connectionId=" << outSession.connectionId
              << " protocol=" << PROTOCOL_VERSION << " screenGranted=true\n";
    return true;
}

void sendControlHeartbeat(const UdpSocket& udp, const Options& opt, const SessionInfo& session,
                          uint32_t& counter) {
    std::array<uint8_t, INNER_HEADER_SIZE> pt{};
    satellite::writeBE16(pt.data(), MSG_HEARTBEAT_PING);
    satellite::writeBE16(pt.data() + 2, 0U);
    std::array<uint8_t, HEADER_SIZE + INNER_HEADER_SIZE + AUTH_TAG_SIZE> pkt{};
    const uint32_t seq = ++counter;
    satellite::writeBE32(pkt.data(), session.token);
    satellite::writeBE32(pkt.data() + 4, seq);
    unsigned long long ctLen = 0ULL;
    if (encryptPacket(session.sessionKey.data(), CRYPTO_DIR_CLIENT_TO_SERVER, seq, session.token,
                      pt.data(), pt.size(), pkt.data() + HEADER_SIZE, &ctLen)) {
        udp.sendTo(opt.host, opt.udpPort, {pkt.data(), HEADER_SIZE + static_cast<size_t>(ctLen)});
    }
}

bool startScreenStream(httplib::SSLClient& client, const Options& opt,
                       const MediaKeyBytes& pairingKey, uint16_t viewerPort,
                       const ViewerSalt& viewerSalt, StreamInfo& outStream,
                       Clock::time_point& outPostStart) {
    satellite::JsonOut req;
    req["app"] = opt.appId;
    req["video"] = "self";
    req["audio"] = opt.audio ? "picture" : "none";

    satellite::JsonOut viewer;
    viewer["port"] = viewerPort;
    viewer["salt"] = hexEncode(viewerSalt.data(), viewerSalt.size());

    satellite::JsonOut videoCaps = satellite::JsonOut::array();
    satellite::JsonOut primaryCodec;
    primaryCodec["codec"] = (opt.codec == VideoCodec::Hevc) ? "hevc" : "h264";
    primaryCodec["maxWidth"] = opt.width;
    primaryCodec["maxHeight"] = opt.height;
    primaryCodec["maxFps"] = opt.fps;
    videoCaps.push_back(std::move(primaryCodec));
    viewer["video"] = std::move(videoCaps);

    satellite::JsonOut display;
    display["width"] = opt.width;
    display["height"] = opt.height;
    display["refreshHz"] = opt.fps;
    viewer["display"] = std::move(display);

    if (opt.audio) {
        satellite::JsonOut audio;
        audio["codecs"] = satellite::JsonOut::array({"opus"});
        audio["maxChannels"] = 2;
        viewer["audio"] = std::move(audio);
    }

    viewer["aead"] = satellite::JsonOut::array({"aes256gcm", "chacha20poly1305"});
    viewer["link"] = "ethernet";
    req["viewer"] = std::move(viewer);

    outPostStart = Clock::now();
    const auto res = client.Post("/api/screen", authHeaders(opt.deviceId, pairingKey),
                                 satellite::jsonDump(req), "application/json");
    if (!res || res->status != 200) {
        std::cerr << "POST /api/screen failed (status=" << (res ? res->status : -1)
                  << " body=" << (res ? res->body : "") << ")\n";
        return false;
    }
    satellite::Json body;
    if (!satellite::jsonParse(res->body, body)) {
        std::cerr << "POST /api/screen invalid JSON\n";
        return false;
    }
    const satellite::Json stream = satellite::jsonObject(body, "stream");
    if (stream.empty()) {
        std::cerr << "POST /api/screen returned no stream: " << res->body << "\n";
        return false;
    }

    long idVal = 0;
    long portVal = 0;
    long repVal = 1;
    if (!satellite::jsonTryInt(stream, "id", idVal) ||
        !satellite::jsonTryInt(stream, "port", portVal)) {
        std::cerr << "Stream JSON missing id/port: " << res->body << "\n";
        return false;
    }
    satellite::jsonTryInt(stream, "reportEveryFrames", repVal);
    outStream.id = static_cast<uint32_t>(idVal);
    outStream.hostPort = static_cast<uint16_t>(portVal);
    outStream.reportEveryFrames = static_cast<uint32_t>(std::max<long>(1, repVal));

    const std::string saltHex = satellite::jsonStr(stream, "salt");
    if (!decodeHexBytes(saltHex, outStream.salt.data(), outStream.salt.size())) {
        std::cerr << "Stream JSON missing valid salt\n";
        return false;
    }
    const std::string aead = satellite::jsonStr(stream, "aead");
    outStream.cipher =
        (aead == "aes256gcm") ? MediaCipher::Aes256Gcm : MediaCipher::ChaCha20Poly1305;

    const satellite::Json video = satellite::jsonObject(stream, "video");
    const std::string codecStr = satellite::jsonStr(video, "codec");
    outStream.codec = (codecStr == "hevc") ? VideoCodec::Hevc : VideoCodec::H264;
    long w = 0;
    long h = 0;
    long f = 60;
    satellite::jsonTryInt(video, "width", w);
    satellite::jsonTryInt(video, "height", h);
    satellite::jsonTryInt(video, "fps", f);
    outStream.width = static_cast<uint32_t>(w);
    outStream.height = static_cast<uint32_t>(h);
    outStream.fps = static_cast<uint32_t>(f);
    outStream.hasAudio = stream.contains("audio") && !stream["audio"].is_null();

    std::cout << "Stream started id=" << outStream.id << " hostPort=" << outStream.hostPort
              << " aead=" << aead << " codec=" << codecStr << " " << outStream.width << "x"
              << outStream.height << "@" << outStream.fps << " audio="
              << (outStream.hasAudio ? "opus" : "none") << "\n"
              << std::flush;
    return true;
}

void fetchAndPrintScreenState(httplib::SSLClient& client, const Options& opt,
                              const MediaKeyBytes& pairingKey, const char* label) {
    const auto res = client.Get("/api/screen", authHeaders(opt.deviceId, pairingKey));
    std::cout << "--- GET /api/screen (" << label << ", status=" << (res ? res->status : -1)
              << ") ---\n"
              << (res ? res->body : "<no response>") << "\n"
              << std::flush;
}

int runViewerMain(int argc, char** argv) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) return 2;

    if (!opt.verifyLumaPath.empty()) {
        return runVerifyLuma(opt.verifyLumaPath, opt.verifyWidth, opt.verifyHeight);
    }

    if (sodium_init() < 0) {
        std::cerr << "sodium_init failed\n";
        return 1;
    }
    if (!netInit()) {
        std::cerr << "netInit failed\n";
        return 1;
    }
    if (std::signal(SIGINT, handleSignal) == SIG_ERR ||
        std::signal(SIGTERM, handleSignal) == SIG_ERR) {
        std::cerr << "Warning: failed to install signal handler\n";
    }

    MediaKeyBytes pairingKey{};
    httplib::SSLClient client(opt.host, opt.clientPort);
    client.enable_server_certificate_verification(false);
    client.set_connection_timeout(5, 0);
    client.set_read_timeout(5, 0);

    if (!opt.pairingKeyHex.empty()) {
        if (!decodeHexBytes(opt.pairingKeyHex, pairingKey.data(), pairingKey.size())) {
            std::cerr << "Invalid --key hex\n";
            netShutdown();
            return 2;
        }
    } else if (!opt.pin.empty()) {
        if (!pairWithSatellite(client, opt, pairingKey)) {
            netShutdown();
            return 1;
        }
    } else {
        std::cerr << "Specify --pin <4-digit> or --key <64-hex>\n";
        netShutdown();
        return 2;
    }

    SessionInfo session;
    if (!openProtocol6Session(client, opt, pairingKey, session)) {
        netShutdown();
        return 1;
    }

    if (opt.printState) fetchAndPrintScreenState(client, opt, pairingKey, "before");

    UdpSocket udp;
    const std::string bindIp = (opt.host == "127.0.0.1") ? "127.0.0.1" : "0.0.0.0";
    if (!udp.open(bindIp)) {
        std::cerr << "Failed to bind viewer UDP socket\n";
        netShutdown();
        return 1;
    }

    ViewerSalt viewerSalt{};
    randombytes_buf(viewerSalt.data(), viewerSalt.size());

    StreamInfo stream;
    Clock::time_point postStart{};
    if (!startScreenStream(client, opt, pairingKey, udp.port(), viewerSalt, stream, postStart)) {
        client.Delete("/api/connections/" + session.connectionId,
                      authHeaders(opt.deviceId, pairingKey));
        sodium_memzero(session.sessionKey.data(), session.sessionKey.size());
        netShutdown();
        return 1;
    }

    const MediaKeyBytes c2hKey = deriveMediaKey(pairingKey, stream.salt, viewerSalt,
                                                MediaDirection::ClientToHost, stream.id);
    const MediaKeyBytes h2cKey = deriveMediaKey(pairingKey, stream.salt, viewerSalt,
                                                MediaDirection::HostToClient, stream.id);
    MediaSealer sealer(stream.cipher, c2hKey, stream.id);
    MediaOpener opener(stream.cipher, h2cKey, stream.id);

    auto sendInner = [&](std::span<const uint8_t> inner) {
        Bytes dgram(inner.size() + MEDIA_OVERHEAD_BYTES);
        std::copy(inner.begin(), inner.end(), dgram.begin() + MEDIA_CLEAR_HEADER_BYTES);
        if (sealer.seal(dgram)) {
            udp.sendTo(opt.host, stream.hostPort, dgram);
        }
    };

    ReferenceReceiver rx(stream.codec, stream.reportEveryFrames, opt.dumpPath, opt.dumpSecs);
    SplitMix64 rng;
    uint32_t burstRemaining = 0U;
    uint32_t pingSeq = 0U;
    const auto streamStart = Clock::now();
    auto nowUs = [&]() -> uint64_t {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - streamStart)
                .count());
    };

    uint64_t nextPingUs = 0ULL;
    uint64_t nextHeartbeatUs = 0ULL;
    uint32_t heartbeatCounter = 0U;
    uint64_t nextLineUs = 1'000'000ULL;
    const uint64_t stopAtUs =
        opt.durationSec > 0.0 ? static_cast<uint64_t>(opt.durationSec * 1'000'000.0) : 0ULL;

    ReferenceReceiver::Stats prev = rx.stats();
    uint32_t secIndex = 0U;

    while (!gStopSignal.load(std::memory_order_relaxed) && !rx.stats().ended) {
        const uint64_t now = nowUs();
        if (stopAtUs > 0ULL && now >= stopAtUs) break;

        if (now >= nextHeartbeatUs) {
            sendControlHeartbeat(udp, opt, session, heartbeatCounter);
            nextHeartbeatUs = now + 2'000'000ULL;
        }

        if (now >= nextPingUs) {
            std::array<uint8_t, PING_BYTES> pingBuf{};
            const size_t n = encodePing({++pingSeq, now}, pingBuf);
            sendInner({pingBuf.data(), n});
            nextPingUs = now + (rx.stats().packetsAccepted == 0ULL ? 50'000ULL : 1'000'000ULL);
        }

        for (int batch = 0; batch < 64; ++batch) {
            std::optional<Bytes> raw = udp.receive(batch == 0 ? 5 : 0);
            if (!raw) break;

            const size_t wireBytes = raw->size();
            const auto opened = opener.open(*raw);
            if (!opened) continue;

            // Respond to PROBE even under loss injection so address verification succeeds;
            // apply simulated loss to media datagrams (VIDEO / AUDIO).
            if (const auto probe = decodeProbe(opened->inner)) {
                std::array<uint8_t, PROBE_ACK_BYTES> ack{};
                const size_t n = encodeProbeAck(
                    {probe->probeId, static_cast<uint16_t>(wireBytes), probe->token}, ack);
                sendInner({ack.data(), n});
                continue;
            }

            const MediaKind kind = mediaKindOf(opened->inner);
            if (kind == MediaKind::Video || kind == MediaKind::Audio) {
                bool drop = false;
                if (burstRemaining > 0U) {
                    --burstRemaining;
                    drop = true;
                } else if (opt.burstLossPct > 0.0) {
                    const double pStart =
                        (opt.burstLossPct / 100.0) / static_cast<double>(opt.burstLen);
                    if (rng.unit() < pStart) {
                        burstRemaining = opt.burstLen - 1U;
                        drop = true;
                    }
                }
                if (!drop && opt.lossPct > 0.0 && rng.unit() < (opt.lossPct / 100.0)) {
                    drop = true;
                }
                if (drop) {
                    rx.noteInjectedDrop();
                    continue;
                }
            }

            const uint64_t rxNow = nowUs();
            rx.onDatagram(rxNow, opened->packetNumber, opened->inner, wireBytes, postStart);
            if (const auto rep = rx.tickReport(rxNow)) {
                std::array<uint8_t, REPORT_MAX_BYTES> repBuf{};
                const size_t n = encodeReport(*rep, repBuf);
                sendInner({repBuf.data(), n});
            }
        }

        const uint64_t tickNow = nowUs();
        if (const auto rep = rx.tickReport(tickNow)) {
            std::array<uint8_t, REPORT_MAX_BYTES> repBuf{};
            const size_t n = encodeReport(*rep, repBuf);
            sendInner({repBuf.data(), n});
        }

        if (tickNow >= nextLineUs) {
            ++secIndex;
            const ReferenceReceiver::Stats cur = rx.stats();
            const uint64_t dFrames = cur.framesDecoded - prev.framesDecoded;
            const uint64_t dKf = cur.keyframes - prev.keyframes;
            const uint64_t dRepFrames = cur.repairedFrames - prev.repairedFrames;
            const uint64_t dRepShards = cur.repairShards - prev.repairShards;
            const uint64_t dInv = cur.invalidAccessUnits - prev.invalidAccessUnits;
            const uint64_t dBytes = cur.bytesReceived - prev.bytesReceived;
            const uint64_t dAcc = cur.packetsAccepted - prev.packetsAccepted;
            const uint64_t dLost = cur.packetsLostBySeq - prev.packetsLostBySeq;
            const uint64_t dAudio = cur.audioPackets - prev.audioPackets;
            const double lossPct =
                (dAcc + dLost > 0ULL)
                    ? (100.0 * static_cast<double>(dLost) / static_cast<double>(dAcc + dLost))
                    : 0.0;
            const uint64_t kbps = (dBytes * 8ULL) / 1000ULL;

            std::cout << "[t=" << std::setw(2) << secIndex << "s] frames=" << std::setw(4)
                      << cur.framesDecoded << " (" << std::setw(2) << dFrames << "/s) kf=" << dKf
                      << " repairs=" << dRepFrames << " (shards=" << dRepShards << ")"
                      << " invalidAU=" << dInv << " loss=" << std::fixed << std::setprecision(1)
                      << lossPct << "% rtt=" << std::setprecision(2) << cur.lastRttMs
                      << "ms kbps=" << kbps << " audio=" << dAudio << "\n"
                      << std::flush;
            prev = cur;
            nextLineUs += 1'000'000ULL;
        }
    }

    const ReferenceReceiver::Stats finalStats = rx.stats();
    if (finalStats.ended) {
        std::cout << "END reason=" << endReasonName(finalStats.endReason)
                  << " (code=" << static_cast<uint32_t>(finalStats.endReason) << ")\n"
                  << std::flush;
    }

    std::cout << "Summary: frames=" << finalStats.framesDecoded
              << " keyframes=" << finalStats.keyframes
              << " repairedFrames=" << finalStats.repairedFrames
              << " repairShards=" << finalStats.repairShards
              << " invalidAU=" << finalStats.invalidAccessUnits
              << " reorderingFail=" << finalStats.reorderingFailures
              << " audio=" << finalStats.audioPackets
              << " reports=" << finalStats.reportsSent
              << " firstDecodableMs=" << std::fixed << std::setprecision(2)
              << finalStats.firstDecodableMs;
    if (!opt.dumpPath.empty()) {
        std::cout << " dumpFrames=" << finalStats.dumpFrames
                  << " dumpBytes=" << finalStats.dumpBytes;
    }
    std::cout << "\n" << std::flush;

    if (opt.printState || finalStats.ended) {
        fetchAndPrintScreenState(client, opt, pairingKey, "after");
    }

    if (opt.stopOnExit && !finalStats.ended) {
        satellite::JsonOut stopReq;
        stopReq["video"] = "none";
        stopReq["audio"] = "none";
        client.Post("/api/screen", authHeaders(opt.deviceId, pairingKey),
                    satellite::jsonDump(stopReq), "application/json");
    }
    client.Delete("/api/connections/" + session.connectionId,
                  authHeaders(opt.deviceId, pairingKey));

    sodium_memzero(session.sessionKey.data(), session.sessionKey.size());
    sodium_memzero(pairingKey.data(), pairingKey.size());
    netShutdown();

    if (finalStats.invalidAccessUnits > 0ULL || finalStats.reorderingFailures > 0ULL) return 1;
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return runViewerMain(argc, argv);
    } catch (const std::exception& ex) {
        std::cerr << "Fatal: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "Fatal: unknown exception\n";
        return 1;
    }
}
