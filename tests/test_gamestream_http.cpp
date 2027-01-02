// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif

#include "gamestream/gs_http_server.h"
#include "gamestream/gs_mdns.h"
#include "net/mdns_records.h"
#include "test_util.h"

#include <httplib.h>
#include <openssl/ssl.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace satellite::gamestream;

namespace {

class StubCatalog final : public IGameStreamAppCatalog {
  public:
    std::vector<AppEntry> listApps() const override {
        return {
            AppEntry{100U, "Desktop", true, true},
            AppEntry{200U, R"(Red Dead & <2> "Demo")", true, false},
        };
    }

    std::vector<uint8_t> getAppAssetPng(uint32_t appId) const override {
        if (appId == 100U) { return {0x89U, 'P', 'N', 'G', 0x0DU, 0x0AU, 0x1AU, 0x0AU}; }
        if (appId == 200U) { return {0xFFU, 0xD8U, 0xFFU, 0xE0U, 0x00U, 0x10U}; }
        if (appId == 300U) {
            return {'R', 'I', 'F', 'F', 0x24U, 0x00U, 0x00U, 0x00U, 'W', 'E', 'B', 'P'};
        }
        if (appId == 400U) { return {'<', 'h', 't', 'm', 'l', '>'}; }
        return {};
    }
};

class StubMediaBridge final : public IGameStreamMediaBridge {
  public:
    bool startSession(const LaunchRequest& request) override {
        lastLaunch = request;
        activeAppId = request.appId;
        ++startCount;
        return true;
    }
    bool applyStreamParams(const RtspSessionParams&) override { return true; }
    void stopSession() override {
        activeAppId = 0U;
        ++stopCount;
    }
    uint32_t currentAppId() const override { return activeAppId; }
    void onVideoFeedback(const VideoFeedbackEvent&) noexcept override {}

    LaunchRequest lastLaunch{};
    uint32_t activeAppId = 0U;
    int startCount = 0;
    int stopCount = 0;
};

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_http", [] {
        GameStreamTrustStore trustStore;
        EXPECT(trustStore.initialize());
        GameStreamPairing pairing(trustStore);
        StubCatalog catalog;
        StubMediaBridge media;

        HostIdentity id;
        id.hostName = "Den-PC";
        id.uniqueId = "11111111-2222-3333-4444-555555555555";
        id.macAddress = "AA:BB:CC:DD:EE:FF";
        id.localIp = "192.168.1.20";
        id.codecModeSupport = SCM_H264 | SCM_HEVC | SCM_HEVC_MAIN10 | SCM_AV1_MAIN8 |
                              SCM_AV1_MAIN10 | SCM_HEVC_REXT10_444;

        GameStreamHttpRouter router(id, trustStore, pairing, &catalog, &media);

        const auto c1Id = satellite::net::makeCertificate("Primary-Client");
        const auto c2Id = satellite::net::makeCertificate("Secondary-Client");
        const auto strangerId = satellite::net::makeCertificate("Unpaired-Client");
        EXPECT(c1Id.has_value() && c2Id.has_value() && strangerId.has_value());

        const auto p1 = trustStore.addOrUpdateClient("u1", "Steam Deck", c1Id->certPem);
        const auto p2 = trustStore.addOrUpdateClient("u2", "Guest TV", c2Id->certPem);
        const std::string strangerFp = satellite::net::certSha256Hex(strangerId->certPem);
        EXPECT(p1.has_value() && p2.has_value() && !strangerFp.empty());

        {
            TEST("HTTP /serverinfo advertises 7.1.431.-1, codecs, MAC, Apollo caps, PairStatus=0");
            GsHttpRequest req;
            req.path = "/serverinfo";
            const auto resp = router.handleHttp(req);
            EXPECT_EQ(resp.statusCode, 200);
            EXPECT(resp.body.find("<appversion>7.1.431.-1</appversion>") != std::string::npos);
            EXPECT(resp.body.find("<PairStatus>0</PairStatus>") != std::string::npos);
            EXPECT(resp.body.find("<mac>AA:BB:CC:DD:EE:FF</mac>") != std::string::npos);
            EXPECT(resp.body.find("<ServerCodecModeSupport>" + std::to_string(id.codecModeSupport) +
                                  "</ServerCodecModeSupport>") != std::string::npos);
            EXPECT(resp.body.find("<VirtualDisplaySupport>1</VirtualDisplaySupport>") !=
                   std::string::npos);
            EXPECT(resp.body.find("<DoubleRefreshSupport>1</DoubleRefreshSupport>") !=
                   std::string::npos);
            EXPECT(resp.body.find("<OtpPair>1</OtpPair>") != std::string::npos);

            // Plaintext /unpair is rejected.
            GsHttpRequest unpair;
            unpair.path = "/unpair";
            EXPECT_EQ(router.handleHttp(unpair).statusCode, 401);
        }

        {
            TEST("HTTPS rejects unpaired certificates and serves /applist + /appasset to paired");
            GsHttpRequest req;
            req.path = "/applist";
            EXPECT_EQ(router.handleHttps(req, strangerFp).statusCode, 401);

            const auto appListResp = router.handleHttps(req, p1->certFingerprintSha256);
            EXPECT_EQ(appListResp.statusCode, 200);
            EXPECT(appListResp.body.find("<AppTitle>Desktop</AppTitle>") != std::string::npos);
            EXPECT(appListResp.body.find(
                       "<AppTitle>Red Dead &amp; &lt;2&gt; &quot;Demo&quot;</AppTitle>") !=
                   std::string::npos);

            GsHttpRequest assetReq;
            assetReq.path = "/appasset";
            assetReq.query["appid"] = "100";
            const auto assetResp = router.handleHttps(assetReq, p1->certFingerprintSha256);
            EXPECT_EQ(assetResp.statusCode, 200);
            EXPECT_EQ(assetResp.contentType, std::string("image/png"));
            EXPECT_EQ(assetResp.headers.at("X-Content-Type-Options"), std::string("nosniff"));
            EXPECT_EQ(assetResp.body.size(), size_t{8});

            // B3 fix: JPEG bytes MUST be served as image/jpeg (never mislabeled image/png).
            assetReq.query["appid"] = "200";
            const auto jpegResp = router.handleHttps(assetReq, p1->certFingerprintSha256);
            EXPECT_EQ(jpegResp.statusCode, 200);
            EXPECT_EQ(jpegResp.contentType, std::string("image/jpeg"));
            EXPECT_EQ(jpegResp.headers.at("X-Content-Type-Options"), std::string("nosniff"));
            EXPECT_EQ(jpegResp.body.size(), size_t{6});

            // WebP magic bytes served as image/webp; non-image bytes rejected with 404.
            assetReq.query["appid"] = "300";
            const auto webpResp = router.handleHttps(assetReq, p1->certFingerprintSha256);
            EXPECT_EQ(webpResp.statusCode, 200);
            EXPECT_EQ(webpResp.contentType, std::string("image/webp"));

            assetReq.query["appid"] = "400";
            const auto badResp = router.handleHttps(assetReq, p1->certFingerprintSha256);
            EXPECT_EQ(badResp.statusCode, 404);
        }

        {
            TEST("HTTPS /launch passes Apollo double_refresh, virtualDisplay, HDR10, surround");
            GsHttpRequest launch;
            launch.path = "/launch";
            launch.query["appid"] = "200";
            launch.query["mode"] = "2560x1440x120";
            launch.query["rikey"] = "00112233445566778899AABBCCDDEEFF";
            launch.query["rikeyid"] = "42";
            launch.query["hdrMode"] = "1";
            launch.query["virtualDisplay"] = "1";
            launch.query["double_refresh"] = "1";
            launch.query["scaleFactor"] = "150";
            launch.query["surroundAudioInfo"] = std::to_string(SURROUND_INFO_51);

            // Secondary client defaults to PERM_VIEW_ONLY -> launch blocked!
            const auto denied = router.handleHttps(launch, p2->certFingerprintSha256);
            EXPECT_EQ(denied.statusCode, 403);
            EXPECT_EQ(media.startCount, 0);

            // Primary client (PERM_ALL) succeeds.
            const auto ok = router.handleHttps(launch, p1->certFingerprintSha256);
            EXPECT_EQ(ok.statusCode, 200);
            EXPECT(ok.body.find("<gamesession>1</gamesession>") != std::string::npos);
            EXPECT(ok.body.find("<sessionUrl0>rtspenc://192.168.1.20:48010</sessionUrl0>") !=
                   std::string::npos);
            EXPECT_EQ(media.lastLaunch.appId, 200U);
            EXPECT_EQ(media.lastLaunch.width, 2560U);
            EXPECT_EQ(media.lastLaunch.height, 1440U);
            EXPECT_EQ(media.lastLaunch.fps, 120U);
            EXPECT(media.lastLaunch.hdrMode);
            EXPECT(media.lastLaunch.virtualDisplay);
            EXPECT(media.lastLaunch.doubleRefresh);
            EXPECT_EQ(media.lastLaunch.scaleFactor, 150U);
            EXPECT_EQ(media.lastLaunch.surroundAudioInfo, SURROUND_INFO_51);

            // Secondary client CAN resume (PERM_VIEW_STREAMS).
            GsHttpRequest resume = launch;
            resume.path = "/resume";
            const auto resOk = router.handleHttps(resume, p2->certFingerprintSha256);
            EXPECT_EQ(resOk.statusCode, 200);
            EXPECT(resOk.body.find("<resume>1</resume>") != std::string::npos);

            // Secondary client CANNOT cancel until granted PERM_LAUNCH_APPS.
            GsHttpRequest cancel;
            cancel.path = "/cancel";
            EXPECT_EQ(router.handleHttps(cancel, p2->certFingerprintSha256).statusCode, 403);

            EXPECT(trustStore.setClientPermissions(p2->uuid, PERM_VIEW_ONLY | PERM_LAUNCH_APPS));
            const auto cancelOk = router.handleHttps(cancel, p2->certFingerprintSha256);
            EXPECT_EQ(cancelOk.statusCode, 200);
            EXPECT(cancelOk.body.find("<cancel>1</cancel>") != std::string::npos);
            EXPECT_EQ(media.activeAppId, 0U);
        }

        {
            TEST("_nvstream._tcp mDNS announcement and TTL=0 goodbye parse cleanly");
            const std::array<uint8_t, 4> ip = {192U, 168U, 1U, 20U};
            NvStreamMdnsInputs inputs;
            inputs.instanceName = "Den-PC";
            inputs.hostLabel = "den-pc";
            inputs.httpPort = 47989U;
            inputs.ipv4 = ip.data();

            std::array<uint8_t, 1024> pkt{};
            const size_t annLen = encodeNvStreamAnnouncement(pkt.data(), pkt.size(), inputs);
            EXPECT(annLen > 12U);
            const auto recs = mdns::readResponse(std::span<const uint8_t>(pkt.data(), annLen));
            EXPECT(recs.has_value());
            EXPECT_EQ(recs->size(), size_t{4}); // PTR, SRV, TXT, A
            bool sawPtr = false;
            bool sawSrv = false;
            bool sawAddr = false;
            for (const auto& r : *recs) {
                EXPECT(r.ttlS > 0U);
                if (std::holds_alternative<mdns::PointerData>(r.data)) { sawPtr = true; }
                if (const auto* srv = std::get_if<mdns::ServiceData>(&r.data)) {
                    sawSrv = (srv->port == 47989U);
                }
                if (std::holds_alternative<mdns::AddressData>(r.data)) { sawAddr = true; }
            }
            EXPECT(sawPtr && sawSrv && sawAddr);

            const size_t byeLen = encodeNvStreamGoodbye(pkt.data(), pkt.size(), inputs);
            EXPECT(byeLen > 12U);
            const auto byeRecs = mdns::readResponse(std::span<const uint8_t>(pkt.data(), byeLen));
            EXPECT(byeRecs.has_value() && byeRecs->size() == 4U);
            for (const auto& r : *byeRecs) { EXPECT_EQ(r.ttlS, 0U); }
        }

        {
            TEST("live loopback HTTP + mTLS HTTPS server authenticates client cert");
            GameStreamHttpServer server(router, trustStore);
            EXPECT(server.start("127.0.0.1", 0U, 0U));
            EXPECT(server.boundHttpPort() > 0U);
            EXPECT(server.boundHttpsPort() > 0U);

            // Plaintext HTTP /serverinfo
            httplib::Client httpCli("127.0.0.1", static_cast<int>(server.boundHttpPort()));
            const auto httpRes = httpCli.Get("/serverinfo");
            EXPECT(httpRes && httpRes->status == 200);
            EXPECT(httpRes->body.find("<PairStatus>0</PairStatus>") != std::string::npos);

            // mTLS HTTPS /serverinfo presenting p1's client certificate.
            const auto tmpDir =
                std::filesystem::temp_directory_path() / "satellite_test_gs_http_mtls";
            std::filesystem::create_directories(tmpDir);
            const auto cliCertPath = tmpDir / "cli.pem";
            const auto cliKeyPath = tmpDir / "cli.key";
            {
                std::ofstream cf(cliCertPath, std::ios::binary);
                cf << c1Id->certPem;
                std::ofstream kf(cliKeyPath, std::ios::binary);
                kf << c1Id->keyPem;
            }

            httplib::SSLClient httpsCli("127.0.0.1", static_cast<int>(server.boundHttpsPort()),
                                        cliCertPath.string(), cliKeyPath.string());
            httpsCli.enable_server_certificate_verification(false);
            const auto httpsRes = httpsCli.Get("/serverinfo");
            EXPECT(httpsRes && httpsRes->status == 200);
            EXPECT(httpsRes->body.find("<PairStatus>1</PairStatus>") != std::string::npos);
            EXPECT(httpsRes->body.find("<Permission>" + std::to_string(PERM_ALL) +
                                       "</Permission>") != std::string::npos);

            server.stop();
            satellite::test::removeTestDir(tmpDir);
        }
    });
}
