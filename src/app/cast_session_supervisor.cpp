// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/cast_session_supervisor.h"

#include "app/screen_service.h"
#include "core/cast/cast_feedback.h"
#include "core/cast/webrtc_sdp.h"
#include "core/json.h"
#include "core/screen/library_index.h"
#include "net/srtp_session.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <span>
#include <utility>

namespace satellite::screen {

cast::LaunchAppInfo CastSessionSupervisor::buildLaunchAppInfo(ScreenService& svc,
                                                              const FoundApp& entry) const {
    cast::LaunchAppInfo info;
    info.title = entry.name;
    if (!entry.category.empty() && entry.category != "desktop") { info.subtitle = entry.category; }
    // WEB-CAST-04 / D-65: fetch artwork strictly off screen.state and off onPort(),
    // embedding inline data URL only when <= 35 KiB (safely under Cast 64 KiB cap).
    if (!entry.id.empty() && entry.id != DESKTOP_APP_ID) {
        const ArtLookupResult art = svc.lookupArt(entry.id, AppArtVariant::Hero, {}, true);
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

void CastSessionSupervisor::dropActiveMedia(ScreenService& svc, bool sendCloseNotify) {
    if (!activeCast_) { return; }
    if (sendCloseNotify && activeCast_->dtls) {
        activeCast_->dtls->shutdown();
        if (CastLane* lane = svc.lanes_.cast()) {
            std::array<uint8_t, net::DtlsTransport::MAX_DATAGRAM_BYTES> out{};
            size_t n = 0U;
            while ((n = activeCast_->dtls->pollOutgoing(out)) > 0U) {
                DtlsDatagram* cell = lane->dtlsOutbound.claim();
                if (cell == nullptr) { break; }
                std::copy_n(out.begin(), n, cell->bytes.begin());
                cell->size = static_cast<uint16_t>(n);
                lane->dtlsOutbound.publish();
            }
            svc.lanes_.wakeSender();
        }
    }
    auto& picSup = svc.pictureSupervisor_.get();
    if (picSup.singlePicture().stream == CAST_ATTACHMENT_ID) { picSup.detachPicture(svc); }
    if (picSup.multiPictures().contains(CAST_ATTACHMENT_ID)) {
        // B-7: detach ONLY the Cast attachment; preserve co-watching Native/GameStream viewers!
        picSup.detachMultiStream(svc, CAST_ATTACHMENT_ID);
    }
    auto& audSup = svc.audioSupervisor_.get();
    if (audSup.hasSubscriber(CAST_ATTACHMENT_ID)) {
        audSup.removeSubscriber(svc, CAST_ATTACHMENT_ID);
    }
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.lanes_.dropCast();
    }
    activeCast_.reset();
    lastCastFigures_.reset();
}

void CastSessionSupervisor::onHostScreenRefreshed(ScreenService& svc, const HostScreen& screen,
                                                  bool ready) {
    if (!ready || !activeCast_) { return; }
    if (const std::optional<VideoParams> next = cast::pickCastVideo(activeCast_->display, screen)) {
        activeCast_->video = *next;
    } else {
        svc.failCast(EndReason::EncoderFailed, "the host can no longer encode H.264 for Cast");
        dropActiveMedia(svc, true);
    }
}

void CastSessionSupervisor::handleOffer(ScreenService& svc, CastRef device,
                                        const cast::OfferedStream& offered) {
    dropActiveMedia(svc, false);
    if (!svc.lanes_.running()) { svc.convergeLanes(); }
    if (!svc.lanes_.running()) {
        svc.castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }

    HostScreen host{};
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        host = svc.hostScreen_;
    }
    const std::optional<VideoParams> video = cast::pickCastVideo(offered.display, host);
    if (!video) {
        svc.note(LogLevel::WARN, "Cast offer declined: host cannot encode H.264");
        svc.castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }
    const std::optional<cast::ParsedSdpOffer> parsed = cast::parseOfferSdp(offered.offer.sdp);
    if (!parsed) {
        svc.note(LogLevel::WARN, "Cast offer declined: unreadable or incompatible WebRTC SDP");
        svc.castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }
    const std::optional<net::EphemeralDtlsIdentity> id = net::EphemeralDtlsIdentity::generate();
    if (!id) {
        svc.castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }

    const std::string localUfrag = randomIceToken(8U);
    const std::string localPwd = randomIceToken(24U);
    const std::string cname = "satellite-" + randomIceToken(8U);
    const uint32_t videoSsrc = randomNonZero32();
    const uint32_t audioSsrc = randomNonZero32();

    cast::SdpAnswerConfig answerConfig;
    answerConfig.localUfrag = localUfrag;
    answerConfig.localPwd = localPwd;
    answerConfig.localFingerprint = id->fingerprint;
    answerConfig.cname = cname;
    answerConfig.videoSsrc = videoSsrc;
    answerConfig.audioSsrc = audioSsrc;
    answerConfig.wantAudio = (offered.audioTrack || offered.sound) &&
                             svc.soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
    answerConfig.enableDataChannel = true;
    answerConfig.port = svc.lanes_.port();
    answerConfig.candidateIpv4s = {offered.ownAddress != 0U ? offered.ownAddress
                                                            : LOOPBACK_IPV4_NBO};
    const std::optional<cast::BuiltSdpAnswer> built = cast::buildAnswerSdp(*parsed, answerConfig);
    if (!built) {
        svc.note(LogLevel::WARN, "Cast offer declined: no usable H.264/ICE/DTLS parameters");
        svc.castMediaBridge_->sendLoseStream(device, offered.offer.stream);
        return;
    }
    auto dtls = net::DtlsTransport::createServer(*id, built->remoteFingerprint);
    if (!dtls) {
        svc.castMediaBridge_->sendLoseStream(device, offered.offer.stream);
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
    laneSetup.videoStartSeq = static_cast<uint16_t>(randombytes_random() & 0xFFFFU);
    laneSetup.videoStartTs = randombytes_random();
    laneSetup.audioStartSeq = static_cast<uint16_t>(randombytes_random() & 0xFFFFU);
    laneSetup.audioStartTs = randombytes_random();

    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.lanes_.openCast(laneSetup);
    }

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

    svc.castMediaBridge_->sendAnswer(device, offered.offer.stream, built->sdp);
}

void CastSessionSupervisor::stepDtls(ScreenService& svc) {
    if (!activeCast_ || !activeCast_->dtls) { return; }
    CastLane* lane = svc.lanes_.findCast(activeCast_->laneId);
    if (lane == nullptr) {
        dropActiveMedia(svc, false);
        return;
    }

    const auto flushDtlsOut = [&]() {
        bool sentAny = false;
        std::array<uint8_t, net::DtlsTransport::MAX_DATAGRAM_BYTES> out{};
        size_t n = 0U;
        while ((n = activeCast_->dtls->pollOutgoing(out)) > 0U) {
            DtlsDatagram* cell = lane->dtlsOutbound.claim();
            if (cell == nullptr) { break; }
            std::copy_n(out.begin(), n, cell->bytes.begin());
            cell->size = static_cast<uint16_t>(n);
            lane->dtlsOutbound.publish();
            sentAny = true;
        }
        if (sentAny) { svc.lanes_.wakeSender(); }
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

    const net::DtlsTransport::State st = activeCast_->dtls->state();
    if (st == net::DtlsTransport::State::Established && !activeCast_->srtpReady) {
        const std::optional<net::SrtpKeyMaterial>& keys = activeCast_->dtls->srtpKeys();
        if (!keys) {
            const CastRef dev = activeCast_->device;
            const std::string sid = activeCast_->streamId;
            dropActiveMedia(svc, false);
            svc.castMediaBridge_->sendLoseStream(dev, sid);
            return;
        }
        auto sealer = net::SrtpSession::create(
            keys->profile, std::span(keys->localOutbound.key).first(keys->localOutbound.keyLen),
            std::span(keys->localOutbound.salt).first(keys->localOutbound.saltLen),
            net::SrtpSession::Direction::Protect);
        auto opener = net::SrtpSession::create(
            keys->profile, std::span(keys->remoteInbound.key).first(keys->remoteInbound.keyLen),
            std::span(keys->remoteInbound.salt).first(keys->remoteInbound.saltLen),
            net::SrtpSession::Direction::Unprotect);
        if (!sealer || !opener) {
            const CastRef dev = activeCast_->device;
            const std::string sid = activeCast_->streamId;
            dropActiveMedia(svc, false);
            svc.castMediaBridge_->sendLoseStream(dev, sid);
            return;
        }
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            svc.lanes_.installCastSrtp(activeCast_->laneId, std::move(sealer), std::move(opener));
        }
        if (activeCast_->sctpEnabled && !activeCast_->sctp) {
            cast::SctpConfig sctpCfg;
            sctpCfg.localInitiateTag = randomNonZero32();
            sctpCfg.localInitialTsn = randombytes_random();
            randombytes_buf(sctpCfg.cookieSecret.data(), sctpCfg.cookieSecret.size());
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
            const auto parsedMsg = Json::parse(payload, nullptr, false);
            if (parsedMsg.is_object() && jsonStr(parsedMsg, "t") == "ping") {
                JsonOut pong;
                pong["t"] = "pong";
                if (parsedMsg.contains("id")) { pong["id"] = parsedMsg["id"]; }
                if (parsedMsg.contains("t0")) { pong["t0"] = parsedMsg["t0"]; }
                pong["senderNowMs"] = unixEpochNowUs() / 1000ULL;
                const std::string reply = pong.dump();
                activeCast_->sctp->sendMessage(msgMeta.streamId, cast::SCTP_PPID_STRING,
                                               reinterpret_cast<const uint8_t*>(reply.data()),
                                               reply.size(), nowUs);
            }
        }

        const cast::SctpDataChannel* metaCh = activeCast_->sctp->findChannelByLabel("meta");
        while (const CastFrameMeta* fm = lane->frameMeta.front()) {
            if (metaCh != nullptr && metaCh->open &&
                activeCast_->sctp->state() == cast::SctpState::Established) {
                JsonOut frameMsg;
                frameMsg["t"] = "frame";
                frameMsg["drawMs"] = fm->drawMs;
                frameMsg["rtpTs"] = fm->rtpTimestamp;
                const std::string line = frameMsg.dump();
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

    if (st == net::DtlsTransport::State::Failed || st == net::DtlsTransport::State::Closed ||
        lane->lost.load(std::memory_order_acquire)) {
        const CastRef dev = activeCast_->device;
        const std::string sid = activeCast_->streamId;
        dropActiveMedia(svc, false);
        svc.castMediaBridge_->sendLoseStream(dev, sid);
    }
}

void CastSessionSupervisor::convergeMedia(ScreenService& svc) {
    std::optional<CastRef> castToStop;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (svc.pendingCastStop_) {
            castToStop = svc.pendingCastStop_;
            svc.pendingCastStop_.reset();
        }
    }
    if (castToStop) {
        svc.onPort([&] { svc.ports_.cast.stop(*castToStop, EndReason::Stopped); });
        if (activeCast_ && activeCast_->device == *castToStop) { dropActiveMedia(svc, true); }
    }
    if (!svc.castMediaBridge_) { return; }
    if (svc.stopping_.load(std::memory_order_seq_cst)) {
        dropActiveMedia(svc, true);
        return;
    }
    const std::vector<cast::CastMediaBridge::Command> cmds = svc.castMediaBridge_->takeCommands();
    for (const cast::CastMediaBridge::Command& cmd : cmds) {
        switch (cmd.kind) {
        case cast::CastMediaBridge::CommandKind::TakeOffer:
            handleOffer(svc, cmd.device, cmd.offered);
            break;
        case cast::CastMediaBridge::CommandKind::SetSound:
            if (activeCast_ && activeCast_->device == cmd.device) {
                activeCast_->soundWanted = cmd.sound;
                const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                svc.lanes_.setCastSound(cmd.sound);
            }
            break;
        case cast::CastMediaBridge::CommandKind::Drop:
            if (activeCast_ && activeCast_->device == cmd.device) { dropActiveMedia(svc, true); }
            break;
        }
    }
    stepDtls(svc);
}

void CastSessionSupervisor::convergeDiscovery(ScreenService& svc) {
    bool asked = false;
    CastRef shows = 0U;
    uint32_t play = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        asked = std::exchange(svc.castAsked_, false);
        const StreamEntry* castStream = svc.domain_.findAnyCastStream();
        shows = castStream != nullptr ? castStream->castRef : 0U;
        play = svc.castPlay_;
    }
    if (!svc.castChanged_.exchange(false, std::memory_order_seq_cst) && !asked) { return; }
    CastSearch found =
        svc.onPort([&] { return asked ? svc.ports_.cast.search() : svc.ports_.cast.found(); });
    const std::optional<CastPicture> picture =
        svc.onPort([&] { return svc.ports_.cast.picture(shows); });
    bool newlyBlocked = false;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (play == svc.castPlay_) {
            svc.castPicture_ = picture;
            if (picture && svc.lanes_.hasCast() &&
                (!lastCastFigures_ || *lastCastFigures_ != picture->figures)) {
                lastCastFigures_ = picture->figures;
                const cast::StreamFigures& f = picture->figures;
                const auto decodeUs =
                    static_cast<uint32_t>(std::max(0.0, f.decodeMs.value_or(0.0)) * 1000.0);
                const auto bufferUs =
                    static_cast<uint32_t>(std::max(0.0, f.bufferMs.value_or(0.0)) * 1000.0);
                const auto fpsMilli =
                    static_cast<uint32_t>(std::max(0.0, f.framesPerSecond.value_or(0.0)) * 1000.0);
                const uint64_t dropped = f.framesDropped.value_or(0U);
                svc.lanes_.updateCastMetrics(decodeUs, bufferUs, fpsMilli, dropped);
            }
        }
        const StreamEntry* liveCast = svc.domain_.findAnyCastStream();
        const CastRef inUse = liveCast != nullptr ? liveCast->castRef : 0U;
        std::erase_if(svc.castKnown_, [inUse](const auto& known) { return known.first != inUse; });
        for (const CastDevice& device : found.found) { svc.castKnown_[device.ref] = device; }
        newlyBlocked = found.blocked && !svc.castSearch_.blocked;
        svc.castSearch_ = std::move(found);
    }
    if (newlyBlocked) {
        svc.note(LogLevel::WARN, "Satellite cannot ask the network for Cast devices");
    }
}

} // namespace satellite::screen
