// SPDX-License-Identifier: LGPL-3.0-or-later

// Client API pairing endpoints (/api/pair, /api/pair/status, DELETE /api/pair).
#include "net/routes_client_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/hex.h"
#include "core/json.h"
#include "core/session_service.h"
#include "crypto.h"
#include "net/pairing.h"
#include "net/pairing_keys.h"
#include "net/pairing_service.h"
#include "net/routes_common.h"
#include "net/session_crypto.h"

#include <sodium.h>

#include <string>

using satellite::Json;
using satellite::JsonOut;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::client_routes {

namespace {

struct PairRequest {
    std::string deviceId;
    std::string deviceName;
    satellite::SecretText pin;
    satellite::SecretText qrSecret;
    std::string pakeSuite;
    std::string pakeMsg1;
    std::string pakeSessionId;
    satellite::SecretText pakeConfirmClient;
    satellite::SecretText clientPin;
    std::string clientPkHex;
    std::string hmacProof;
    std::string clientIP;
    long protocolVersion = PROTOCOL_VERSION;
};

PairRequest readPairRequest(const Request& req) {
    const Json body = parseBody(req.body);
    PairRequest pr;
    pr.deviceId = jsonStr(body, "deviceId");
    pr.deviceName = jsonStr(body, "deviceName");
    auto takeSecretField = [](const Json& obj, const char* key) {
        std::string raw = jsonStr(obj, key);
        return satellite::SecretText::takeAndWipe(raw);
    };
    pr.pin = takeSecretField(body, "pin");
    pr.qrSecret = takeSecretField(body, "qrSecret");
    const Json pake = jsonObject(body, "pake");
    pr.pakeSuite = jsonStr(pake, "suite");
    pr.pakeMsg1 = jsonStr(pake, "msg1");
    pr.pakeSessionId = jsonStr(pake, "pakeSessionId");
    pr.pakeConfirmClient = takeSecretField(pake, "confirmClient");
    pr.clientPin = takeSecretField(body, "clientPin");
    pr.clientPkHex = jsonStr(body, "publicKey");
    pr.hmacProof = jsonStr(body, "hmacProof");
    pr.clientIP = req.remote_addr;
    return pr;
}

bool tryRotateKey(SessionService& svc, const PairRequest& pr, Response& res) {
    PairedDevice dev;
    satellite::SecretArray<CRYPTO_KEY_SIZE> currentKey;
    const bool proven = findPairedDevice(pr.deviceId, dev) &&
                        hexDecode(dev.sharedKeyHex.view(), currentKey.data(), currentKey.size()) &&
                        verifyHmacProof(currentKey.data(), pr.deviceId, pr.hmacProof);
    satellite::SecretText newKeyHex;
    const bool rotated = proven && rotatePairedDeviceKey(pr.deviceId, pr.clientIP, newKeyHex);
    if (!rotated) {
        logMsg(LogLevel::WARN, "pairing",
               "Rejected proof-based re-pair for " + pr.deviceId + " (" + pr.clientIP + ")");
        return false;
    }
    svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);
    logMsg(LogLevel::INFO, "pairing",
           "Rotated pairing key for " + pr.deviceId + " (" + pr.clientIP + ")");
    JsonOut ok;
    ok["ok"] = true;
    ok["message"] = "key rotated";
    ok["sharedKey"] = newKeyHex.view();
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

void replyPinFailure(const PinVerifyResult& vr, Response& res, const char* code = nullptr) {
    JsonOut err;
    err["ok"] = false;
    if (vr.status == PinVerifyStatus::PinBurned || vr.status == PinVerifyStatus::Backoff) {
        res.status = 429;
        err["error"] = "pinBurned";
        if (code != nullptr && code[0] != '\0') err["code"] = code;
        err["retryAfterSec"] = vr.retryAfterSec;
        replyJson(res, jsonDump(err));
        return;
    }
    err["error"] = "invalid or expired PIN";
    if (code != nullptr && code[0] != '\0') err["code"] = code;
    replyJson(res, jsonDump(err));
}

bool pairWithPake(const RouteServices& services, const PairRequest& pr, Response& res) {
    if (pr.pakeSuite.empty()) return false;
    const bool isStep2 = !pr.pakeSessionId.empty() || !pr.pakeConfirmClient.empty();
    const bool isStep1 = !pr.pakeMsg1.empty();
    if (!isStep1 && !isStep2) return false;

    const std::string fp =
        services.certFingerprint != nullptr ? services.certFingerprint() : std::string();

    if (isStep2) {
        satellite::SecretText sharedKeyHex;
        const PinVerifyResult vr =
            services.pins.confirmPake(pr.pakeSuite, pr.pakeSessionId, pr.pakeConfirmClient.view(),
                                      pr.deviceId, fp, pr.clientIP, sharedKeyHex);
        if (vr.status != PinVerifyStatus::Ok || sharedKeyHex.empty()) {
            logMsg(LogLevel::WARN, "pairing",
                   "Rejected SPAKE2+ Step 2 confirmation from " + pr.deviceId + " (" + pr.clientIP +
                       ")");
            replyPinFailure(vr, res, "pakeConfirmFailed");
            return true;
        }
        PairedDevice existing;
        if (findPairedDevice(pr.deviceId, existing)) {
            res.status = 409;
            JsonOut err;
            err["ok"] = false;
            err["error"] = "deviceAlreadyPaired";
            replyJson(res, jsonDump(err));
            return true;
        }
        const DeviceRole assignedRole =
            upsertPairedDevice(pr.deviceId, pr.deviceName, pr.clientIP, sharedKeyHex.view());
        services.svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);
        logMsg(LogLevel::INFO, "pairing",
               "Paired device via 2-step SPAKE2+: " + pr.deviceId + " (" + pr.clientIP + ")");
        JsonOut ok;
        ok["ok"] = true;
        ok["message"] = "paired successfully";
        ok["protocolVersion"] = pr.protocolVersion;
        ok["role"] = deviceRoleName(assignedRole);
        replyJson(res, jsonDump(ok));
        return true;
    }

    Spake2PlusServerResult step;
    const PinVerifyResult vr = services.pins.beginPake(pr.pakeSuite, pr.pakeMsg1, pr.deviceId,
                                                       pr.deviceName, fp, pr.clientIP, step);
    if (vr.status != PinVerifyStatus::Ok || !step.ok) {
        logMsg(LogLevel::WARN, "pairing",
               "Rejected SPAKE2+ Step 1 from " + pr.deviceId + " (" + pr.clientIP + ")");
        replyPinFailure(vr, res);
        return true;
    }
    JsonOut ok;
    ok["ok"] = true;
    ok["step"] = "confirm";
    ok["pakeSessionId"] = step.pakeSessionId;
    ok["pake"]["suite"] = pr.pakeSuite;
    ok["pake"]["msg2"] = step.msg2Hex;
    ok["pake"]["confirmServer"] = step.confirmHex;
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

bool pairWithQrSecret(SessionService& svc, PinRotation& pins, const PairRequest& pr,
                      Response& res) {
    uint8_t serverPk[32];
    satellite::SecretArray<32> serverSk;
    generateKeyPair(serverPk, serverSk.data());

    satellite::SecretText sharedKeyHex;
    const PairingKeyOutcome outcome =
        resolvePairingSharedKey(pr.clientPkHex, serverPk, serverSk.data(), sharedKeyHex);
    if (outcome == PairingKeyOutcome::InvalidClientKey) {
        replyJson(res, R"({"ok":false,"error":"invalid public key"})");
        return true;
    }
    const PinVerifyResult vr = pins.verifyQrSecret(pr.qrSecret.view(), pr.clientIP);
    if (vr.status != PinVerifyStatus::Ok) {
        logMsg(LogLevel::WARN, "pairing",
               "Rejected QR pairing from " + pr.deviceId + " (" + pr.clientIP + ")");
        replyPinFailure(vr, res);
        return true;
    }
    upsertPairedDevice(pr.deviceId, pr.deviceName, pr.clientIP, sharedKeyHex.view());
    svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);

    const std::string serverPkHex = hexEncode(serverPk, 32);
    logMsg(LogLevel::INFO, "pairing",
           "Paired device via QR secret: " + pr.deviceId + " (" + pr.clientIP + ")");
    JsonOut ok;
    ok["ok"] = true;
    ok["message"] = "paired successfully";
    if (outcome == PairingKeyOutcome::Derived) {
        ok["serverPublicKey"] = serverPkHex;
    } else {
        ok["sharedKey"] = sharedKeyHex.view();
    }
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

bool pairWithServerPin(SessionService& svc, PinRotation& pins, const PairRequest& pr,
                       Response& res) {
    uint8_t serverPk[32];
    satellite::SecretArray<32> serverSk;
    generateKeyPair(serverPk, serverSk.data());

    satellite::SecretText sharedKeyHex;
    const PairingKeyOutcome outcome =
        resolvePairingSharedKey(pr.clientPkHex, serverPk, serverSk.data(), sharedKeyHex);
    if (outcome == PairingKeyOutcome::InvalidClientKey) {
        logMsg(LogLevel::WARN, "pairing",
               "Rejected pairing: unusable client public key from " + pr.deviceId + " (" +
                   pr.clientIP + ")");
        replyJson(res, R"({"ok":false,"error":"invalid public key"})");
        return true;
    }
    const PinVerifyResult vr = pins.verifyPin(pr.pin.view(), pr.clientIP);
    if (vr.status != PinVerifyStatus::Ok) {
        if (vr.status == PinVerifyStatus::PinBurned || vr.status == PinVerifyStatus::Backoff) {
            logMsg(LogLevel::WARN, "pairing",
                   "PIN burned / rate-limited for " + pr.clientIP +
                       " (retryAfterSec=" + std::to_string(vr.retryAfterSec) + ")");
            replyPinFailure(vr, res);
            return true;
        }
        return false;
    }

    upsertPairedDevice(pr.deviceId, pr.deviceName, pr.clientIP, sharedKeyHex.view());
    svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);

    const std::string serverPkHex = hexEncode(serverPk, 32);
    logMsg(LogLevel::INFO, "pairing",
           "Paired device via server PIN: " + pr.deviceId + " (" + pr.clientIP + ")");
    JsonOut ok;
    ok["ok"] = true;
    ok["message"] = "paired successfully";
    if (outcome == PairingKeyOutcome::Derived) {
        ok["serverPublicKey"] = serverPkHex;
    } else {
        ok["sharedKey"] = sharedKeyHex.view();
    }
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

void registerClientPinRequest(const RouteServices& services, const PairRequest& pr, Response& res) {
    const bool allowClosed =
        g_configStore == nullptr || g_configStore->allowReversePairingWhenWindowClosed();
    if (!services.pins.isWindowOpen() && !allowClosed) {
        res.status = 403;
        JsonOut err;
        err["ok"] = false;
        err["error"] = "pairingWindowClosed";
        replyJson(res, jsonDump(err));
        return;
    }
    int retryAfterSec = 0;
    if (!trySubmitPairRequest(pr.deviceId, pr.deviceName, pr.clientIP, pr.clientPin.view(),
                              retryAfterSec)) {
        res.status = 429;
        JsonOut err;
        err["ok"] = false;
        err["error"] = "rateLimited";
        err["retryAfterSec"] = retryAfterSec;
        replyJson(res, jsonDump(err));
        return;
    }
    logMsg(LogLevel::INFO, "pairing",
           "Pairing request from " + (pr.deviceName.empty() ? pr.deviceId : pr.deviceName) + " (" +
               pr.clientIP + ") awaiting operator approval");
    replyJson(res, R"({"ok":false,"pending":true,"message":"awaiting approval on the satellite"})");
}

void pairRoute(const RouteServices& services, const Request& req, Response& res) {
    PairRequest pr = readPairRequest(req);
    g_seenDevices.note(pr.deviceId, pr.deviceName);
    if (pr.deviceId.empty()) {
        replyJson(res, R"({"ok":false,"error":"missing deviceId"})");
        return;
    }
    if (!protocolVersionOk(req.body, res, pr.protocolVersion)) return;
    if (!pr.hmacProof.empty() && tryRotateKey(services.svc, pr, res)) return;
    if (!pr.pakeSuite.empty() && pairWithPake(services, pr, res)) return;
    if (!pr.qrSecret.empty() && pairWithQrSecret(services.svc, services.pins, pr, res)) return;
    if (!pr.pin.empty() && pairWithServerPin(services.svc, services.pins, pr, res)) return;
    if (!pr.clientPin.empty()) {
        registerClientPinRequest(services, pr, res);
        return;
    }
    logMsg(LogLevel::WARN, "pairing", "Invalid or empty PIN attempt from " + pr.clientIP);
    replyJson(res, R"({"ok":false,"error":"invalid or expired PIN"})");
}

void pairStatusRoute(SessionService& svc, const Request& req, Response& res) {
    const std::string deviceId = req.has_param("deviceId") ? req.get_param_value("deviceId") : "";
    if (deviceId.empty()) {
        res.status = 400;
        replyJson(res, R"({"ok":false,"error":"missing deviceId"})");
        return;
    }
    satellite::SecretText keyHex;
    const PairRequestState st = pollPairRequest(deviceId, keyHex);
    if (st == PairRequestState::Approved) {
        svc.closeSessionsForDevice(deviceId, CLOSE_REASON_REPLACED);
        JsonOut ok;
        ok["ok"] = true;
        ok["status"] = "approved";
        ok["sharedKey"] = keyHex.view();
        replyJson(res, jsonDump(ok));
        return;
    }
    JsonOut r;
    r["ok"] = false;
    r["status"] = pairRequestStateName(st);
    replyJson(res, jsonDump(r));
}

void selfUnpairRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;

    const UnpairDeviceOutcome outcome =
        unpairDeviceComplete(services.svc, services.pins, auth.deviceId);
    logMsg(LogLevel::INFO, "pairing",
           "Device self-unpaired: " + auth.deviceId +
               (outcome.wasPaired ? "" : " (record already gone: an admin unpair raced it)"));
    replyOk(res);
}

} // namespace

void registerClientPairRoutes(httplib::Server& server, const RouteServices& services) {
    SessionService& svc = services.svc;
    server.Post("/api/pair",
                [services](const Request& req, Response& res) { pairRoute(services, req, res); });
    server.Get("/api/pair/status",
               [&svc](const Request& req, Response& res) { pairStatusRoute(svc, req, res); });
    server.Delete("/api/pair", [services](const Request& req, Response& res) {
        selfUnpairRoute(services, req, res);
    });
}

} // namespace satellite::net::client_routes
