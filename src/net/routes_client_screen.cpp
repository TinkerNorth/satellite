// SPDX-License-Identifier: LGPL-3.0-or-later

// Client API screen, library, artwork, cast targets & v8 multi-stream endpoints.
#include "net/routes_client_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/catalog.h"
#include "core/controller_db.h"
#include "core/hex.h"
#include "core/ipv4_util.h"
#include "core/json.h"
#include "core/screen/screen_api.h"
#include "core/screen/steam_vdf.h"
#include "core/session_service.h"
#include "net/routes_common.h"
#include "net/screen_json.h"

#include <sodium.h>

#include <cstdlib>
#include <string>

using satellite::Json;
using satellite::jsonBool;
using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonRequestBody;
using satellite::jsonStr;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::client_routes {

namespace {

void rejectNoScreenGrant(Response& res) {
    res.status = 403;
    JsonOut err;
    err["error"] = "forbidden";
    err["code"] = "SCREEN_NOT_GRANTED";
    replyJson(res, jsonDump(err));
}

bool screenAuthed(const RouteServices& services, const Request& req, Response& res,
                  ClientAuth& out) {
    if (!clientAuthed(req, res, out)) return false;
    if (services.screen != nullptr && services.svc.holdsScreenGrant(out.deviceId)) return true;
    rejectNoScreenGrant(res);
    return false;
}

std::string desktopNameFor(const Request& req) {
    const std::string locale =
        satellite::resolveCatalogLocale(req.get_header_value("Accept-Language"));
    const std::string langJson = readFile(g_webDir + "/lang/" + locale + ".json");
    const std::string enJson = (locale == "en") ? langJson : readFile(g_webDir + "/lang/en.json");
    return satellite::catalogString(langJson, enJson, "catalog.app.desktop.name");
}

void replyScreenState(satellite::screen::IScreenServiceApi& screen, const std::string& deviceId,
                      DeviceRole role, const Request& req, Response& res) {
    res.set_header("Vary", "Accept-Language");
    replyJson(res, jsonDump(satellite::screen::screenStateJson(screen.view(deviceId, role),
                                                               desktopNameFor(req))));
}

void screenStateRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    replyScreenState(*services.screen, auth.deviceId, auth.device.role, req, res);
}

void writeScreenRoute(const RouteServices& services, const Request& req, Response& res) {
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

void closeAppRoute(const RouteServices& services, const Request& req, Response& res) {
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

void refreshAppsRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto lib = services.screen->refreshAppsNow();
    replyJson(res, jsonDump(satellite::screen::screenLibraryJson(lib, desktopNameFor(req))));
}

void overlayScreenRoute(const RouteServices& services, const Request& req, Response& res) {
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

void castTargetsRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) return;
    const uint32_t asker = satellite::parseIPv4Nbo(req.remote_addr);
    replyJson(res,
              jsonDump(satellite::screen::castTargetsJson(services.screen->castTargets(asker))));
}

void screenLibraryRoute(const RouteServices& services, const Request& req, Response& res) {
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

void screenAppArtRoute(const RouteServices& services, const Request& req, Response& res) {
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

void replyV8DomainError(Response& res, satellite::screen::DomainError err,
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

void listStreamsV8Route(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto roster = services.screen->streamsRoster(auth.deviceId, auth.device.role);
    replyJson(res, jsonDump(satellite::screen::streamsRosterJson(
                       roster, auth.device.role == DeviceRole::Admin)));
}

void createStreamV8Route(const RouteServices& services, const Request& req, Response& res) {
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

void patchStreamV8Route(const RouteServices& services, const Request& req, Response& res) {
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

void deleteStreamV8Route(const RouteServices& services, const Request& req, Response& res) {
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

void screenDisplaysV8Route(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!screenAuthed(services, req, res, auth)) { return; }
    const auto roster = services.screen->streamsRoster(auth.deviceId, auth.device.role);
    const auto ov = services.screen->overview();
    replyJson(res, jsonDump(satellite::screen::displaysResponseJson(
                       roster, ov.virtualDisplayDriver, auth.device.role == DeviceRole::Admin)));
}

void streamInputPolicyV8Route(const RouteServices& services, const Request& req, Response& res) {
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

void panicMuteV8Route(const RouteServices& services, const Request& req, Response& res) {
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

} // namespace

void registerClientScreenRoutes(httplib::Server& server, const RouteServices& services) {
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

} // namespace satellite::net::client_routes
