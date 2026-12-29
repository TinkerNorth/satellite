// SPDX-License-Identifier: LGPL-3.0-or-later

// Client API (sender-facing HTTPS) route handlers. Each handler is a named
// function and registerClientRoutes is the table that binds paths to them;
// the JSON builders used only by this surface stay file-static.
#include "routes_client.h"
#include "local_iface.h"
#include "machine_id.h"
#include "net_compat.h"
#include "routes_common.h"
#include "screen_json.h"
#include "crypto.h"
#include "config.h"
#include "pairing.h"
#include "pairing_keys.h"
#include "pairing_service.h"
#include "session_crypto.h"
#include "status_json.h"
#include "app/app_state.h"
#include "app/screen_service.h"
#include "core/catalog.h"
#include "core/connection_diagnostics.h"
#include "core/controller_db.h"
#include "core/descriptor_json.h"
#include "core/hex.h"
#include "core/ipv4_util.h"
#include "core/json.h"
#include "core/screen/steam_vdf.h"
#include "core/session_service.h"
#include "core/tracked_mutex.h"
#include "core/version.h"
#include "app/wire_stats.h"

#include <sodium.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

using satellite::capsJsonObj;
using satellite::Json;
using satellite::jsonBool;
using satellite::jsonDump;
using satellite::jsonObject;
using satellite::JsonOut;
using satellite::jsonRequestBody;
using satellite::jsonStr;
using satellite::jsonTryInt;
using satellite::parseControllerDescriptors;
using satellite::parseDescriptorObject;
using satellite::saturateToByte;

using Request = httplib::Request;
using Response = httplib::Response;

struct ClientAuth {
    std::string deviceId;
    PairedDevice device;
    CryptoKey pairingKey{};
};

static std::string headerOrBody(const Request& req, const char* header, const char* bodyKey) {
    const auto hdr = req.headers.find(header);
    if (hdr != req.headers.end() && !hdr->second.empty()) return hdr->second;
    if (!req.body.empty()) return jsonStr(parseBody(req.body), bodyKey);
    return "";
}

// The 401 every unauthenticated client call gets, counted by cause: a stranger
// is NOT_PAIRED, a paired device with the wrong key is BAD_PROOF, and the two
// never swap, so a stranger learns nothing about which ids are paired.
static void rejectUnauthorized(const Request& req, Response& res, const char* code,
                               const std::string& deviceId) {
    const bool badProof = std::string(code) == "BAD_PROOF";
    if (badProof) {
        satellite::g_wire.authBadProof.fetch_add(1, std::memory_order_relaxed);
    } else {
        satellite::g_wire.authNotPaired.fetch_add(1, std::memory_order_relaxed);
    }
    logMsg(LogLevel::WARN, "client",
           "401 unauthorized " + req.method + " " + req.path + " (" + code +
               (deviceId.empty() ? ", no deviceId supplied" : ", deviceId " + deviceId) + ")");
    res.status = 401;
    JsonOut err;
    err["error"] = "unauthorized";
    err["code"] = code;
    replyJson(res, jsonDump(err));
}

// Every authenticated client route requires a paired deviceId AND an hmacProof
// of the pairing key, so a diverged key fails HERE with a terminal 401 instead
// of a silently-undecryptable UDP session.
static bool clientAuthed(const Request& req, Response& res, ClientAuth& out) {
    out.deviceId = headerOrBody(req, "X-Device-Id", "deviceId");
    const std::string proof = headerOrBody(req, "X-Hmac-Proof", "hmacProof");

    const char* code = "NOT_PAIRED";
    if (!out.deviceId.empty() && findPairedDevice(out.deviceId, out.device)) {
        const bool proven =
            hexDecode(out.device.sharedKeyHex, out.pairingKey.data(), out.pairingKey.size()) &&
            verifyHmacProof(out.pairingKey.data(), out.deviceId, proof);
        g_seenDevices.note(out.deviceId, out.device.name);
        if (proven) return true;
        code = "BAD_PROOF";
    }
    g_seenDevices.note(out.deviceId, "");
    rejectUnauthorized(req, res, code, out.deviceId);
    return false;
}

// The satellite accepts [PROTOCOL_VERSION_MIN, PROTOCOL_VERSION] and settles the
// session on the client's offer; an absent field is a pre-versioning client and
// reads as 1. Only an out-of-range offer is refused, with `supported` (the newest
// this satellite speaks) telling the client which side must update.
static bool protocolVersionOk(const std::string& body, Response& res, long& pv) {
    pv = 1;
    jsonTryInt(parseBody(body), "protocolVersion", pv);
    if (pv >= PROTOCOL_VERSION_MIN && pv <= PROTOCOL_VERSION) return true;
    res.status = 409;
    JsonOut err;
    err["error"] = "protocol version unsupported";
    err["supported"] = PROTOCOL_VERSION;
    err["supportedMin"] = PROTOCOL_VERSION_MIN;
    replyJson(res, jsonDump(err));
    return false;
}

static JsonOut controllerApplyObj(const ControllerApplyResult& r) {
    JsonOut j;
    j["ctrlIdx"] = r.ctrlIdx;
    j["result"] = applyResultName(r.result);
    j["appliedType"] = r.appliedType;
    if (r.backendId.empty()) {
        j["backend"] = nullptr;
    } else {
        j["backend"] = r.backendId;
    }
    JsonOut motion;
    motion["sinkSupportedForType"] = r.motionSinkSupportedForType;
    motion["backendOk"] = r.motionBackendOk;
    j["motion"] = std::move(motion);
    return j;
}

static JsonOut grantObj(bool granted, const std::string& denyReason) {
    JsonOut j;
    j["granted"] = granted;
    if (!granted && !denyReason.empty()) j["reason"] = denyReason;
    return j;
}

static std::string buildUpsertResponseJson(const SessionUpsertResult& r) {
    JsonOut j;
    j["connectionId"] = r.connectionId;
    j["token"] = hexEncodeBE32(r.token);
    j["sessionSalt"] = hexEncode(r.sessionSalt, r.sessionSaltLen);
    j["epoch"] = r.epoch;
    j["maxControllers"] = r.maxControllers;
    j["protocolVersion"] = r.protocolVersion;
    JsonOut controllers = JsonOut::array();
    for (const auto& c : r.controllers) controllers.push_back(controllerApplyObj(c));
    j["controllers"] = std::move(controllers);
    JsonOut hostFeatures;
    hostFeatures["mouseControl"] = grantObj(r.mouseControlGranted, r.mouseControlDenyReason);
    if (r.keyboardControlRequested) {
        hostFeatures["keyboardControl"] =
            grantObj(r.keyboardControlGranted, r.keyboardControlDenyReason);
    }
    if (r.clipboardRequested) {
        hostFeatures["clipboard"] = grantObj(r.clipboardGranted, r.clipboardDenyReason);
    }
    if (r.screenRequested) {
        hostFeatures["screen"] = grantObj(r.screen.granted, r.screen.denyReason);
    }
    j["hostFeatures"] = std::move(hostFeatures);
    return jsonDump(j);
}

static JsonOut sessionViewControllerObj(const SessionService::SessionView::CtrlView& c) {
    JsonOut o;
    o["ctrlIdx"] = c.ctrlIdx;
    o["active"] = true;
    o["appliedType"] = c.appliedType;
    o["caps"] = capsJsonObj(c.caps);
    o["touchpadMode"] = touchpadModeName(c.touchpadMode);
    if (c.backendId.empty()) {
        o["backend"] = nullptr;
    } else {
        o["backend"] = c.backendId;
    }
    if (c.preferredBackend.empty()) {
        o["preferredBackend"] = nullptr;
    } else {
        o["preferredBackend"] = c.preferredBackend;
    }
    JsonOut motion;
    motion["sinkSupportedForType"] = c.motionSinkSupportedForType;
    motion["backendOk"] = c.motionBackendOk;
    o["motion"] = std::move(motion);
    return o;
}

static std::string buildSessionViewJson(const SessionService::SessionView& v) {
    JsonOut j;
    j["connectionId"] = v.connectionId;
    j["deviceId"] = v.deviceId;
    j["epoch"] = v.epoch;
    j["protocolVersion"] = v.protocolVersion;
    j["maxControllers"] = MAX_BACKEND_CONTROLLERS;
    JsonOut controllers = JsonOut::array();
    for (const auto& c : v.controllers) controllers.push_back(sessionViewControllerObj(c));
    j["controllers"] = std::move(controllers);
    JsonOut hostFeatures;
    hostFeatures["mouseControl"] = grantObj(v.mouseControlGranted, v.mouseControlDenyReason);
    if (v.keyboardControlRequested) {
        hostFeatures["keyboardControl"] =
            grantObj(v.keyboardControlGranted, v.keyboardControlDenyReason);
    }
    if (v.clipboardRequested) {
        hostFeatures["clipboard"] = grantObj(v.clipboardGranted, v.clipboardDenyReason);
    }
    if (v.screenRequested) {
        hostFeatures["screen"] = grantObj(v.screen.granted, v.screen.denyReason);
    }
    j["hostFeatures"] = std::move(hostFeatures);
    return jsonDump(j);
}

// PUT /api/connections: the declarative upsert. Connect + full topology = ONE
// call; re-PUT converges; partial success rides in the body, never the status.
static void upsertConnectionRoute(SessionService& svc, const Request& req, Response& res) {
    if (!g_appRunning) {
        replyError(res, 503, "shutting down");
        return;
    }
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    // Read as {}, a garbled body would be the empty desired set and unplug every pad.
    Json body;
    if (!jsonRequestBody(req.body, body)) {
        replyError(res, 400, "body must be a JSON object");
        return;
    }
    long pv = PROTOCOL_VERSION;
    if (!protocolVersionOk(req.body, res, pv)) return;
    if (pv < PROTOCOL_VERSION) {
        logMsg(LogLevel::WARN, "client",
               "device " + auth.deviceId + " speaks protocol v" + std::to_string(pv) +
                   " (current v" + std::to_string(PROTOCOL_VERSION) +
                   "): update the Dish app for the full feature set");
    }

    std::string deviceName = jsonStr(body, "deviceName");
    if (deviceName.empty()) deviceName = auth.device.name;
    g_seenDevices.note(auth.deviceId, deviceName);

    std::vector<ControllerDescriptor> descriptors;
    if (!parseControllerDescriptors(body, descriptors)) {
        logMsg(LogLevel::WARN, "client",
               "PUT /api/connections: malformed controllers array (ctrlIdx and type are "
               "required) from " +
                   auth.deviceId);
        replyError(res, 400, "controllers entries require ctrlIdx and type");
        return;
    }

    const Json wantedFeatures = jsonObject(body, "hostFeatures");
    const bool mouseRequested = jsonBool(wantedFeatures, "mouseControl");
    const bool screenRequested = jsonBool(wantedFeatures, "screen");
    const bool keyboardRequested = jsonBool(wantedFeatures, "keyboardControl");
    const bool clipboardRequested = jsonBool(wantedFeatures, "clipboard");

    const auto result = svc.upsertSession(
        auth.deviceId, deviceName, req.remote_addr, auth.pairingKey, descriptors, mouseRequested,
        static_cast<int>(pv), screenRequested, keyboardRequested, clipboardRequested);
    if (!result.ok) {
        const bool full = result.error == UPSERT_ERROR_TOO_MANY_SESSIONS;
        replyError(res, full ? 503 : 500, result.error);
        return;
    }
    refreshPairedDeviceIdentity(auth.deviceId, req.remote_addr, deviceName,
                                jsonStr(body, "clientFormFactor"), jsonStr(body, "clientPlatform"));
    replyJson(res, buildUpsertResponseJson(result));
}

// What one POST /api/pair carries. Read once; each path below takes what it
// needs.
struct PairRequest {
    std::string deviceId;
    std::string deviceName;
    std::string pin;               // server-shown PIN (Path A)
    std::string qrSecret;          // single-use 128-bit QR secret (32 hex, Protocol 7)
    std::string pakeSuite;         // optional SPAKE2+ suite ("spake2plus-x25519")
    std::string pakeMsg1;          // optional SPAKE2+ Step 1 client message 1 (hex)
    std::string pakeSessionId;     // optional SPAKE2+ Step 2 session id (32 hex)
    std::string pakeConfirmClient; // optional SPAKE2+ Step 2 client confirm MAC (64 hex)
    std::string clientPin;         // dish-shown PIN (Path B)
    std::string clientPkHex;       // client's X25519 public key
    std::string hmacProof;         // key-rotation proof
    std::string clientIP;
    long protocolVersion = PROTOCOL_VERSION;
};

static PairRequest readPairRequest(const Request& req) {
    const Json body = parseBody(req.body);
    PairRequest pr;
    pr.deviceId = jsonStr(body, "deviceId");
    pr.deviceName = jsonStr(body, "deviceName");
    pr.pin = jsonStr(body, "pin");
    pr.qrSecret = jsonStr(body, "qrSecret");
    const Json pake = jsonObject(body, "pake");
    pr.pakeSuite = jsonStr(pake, "suite");
    pr.pakeMsg1 = jsonStr(pake, "msg1");
    pr.pakeSessionId = jsonStr(pake, "pakeSessionId");
    pr.pakeConfirmClient = jsonStr(pake, "confirmClient");
    pr.clientPin = jsonStr(body, "clientPin");
    pr.clientPkHex = jsonStr(body, "publicKey");
    pr.hmacProof = jsonStr(body, "hmacProof");
    pr.clientIP = req.remote_addr;
    return pr;
}

// Key rotation / re-pair with proof of the current key. False when the proof
// does not hold (or the record vanished under it), in which case the caller
// falls through to the PIN paths, identical to a fresh pairing attempt.
static bool tryRotateKey(SessionService& svc, const PairRequest& pr, Response& res) {
    PairedDevice dev;
    uint8_t currentKey[CRYPTO_KEY_SIZE];
    const bool proven = findPairedDevice(pr.deviceId, dev) &&
                        hexDecode(dev.sharedKeyHex, currentKey, CRYPTO_KEY_SIZE) &&
                        verifyHmacProof(currentKey, pr.deviceId, pr.hmacProof);
    std::string newKeyHex;
    const bool rotated = proven && rotatePairedDeviceKey(pr.deviceId, pr.clientIP, newKeyHex);
    if (!rotated) {
        logMsg(LogLevel::WARN, "pairing",
               "Rejected proof-based re-pair for " + pr.deviceId + " (" + pr.clientIP + ")");
        return false;
    }
    // The old key dies with the rotation, so any live session keyed on it
    // must die too.
    svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);
    logMsg(LogLevel::INFO, "pairing",
           "Rotated pairing key for " + pr.deviceId + " (" + pr.clientIP + ")");
    JsonOut ok;
    ok["ok"] = true;
    ok["message"] = "key rotated";
    ok["sharedKey"] = newKeyHex;
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

static void replyPinFailure(const PinVerifyResult& vr, Response& res, const char* code = nullptr) {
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

// Strict 2-step SPAKE2+ pairing bound to the server's TLS certificate fingerprint (SAT-P0-3).
static bool pairWithPake(const RouteServices& services, const PairRequest& pr, Response& res) {
    if (pr.pakeSuite.empty()) return false;
    const bool isStep2 = !pr.pakeSessionId.empty() || !pr.pakeConfirmClient.empty();
    const bool isStep1 = !pr.pakeMsg1.empty();
    if (!isStep1 && !isStep2) return false;

    const std::string fp =
        services.certFingerprint != nullptr ? services.certFingerprint() : std::string();

    if (isStep2) {
        std::string sharedKeyHex;
        const PinVerifyResult vr =
            services.pins.confirmPake(pr.pakeSuite, pr.pakeSessionId, pr.pakeConfirmClient,
                                      pr.deviceId, fp, pr.clientIP, sharedKeyHex);
        if (vr.status != PinVerifyStatus::Ok || sharedKeyHex.empty()) {
            logMsg(LogLevel::WARN, "pairing",
                   "Rejected SPAKE2+ Step 2 confirmation from " + pr.deviceId + " (" + pr.clientIP +
                       ")");
            replyPinFailure(vr, res, "pakeConfirmFailed");
            return true;
        }
        // Reject overwriting an already-paired deviceId on the unauthenticated PAKE path.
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
            upsertPairedDevice(pr.deviceId, pr.deviceName, pr.clientIP, sharedKeyHex);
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

// Protocol 7 single-use 128-bit QR secret pairing.
static bool pairWithQrSecret(SessionService& svc, PinRotation& pins, const PairRequest& pr,
                             Response& res) {
    uint8_t serverPk[32];
    uint8_t serverSk[32];
    generateKeyPair(serverPk, serverSk);

    std::string sharedKeyHex;
    const PairingKeyOutcome outcome =
        resolvePairingSharedKey(pr.clientPkHex, serverPk, serverSk, sharedKeyHex);
    if (outcome == PairingKeyOutcome::InvalidClientKey) {
        sodium_memzero(serverSk, 32);
        replyJson(res, R"({"ok":false,"error":"invalid public key"})");
        return true;
    }
    const PinVerifyResult vr = pins.verifyQrSecret(pr.qrSecret, pr.clientIP);
    if (vr.status != PinVerifyStatus::Ok) {
        sodium_memzero(serverSk, 32);
        logMsg(LogLevel::WARN, "pairing",
               "Rejected QR pairing from " + pr.deviceId + " (" + pr.clientIP + ")");
        replyPinFailure(vr, res);
        return true;
    }
    upsertPairedDevice(pr.deviceId, pr.deviceName, pr.clientIP, sharedKeyHex);
    svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);

    const std::string serverPkHex = hexEncode(serverPk, 32);
    sodium_memzero(serverSk, 32);
    logMsg(LogLevel::INFO, "pairing",
           "Paired device via QR secret: " + pr.deviceId + " (" + pr.clientIP + ")");
    JsonOut ok;
    ok["ok"] = true;
    ok["message"] = "paired successfully";
    if (outcome == PairingKeyOutcome::Derived) {
        ok["serverPublicKey"] = serverPkHex;
    } else {
        ok["sharedKey"] = sharedKeyHex;
    }
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

// Path A: the dish entered the operator's server-generated PIN. Returns true
// whenever it has written a response (success, invalid public key, or 429 burn/backoff).
static bool pairWithServerPin(SessionService& svc, PinRotation& pins, const PairRequest& pr,
                              Response& res) {
    uint8_t serverPk[32];
    uint8_t serverSk[32];
    generateKeyPair(serverPk, serverSk);

    // Key resolved BEFORE the PIN: a successful verify consumes the operator PIN,
    // which a malformed key must not burn.
    std::string sharedKeyHex;
    const PairingKeyOutcome outcome =
        resolvePairingSharedKey(pr.clientPkHex, serverPk, serverSk, sharedKeyHex);
    if (outcome == PairingKeyOutcome::InvalidClientKey) {
        sodium_memzero(serverSk, 32);
        logMsg(LogLevel::WARN, "pairing",
               "Rejected pairing: unusable client public key from " + pr.deviceId + " (" +
                   pr.clientIP + ")");
        replyJson(res, R"({"ok":false,"error":"invalid public key"})");
        return true;
    }
    const PinVerifyResult vr = pins.verifyPin(pr.pin, pr.clientIP);
    if (vr.status != PinVerifyStatus::Ok) {
        sodium_memzero(serverSk, 32);
        if (vr.status == PinVerifyStatus::PinBurned || vr.status == PinVerifyStatus::Backoff) {
            logMsg(LogLevel::WARN, "pairing",
                   "PIN burned / rate-limited for " + pr.clientIP +
                       " (retryAfterSec=" + std::to_string(vr.retryAfterSec) + ")");
            replyPinFailure(vr, res);
            return true;
        }
        return false;
    }

    upsertPairedDevice(pr.deviceId, pr.deviceName, pr.clientIP, sharedKeyHex);
    // A re-pair invalidates the previous key; a session still keyed on it
    // would churn undecryptably, so close it now.
    svc.closeSessionsForDevice(pr.deviceId, CLOSE_REASON_REPLACED);

    const std::string serverPkHex = hexEncode(serverPk, 32);
    sodium_memzero(serverSk, 32);
    logMsg(LogLevel::INFO, "pairing",
           "Paired device via server PIN: " + pr.deviceId + " (" + pr.clientIP + ")");
    JsonOut ok;
    ok["ok"] = true;
    ok["message"] = "paired successfully";
    if (outcome == PairingKeyOutcome::Derived) {
        ok["serverPublicKey"] = serverPkHex;
    } else {
        ok["sharedKey"] = sharedKeyHex;
    }
    ok["protocolVersion"] = pr.protocolVersion;
    replyJson(res, jsonDump(ok));
    return true;
}

// Path B: register the dish's request; it then polls /api/pair/status. The
// clientPin is never echoed server-side; the operator must read it off the
// dish, which is what makes the accept meaningful.
static void registerClientPinRequest(const RouteServices& services, const PairRequest& pr,
                                     Response& res) {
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
    if (!trySubmitPairRequest(pr.deviceId, pr.deviceName, pr.clientIP, pr.clientPin,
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

// Dual-path device pairing over HTTPS.
// Path A: `pin` (server-generated, typed into the dish), verified, pair now.
// Path B: `clientPin` (dish-shown), register a request, reply pending=true; the
//   operator accepts on the dashboard/tray and the dish polls /api/pair/status.
// Key rotation: `hmacProof` of the CURRENT key mints and returns a fresh key.
// There is NO PIN-free already-paired short-circuit: handing the stored key to
// anyone who learned a deviceId would let any LAN actor exfiltrate it.
// Always 200 on the PIN paths; the sender classifies on `ok`/`pending`.
static void pairRoute(const RouteServices& services, const Request& req, Response& res) {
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

// Path-B poll. No device auth (not paired yet); the minted key is handed back
// exactly once on approval (pollPairRequest clears it).
static void pairStatusRoute(SessionService& svc, const Request& req, Response& res) {
    const std::string deviceId = req.has_param("deviceId") ? req.get_param_value("deviceId") : "";
    if (deviceId.empty()) {
        res.status = 400;
        replyJson(res, R"({"ok":false,"error":"missing deviceId"})");
        return;
    }
    std::string keyHex;
    const PairRequestState st = pollPairRequest(deviceId, keyHex);
    if (st == PairRequestState::Approved) {
        // As on the other pairing paths: a session keyed on the key this one replaces
        // ends with it.
        svc.closeSessionsForDevice(deviceId, CLOSE_REASON_REPLACED);
        JsonOut ok;
        ok["ok"] = true;
        ok["status"] = "approved";
        ok["sharedKey"] = keyHex;
        replyJson(res, jsonDump(ok));
        return;
    }
    JsonOut r;
    r["ok"] = false;
    r["status"] = pairRequestStateName(st);
    replyJson(res, jsonDump(r));
}

// DELETE /api/pair: client self-unpair (hmacProof-authed). Closes any live
// session first (close-notify reason=unpaired rides the still-valid key).
static void selfUnpairRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;

    svc.closeSessionsForDevice(auth.deviceId, CLOSE_REASON_UNPAIRED);
    const bool wasPaired = forgetPairedDevice(auth.deviceId);
    logMsg(LogLevel::INFO, "pairing",
           "Device self-unpaired: " + auth.deviceId +
               (wasPaired ? "" : " (record already gone: an admin unpair raced it)"));
    replyOk(res);
}

// GET /api/connections/:id: the reconcile endpoint, scoped to OWN session.
static void sessionViewRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    const auto view = svc.getSessionView(req.matches[1].str(), auth.deviceId);
    if (!view.found) {
        replyError(res, 404, "connection not found");
        return;
    }
    replyJson(res, buildSessionViewJson(view));
}

// DELETE /api/connections/:id: graceful close of OWN session (no notify: the
// closer already knows).
static void closeSessionRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    const int removed = svc.closeSessionById(req.matches[1].str(), auth.deviceId,
                                             CLOSE_REASON_REPLACED, /*notify=*/false);
    if (removed < 0) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut ok;
    ok["ok"] = true;
    ok["controllersRemoved"] = removed;
    replyJson(res, jsonDump(ok));
}

// The controller index from a /controllers/:idx path, saturated to the byte
// the wire carries.
static uint8_t ctrlIdxFromPath(const Request& req) {
    return saturateToByte(strtol(req.matches[2].str().c_str(), nullptr, 10));
}

// PUT /api/connections/:id/controllers/:idx: standalone single-descriptor
// upsert (the FULL descriptor; ctrlIdx in the path wins). No version gate here:
// the version is negotiated once, on the session PUT, and a sub-resource write
// inherits its session's settled version.
static void putControllerRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    ControllerDescriptor d;
    if (!parseDescriptorObject(parseBody(req.body), /*requireIdx=*/false, d)) {
        replyError(res, 400, "descriptor requires type");
        return;
    }
    d.ctrlIdx = ctrlIdxFromPath(req);
    ControllerApplyResult ar;
    uint16_t epoch = 0;
    if (!svc.applyController(req.matches[1].str(), auth.deviceId, d, ar, epoch)) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut j;
    j["epoch"] = epoch;
    j["controller"] = controllerApplyObj(ar);
    replyJson(res, jsonDump(j));
}

// DELETE /api/connections/:id/controllers/:idx: removes the SLOT only; the
// session lives on (zero-controller sessions are valid).
static void deleteControllerRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    uint16_t epoch = 0;
    if (!svc.removeController(req.matches[1].str(), auth.deviceId, ctrlIdxFromPath(req), epoch)) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut ok;
    ok["ok"] = true;
    ok["epoch"] = epoch;
    replyJson(res, jsonDump(ok));
}

static void capabilitiesRoute(const RouteServices& services, const Request&, Response& res) {
    std::optional<satellite::HostMediaCapabilities> mediaCaps;
    if (services.screen != nullptr) mediaCaps = services.screen->hostCapabilities();
    replyJson(res, buildCapabilitiesJson(services.svc.hostMediaSupport(),
                                         mediaCaps ? &*mediaCaps : nullptr));
}

// GET /api/host: compact (< 300 B) unauthenticated probe endpoint for parallel
// < 800 ms LAN auto-probe & MAC deduplication.
static void hostProbeRoute(const Request&, Response& res) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    std::vector<std::string> allMacs;
    const std::string primaryMac = primaryMacAddress(cfg->networkInterface, &allMacs);
    char hostname[256] = {};
    const std::string hostName =
        (netGetHostname(hostname, sizeof(hostname) - 1) && hostname[0] != '\0')
            ? std::string(hostname)
            : std::string("Satellite");
    const int gsHttp = cfg->gamestreamHttpPort > 0 ? cfg->gamestreamHttpPort : 47989;
    JsonOut j;
    j["software"] = "satellite";
    j["machineId"] = ensureMachineId();
    j["hostName"] = hostName;
    j["serverVersion"] = SATELLITE_VERSION;
    j["protocolVersion"] = PROTOCOL_VERSION;
    if (!primaryMac.empty()) j["macAddress"] = primaryMac;
    j["macAddresses"] = allMacs;
    j["gamestreamHost"]["enabled"] = cfg->gamestreamHost;
    j["gamestreamHost"]["httpPort"] = gsHttp;
    j["gamestreamHost"]["httpsPort"] = gsHttp > 5 ? (gsHttp - 5) : 47984;
    j["multiStream"]["supported"] = true;
    j["multiStream"]["maxStreams"] = satellite::screen::MAX_ACTIVE_STREAMS;
    j["multiStream"]["maxCastLanes"] = satellite::screen::MAX_CAST_LANES_V8;
    j["inputModel"]["maxGamepads"] = MAX_BACKEND_CONTROLLERS;
    j["inputModel"]["multiCursorDesktop"] = false;
    j["inputModel"]["perDisplayAbsolutePointer"] = true;
    replyJson(res, jsonDump(j));
}

// POST /api/host/sleep: client-authed, gated on allowRemoteSleep (default false).
static void hostSleepRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    if (!g_configStore->allowRemoteSleep()) {
        res.status = 403;
        JsonOut err;
        err["error"] = "forbidden";
        err["code"] = "REMOTE_SLEEP_DISABLED";
        replyJson(res, jsonDump(err));
        return;
    }
    if (services.screen != nullptr) services.screen->stopShowing();
    logMsg(LogLevel::INFO, "client",
           "Remote sleep requested by paired device " + auth.deviceId + " (" + req.remote_addr +
               ")");
#ifdef SATELLITE_BUILD_TESTS
    replyOk(res);
#else
    if (!triggerSystemSleep()) {
        replyError(res, 500, "sleep command failed");
        return;
    }
    replyOk(res);
#endif
}

static const char* platformSlug() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

static satellite::ConnectionController
connectionController(const SessionService::ConnectionSnapshot::CtrlInfo& c) {
    satellite::ConnectionController out;
    out.ctrlIdx = c.index;
    out.requestedType = c.requestedType;
    out.appliedType = c.controllerType;
    out.backend = c.backendId;
    out.composite = c.composite;
    out.pluggedIn = c.pluggedIn;
    out.caps = c.caps;
    out.touchpadMode = c.touchpadMode;
    out.motionSinkSupportedForType = c.motionSinkSupportedForType;
    out.motionBackendOk = c.motionBackendOk;
    out.serial = c.serial;
    out.pluggedAtMs = c.pluggedAtMs;
    out.input = c.input;
    out.output = c.output;
    out.lastGameOutput = c.lastGameOutput;
    out.lastGameOutputAtMs = c.lastGameOutputAtMs;
    return out;
}

static std::vector<satellite::ConnectionBackend> connectionBackends() {
    const std::string preferred = probeBackend().id;
    std::vector<satellite::ConnectionBackend> out;
    for (const satellite::BackendRuntimeStatus& st : enumerateBackends()) {
        satellite::ConnectionBackend b;
        b.id = st.id;
        b.available = st.available;
        b.driver = st.driverVersion;
        b.bundled = st.bundledVersion;
        b.preferred = st.id == preferred;
        const satellite::BackendDescriptor* d = satellite::backendDescriptorById(st.id);
        if (d != nullptr) b.lifecycle = d->lifecycle;
        out.push_back(std::move(b));
    }
    return out;
}

// The process-wide counters /api/debug breaks down, regrouped: what came in,
// what went out, the audio lanes, and what was turned away.
static Json connectionCounters(SessionService& svc) {
    const satellite::WireCounts w = satellite::g_wire.snapshot();
    satellite::RxCounts rx = w.rx;
    rx.input = g_submitOk.load() + g_submitFail.load();
    JsonOut rejected;
    rejected["decryptFail"] = g_decryptFail.load();
    rejected["replayDrop"] = g_replayDrop.load();
    rejected["malformed"] = w.rx.malformed;
    rejected["unknownType"] = w.rx.unknownType;
    rejected["runt"] = w.rx.runt;
    rejected["unknownToken"] = w.rx.unknownToken;
    rejected["authNotPaired"] = w.authNotPaired;
    rejected["authBadProof"] = w.authBadProof;
    JsonOut j;
    j["rx"] = satellite::rxCountsJson(rx);
    j["tx"] = satellite::txCountsJson(w.tx);
    j["audio"] = satellite::audioCountsJson(svc.audioCounts());
    j["rejected"] = std::move(rejected);
    Json out;
    satellite::jsonParse(jsonDump(j), out);
    return out;
}

static Json controllerAudioGrants(const SessionService& svc) {
    Json caps;
    satellite::jsonParse(buildCapabilitiesJson(svc.hostMediaSupport()), caps);
    return jsonObject(caps, "controllerAudio");
}

// Everyone but the requester, connected, paired or only met by the pairing and
// session routes this run, and every pairing key
// as text, so a log line can be scrubbed of all of them.
static void readOtherClients(const SessionService::ConnectionsSnapshot& snap,
                             const std::string& connectionId,
                             satellite::ConnectionDiagnosticsInput& in) {
    for (const auto& cs : snap.connections) {
        if (cs.connectionId != connectionId) {
            in.others.push_back({cs.deviceId, cs.deviceName, cs.clientIP});
        }
    }
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    for (const PairedDevice& d : cfg->pairedDevices) {
        in.secrets.push_back(d.sharedKeyHex);
        if (d.id != in.self.deviceId) in.others.push_back({d.id, d.name, d.lastIP});
    }
    if (!cfg->screenRestoreToken.empty()) in.secrets.push_back(cfg->screenRestoreToken);
    for (const PairRequestView& pending : pendingPairRequests()) {
        if (pending.deviceId != in.self.deviceId) {
            in.others.push_back({pending.deviceId, pending.deviceName, pending.clientIP});
        }
    }
    for (const satellite::HostIdentity& seen : g_seenDevices.all()) {
        const bool isSelf =
            seen.deviceId == in.self.deviceId && seen.deviceName == in.self.deviceName;
        if (!isSelf) in.others.push_back(seen);
    }
}

// False when the connection is not there or is not the requester's own.
static bool readConnectionDiagnostics(SessionService& svc,
                                      const satellite::ControllerDbService* controllerDb,
                                      const std::string& connectionId, const std::string& deviceId,
                                      satellite::ConnectionDiagnosticsInput& in) {
    const SessionService::ConnectionsSnapshot snap = svc.getConnectionsSnapshot();
    const auto own =
        std::find_if(snap.connections.begin(), snap.connections.end(),
                     [&](const SessionService::ConnectionSnapshot& cs) {
                         return cs.connectionId == connectionId && cs.deviceId == deviceId;
                     });
    if (own == snap.connections.end()) return false;
    in.connectionId = own->connectionId;
    in.self = {own->deviceId, own->deviceName, own->clientIP};
    for (const auto& c : own->controllers) in.controllers.push_back(connectionController(c));
    readOtherClients(snap, connectionId, in);
    in.version = SATELLITE_VERSION;
    in.platform = platformSlug();
    in.protocolMin = PROTOCOL_VERSION_MIN;
    in.protocolMax = PROTOCOL_VERSION;
    in.uptimeS = svc.uptimeSeconds();
    in.backends = connectionBackends();
    in.grants = controllerAudioGrants(svc);
    in.counters = connectionCounters(svc);
    if (controllerDb != nullptr) in.controllerDb = controllerDb->status();
    in.machineNames = machineNames();
    in.log = recentLogLines();
    return true;
}

// GET /api/connections/:id/diagnostics: the satellite-connection-diagnostics.v1
// document about the requester's OWN connection, scrubbed in
// core/connection_diagnostics before it leaves.
static void connectionDiagnosticsRoute(SessionService& svc,
                                       const satellite::ControllerDbService* controllerDb,
                                       const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    satellite::ConnectionDiagnosticsInput in;
    if (!readConnectionDiagnostics(svc, controllerDb, req.matches[1].str(), auth.deviceId, in)) {
        replyError(res, 404, "connection not found");
        return;
    }
    replyJson(res, jsonDump(satellite::buildConnectionDiagnostics(in)));
}

// Catalog routes are unauthenticated: the UI renders BEFORE pairing.
static void catalogRoute(const SessionService& svc,
                         const satellite::ControllerDbService* controllerDb, const Request& req,
                         Response& res) {
    const std::string locale =
        satellite::resolveCatalogLocale(req.get_header_value("Accept-Language"));
    const auto controllers = activeControllerDb(controllerDb);
    const std::string etag =
        satellite::catalogETag(SATELLITE_VERSION, locale, controllers->db.dbVersion);
    res.set_header("ETag", etag);
    res.set_header("Vary", "Accept-Language");
    if (req.get_header_value("If-None-Match") == etag) {
        res.status = 304;
        return;
    }
    const std::string langJson = readFile(g_webDir + "/lang/" + locale + ".json");
    const std::string enJson = (locale == "en") ? langJson : readFile(g_webDir + "/lang/en.json");
    replyJson(res, satellite::buildCatalogJson(locale, langJson, enJson, SATELLITE_VERSION,
                                               catalogBackendTraits(), controllers->db,
                                               svc.hostMediaSupport()));
}

// The active controller database, byte for byte, for a client whose network
// cannot reach dish.tinkernorth.com. Unauthenticated like the catalog.
static void replyMirrorFile(const satellite::ControllerDbService* controllerDb, const Request& req,
                            Response& res, const std::string& path) {
    const auto snap = activeControllerDb(controllerDb);
    satellite::MirrorFile file;
    if (!satellite::controllerDbMirrorFile(*snap, path, file)) {
        replyError(res, 404, "not in the active controller database");
        return;
    }
    res.set_header("ETag", file.etag);
    if (satellite::ifNoneMatchHits(req.get_header_value("If-None-Match"), file.etag)) {
        res.status = 304;
        return;
    }
    res.set_content(*file.bytes, JSON_MIME);
}

static void mirrorManifestRoute(const satellite::ControllerDbService* controllerDb,
                                const Request& req, Response& res) {
    replyMirrorFile(controllerDb, req, res, satellite::CONTROLLER_DB_MANIFEST);
}

static void mirrorRecordsRoute(const satellite::ControllerDbService* controllerDb,
                               const Request& req, Response& res) {
    replyMirrorFile(controllerDb, req, res, satellite::CONTROLLER_DB_RECORDS);
}

static void mirrorStringsRoute(const satellite::ControllerDbService* controllerDb,
                               const Request& req, Response& res) {
    replyMirrorFile(controllerDb, req, res, "strings/" + req.matches[1].str() + ".json");
}

static void catalogImageRoute(const Request& req, Response& res) {
    const std::string slug = req.matches[1].str();
    const auto& slugs = satellite::catalogImageSlugs();
    const bool known = std::find(slugs.begin(), slugs.end(), slug) != slugs.end();
    const std::string svg = known ? readFile(g_webDir + "/img/catalog/" + slug + ".svg") : "";
    if (svg.empty()) {
        replyError(res, 404, "unknown catalog image");
        return;
    }
    const std::string etag = std::string("\"") + SATELLITE_VERSION + "\"";
    res.set_header("ETag", etag);
    if (req.get_header_value("If-None-Match") == etag) {
        res.status = 304;
        return;
    }
    res.set_content(svg, "image/svg+xml");
}

// ---- the PC's screen ---------------------------------------------------------------

static void rejectNoScreenGrant(Response& res) {
    res.status = 403;
    JsonOut err;
    err["error"] = "forbidden";
    err["code"] = "SCREEN_NOT_GRANTED";
    replyJson(res, jsonDump(err));
}

// The device asking, when it is paired and has a session that may see the screen.
// Nothing after an answer was written.
static bool screenAuthed(const RouteServices& services, const Request& req, Response& res,
                         ClientAuth& out) {
    if (!clientAuthed(req, res, out)) return false;
    if (services.screen != nullptr && services.svc.holdsScreenGrant(out.deviceId)) return true;
    rejectNoScreenGrant(res);
    return false;
}

static std::string desktopNameFor(const Request& req) {
    const std::string locale =
        satellite::resolveCatalogLocale(req.get_header_value("Accept-Language"));
    const std::string langJson = readFile(g_webDir + "/lang/" + locale + ".json");
    const std::string enJson = (locale == "en") ? langJson : readFile(g_webDir + "/lang/en.json");
    return satellite::catalogString(langJson, enJson, "catalog.app.desktop.name");
}

static void replyScreenState(satellite::screen::ScreenService& screen, const std::string& deviceId,
                             DeviceRole role, const Request& req, Response& res) {
    res.set_header("Vary", "Accept-Language");
    replyJson(res, jsonDump(satellite::screen::screenStateJson(screen.view(deviceId, role),
                                                               desktopNameFor(req))));
}

static void screenStateRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    replyScreenState(*services.screen, auth.deviceId, auth.device.role, req, res);
}

static void writeScreenRoute(const RouteServices& services, const Request& req, Response& res) {
    using satellite::screen::ScreenAnswer;
    if (!g_appRunning) {
        replyError(res, 503, "shutting down");
        return;
    }
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    Json body;
    satellite::screen::ScreenRequest request;
    if (!jsonRequestBody(req.body, body) || !satellite::screen::parseScreenRequest(body, request)) {
        replyError(res, 400,
                   "at least one of app, video and audio is required, each with a known value; "
                   "viewer must describe the viewer");
        return;
    }
    satellite::screen::ScreenCaller caller{auth.deviceId, auth.device.name, auth.pairingKey,
                                           satellite::parseIPv4Nbo(req.remote_addr),
                                           auth.device.role};
    const ScreenAnswer answer = services.screen->put(caller, request);
    sodium_memzero(caller.pairingKey.data(), caller.pairingKey.size());
    switch (answer) {
    case ScreenAnswer::Ok:
        replyScreenState(*services.screen, auth.deviceId, auth.device.role, req, res);
        return;
    case ScreenAnswer::UnknownApp:
        replyError(res, 404, "unknownApp");
        return;
    case ScreenAnswer::UnknownTarget:
        replyError(res, 404, "unknownTarget");
        return;
    case ScreenAnswer::ViewerNeeded:
        replyError(res, 400, "viewer is required to view on this device");
        return;
    case ScreenAnswer::NothingPlayable:
        replyError(res, 422, "nothingPlayable");
        return;
    case ScreenAnswer::NotGranted:
        rejectNoScreenGrant(res);
        return;
    case ScreenAnswer::NotReady:
        replyError(res, 503, "not ready");
        return;
    }
}

static void closeAppRoute(const RouteServices& services, const Request& req, Response& res) {
    using satellite::screen::DomainCloseResult;
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    const std::string appId = req.matches[1];
    const bool force = req.has_param("force") &&
                       satellite::screen::parseForceQueryParam(req.get_param_value("force"));
    switch (services.screen->closeAppV8(auth.deviceId, auth.device.role, appId, force)) {
    case DomainCloseResult::Ok:
        replyScreenState(*services.screen, auth.deviceId, auth.device.role, req, res);
        return;
    case DomainCloseResult::UnknownApp:
        replyError(res, 404, "unknownApp");
        return;
    case DomainCloseResult::NotClosable:
        replyError(res, 400,
                   appId == satellite::screen::DESKTOP_APP_ID ? "the desktop cannot be closed"
                                                              : "this system app cannot be closed");
        return;
    case DomainCloseResult::Forbidden: {
        res.status = 403;
        JsonOut j;
        j["ok"] = false;
        j["error"] = "forbidden";
        j["code"] = "FORBIDDEN";
        replyJson(res, jsonDump(j));
        return;
    }
    }
}

static void refreshAppsRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto lib = services.screen->refreshAppsNow();
    replyJson(res, jsonDump(satellite::screen::screenLibraryJson(lib, desktopNameFor(req))));
}

static void overlayScreenRoute(const RouteServices& services, const Request& req, Response& res) {
    if (!g_appRunning) {
        replyError(res, 503, "shutting down");
        return;
    }
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    Json body;
    satellite::cast::StreamOverlayMode mode = satellite::cast::StreamOverlayMode::Off;
    if (!jsonRequestBody(req.body, body) || !satellite::screen::parseOverlayRequest(body, mode)) {
        replyError(res, 400, "overlay must be off, intro or pinned");
        return;
    }
    const bool appliedToCast = services.screen->setCastOverlay(mode);
    JsonOut out;
    out["ok"] = true;
    out["overlay"] = satellite::cast::streamOverlayModeName(mode);
    out["appliedToCast"] = appliedToCast;
    replyJson(res, jsonDump(out));
}

static void castTargetsRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    const uint32_t asker = satellite::parseIPv4Nbo(req.remote_addr);
    replyJson(res,
              jsonDump(satellite::screen::castTargetsJson(services.screen->castTargets(asker))));
}

static void screenLibraryRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    const std::string locale =
        satellite::resolveCatalogLocale(req.get_header_value("Accept-Language"));
    const auto lib = services.screen->library();
    const std::string etag = "\"lib-" + std::to_string(lib.catalogVersion) + "-" +
                             std::to_string(lib.epoch) + "-" + locale + "\"";
    res.set_header("ETag", etag);
    res.set_header("Vary", "Accept-Language");
    if (satellite::ifNoneMatchHits(req.get_header_value("If-None-Match"), etag)) {
        res.status = 304;
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenLibraryJson(lib, desktopNameFor(req))));
}

static void screenAppArtRoute(const RouteServices& services, const Request& req, Response& res) {
    static constexpr const char* ART_CACHE_CONTROL = "private, max-age=86400, must-revalidate";
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    const std::string appId = req.matches[1];
    std::string rawVariant = "cover";
    if (req.has_param("variant")) {
        rawVariant = req.get_param_value("variant");
    } else if (req.has_param("kind")) {
        rawVariant = req.get_param_value("kind");
    }
    const bool strict = req.has_param("strict") && (req.get_param_value("strict") == "1" ||
                                                    req.get_param_value("strict") == "true");
    const satellite::screen::AppArtVariant variant =
        satellite::screen::parseAppArtVariant(rawVariant);
    const std::string ifNoneMatch = req.get_header_value("If-None-Match");
    const satellite::screen::ArtLookupResult lookup =
        services.screen->lookupArt(appId, variant, ifNoneMatch, !strict);
    const std::string resolvedVariantName =
        satellite::screen::appArtVariantName(lookup.resolvedVariant);
    const std::string resolvedAspect =
        !lookup.aspect.empty()
            ? lookup.aspect
            : std::string(satellite::screen::appArtVariantAspect(lookup.resolvedVariant));
    if (lookup.status == satellite::screen::ArtLookupStatus::NotModified) {
        if (!lookup.etag.empty()) res.set_header("ETag", lookup.etag);
        res.set_header("X-Dish-Art-Variant", resolvedVariantName);
        if (!resolvedAspect.empty()) res.set_header("X-Dish-Art-Aspect", resolvedAspect);
        res.set_header("Cache-Control", ART_CACHE_CONTROL);
        res.set_header("X-Content-Type-Options", "nosniff");
        res.status = 304;
        return;
    }
    if (lookup.status != satellite::screen::ArtLookupStatus::Found || !lookup.file ||
        lookup.file->bytes.empty()) {
        replyError(res, 404, "artNotFound");
        return;
    }
    const std::string_view sniffedType =
        satellite::screen::sniffImageContentType(lookup.file->bytes);
    if (sniffedType.empty()) {
        replyError(res, 404, "artNotFound");
        return;
    }
    const std::string& etag = !lookup.file->etag.empty() ? lookup.file->etag : lookup.etag;
    if (!etag.empty()) {
        res.set_header("ETag", etag);
        if (satellite::ifNoneMatchHits(ifNoneMatch, etag)) {
            res.set_header("X-Dish-Art-Variant", resolvedVariantName);
            if (!resolvedAspect.empty()) res.set_header("X-Dish-Art-Aspect", resolvedAspect);
            res.set_header("Cache-Control", ART_CACHE_CONTROL);
            res.set_header("X-Content-Type-Options", "nosniff");
            res.status = 304;
            return;
        }
    }
    res.set_header("X-Dish-Art-Variant", resolvedVariantName);
    if (!resolvedAspect.empty()) res.set_header("X-Dish-Art-Aspect", resolvedAspect);
    res.set_header("Cache-Control", ART_CACHE_CONTROL);
    res.set_header("X-Content-Type-Options", "nosniff");
    res.set_content(lookup.file->bytes, std::string(sniffedType));
}

static void replyV8DomainError(Response& res, satellite::screen::DomainError err,
                               uint32_t maxVirtualDisplays = 0U,
                               const std::string& fallbackDisplayId = {},
                               const std::string& installedVersion = {},
                               const std::string& bundledVersion = {}) {
    using satellite::screen::DomainError;
    if (err == DomainError::None) { return; }
    res.status = satellite::screen::domainErrorHttpStatus(err);
    JsonOut j;
    j["ok"] = false;
    j["error"] = satellite::screen::domainErrorCode(err);
    j["code"] = satellite::screen::domainErrorCode(err);
    if (err == DomainError::VirtualDisplayLimitReached) {
        j["maxVirtualDisplays"] = maxVirtualDisplays;
    }
    if (!fallbackDisplayId.empty()) { j["fallbackAttachDisplayId"] = fallbackDisplayId; }
    if (!installedVersion.empty()) { j["installedVersion"] = installedVersion; }
    if (!bundledVersion.empty()) { j["bundledVersion"] = bundledVersion; }
    replyJson(res, jsonDump(j));
}

static void listStreamsV8Route(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto roster = services.screen->streamsRoster(auth.deviceId, auth.device.role);
    replyJson(res, jsonDump(satellite::screen::streamsRosterJson(roster, auth.device.role ==
                                                                             DeviceRole::Admin)));
}

static void createStreamV8Route(const RouteServices& services, const Request& req, Response& res) {
    if (!g_appRunning) {
        replyError(res, 503, "shutting down");
        return;
    }
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    Json body;
    satellite::screen::CreateStreamRequest createReq;
    if (!jsonRequestBody(req.body, body) ||
        !satellite::screen::parseCreateStreamRequest(body, createReq)) {
        replyV8DomainError(res, satellite::screen::DomainError::InvalidRequest);
        return;
    }
    satellite::screen::ScreenCaller caller{auth.deviceId, auth.device.name, auth.pairingKey,
                                           satellite::parseIPv4Nbo(req.remote_addr),
                                           auth.device.role};
    satellite::screen::StreamEntry entry;
    satellite::screen::StreamSalt salt{};
    satellite::screen::ViewerTag tag{};
    uint16_t port = 0U;
    const auto out = services.screen->createStreamV8(caller, auth.device.role, createReq, &entry,
                                                     &salt, &tag, &port);
    sodium_memzero(caller.pairingKey.data(), caller.pairingKey.size());
    if (out.error != satellite::screen::DomainError::None) {
        replyV8DomainError(res, out.error, out.maxVirtualDisplays, out.fallbackAttachDisplayId,
                           out.installedVersion, out.bundledVersion);
        return;
    }
    const auto ov = services.screen->overview();
    res.status = 201;
    // ERR-WIRE-02: full 13-field 201 Created response for zero-RTT client launch.
    JsonOut j;
    j["ok"] = true;
    j["stream"] = satellite::screen::streamEntryJson(entry, auth.device.role == DeviceRole::Admin);
    j["port"] = port;
    j["salt"] = hexEncode(salt.data(), salt.size());
    j["viewerTag"] = hexEncode(tag.data(), tag.size());
    j["aead"] = entry.params.cipher == satellite::screen::MediaCipher::Aes256Gcm
                    ? "aes256gcm"
                    : "chacha20poly1305";
    j["reportEveryFrames"] = entry.params.reportEveryFrames;
    j["maxFrameBytes"] = satellite::screen::STREAM_MAX_FRAME_BYTES;
    j["audioChannels"] = entry.hasAudio ? entry.params.audioChannels : uint8_t{0U};
    j["capturedChannels"] = ov.capturedAudioChannels;
    j["fastPath"] = 2;
    j["displayId"] = entry.displaySourceId;
    j["inputPolicy"] = satellite::screen::inputControlModeName(entry.inputPolicy.mode);
    replyJson(res, jsonDump(j));
}

static void patchStreamV8Route(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    Json body;
    satellite::screen::PatchStreamRequest patchReq;
    if (!jsonRequestBody(req.body, body) ||
        !satellite::screen::parsePatchStreamRequest(body, patchReq)) {
        replyV8DomainError(res, satellite::screen::DomainError::InvalidRequest);
        return;
    }
    satellite::screen::StreamEntry entry;
    satellite::screen::StreamSalt salt{};
    satellite::screen::ViewerTag tag{};
    uint16_t port = 0U;
    const auto out = services.screen->patchStreamV8(auth.deviceId, auth.device.role, streamId,
                                                    patchReq, &entry, &salt, &tag, &port);
    if (out.error != satellite::screen::DomainError::None) {
        replyV8DomainError(res, out.error);
        return;
    }
    const auto ov = services.screen->overview();
    JsonOut j;
    j["ok"] = true;
    j["fastPath"] = out.fastPath;
    j["stream"] = satellite::screen::streamEntryJson(entry, auth.device.role == DeviceRole::Admin);
    j["audioChannels"] = entry.hasAudio ? entry.params.audioChannels : uint8_t{0U};
    j["capturedChannels"] = ov.capturedAudioChannels;
    j["displayId"] = entry.displaySourceId;
    j["inputPolicy"] = satellite::screen::inputControlModeName(entry.inputPolicy.mode);
    // ERR-WIRE-02: fastPath 3 rotated streamId returns fresh media credentials immediately.
    if (out.fastPath == 3U) {
        j["port"] = port;
        j["salt"] = hexEncode(salt.data(), salt.size());
        j["viewerTag"] = hexEncode(tag.data(), tag.size());
        j["aead"] = entry.params.cipher == satellite::screen::MediaCipher::Aes256Gcm
                        ? "aes256gcm"
                        : "chacha20poly1305";
        j["reportEveryFrames"] = entry.params.reportEveryFrames;
        j["maxFrameBytes"] = satellite::screen::STREAM_MAX_FRAME_BYTES;
    }
    replyJson(res, jsonDump(j));
}

static void deleteStreamV8Route(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    const bool stopApp = req.has_param("stopApp") && (req.get_param_value("stopApp") == "1" ||
                                                      req.get_param_value("stopApp") == "true");
    const auto out =
        services.screen->deleteStreamV8(auth.deviceId, auth.device.role, streamId, stopApp);
    if (out.error != satellite::screen::DomainError::None) {
        replyV8DomainError(res, out.error);
        return;
    }
    JsonOut j;
    j["ok"] = true;
    j["streamId"] = streamId;
    replyJson(res, jsonDump(j));
}

static void screenDisplaysV8Route(const RouteServices& services, const Request& req,
                                  Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto roster = services.screen->streamsRoster(auth.deviceId, auth.device.role);
    const auto ov = services.screen->overview();
    replyJson(res, jsonDump(satellite::screen::displaysResponseJson(
                       roster, ov.virtualDisplayDriver, auth.device.role == DeviceRole::Admin)));
}

static void streamInputPolicyV8Route(const RouteServices& services, const Request& req,
                                     Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    const Json body = parseBody(req.body);
    const auto parsed = satellite::screen::parseInputControlMode(jsonStr(body, "inputPolicy"));
    if (!parsed) {
        replyV8DomainError(res, satellite::screen::DomainError::InvalidRequest);
        return;
    }
    const auto err =
        services.screen->setStreamInputPolicy(auth.deviceId, auth.device.role, streamId, *parsed);
    if (err != satellite::screen::DomainError::None) {
        replyV8DomainError(res, err);
        return;
    }
    JsonOut j;
    j["ok"] = true;
    j["streamId"] = streamId;
    j["inputPolicy"] = satellite::screen::inputControlModeName(*parsed);
    replyJson(res, jsonDump(j));
}

static void panicMuteV8Route(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const Json body = parseBody(req.body);
    const bool muted = jsonBool(body, "muted", true);
    const auto err = services.screen->setPanicMuteGuests(auth.device.role, muted);
    if (err != satellite::screen::DomainError::None) {
        replyV8DomainError(res, err);
        return;
    }
    JsonOut j;
    j["ok"] = true;
    j["panicMutedGuests"] = muted;
    replyJson(res, jsonDump(j));
}

static void registerScreenRoutes(httplib::Server& server, const RouteServices& services) {
    server.Get("/api/screen", [services](const Request& req, Response& res) {
        screenStateRoute(services, req, res);
    });
    server.Post("/api/screen", [services](const Request& req, Response& res) {
        writeScreenRoute(services, req, res);
    });
    server.Get("/api/screen/streams", [services](const Request& req, Response& res) {
        listStreamsV8Route(services, req, res);
    });
    server.Post("/api/screen/streams", [services](const Request& req, Response& res) {
        createStreamV8Route(services, req, res);
    });
    server.Patch(R"(/api/screen/streams/(\d+))", [services](const Request& req, Response& res) {
        patchStreamV8Route(services, req, res);
    });
    server.Delete(R"(/api/screen/streams/(\d+))", [services](const Request& req, Response& res) {
        deleteStreamV8Route(services, req, res);
    });
    server.Post(R"(/api/screen/streams/(\d+)/input-policy)",
                [services](const Request& req, Response& res) {
                    streamInputPolicyV8Route(services, req, res);
                });
    server.Post("/api/screen/roster/panic-mute", [services](const Request& req, Response& res) {
        panicMuteV8Route(services, req, res);
    });
    server.Get("/api/screen/displays", [services](const Request& req, Response& res) {
        screenDisplaysV8Route(services, req, res);
    });
    server.Post("/api/screen/overlay", [services](const Request& req, Response& res) {
        overlayScreenRoute(services, req, res);
    });
    server.Get("/api/screen/library", [services](const Request& req, Response& res) {
        screenLibraryRoute(services, req, res);
    });
    server.Post("/api/screen/apps/refresh", [services](const Request& req, Response& res) {
        refreshAppsRoute(services, req, res);
    });
    server.Get(R"(/api/screen/apps/([^/]+)/art)", [services](const Request& req, Response& res) {
        screenAppArtRoute(services, req, res);
    });
    server.Get(
        R"(/api/screen/apps/([^/]+)/artwork)",
        [services](const Request& req, Response& res) { screenAppArtRoute(services, req, res); });
    server.Delete(R"(/api/screen/apps/([^/]+))", [services](const Request& req, Response& res) {
        closeAppRoute(services, req, res);
    });
    server.Get("/api/screen/targets", [services](const Request& req, Response& res) {
        castTargetsRoute(services, req, res);
    });
}

static httplib::Server::HandlerResponse nameClientThread(const Request&, Response&) {
    setThreadRole(ThreadRole::HttpClient);
    return httplib::Server::HandlerResponse::Unhandled;
}

// Client API server routes: pairing + sessions + catalog.
void registerClientRoutes(httplib::Server& server, const RouteServices& services) {
    SessionService& svc = services.svc;
    const satellite::ControllerDbService* const controllerDb = services.controllerDb;
    server.set_pre_routing_handler(nameClientThread);
    // POST /api/pair: PIN-gated (or QR/SPAKE2+/hmacProof-gated); no device auth
    // for the unauthenticated pairing paths (the device is not paired yet).
    server.Post("/api/pair",
                [services](const Request& req, Response& res) { pairRoute(services, req, res); });
    server.Get("/api/pair/status",
               [&svc](const Request& req, Response& res) { pairStatusRoute(svc, req, res); });
    server.Delete("/api/pair",
                  [&svc](const Request& req, Response& res) { selfUnpairRoute(svc, req, res); });

    // PUT /api/connections: idempotent session upsert keyed on deviceId.
    server.Put("/api/connections",
               [&svc](const Request& req, Response& res) { upsertConnectionRoute(svc, req, res); });
    server.Get(R"(/api/connections/(\w+))",
               [&svc](const Request& req, Response& res) { sessionViewRoute(svc, req, res); });
    server.Delete(R"(/api/connections/(\w+))",
                  [&svc](const Request& req, Response& res) { closeSessionRoute(svc, req, res); });
    server.Get(R"(/api/connections/(\w+)/diagnostics)",
               [&svc, controllerDb](const Request& req, Response& res) {
                   connectionDiagnosticsRoute(svc, controllerDb, req, res);
               });
    server.Put(R"(/api/connections/(\w+)/controllers/(\d+))",
               [&svc](const Request& req, Response& res) { putControllerRoute(svc, req, res); });
    server.Delete(
        R"(/api/connections/(\w+)/controllers/(\d+))",
        [&svc](const Request& req, Response& res) { deleteControllerRoute(svc, req, res); });

    // No auth on the read-only info surface: the client UI renders BEFORE pairing.
    server.Get("/api/host", hostProbeRoute);
    server.Post("/api/host/sleep", [services](const Request& req, Response& res) {
        hostSleepRoute(services, req, res);
    });
    server.Get("/api/server/capabilities", [services](const Request& req, Response& res) {
        capabilitiesRoute(services, req, res);
    });
    server.Get("/api/catalog", [&svc, controllerDb](const Request& req, Response& res) {
        catalogRoute(svc, controllerDb, req, res);
    });
    server.Get(R"(/api/catalog/images/([\w-]+))", catalogImageRoute);
    server.Get("/api/controllers/v1/manifest.json",
               [controllerDb](const Request& req, Response& res) {
                   mirrorManifestRoute(controllerDb, req, res);
               });
    server.Get("/api/controllers/v1/controllers.json",
               [controllerDb](const Request& req, Response& res) {
                   mirrorRecordsRoute(controllerDb, req, res);
               });
    server.Get(R"(/api/controllers/v1/strings/([A-Za-z-]+)\.json)",
               [controllerDb](const Request& req, Response& res) {
                   mirrorStringsRoute(controllerDb, req, res);
               });
    registerScreenRoutes(server, services);
}
