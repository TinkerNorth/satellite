// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/picture_pipeline_supervisor.h"

#include "app/supervisor_host.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "net/screen_lane.h"

#include <algorithm>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace satellite::screen {

using namespace std::chrono_literals;

// ---- ExternalPictureSink & CursorLaneFanout (hot-path lock-free) ----

void ExternalPictureSink::reset(IExternalMediaSink* sink, uint64_t targetBps, uint32_t fps,
                                uint32_t maxBytes) noexcept {
    targetBps_.store(std::max<uint64_t>(targetBps, 500'000ULL), std::memory_order_release);
    fps_.store(std::max<uint32_t>(fps, 1U), std::memory_order_release);
    maxBytes_.store(std::max<uint32_t>(maxBytes, 65536U), std::memory_order_release);
    wantKeyframe_.store(true, std::memory_order_release);
    wantRepair_.store(false, std::memory_order_release);
    repairRefFrame_.store(0U, std::memory_order_release);
    nextFrame_.store(1U, std::memory_order_release);
    lastFrame_.store(0U, std::memory_order_release);
    framesSent_.store(0U, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    sink_.store(sink, std::memory_order_seq_cst);
}

void ExternalPictureSink::reconfigure(uint64_t targetBps, uint32_t fps,
                                      uint32_t maxBytes) noexcept {
    targetBps_.store(std::max<uint64_t>(targetBps, 500'000ULL), std::memory_order_release);
    fps_.store(std::max<uint32_t>(fps, 1U), std::memory_order_release);
    maxBytes_.store(std::max<uint32_t>(maxBytes, 65536U), std::memory_order_release);
    wantKeyframe_.store(true, std::memory_order_release);
    wantRepair_.store(false, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
}

void ExternalPictureSink::detachSink() noexcept {
    sink_.store(nullptr, std::memory_order_seq_cst);
    while (inFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
}

void ExternalPictureSink::requestKeyframe() noexcept {
    wantKeyframe_.store(true, std::memory_order_release);
}

void ExternalPictureSink::requestRepair(uint32_t refFrame) noexcept {
    repairRefFrame_.store(refFrame, std::memory_order_relaxed);
    wantRepair_.store(true, std::memory_order_release);
}

void ExternalPictureSink::setTargetBitrateBps(uint64_t bps) noexcept {
    targetBps_.store(std::clamp<uint64_t>(bps, 500'000ULL, 250'000'000ULL),
                     std::memory_order_release);
}

std::optional<PictureOrder> ExternalPictureSink::takeOrder(bool fresh) noexcept {
    const uint64_t bps = targetBps_.load(std::memory_order_acquire);
    const uint32_t fps = fps_.load(std::memory_order_acquire);
    const uint32_t maxBytes = maxBytes_.load(std::memory_order_acquire);
    const auto targetBytes = static_cast<uint32_t>(
        std::min<uint64_t>(bps / 8ULL / std::max<uint32_t>(fps, 1U), uint64_t{maxBytes}));

    if (wantKeyframe_.exchange(false, std::memory_order_acq_rel)) {
        PictureOrder order;
        order.kind = PictureOrderKind::Keyframe;
        order.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
        order.refFrame = 0U;
        order.bitsPerSecond = bps;
        order.targetBytes = targetBytes;
        order.maxBytes = maxBytes;
        return order;
    }
    if (wantRepair_.exchange(false, std::memory_order_acq_rel)) {
        const uint32_t ref = repairRefFrame_.load(std::memory_order_relaxed);
        PictureOrder order;
        order.kind = ref != 0U ? PictureOrderKind::Repair : PictureOrderKind::Keyframe;
        order.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
        order.refFrame = ref;
        order.bitsPerSecond = bps;
        order.targetBytes = targetBytes;
        order.maxBytes = maxBytes;
        return order;
    }
    if (!fresh) { return std::nullopt; }
    PictureOrder order;
    order.kind = PictureOrderKind::Next;
    order.frame = nextFrame_.fetch_add(1U, std::memory_order_relaxed);
    order.refFrame = lastFrame_.load(std::memory_order_relaxed);
    order.bitsPerSecond = bps;
    order.targetBytes = targetBytes;
    order.maxBytes = maxBytes;
    return order;
}

void ExternalPictureSink::onPicture(const EncodedPicture& picture) noexcept {
    lastFrame_.store(picture.frame, std::memory_order_relaxed);
    inFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (IExternalMediaSink* const s = sink_.load(std::memory_order_seq_cst); s != nullptr) {
        framesSent_.fetch_add(1U, std::memory_order_relaxed);
        s->onExternalVideoFrame(picture);
    }
    inFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

void ExternalPictureSink::onCannot() noexcept {
    wantKeyframe_.store(true, std::memory_order_release);
}

void ExternalPictureSink::onFailed(PictureStage, int64_t) noexcept {
    failed_.store(true, std::memory_order_release);
}

void CursorLaneFanout::drainActiveCalls() noexcept {
    while (activeCalls_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
}

void CursorLaneFanout::setTarget(ScreenLane* lane, PictureLink::Wake wake) noexcept {
    target_.store(nullptr, std::memory_order_seq_cst);
    drainActiveCalls();
    wake_ = wake;
    if (lane != nullptr) { target_.store(lane, std::memory_order_seq_cst); }
}

void CursorLaneFanout::clearTarget(ScreenLane* expected) noexcept {
    if (expected == nullptr) {
        target_.store(nullptr, std::memory_order_seq_cst);
    } else {
        ScreenLane* cur = expected;
        target_.compare_exchange_strong(cur, nullptr, std::memory_order_seq_cst);
    }
    drainActiveCalls();
}

void CursorLaneFanout::onCursor(const CursorUpdate& update) noexcept {
    activeCalls_.fetch_add(1U, std::memory_order_seq_cst);
    ScreenLane* const lane = target_.load(std::memory_order_seq_cst);
    if (lane == nullptr) {
        activeCalls_.fetch_sub(1U, std::memory_order_release);
        return;
    }
    const size_t totalBytes = update.shapeChanged ? update.rgbaShape.size() : 0U;
    const auto chunkCount =
        totalBytes == 0U
            ? uint16_t{1U}
            : static_cast<uint16_t>((totalBytes + CursorPacket::MAX_SHAPE_CHUNK_BYTES - 1U) /
                                    CursorPacket::MAX_SHAPE_CHUNK_BYTES);
    bool pushed = false;
    for (uint16_t idx = 0U; idx < chunkCount; ++idx) {
        CursorPacket* cell = lane->cursor.claim();
        if (cell == nullptr) { break; }
        cell->header = {};
        cell->header.shapeGen = static_cast<uint16_t>(update.seq);
        cell->header.flags =
            static_cast<uint8_t>((update.visible ? CURSOR_FLAG_VISIBLE : 0U) |
                                 (update.shapeChanged ? CURSOR_FLAG_HAS_SHAPE : 0U));
        cell->header.x = update.x;
        cell->header.y = update.y;
        cell->header.width = update.width;
        cell->header.height = update.height;
        cell->header.hotspotX = update.hotspotX;
        cell->header.hotspotY = update.hotspotY;
        cell->header.chunkIdx = static_cast<uint8_t>(idx);
        cell->header.chunkTotal = static_cast<uint8_t>(chunkCount);
        if (totalBytes > 0U) {
            const size_t off = size_t{idx} * CursorPacket::MAX_SHAPE_CHUNK_BYTES;
            const size_t len =
                std::min<size_t>(totalBytes - off, CursorPacket::MAX_SHAPE_CHUNK_BYTES);
            std::copy_n(update.rgbaShape.data() + off, len, cell->shapeBytes.data());
            cell->shapeSize = static_cast<uint16_t>(len);
        } else {
            cell->shapeSize = 0U;
        }
        lane->cursor.publish();
        pushed = true;
    }
    if (pushed && wake_.wake != nullptr) { wake_.wake(wake_.target); }
    activeCalls_.fetch_sub(1U, std::memory_order_release);
}

// ---- PicturePipelineSupervisor (ThreadRole::ScreenWorker) ----

void PicturePipelineSupervisor::convergeRestoreDisplays(IPictureSupervisorHost& host) {
    if (!host.takeRestoreDisplaysRequested()) { return; }
    std::string err;
    const bool picRestored =
        invokeOnPort(host, [&host] { return host.picturePort().restorePhysicalDisplays(); });
    const bool topoRestored =
        invokeOnPort(host, [&] { return host.topologyPort().restorePhysicalMonitors(err); });
    host.onPhysicalDisplaysRestored(host.topologyPort().physicalMonitorsBlanked());
    if (!picRestored || !topoRestored) {
        host.log(LogLevel::WARN, "Physical display restore reported an issue: " + err);
    } else {
        host.log(LogLevel::INFO, "Physical displays restored");
    }
}

void PicturePipelineSupervisor::convergeVirtualAcquires(IPictureSupervisorHost& host) {
    const std::vector<PendingVirtualAcquire> batch = host.takePendingVirtualAcquires();
    if (batch.empty()) { return; }
    for (const PendingVirtualAcquire& req : batch) {
        if (!host.streamStillExists(req.streamId)) { continue; }
        IVirtualDisplayPool* const vddPool = host.virtualDisplayPool();
        if (vddPool == nullptr) {
            host.onVirtualDisplayAcquireFailed(req.displaySourceId, EndReason::EncoderFailed);
            continue;
        }
        VirtualDisplayHandleInfo hinfo{};
        std::string err;
        const VirtualDisplayHandle handle =
            invokeOnPort(host, [&] { return vddPool->acquire(req.spec, hinfo, err); });
        if (handle == INVALID_VIRTUAL_DISPLAY_HANDLE) {
            host.log(LogLevel::WARN, "Virtual display acquisition failed for stream " +
                                         std::to_string(req.streamId) + ": " + err);
            host.onVirtualDisplayAcquireFailed(req.displaySourceId, EndReason::EncoderFailed);
            continue;
        }
        if (!host.commitVirtualDisplayAcquired(req.streamId, req.displaySourceId, handle, hinfo)) {
            invokeOnPort(host, [&] { vddPool->release(handle); });
        }
    }
}

void PicturePipelineSupervisor::convergeVirtualReleases(IPictureSupervisorHost& host) {
    // SAT-P0-2 structural invariant: ALWAYS restore blanked physical monitors strictly
    // BEFORE releasing any departing virtual display lease!
    if (host.isRestoreDisplaysRequested()) { convergeRestoreDisplays(host); }
    const std::vector<uint64_t> leases = host.takePendingVirtualLeaseReleases();
    if (leases.empty()) { return; }
    IVirtualDisplayPool* const vddPool = host.virtualDisplayPool();
    if (vddPool == nullptr) { return; }
    for (const uint64_t leaseId : leases) {
        if (leaseId == 0ULL) { continue; }
        invokeOnPort(host, [&] { vddPool->release(leaseId); });
    }
}

void PicturePipelineSupervisor::clearOrRebindMultiCursor(IPictureSupervisorHost& host,
                                                         uint32_t departingStreamId) {
    auto& pool = host.encodePool().get();
    ScreenLane* const departingLane = departingStreamId != CAST_ATTACHMENT_ID
                                          ? host.findNativeLane(departingStreamId)
                                          : nullptr;
    uint32_t nextStreamId = 0U;
    ScreenLane* nextLane = nullptr;
    for (const auto& [otherSid, otherAtt] : multiPictures_) {
        if (otherSid == departingStreamId || otherAtt.isCast || !otherAtt.video.cursorChannel) {
            continue;
        }
        if (ScreenLane* candidate = host.findNativeLane(otherSid)) {
            nextStreamId = otherSid;
            nextLane = candidate;
            break;
        }
    }
    const bool wasTarget =
        (cursorTargetStream_ == departingStreamId) ||
        (departingLane != nullptr && host.cursorFanout().currentTarget() == departingLane);
    if (!wasTarget) { return; }

    if (nextLane != nullptr) {
        host.cursorFanout().setTarget(nextLane, host.senderWake());
        cursorTargetStream_ = nextStreamId;
        invokeOnPort(host, [&] { pool.setCursorSink(&host.cursorFanout()); });
    } else {
        invokeOnPort(host, [&] { pool.setCursorSink(nullptr); });
        host.cursorFanout().clearTarget(nullptr);
        cursorTargetStream_ = 0U;
    }
}

void PicturePipelineSupervisor::detachMultiStream(IPictureSupervisorHost& host, uint32_t streamId) {
    const auto it = multiPictures_.find(streamId);
    if (it == multiPictures_.end()) { return; }
    const bool isCast = it->second.isCast;
    auto& pool = host.encodePool().get();
    // B-10: clear/rebind & drain cursorFanout_ strictly BEFORE detaching and clearing lane!
    clearOrRebindMultiCursor(host, streamId);
    invokeOnPort(host, [&] { pool.detachStream(streamId); });
    host.clearLanePicture(streamId, isCast);
    multiPictures_.erase(it);
}

void PicturePipelineSupervisor::detachMultiPictures(IPictureSupervisorHost& host) {
    if (multiPictures_.empty()) { return; }
    auto& pool = host.encodePool().get();
    // B-10: remove cursor sink and drain cursorFanout_ strictly BEFORE tearing down lanes!
    invokeOnPort(host, [&] { pool.setCursorSink(nullptr); });
    host.cursorFanout().clearTarget(nullptr);
    cursorTargetStream_ = 0U;
    for (const auto& [sid, att] : multiPictures_) {
        (void)att;
        invokeOnPort(host, [&] { pool.detachStream(sid); });
    }
    for (const auto& [sid, att] : multiPictures_) { host.clearLanePicture(sid, att.isCast); }
    multiPictures_.clear();
}

void PicturePipelineSupervisor::detachPicture(IPictureSupervisorHost& host) {
    if (picture_.stream == 0U) { return; }
    const uint32_t departing = picture_.stream;
    const bool wasExternal = (departing == GAMESTREAM_ATTACHMENT_ID);
    host.picturePort().setCursorSink(nullptr);
    host.cursorFanout().clearTarget(nullptr);
    invokeOnPort(host, [&host] { host.picturePort().stop(); });
    if (departing == CAST_ATTACHMENT_ID) {
        host.clearLanePicture(departing, /*isCast=*/true);
    } else if (!wasExternal) {
        host.clearLanePicture(departing, /*isCast=*/false);
    }
    picture_ = {};
    if (wasExternal) { host.onExternalPictureDetached(); }
}

void PicturePipelineSupervisor::convergePicture(IPictureSupervisorHost& host) {
    const PictureConvergenceSnapshot snap = host.snapshotPictureConvergence();

    if (snap.hasEncodePool) {
        bool useMultiPool = snap.wantedMulti.size() > 1U;
        if (!useMultiPool && snap.wantedMulti.size() == 1U) {
            const auto& [onlySid, onlyW] = *snap.wantedMulti.begin();
            if (onlyW.displayKind == DisplaySourceKind::Virtual || onlyW.nonPrimaryAttach ||
                multiPictures_.contains(onlySid)) {
                useMultiPool = true;
            }
        }

        if (!useMultiPool) {
            detachMultiPictures(host);
        } else {
            auto& pool = host.encodePool().get();
            for (auto it = multiPictures_.begin(); it != multiPictures_.end();) {
                const auto wit = snap.wantedMulti.find(it->first);
                const bool keep = wit != snap.wantedMulti.end() && !wit->second.allocatingDisplay &&
                                  wit->second.displaySourceId == it->second.displaySourceId &&
                                  wit->second.video == it->second.video &&
                                  wit->second.isCast == it->second.isCast;
                if (!keep) {
                    const uint32_t sid = it->first;
                    const bool wasCast = it->second.isCast;
                    clearOrRebindMultiCursor(host, sid);
                    invokeOnPort(host, [&] { pool.detachStream(sid); });
                    host.clearLanePicture(sid, wasCast);
                    it = multiPictures_.erase(it);
                } else {
                    const uint64_t capBps = userCapBpsFor(wit->second.quickSettings.maxBitrateKbps);
                    if (capBps != it->second.capBps) {
                        const SendLimits limits =
                            wit->second.isCast
                                ? castLimitsFor(wit->second.video, snap.maxReferenceDistance)
                                : limitsFor(wit->second.video, wit->second.params.reportEveryFrames,
                                            snap.maxReferenceDistance,
                                            wit->second.quickSettings.maxBitrateKbps,
                                            wit->second.quickSettings.pacingMode.value_or(
                                                PacingMode::Balanced));
                        const uint64_t nextBps =
                            limits.initialUserCapBps > 0ULL
                                ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                                : limits.bitrate.startBps;
                        pool.updateStreamBitrate(it->first, nextBps);
                        it->second.capBps = capBps;
                    }
                    ++it;
                }
            }

            for (const auto& [sid, w] : snap.wantedMulti) {
                if (w.allocatingDisplay || multiPictures_.contains(sid)) { continue; }
                if (picture_.stream != 0U && picture_.stream != GAMESTREAM_ATTACHMENT_ID) {
                    detachPicture(host);
                }
                const SendLimits limits =
                    w.isCast ? castLimitsFor(w.video, snap.maxReferenceDistance)
                             : limitsFor(w.video, w.params.reportEveryFrames,
                                         snap.maxReferenceDistance, w.quickSettings.maxBitrateKbps,
                                         w.quickSettings.pacingMode.value_or(PacingMode::Balanced));
                PictureLink* const link =
                    host.bindLanePicture(sid, w.isCast, host.poolWakePort(), limits);
                if (link == nullptr) { continue; }
                const uint64_t initialBps =
                    limits.initialUserCapBps > 0ULL
                        ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                        : limits.bitrate.startBps;
                DisplayCaptureHubStart hubSpec;
                hubSpec.sourceId = w.displaySourceId;
                hubSpec.kind = w.displayKind;
                hubSpec.virtualLeaseId = w.virtualLeaseId;
                hubSpec.cursorChannel = !w.isCast && w.video.cursorChannel;
                if (w.displayKind == DisplaySourceKind::Virtual && w.virtualLeaseId != 0ULL &&
                    host.virtualDisplayPool() != nullptr) {
                    if (const auto vinfo = invokeOnPort(
                            host, [&] { return host.virtualDisplayPool()->info(w.virtualLeaseId); })) {
                        hubSpec.captureDisplayId = vinfo->displayId;
                    }
                }
                EncodeProfileKey profileKey;
                profileKey.displaySourceKey = displayKeyFromId(w.displaySourceId);
                profileKey.codec = w.video.codec;
                profileKey.width = w.video.width;
                profileKey.height = w.video.height;
                profileKey.fps = w.video.fps;
                profileKey.hdr10 = w.video.hdr10;
                profileKey.chroma = w.video.chroma;
                profileKey.bitrateBucketMbps = quantizeBitrateBucketMbps(initialBps);

                std::string attachErr;
                const AttachedPipelineInfo attached = invokeOnPort(host, [&] {
                    return pool.attachStream(sid, hubSpec, profileKey, w.viewer, w.video,
                                             initialBps, limits.maxFrameBytes, w.hdrMode, *link,
                                             attachErr);
                });
                if (attached.pipelineId != 0U) {
                    multiPictures_.emplace(
                        sid,
                        AttachedMultiPicture{sid, attached.pipelineId, w.isCast, w.displaySourceId,
                                             w.video, userCapBpsFor(w.quickSettings.maxBitrateKbps),
                                             link, ScreenClock::now()});
                    if (!w.isCast && w.video.cursorChannel) {
                        if (ScreenLane* cursorLane = host.findNativeLane(sid)) {
                            host.cursorFanout().setTarget(cursorLane, host.senderWake());
                            cursorTargetStream_ = sid;
                            invokeOnPort(host, [&] { pool.setCursorSink(&host.cursorFanout()); });
                        }
                    }
                    host.onPictureWorking();
                } else {
                    host.clearLanePicture(sid, w.isCast);
                    host.log(LogLevel::WARN, "EncodePipelinePool attach failed for stream " +
                                                 std::to_string(sid) + ": " + attachErr);
                    if (snap.wantedMulti.size() == 1U && multiPictures_.empty()) { break; }
                    if (w.isCast) {
                        host.onCastPictureFailed(EndReason::EncoderFailed, attachErr);
                    } else {
                        host.onStreamFailed(sid, EndReason::EncoderFailed, attachErr);
                    }
                }
            }

            if (!multiPictures_.empty() &&
                (!snap.castReady || multiPictures_.contains(CAST_ATTACHMENT_ID)) &&
                !snap.hasExternalMedia) {
                return;
            }
        }
    }

    std::optional<WantedVideoRuntime> chosenSingle;
    if (snap.castReady && snap.wantedCastSingle && !multiPictures_.contains(CAST_ATTACHMENT_ID)) {
        chosenSingle = snap.wantedCastSingle;
    } else {
        for (const auto& [id, w] : snap.wantedMulti) {
            if (w.isCast || w.allocatingDisplay || multiPictures_.contains(id)) { continue; }
            chosenSingle = w;
        }
        if (!chosenSingle && snap.wantedExternalSingle) {
            chosenSingle = snap.wantedExternalSingle;
        }
    }

    if (!chosenSingle.has_value()) {
        detachPicture(host);
        return;
    }

    const WantedVideoRuntime& single = *chosenSingle;
    const uint32_t wanted = single.streamId;
    const VideoParams& wantedVideo = single.video;
    const DisplayStrategy wantedStrategy = single.effectiveDisplayStrategy;
    const bool wantedMatchMode = single.matchClientMode;
    const RefreshMultiplier wantedMult = single.refreshMultiplier;
    const bool wantedBlank = snap.configuredBlankPhysicalMonitors;
    const HdrMode wantedHdrMode = single.hdrMode;
    const std::string& wantedPhysicalDisplayId = snap.configuredPhysicalDisplayId;

    const bool sameConfig =
        wantedStrategy == picture_.strategy && wantedMatchMode == picture_.matchClientMode &&
        wantedMult == picture_.refreshMultiplier && wantedBlank == picture_.blankPhysicalMonitors &&
        wantedHdrMode == picture_.hdrMode && wantedPhysicalDisplayId == picture_.physicalDisplayId;
    const bool sameExternalGen =
        (wanted != GAMESTREAM_ATTACHMENT_ID || snap.externalPictureGen == single.externalGen);
    if (wanted == picture_.stream && wantedVideo == picture_.video && sameConfig &&
        sameExternalGen) {
        return;
    }

    const AttachedPicture prevPicture = picture_;
    const bool inPlaceReconfigure =
        (picture_.stream != 0U && wanted == picture_.stream &&
         (wanted != GAMESTREAM_ATTACHMENT_ID || snap.externalPictureGen == single.externalGen));
    if (!inPlaceReconfigure) { detachPicture(host); }

    const auto recordStrategy = [&](const PictureStartResult& res) {
        if (!res.started) { return; }
        host.recordActiveDisplayStrategy(res.activeStrategy, single.quickSettings.displayStrategy,
                                         host.topologyPort().physicalMonitorsBlanked());
    };

    if (wanted == GAMESTREAM_ATTACHMENT_ID) {
        if (!host.tryActivateExternalPicture(single.externalGen, inPlaceReconfigure,
                                             single.externalBitrateBps, wantedVideo.fps,
                                             STREAM_MAX_FRAME_BYTES)) {
            if (inPlaceReconfigure) { detachPicture(host); }
            return;
        }
        picture_ = {wanted,
                    wantedVideo,
                    wantedStrategy,
                    wantedHdrMode,
                    wantedMatchMode,
                    wantedMult,
                    wantedBlank,
                    wantedPhysicalDisplayId,
                    single.externalSlot,
                    single.externalBitrateBps,
                    STREAM_MAX_FRAME_BYTES,
                    nullptr,
                    ScreenClock::now()};
        PictureStart what;
        what.video = wantedVideo;
        what.bitsPerSecond = single.externalBitrateBps;
        what.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
        what.displayStrategy = wantedStrategy;
        what.matchClientMode = wantedMatchMode;
        what.refreshMultiplier = wantedMult;
        what.blankPhysicalMonitors = wantedBlank;
        what.hdrMode = wantedHdrMode;
        what.physicalDisplayId = wantedPhysicalDisplayId;
        what.clientIdentitySlot = single.externalSlot;
        what.cursorChannel = false;
        const PictureStartResult started = invokeOnPort(host, [&] {
            return inPlaceReconfigure
                       ? host.picturePort().reconfigure(what, host.externalPictureSink())
                       : host.picturePort().start(what, host.externalPictureSink());
        });
        picture_.startedAt = ScreenClock::now();
        if (started.started) {
            recordStrategy(started);
            return;
        }
        detachPicture(host);
        host.onPictureFailed(started.reason, started.detail);
        return;
    }

    const SendLimits limits =
        wanted == CAST_ATTACHMENT_ID
            ? castLimitsFor(wantedVideo, snap.maxReferenceDistance)
            : limitsFor(wantedVideo, single.params.reportEveryFrames, snap.maxReferenceDistance,
                        single.quickSettings.maxBitrateKbps,
                        single.quickSettings.pacingMode.value_or(PacingMode::Balanced));
    ScreenLane* nativeCursorLane = nullptr;
    PictureLink* const link = host.bindLanePicture(
        wanted, wanted == CAST_ATTACHMENT_ID, host.picturePort(), limits,
        (wanted != CAST_ATTACHMENT_ID && wantedVideo.cursorChannel) ? &nativeCursorLane : nullptr);
    if (link == nullptr) {
        if (inPlaceReconfigure) { detachPicture(host); }
        return;
    }
    if (nativeCursorLane != nullptr) {
        host.cursorFanout().setTarget(nativeCursorLane, host.senderWake());
        host.picturePort().setCursorSink(&host.cursorFanout());
    } else {
        host.picturePort().setCursorSink(nullptr);
        host.cursorFanout().clearTarget(nullptr);
    }

    const uint64_t startBps = limits.initialUserCapBps > 0ULL
                                  ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                                  : limits.bitrate.startBps;
    const uint8_t identitySlot = deriveClientIdentitySlot("satellite", single.viewerDeviceId);
    picture_ = {wanted,
                wantedVideo,
                wantedStrategy,
                wantedHdrMode,
                wantedMatchMode,
                wantedMult,
                wantedBlank,
                wantedPhysicalDisplayId,
                identitySlot,
                startBps,
                limits.maxFrameBytes,
                link,
                ScreenClock::now()};
    PictureStart what;
    what.video = wantedVideo;
    what.bitsPerSecond = startBps;
    what.maxFrameBytes = limits.maxFrameBytes;
    what.displayStrategy = wantedStrategy;
    what.matchClientMode = wantedMatchMode;
    what.refreshMultiplier = wantedMult;
    what.blankPhysicalMonitors = wantedBlank;
    what.hdrMode = wantedHdrMode;
    what.physicalDisplayId = wantedPhysicalDisplayId;
    what.clientIdentitySlot = identitySlot;
    what.cursorChannel = wantedVideo.cursorChannel;
    const PictureStartResult started = invokeOnPort(host, [&] {
        return inPlaceReconfigure ? host.picturePort().reconfigure(what, *link)
                                  : host.picturePort().start(what, *link);
    });
    picture_.startedAt = ScreenClock::now();
    if (started.started) {
        recordStrategy(started);
        return;
    }

    // RES-7: if an in-place reconfigure() failed, attempt a single clean rollback to the
    // previous working mode before terminating the active viewer stream!
    if (inPlaceReconfigure && prevPicture.stream == wanted && prevPicture.bitsPerSecond > 0ULL) {
        PictureStart rollback;
        rollback.video = prevPicture.video;
        rollback.bitsPerSecond = prevPicture.bitsPerSecond;
        rollback.maxFrameBytes = prevPicture.maxFrameBytes;
        rollback.displayStrategy = prevPicture.strategy;
        rollback.matchClientMode = prevPicture.matchClientMode;
        rollback.refreshMultiplier = prevPicture.refreshMultiplier;
        rollback.blankPhysicalMonitors = prevPicture.blankPhysicalMonitors;
        rollback.hdrMode = prevPicture.hdrMode;
        rollback.physicalDisplayId = prevPicture.physicalDisplayId;
        rollback.clientIdentitySlot = prevPicture.clientIdentitySlot;
        rollback.cursorChannel = prevPicture.video.cursorChannel;
        const PictureStartResult rolled =
            invokeOnPort(host, [&] { return host.picturePort().start(rollback, *link); });
        if (rolled.started) {
            picture_ = prevPicture;
            picture_.link = link;
            picture_.startedAt = ScreenClock::now();
            recordStrategy(rolled);
            host.log(LogLevel::WARN,
                     "In-place picture reconfigure failed; rolled back cleanly to previous mode");
            return;
        }
    }

    detachPicture(host);
    host.onPictureFailed(started.reason, started.detail);
    const std::string detail = std::string("the ") + stageName(started.stage) + " did not start (" +
                               std::to_string(started.code) + ")";
    if (wanted == CAST_ATTACHMENT_ID) {
        host.onCastPictureFailed(reasonFor(started.stage), detail);
    } else {
        host.onStreamFailed(wanted, reasonFor(started.stage), detail);
    }
}

void PicturePipelineSupervisor::watchPicture(IPictureSupervisorHost& host) {
    const auto now = ScreenClock::now();
    if (!multiPictures_.empty()) {
        std::vector<std::tuple<uint32_t, bool, PictureStage, std::string>> broken;
        std::vector<std::string> firstFrameVirtualDisplays;
        for (const auto& [sid, att] : multiPictures_) {
            if (att.link == nullptr) { continue; }
            if (const std::optional<PictureLink::Failure> failure = att.link->failure()) {
                broken.emplace_back(
                    sid, att.isCast, failure->stage,
                    failure->unusable
                        ? std::string("the encoder gave hardly a frame that can be sent")
                        : std::string("the ") + stageName(failure->stage) + " stopped by itself (" +
                              std::to_string(failure->code) + ")");
                continue;
            }
            const std::optional<PictureLink::Owed> owed = att.link->owed(now);
            const auto runs = now - att.startedAt;
            if (owed && std::min(owed->waited, runs) >= pictureOwedFor_) {
                broken.emplace_back(sid, att.isCast, owed->stage,
                                    std::string("the ") + stageName(owed->stage) +
                                        " did not answer for a second");
                continue;
            }
            if (!owed && runs >= 250ms && att.displaySourceId.rfind("virtual:", 0U) == 0U) {
                firstFrameVirtualDisplays.push_back(att.displaySourceId);
            }
        }
        if (!firstFrameVirtualDisplays.empty()) {
            host.onVirtualDisplayFirstFrames(firstFrameVirtualDisplays);
        }
        for (const auto& [sid, isCast, stage, why] : broken) {
            if (isCast) {
                host.onCastPictureFailed(reasonFor(stage), why);
            } else {
                host.onStreamFailed(sid, reasonFor(stage), why);
            }
        }
        if (!broken.empty()) {
            convergePicture(host);
            convergeVirtualReleases(host);
        }
    }
    if (picture_.stream == 0U) { return; }
    if (picture_.stream == GAMESTREAM_ATTACHMENT_ID) {
        if (host.externalPictureSink().failed()) {
            host.onPictureFailed(PictureReason::GraphicsFailed,
                                 "the external picture pipeline failed");
            detachPicture(host);
        }
        return;
    }
    if (picture_.link == nullptr) { return; }
    const auto failed = [&](PictureStage stage, const std::string& why) {
        host.onPictureFailed(PictureReason::GraphicsFailed, why);
        if (picture_.stream == CAST_ATTACHMENT_ID) {
            host.onCastPictureFailed(reasonFor(stage), why);
        } else {
            host.onStreamFailed(picture_.stream, reasonFor(stage), why);
        }
        convergePicture(host);
    };
    if (const std::optional<PictureLink::Failure> failure = picture_.link->failure()) {
        failed(failure->stage, failure->unusable
                                   ? std::string("the encoder gave hardly a frame that can be sent")
                                   : std::string("the ") + stageName(failure->stage) +
                                         " stopped by itself (" + std::to_string(failure->code) +
                                         ")");
        return;
    }
    const std::optional<PictureLink::Owed> owed = picture_.link->owed(now);
    const auto runs = now - picture_.startedAt;
    if (owed && std::min(owed->waited, runs) >= pictureOwedFor_) {
        failed(owed->stage,
               std::string("the ") + stageName(owed->stage) + " did not answer for a second");
        return;
    }
    if (runs >= pictureOwedFor_) { host.onPictureWorking(); }
}

void PicturePipelineSupervisor::convergeKeepAwake(IPictureSupervisorHost& host) {
    const bool shown = picture_.stream != 0U || !multiPictures_.empty() || host.hasAnyCastStream();
    if (shown == heldAwake_) { return; }
    heldAwake_ = shown;
    invokeOnPort(host, [&] { host.keepAwakePort().hold(shown); });
}

} // namespace satellite::screen
