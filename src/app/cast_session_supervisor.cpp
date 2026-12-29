// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/cast_session_supervisor.h"

#include "app/supervisor_host.h"
#include "core/cast/cast_feedback.h"
#include "core/cast/cast_meta_channel.h"
#include "core/cast/webrtc_sdp.h"
#include "core/screen/library_index.h"
#include "net/cast_lane.h"

#include <algorithm>
#include <array>
#include <span>
#include <utility>

namespace satellite::screen {

cast::LaunchAppInfo CastSessionSupervisor::buildLaunchAppInfo(ICastSupervisorHost& host,
                                                              const FoundApp& entry) const {
    cast::LaunchAppInfo info;
    info.title = entry.name;
    if (!entry.category.empty() && entry.category != "desktop") { info.subtitle = entry.category; }
    // WEB-CAST-04 / D-65: fetch artwork strictly off screen.state and off onPort(),
    // embedding inline data URL only when <= 35 KiB (safely under Cast 64 KiB cap).
    if (!entry.id.empty() && entry.id != DESKTOP_APP_ID) {
        const ArtLookupResult art = host.lookupArtOffLock(entry.id, AppArtVariant::Hero);
        if (art.status == ArtLookupStatus::Found && art.file && !art.file->bytes.empty()) {
            const std::string_view mime = sniffImageContentType(art.file->bytes);
            if (!mime.empty()) {
                info.artDataUrl =
                    encodeBase64DataUrl(mime, art.file->bytes, CAST_LAUNCH_ART_DATA_URL_MAX_BYTES);
            }
        }
    }
    return info;
}

void CastSessionSupervisor::dropActiveMedia(ICastSupervisorHost& host, bool sendCloseNotify) {
    if (!activeCast_) { return; }
    if (sendCloseNotify && activeCast_->dtls) {
        activeCast_->dtls->shutdown();
        if (CastLane* lane = host.activeCastLane()) {
            std::array<uint8_t, IScreenDtlsTransport::MAX_DATAGRAM_BYTES> out{};
            size_t n = 0U;
            while ((n = activeCast_->dtls->pollOutgoing(out)) > 0U) {
                DtlsDatagram* cell = lane->dtlsOutbound.claim();
                if (cell == nullptr) { break; }
                std::copy_n(out.begin(), n, cell->bytes.begin());
                cell->size = static_cast<uint16_t>(n);
                lane->dtlsOutbound.publish();
            }
            host.wakeSender();
        }
    }
    // B-7: detach ONLY the Cast attachment; preserve co-watching Native/GameStream viewers!
    host.detachCastFromPipelines();
    host.dropCastLane();
    activeCast_.reset();
    lastCastFigures_.reset();
}

void CastSessionSupervisor::onHostScreenRefreshed(ICastSupervisorHost& host,
                                                  const HostScreen& screen, bool ready) {
    if (!ready || !activeCast_) { return; }
    if (const std::optional<VideoParams> next = cast::pickCastVideo(activeCast_->display, screen)) {
        activeCast_->video = *next;
    } else {
        host.onCastFailed(EndReason::EncoderFailed, "the host can no longer encode H.264 for Cast");
        dropActiveMedia(host, true);
    }
}

void CastSessionSupervisor::handleOffer(ICastSupervisorHost& host, CastRef device,
                                        const cast::OfferedStream& offered) {
    dropActiveMedia(host, false);
    if (!host.ensureLanesRunning()) {
        if (auto* bridge = host.castMediaBridge()) {
            bridge->sendLoseStream(device, offered.offer.stream);
        }
        return;
    }

    const HostScreen screen = host.currentHostScreen();
    const std::optional<VideoParams> video = cast::pickCastVideo(offered.display, screen);
    if (!video) {
        host.log(LogLevel::WARN, "Cast offer declined: host cannot encode H.264");
        if (auto* bridge = host.castMediaBridge()) {
            bridge->sendLoseStream(device, offered.offer.stream);
        }
        return;
    }
    const std::optional<cast::ParsedSdpOffer> parsed = cast::parseOfferSdp(offered.offer.sdp);
    if (!parsed) {
        host.log(LogLevel::WARN, "Cast offer declined: unreadable or incompatible WebRTC SDP");
        if (auto* bridge = host.castMediaBridge()) {
            bridge->sendLoseStream(device, offered.offer.stream);
        }
        return;
    }
    auto& crypto = host.crypto();
    const std::unique_ptr<IScreenDtlsIdentity> id = crypto.generateDtlsIdentity();
    if (!id) {
        if (auto* bridge = host.castMediaBridge()) {
            bridge->sendLoseStream(device, offered.offer.stream);
        }
        return;
    }

    const std::string localUfrag = crypto.randomIceToken(8U);
    const std::string localPwd = crypto.randomIceToken(24U);
    const std::string cname = "satellite-" + crypto.randomIceToken(8U);
    const uint32_t videoSsrc = crypto.randomNonZero32();
    const uint32_t audioSsrc = crypto.randomNonZero32();

    cast::SdpAnswerConfig answerConfig;
    answerConfig.localUfrag = localUfrag;
    answerConfig.localPwd = localPwd;
    answerConfig.localFingerprint = id->fingerprint();
    answerConfig.cname = cname;
    answerConfig.videoSsrc = videoSsrc;
    answerConfig.audioSsrc = audioSsrc;
    answerConfig.wantAudio = (offered.audioTrack || offered.sound) && host.isSoundHealthy();
    answerConfig.enableDataChannel = true;
    answerConfig.port = host.boundMediaPort();
    answerConfig.candidateIpv4s = {offered.ownAddress != 0U ? offered.ownAddress
                                                            : LOOPBACK_IPV4_NBO};
    const std::optional<cast::BuiltSdpAnswer> built = cast::buildAnswerSdp(*parsed, answerConfig);
    if (!built) {
        host.log(LogLevel::WARN, "Cast offer declined: no usable H.264/ICE/DTLS parameters");
        if (auto* bridge = host.castMediaBridge()) {
            bridge->sendLoseStream(device, offered.offer.stream);
        }
        return;
    }
    auto dtls = crypto.createDtlsServer(*id, built->remoteFingerprint);
    if (!dtls) {
        if (auto* bridge = host.castMediaBridge()) {
            bridge->sendLoseStream(device, offered.offer.stream);
        }
        return;
    }

    CastLaneSetup laneSetup;
    laneSetup.id = nextCastLaneId_++;
    laneSetup.localUfrag = localUfrag;
    laneSetup.localPwd = localPwd;
    laneSetup.remoteUfrag = built->remoteUfrag;
    laneSetup.videoPt = built->videoPayloadType;
    laneSetup.videoSsrc = videoSsrc;
    laneSetup.videoMid = built->videoMid;
    laneSetup.hasAudio = built->audioAccepted;
    if (built->audioAccepted) {
        laneSetup.audioPt = built->audioPayloadType;
        laneSetup.audioSsrc = audioSsrc;
        laneSetup.audioMid = built->audioMid;
        laneSetup.audioPtimeMs = built->audioPtimeMs;
    }
    laneSetup.videoExtensions = built->videoExtensions;
    laneSetup.audioExtensions = built->audioExtensions;
    laneSetup.cname = cname;
    laneSetup.videoCname = cname + "-v";
    laneSetup.audioCname = cname + "-a";
    laneSetup.ntpEpochAtStartUs = unixEpochNowUs();
    laneSetup.sound = offered.sound;
    laneSetup.videoStartSeq = static_cast<uint16_t>(crypto.randomU32() & 0xFFFFU);
    laneSetup.videoStartTs = crypto.randomU32();
    laneSetup.audioStartSeq = static_cast<uint16_t>(crypto.randomU32() & 0xFFFFU);
    laneSetup.audioStartTs = crypto.randomU32();

    host.openCastLane(laneSetup);

    ActiveCastMedia active;
    active.device = device;
    active.laneId = laneSetup.id;
    active.streamId = offered.offer.stream;
    active.display = offered.display;
    active.video = *video;
    active.hasAudio = built->audioAccepted;
    active.audioPtimeMs = built->audioPtimeMs;
    active.audioInbandFec = built->audioInbandFec;
    active.soundWanted = offered.sound;
    active.sctpEnabled = built->dataChannelAccepted;
    active.dtls = std::move(dtls);
    activeCast_ = std::move(active);
    lastCastFigures_.reset();

    if (auto* bridge = host.castMediaBridge()) {
        bridge->sendAnswer(device, offered.offer.stream, built->sdp);
    }
}

void CastSessionSupervisor::stepDtls(ICastSupervisorHost& host) {
    if (!activeCast_ || !activeCast_->dtls) { return; }
    CastLane* lane = host.findCastLane(activeCast_->laneId);
    if (lane == nullptr) {
        dropActiveMedia(host, false);
        return;
    }

    const auto flushDtlsOut = [&]() {
        bool sentAny = false;
        std::array<uint8_t, IScreenDtlsTransport::MAX_DATAGRAM_BYTES> out{};
        size_t n = 0U;
        while ((n = activeCast_->dtls->pollOutgoing(out)) > 0U) {
            DtlsDatagram* cell = lane->dtlsOutbound.claim();
            if (cell == nullptr) { break; }
            std::copy_n(out.begin(), n, cell->bytes.begin());
            cell->size = static_cast<uint16_t>(n);
            lane->dtlsOutbound.publish();
            sentAny = true;
        }
        if (sentAny) { host.wakeSender(); }
    };

    while (const DtlsDatagram* pkt = lane->dtlsInbound.front()) {
        activeCast_->dtls->feed(pkt->span());
        lane->dtlsInbound.release();
    }

    const auto now = ScreenClock::now();
    if (activeCast_->dtlsTimeoutAt && now >= *activeCast_->dtlsTimeoutAt) {
        activeCast_->dtlsTimeoutAt.reset();
        activeCast_->dtls->handleTimeout();
    }
    if (const std::optional<uint32_t> timeoutMs = activeCast_->dtls->nextTimeoutMs()) {
        activeCast_->dtlsTimeoutAt = now + std::chrono::milliseconds(*timeoutMs);
    } else {
        activeCast_->dtlsTimeoutAt.reset();
    }

    flushDtlsOut();

    const DtlsTransportState st = activeCast_->dtls->state();
    if (st == DtlsTransportState::Established && !activeCast_->srtpReady) {
        const std::optional<SrtpKeyMaterial>& keys = activeCast_->dtls->srtpKeys();
        const bool installed = keys && host.installCastSrtpKeys(activeCast_->laneId, *keys);
        if (!installed) {
            const CastRef dev = activeCast_->device;
            const std::string sid = activeCast_->streamId;
            dropActiveMedia(host, false);
            if (auto* bridge = host.castMediaBridge()) { bridge->sendLoseStream(dev, sid); }
            return;
        }
        if (activeCast_->sctpEnabled && !activeCast_->sctp) {
            auto& crypto = host.crypto();
            cast::SctpConfig sctpCfg;
            sctpCfg.localInitiateTag = crypto.randomNonZero32();
            sctpCfg.localInitialTsn = crypto.randomU32();
            crypto.randomBytes(sctpCfg.cookieSecret.data(), sctpCfg.cookieSecret.size());
            activeCast_->sctp = std::make_unique<cast::SctpAssociation>(sctpCfg);
        }
        activeCast_->srtpReady = true;
    }

    if (activeCast_->srtpReady && activeCast_->sctp) {
        const uint64_t nowUs = lane->clockUs(ScreenClock::now());
        std::array<uint8_t, cast::SCTP_MAX_DATAGRAM_BYTES> appBuf{};
        size_t appLen = 0U;
        while ((appLen = activeCast_->dtls->readApplicationData(appBuf)) > 0U) {
            activeCast_->sctp->onInboundPacket(appBuf.data(), appLen, nowUs);
        }

        cast::SctpMessageMeta msgMeta{};
        std::array<uint8_t, cast::SCTP_MAX_MESSAGE_BYTES> msgBuf{};
        size_t msgLen = 0U;
        while (
            activeCast_->sctp->pollInboundMessage(msgMeta, msgBuf.data(), msgBuf.size(), msgLen)) {
            const cast::SctpDataChannel* ch =
                activeCast_->sctp->findChannelByStream(msgMeta.streamId);
            if (ch == nullptr || ch->labelView() != "meta" ||
                msgMeta.ppid != cast::SCTP_PPID_STRING || msgLen == 0U) {
                continue;
            }
            const std::string_view payload(reinterpret_cast<const char*>(msgBuf.data()), msgLen);
            if (const std::optional<std::string> reply =
                    cast::handleCastMetaInboundPing(payload, unixEpochNowUs() / 1000ULL)) {
                activeCast_->sctp->sendMessage(msgMeta.streamId, cast::SCTP_PPID_STRING,
                                               reinterpret_cast<const uint8_t*>(reply->data()),
                                               reply->size(), nowUs);
            }
        }

        const cast::SctpDataChannel* metaCh = activeCast_->sctp->findChannelByLabel("meta");
        while (const CastFrameMeta* fm = lane->frameMeta.front()) {
            if (metaCh != nullptr && metaCh->open &&
                activeCast_->sctp->state() == cast::SctpState::Established) {
                const std::string line =
                    cast::encodeCastMetaFrameTiming(fm->drawMs, fm->rtpTimestamp);
                activeCast_->sctp->sendMessage(metaCh->streamId, cast::SCTP_PPID_STRING,
                                               reinterpret_cast<const uint8_t*>(line.data()),
                                               line.size(), nowUs);
            }
            lane->frameMeta.release();
        }

        cast::SctpDatagram outPkt{};
        while (activeCast_->sctp->pollOutboundPacket(nowUs, outPkt)) {
            if (outPkt.length > 0U) {
                activeCast_->dtls->writeApplicationData(
                    std::span<const uint8_t>(outPkt.data.data(), outPkt.length));
            }
        }
        flushDtlsOut();
    }

    if (st == DtlsTransportState::Failed || st == DtlsTransportState::Closed ||
        lane->lost.load(std::memory_order_acquire)) {
        const CastRef dev = activeCast_->device;
        const std::string sid = activeCast_->streamId;
        dropActiveMedia(host, false);
        if (auto* bridge = host.castMediaBridge()) { bridge->sendLoseStream(dev, sid); }
    }
}

void CastSessionSupervisor::convergeMedia(ICastSupervisorHost& host) {
    if (const std::optional<CastRef> castToStop = host.takePendingCastStop()) {
        invokeOnPort(host, [&] { host.castPort().stop(*castToStop, EndReason::Stopped); });
        if (activeCast_ && activeCast_->device == *castToStop) { dropActiveMedia(host, true); }
    }
    auto* const bridge = host.castMediaBridge();
    if (bridge == nullptr) { return; }
    if (host.isStopping()) {
        dropActiveMedia(host, true);
        return;
    }
    const std::vector<cast::CastMediaBridge::Command> cmds = bridge->takeCommands();
    for (const cast::CastMediaBridge::Command& cmd : cmds) {
        switch (cmd.kind) {
        case cast::CastMediaBridge::CommandKind::TakeOffer:
            handleOffer(host, cmd.device, cmd.offered);
            break;
        case cast::CastMediaBridge::CommandKind::SetSound:
            if (activeCast_ && activeCast_->device == cmd.device) {
                activeCast_->soundWanted = cmd.sound;
                host.setCastLaneSound(cmd.sound);
            }
            break;
        case cast::CastMediaBridge::CommandKind::Drop:
            if (activeCast_ && activeCast_->device == cmd.device) { dropActiveMedia(host, true); }
            break;
        }
    }
    stepDtls(host);
}

void CastSessionSupervisor::convergeDiscovery(ICastSupervisorHost& host) {
    const CastDiscoveryDemand demand = host.takeCastDiscoveryDemand();
    if (!demand.castChanged && !demand.asked) { return; }
    CastSearch found = invokeOnPort(
        host, [&] { return demand.asked ? host.castPort().search() : host.castPort().found(); });
    const std::optional<CastPicture> picture =
        invokeOnPort(host, [&] { return host.castPort().picture(demand.activeCastRef); });
    bool updateMetrics = false;
    if (picture && (!lastCastFigures_ || *lastCastFigures_ != picture->figures)) {
        lastCastFigures_ = picture->figures;
        updateMetrics = true;
    }
    const bool newlyBlocked =
        host.applyCastDiscoveryResult(demand.castPlay, std::move(found), picture, updateMetrics);
    if (newlyBlocked) {
        host.log(LogLevel::WARN, "Satellite cannot ask the network for Cast devices");
    }
}

} // namespace satellite::screen
