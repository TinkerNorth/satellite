// SPDX-License-Identifier: LGPL-3.0-or-later
//
// dish_bench - PC-side latency/throughput benchmark for the satellite receive path.
//
// What it does
// ------------
// Pretends to be a paired "dish" client: opens an encrypted protocol-1 session
// (PUT /api/connections over HTTPS), then streams MSG_GAMEPAD_DATA packets to the
// UDP data plane while a co-located XInput reader watches the resulting ViGEm
// virtual pad. Sender and reader share one QueryPerformanceCounter clock, so the
// ENTIRE receive-side chain is timed end to end without any cross-device sync:
//
//   sendto -> [loopback UDP] -> recvfrom -> decrypt -> parse -> ViGEm submit
//          -> ViGEmBus driver -> XInput-visible
//
// Each packet carries a 16-bit sequence number embedded in the right-stick X axis
// (an axis the satellite passes through verbatim). The reader decodes that axis on
// every XInput packet-number change, matches it to the send timestamp, and records
// the delta. The same change events give the inter-update interval -> the exact
// metric cakama3a/Polling reports ("<3 ms").
//
// It also polls the admin telemetry (GET 127.0.0.1:9877/api/debug) for the
// server's own recv->submit timing (g_lastLoopUs) so stage 3 (server CPU work) can
// be split out from stage 4 (driver -> XInput-visible).
//
// Stages measured here (run sender+reader on the satellite PC -> loopback, net~=0):
//   stage 3  recv -> ViGEm submit returns      : telemetry lastLoopUs
//   stage 4  submit -> XInput-visible          : end_to_end - stage3 (derived)
//   poll     XInput inter-update interval        : cakama3a-equivalent cadence
//   e2e      sendto -> XInput-visible           : full receive-side pipeline
//
// The device-side stages (0 controller/USB poll, 1 Android hot path, 2 network)
// are measured separately on the phone; see tools/bench/README.md.
//
// Build: cmake --build <build dir> --target dish_bench

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <xinput.h>

#include <httplib.h>
#include <sodium.h>

#include "core/byte_order.h"
#include "core/checked_io.h"
#include "core/file_util.h"
#include "core/json.h"
#include "core/types.h"         // GamepadReport, CRYPTO_*, MSG sizes
#include "net/session_crypto.h" // deriveSessionKey, computeHmacProof, encryptPacket

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---- protocol constants (MSG_GAMEPAD_DATA comes from core/types.h) ----------
static constexpr int OUTER_HEADER = 8; // token(4 BE) + counter(4 BE)
static constexpr int INNER_HEADER = 4; // msgType(2 BE) + msgLen(2 BE)

// ---- timing -----------------------------------------------------------------
static double g_qpcFreq = 0.0;
static inline double nowUs() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e6 / g_qpcFreq;
}

// ---- small helpers ----------------------------------------------------------
// To stderr: the report itself goes to stdout.
static void say(const char* line) { satellite::io::stderrWritten(std::fputs(line, stderr)); }
template <typename First, typename... More>
static void say(const char* format, First first, More... more) {
    satellite::io::stderrWritten(std::fprintf(stderr, format, first, more...));
}

static bool hexToBytes(const std::string& hex, uint8_t* out, size_t outLen) {
    if (hex.size() != outLen * 2U) return false;
    if (outLen == 0U) return true;
    size_t binLen = 0U;
    const char* end = nullptr;
    return sodium_hex2bin(out, outLen, hex.data(), hex.size(), nullptr, &binLen, &end) == 0 &&
           binLen == outLen && end == hex.data() + hex.size();
}

static bool httpGet(const std::string& host, int port, const std::string& path, int& outStatus,
                    std::string& outBody) {
    outStatus = 0;
    outBody.clear();
    httplib::Client cli(host, port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    const auto res = cli.Get(path);
    if (!res) return false;
    outStatus = res->status;
    outBody = res->body;
    return true;
}

// ---- XInput via dynamic load (avoids any import-lib ambiguity) ---------------
using PFN_XInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
static PFN_XInputGetState g_XInputGetState = nullptr;
static bool loadXInput() {
    const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    for (auto d : dlls) {
        HMODULE m = LoadLibraryW(d);
        if (m != nullptr) {
            // Through void (*)(), GCC's match-anything function type, as
            // procAddress in app_lifecycle.cpp does for -Wcast-function-type.
            using Anything = void (*)();
            g_XInputGetState = reinterpret_cast<PFN_XInputGetState>(
                reinterpret_cast<Anything>(GetProcAddress(m, "XInputGetState")));
            if (g_XInputGetState != nullptr) return true;
        }
    }
    return false;
}

// ---- shared state between sender + reader ------------------------------------
static std::atomic<bool> g_running{true};
static double g_sendTs[65536];          // sendTs[seq] = QPC us at sendto
static std::atomic<int> g_padIndex{-1}; // discovered XInput slot

struct Stats {
    std::vector<double> e2e;     // sendto -> XInput-visible (us)
    std::vector<double> pollIvl; // XInput inter-update interval (us)
};
static Stats g_stats;
static std::mutex g_statsMtx;

// ---- percentile reporting ----------------------------------------------------
struct Pctl {
    double n, mn, p50, p90, p99, mx, mean;
};
static Pctl pctl(std::vector<double> v) {
    Pctl r{0, 0, 0, 0, 0, 0, 0};
    if (v.empty()) return r;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) {
        const auto i = static_cast<size_t>(std::floor(q * (v.size() - 1) + 0.5));
        return v[std::min(i, v.size() - 1)];
    };
    double sum = 0;
    for (double x : v) sum += x;
    r.n = (double)v.size();
    r.mn = v.front();
    r.mx = v.back();
    r.p50 = at(0.50);
    r.p90 = at(0.90);
    r.p99 = at(0.99);
    r.mean = sum / v.size();
    return r;
}

// =============================================================================
// XInput reader thread: find the pad, then record every state change.
// =============================================================================
static void readerThread() {
    int idx = -1;
    DWORD lastPkt = 0;
    double lastSeenUs = 0;
    // discover which XInput slot is live
    while (g_running.load() && idx < 0) {
        for (int i = 0; i < 4; i++) {
            XINPUT_STATE s{};
            if (g_XInputGetState((DWORD)i, &s) == ERROR_SUCCESS) {
                idx = i;
                lastPkt = s.dwPacketNumber;
                g_padIndex.store(i);
                break;
            }
        }
        if (idx < 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (idx < 0) return;

    // tight read loop: spin so we don't under-sample the pad's update cadence
    while (g_running.load()) {
        XINPUT_STATE s{};
        if (g_XInputGetState((DWORD)idx, &s) != ERROR_SUCCESS) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (s.dwPacketNumber != lastPkt) {
            double t = nowUs();
            lastPkt = s.dwPacketNumber;
            const auto seq = static_cast<uint16_t>(s.Gamepad.sThumbRX); // we encoded seq here
            double sent = g_sendTs[seq];
            std::lock_guard<std::mutex> lk(g_statsMtx);
            if (sent > 0) {
                double d = t - sent;
                if (d >= 0 && d < 2e6) g_stats.e2e.push_back(d); // sanity < 2 s
            }
            if (lastSeenUs > 0) g_stats.pollIvl.push_back(t - lastSeenUs);
            lastSeenUs = t;
        }
        YieldProcessor();
    }
}

// =============================================================================
// telemetry thread: poll /api/debug for the server's recv->submit timing.
// =============================================================================
static std::vector<double> g_stage3Us; // server lastLoopUs samples
static long long g_finalSubmitOk = 0, g_finalDecryptFail = 0, g_finalReplay = 0, g_finalMaxLoop = 0;
static void telemetryThread(const std::string& adminHost, int adminPort) {
    while (g_running.load()) {
        int st = 0;
        std::string body;
        satellite::Json doc;
        if (httpGet(adminHost, adminPort, "/api/debug", st, body) && st == 200 &&
            satellite::jsonParse(body, doc) && doc.is_object()) {
            int64_t val = 0;
            if (satellite::jsonTryI64(doc, "lastLoopUs", val) && val >= 0) {
                g_stage3Us.push_back(static_cast<double>(val));
            }
            if (satellite::jsonTryI64(doc, "submitOk", val)) g_finalSubmitOk = val;
            if (satellite::jsonTryI64(doc, "decryptFail", val)) g_finalDecryptFail = val;
            if (satellite::jsonTryI64(doc, "replayDrop", val)) g_finalReplay = val;
            if (satellite::jsonTryI64(doc, "maxLoopUs", val) && val > g_finalMaxLoop) {
                g_finalMaxLoop = val; // exchange(0) on server read
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

// =============================================================================
// session setup over HTTPS
// =============================================================================
struct Session {
    uint32_t token = 0;
    uint8_t sessionKey[CRYPTO_KEY_SIZE]{};
    bool ok = false;
};
static Session openSession(const std::string& host, const std::string& deviceId,
                           const uint8_t pairingKey[CRYPTO_KEY_SIZE]) {
    Session s;
    std::string proof = computeHmacProof(pairingKey, deviceId);
    // NOTE: deviceName is intentionally omitted. The server falls back to the
    // paired record's existing name, so a bench run never renames a real device.
    satellite::JsonOut req = {
        {"protocolVersion", 1},
        {"deviceId", deviceId},
        {"hmacProof", proof},
        {"controllers", satellite::JsonOut::array({{
                            {"ctrlIdx", 0},
                            {"type", 0},
                            {"caps",
                             {{"rumble", false},
                              {"motion", false},
                              {"analogTriggers", false},
                              {"lightbar", false}}},
                            {"touchpadMode", "off"},
                        }})},
        {"hostFeatures", {{"mouseControl", false}}},
    };
    const std::string body = satellite::jsonDump(req);

    httplib::SSLClient cli(host, DEFAULT_CLIENT_PORT);
    cli.enable_server_certificate_verification(false);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    const httplib::Headers hdrs = {
        {"X-Device-Id", deviceId},
        {"X-Hmac-Proof", proof},
    };
    const auto res = cli.Put("/api/connections", hdrs, body, "application/json");
    const int st = res ? res->status : 0;
    const std::string resp = res ? res->body : std::string();
    if (st != 200) {
        say("[session] PUT /api/connections failed: HTTP %d\n%s\n", st, resp.c_str());
        return s;
    }
    satellite::Json doc;
    if (!satellite::jsonParse(resp, doc) || !doc.is_object()) {
        say("[session] invalid JSON in response: %s\n", resp.c_str());
        return s;
    }
    const std::string tokenHex = satellite::jsonStr(doc, "token");
    const std::string saltHex = satellite::jsonStr(doc, "sessionSalt");
    uint8_t tokenBytes[4]{};
    if (!hexToBytes(tokenHex, tokenBytes, sizeof(tokenBytes))) {
        say("[session] bad token in response: %s\n", resp.c_str());
        return s;
    }
    const uint32_t token = satellite::readBE32(tokenBytes);
    uint8_t salt[SESSION_SALT_SIZE]{};
    if (!hexToBytes(saltHex, salt, SESSION_SALT_SIZE)) {
        say("[session] bad sessionSalt in response: %s\n", resp.c_str());
        return s;
    }
    s.token = token;
    deriveSessionKey(pairingKey, salt, token, s.sessionKey);
    s.ok = true;
    say("[session] open: token=%08x connectionId=%s\n", token,
        satellite::jsonStr(doc, "connectionId").c_str());
    return s;
}

// build + encrypt one MSG_GAMEPAD_DATA packet, return wire bytes
static size_t buildPacket(const Session& s, uint32_t counter, uint16_t seq, uint8_t* out) {
    uint8_t inner[INNER_HEADER + 1 + sizeof(GamepadReport)];
    satellite::writeBE16(inner, MSG_GAMEPAD_DATA);
    satellite::writeBE16(inner + 2, static_cast<uint16_t>(1 + sizeof(GamepadReport)));
    inner[INNER_HEADER + 0] = 0; // ctrlIdx 0
    GamepadReport r{};
    r.sThumbRX = (int16_t)seq; // the correlation key the reader decodes
    r.sThumbLX = (int16_t)seq; // redundant copy
    std::memcpy(inner + INNER_HEADER + 1, &r, sizeof(r));

    uint8_t cipher[sizeof(inner) + 16];
    unsigned long long clen = 0;
    if (!encryptPacket(s.sessionKey, CRYPTO_DIR_CLIENT_TO_SERVER, counter, s.token, inner,
                       sizeof(inner), cipher, &clen)) {
        return 0;
    }
    satellite::writeBE32(out, s.token);
    satellite::writeBE32(out + 4, counter);
    std::memcpy(out + OUTER_HEADER, cipher, (size_t)clen);
    return OUTER_HEADER + (size_t)clen;
}

// =============================================================================
// crypto self-test against the pinned interop vector (no server needed)
// =============================================================================
static int selftest() {
    if (sodium_init() < 0) {
        printf("sodium_init failed\n");
        return 1;
    }
    uint8_t pk[CRYPTO_KEY_SIZE];
    for (int i = 0; i < CRYPTO_KEY_SIZE; i++) pk[i] = (uint8_t)(i + 1);
    uint8_t salt[SESSION_SALT_SIZE] = {0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6, 0x07, 0x18};
    uint8_t key[CRYPTO_KEY_SIZE];
    deriveSessionKey(pk, salt, 0x12345678u, key);
    char hex[CRYPTO_KEY_SIZE * 2 + 1];
    sodium_bin2hex(hex, sizeof(hex), key, sizeof(key));
    const char* want = "946f704cf07e2dde5e9995a70d3d103753b4687a7ed9656bc6481b06065a8584";
    printf("deriveSessionKey: %s\n", hex);
    printf("expected        : %s\n", want);
    bool keyOk = std::string(hex) == want;
    std::string proof = computeHmacProof(pk, "device-1");
    const char* wantProof = "05a035a10c55fdfe254c9df5df55a614ac128b123a5de225ea33b41f1d4eedde";
    printf("hmacProof       : %s\n", proof.c_str());
    printf("expected        : %s\n", wantProof);
    bool proofOk = proof == wantProof;
    printf("%s\n", (keyOk && proofOk) ? "SELFTEST PASS" : "SELFTEST FAIL");
    return (keyOk && proofOk) ? 0 : 1;
}

// read first paired (deviceId, sharedKey) from satellite config.json
static bool readConfigDevice(std::string& deviceId, std::string& keyHex) {
    wchar_t appdata[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return false;
    const std::filesystem::path path = std::filesystem::path(appdata) / "satellite" / "config.json";
    std::string text;
    if (!satellite::readFileBytes(path, text)) {
        say("[config] not found: %s\n", path.string().c_str());
        return false;
    }
    satellite::Json doc;
    if (!satellite::jsonParse(text, doc) || !doc.is_object()) return false;
    const auto it = doc.find("pairedDevices");
    if (it == doc.end() || !it->is_array() || it->empty() || !(*it)[0].is_object()) return false;
    deviceId = satellite::jsonStr((*it)[0], "id");
    keyHex = satellite::jsonStr((*it)[0], "sharedKey");
    return !deviceId.empty() && keyHex.size() == size_t{CRYPTO_KEY_SIZE} * 2;
}

static void usage() {
    printf(
        "dish_bench - satellite receive-path latency benchmark\n"
        "  dish_bench selftest                 validate crypto vs pinned vector (no server)\n"
        "  dish_bench run [opts]               run the benchmark\n"
        "options for run:\n"
        "  --host <ip>        satellite host (default 127.0.0.1; use the PC's LAN IP if remote)\n"
        "  --admin-host <ip>  admin telemetry host (default 127.0.0.1)\n"
        "  --device-id <s>    paired deviceId (default: first in config.json)\n"
        "  --key <hex64>      32-byte pairing key hex (default: from config.json)\n"
        "  --rate <hz>        send rate (default 500)\n"
        "  --secs <n>         duration seconds (default 10)\n"
        "  --csv <path>       write per-sample CSV\n");
}

// precise pacer: timeBeginPeriod(1) + spin tail
static void paceTo(double targetUs) {
    for (;;) {
        double r = targetUs - nowUs();
        if (r <= 0) return;
        if (r > 1500) {
            Sleep(1);
        } else {
            YieldProcessor();
        }
    }
}

int runBench(int argc, char** argv) {
    std::string host = "127.0.0.1", adminHost = "127.0.0.1", deviceId, keyHex, csvPath;
    int rate = 500, secs = 10;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (a == "--host") {
            host = next();
        } else if (a == "--admin-host") {
            adminHost = next();
        } else if (a == "--device-id") {
            deviceId = next();
        } else if (a == "--key") {
            keyHex = next();
        } else if (a == "--rate") {
            rate = std::stoi(next());
        } else if (a == "--secs") {
            secs = std::stoi(next());
        } else if (a == "--csv") {
            csvPath = next();
        }
    }
    if (sodium_init() < 0) {
        say("sodium_init failed\n");
        return 1;
    }
    if (deviceId.empty() || keyHex.empty()) {
        std::string cid, ckey;
        if (readConfigDevice(cid, ckey)) {
            if (deviceId.empty()) deviceId = cid;
            if (keyHex.empty()) keyHex = ckey;
            say("[config] using paired device '%s'\n", deviceId.c_str());
        }
    }
    uint8_t pairingKey[CRYPTO_KEY_SIZE]{};
    if (!hexToBytes(keyHex, pairingKey, CRYPTO_KEY_SIZE)) {
        say("no usable pairing key (pass --key <hex64> or pair a device first)\n");
        return 1;
    }
    if (!loadXInput()) say("[warn] XInput DLL not found; stage-4/poll metrics disabled\n");

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcFreq = (double)f.QuadPart;

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    Session s = openSession(host, deviceId, pairingKey);
    if (!s.ok) return 1;

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((u_short)DEFAULT_UDP_PORT);
    inet_pton(AF_INET, host.c_str(), &dst.sin_addr);

    std::memset(g_sendTs, 0, sizeof(g_sendTs));
    std::thread reader, telem(telemetryThread, adminHost, DEFAULT_WEB_PORT);
    if (g_XInputGetState != nullptr) reader = std::thread(readerThread);

    timeBeginPeriod(1);
    double startUs = nowUs();
    double interval = 1e6 / rate;
    uint32_t counter = 1;
    uint16_t seq = 1;
    uint8_t pkt[OUTER_HEADER + INNER_HEADER + 1 + sizeof(GamepadReport) + 16];
    long long sent = 0;
    double nextUs = startUs;
    say("[run] streaming %d Hz for %d s to %s:%d ...\n", rate, secs, host.c_str(),
        DEFAULT_UDP_PORT);
    while (nowUs() - startUs < secs * 1e6) {
        size_t len = buildPacket(s, counter, seq, pkt);
        g_sendTs[seq] = nowUs();
        sendto(sock, (const char*)pkt, (int)len, 0, (sockaddr*)&dst, sizeof(dst));
        counter++;
        seq++;
        if (seq == 0) seq = 1; // skip 0 so sendTs[0]==unused sentinel stays clean
        sent++;
        nextUs += interval;
        paceTo(nextUs);
    }
    timeEndPeriod(1);
    // let the last packets drain through the pipeline + one telemetry poll
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    g_running.store(false);
    if (reader.joinable()) reader.join();
    if (telem.joinable()) telem.join();
    closesocket(sock);
    WSACleanup();

    // ---- report ----
    Pctl e2e = pctl(g_stats.e2e);
    Pctl poll = pctl(g_stats.pollIvl);
    Pctl stg3 = pctl(g_stage3Us);

    printf("\n================ dish_bench results ================\n");
    printf("sent packets        : %lld @ %d Hz over %d s\n", sent, rate, secs);
    printf("server submitOk     : %lld   decryptFail: %lld   replayDrop: %lld\n", g_finalSubmitOk,
           g_finalDecryptFail, g_finalReplay);
    printf("XInput pad slot     : %d\n", g_padIndex.load());
    auto line = [](const char* name, const char* unit, const Pctl& p) {
        if (p.n == 0) {
            printf("  %-30s (no samples)\n", name);
            return;
        }
        printf("  %-30s n=%-6.0f min=%.3f p50=%.3f p90=%.3f p99=%.3f max=%.3f mean=%.3f %s\n", name,
               p.n, p.mn, p.p50, p.p90, p.p99, p.mx, p.mean, unit);
    };
    printf("\n-- receive-side chain (one PC, one clock; loopback => network~=0) --\n");
    line("stage3 recv->ViGEm submit", "ms",
         {stg3.n, stg3.mn / 1000, stg3.p50 / 1000, stg3.p90 / 1000, stg3.p99 / 1000, stg3.mx / 1000,
          stg3.mean / 1000});
    line("e2e sendto->XInput-visible", "ms",
         {e2e.n, e2e.mn / 1000, e2e.p50 / 1000, e2e.p90 / 1000, e2e.p99 / 1000, e2e.mx / 1000,
          e2e.mean / 1000});
    if (e2e.n > 0 && stg3.n > 0) {
        double s4 = (e2e.p50 - stg3.p50) / 1000.0;
        printf("  %-30s ~= %.3f ms (e2e p50 - stage3 p50)\n", "stage4 submit->visible (derived)",
               s4 < 0 ? 0 : s4);
    }
    printf("\n-- poll cadence as the PC sees it (cakama3a/Polling equivalent) --\n");
    line("XInput inter-update interval", "ms",
         {poll.n, poll.mn / 1000, poll.p50 / 1000, poll.p90 / 1000, poll.p99 / 1000, poll.mx / 1000,
          poll.mean / 1000});
    if (poll.n > 0 && poll.p50 > 0) {
        printf("  %-30s ~= %.0f Hz\n", "effective update rate", 1e6 / poll.p50);
    }
    printf("server maxLoopUs (window): %.3f ms\n", g_finalMaxLoop / 1000.0);
    printf("====================================================\n");

    if (!csvPath.empty()) {
        std::ofstream csv(csvPath, std::ios::binary);
        csv << "metric,sample_us\n" << std::fixed << std::setprecision(3);
        for (const double x : g_stats.e2e) csv << "e2e," << x << "\n";
        for (const double x : g_stats.pollIvl) csv << "poll," << x << "\n";
        for (const double x : g_stage3Us) csv << "stage3," << x << "\n";
        csv.close();
        say(csv ? "[csv] wrote %s\n" : "[csv] could not write %s\n", csvPath.c_str());
    }
    return 0;
}

static int run(int argc, char** argv) {
    const std::string cmd = argc < 2 ? "" : argv[1];
    if (cmd == "selftest") return selftest();
    if (cmd == "run") return runBench(argc, argv);
    usage();
    return 1;
}

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& error) {
        satellite::io::stderrWritten(std::fprintf(stderr, "%s\n", error.what()));
        return 1;
    }
}
