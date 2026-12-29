// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/picture_pipeline_supervisor.h"

#include "app/screen_service.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/session_service.h"

#include <algorithm>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {
constexpr auto PICTURE_OWED_FOR = 1s;
} // namespace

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
    // Pause and drain all in-flight onCursor() callbacks before updating wake_ and target_
    // so neither wake_ nor a previous lane pointer can race with a live capture thread.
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
    // Always drain in-flight callbacks before the caller clears/destroys the lane.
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

void PicturePipelineSupervisor::convergeRestoreDisplays(ScreenService& svc) {
    if (!svc.restoreDisplaysRequested_.exchange(false, std::memory_order_acq_rel)) { return; }
    std::string err;
    const bool picRestored =
        svc.onPort([&svc] { return svc.ports_.picture.restorePhysicalDisplays(); });
    const bool topoRestored =
        svc.onPort([&] { return svc.topologyPort().restorePhysicalMonitors(err); });
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.blankConfirm_.cancel();
        svc.physicalMonitorsBlanked_ = svc.topologyPort().physicalMonitorsBlanked();
        svc.domain_.onPhysicalMonitorsBlankedChanged(svc.physicalMonitorsBlanked_);
        ++svc.restoreDisplaysDoneGen_;
    }
    svc.restoreDisplaysCv_.notify_all();
    if (!picRestored || !topoRestored) {
        svc.note(LogLevel::WARN, "Physical display restore reported an issue: " + err);
    } else {
        svc.note(LogLevel::INFO, "Physical displays restored");
    }
    svc.notifyChanged();
}

void PicturePipelineSupervisor::convergeVirtualAcquires(ScreenService& svc) {
    std::vector<PendingVirtualAcquire> batch;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (svc.pendingVirtualAcquires_.empty()) { return; }
        batch.swap(svc.pendingVirtualAcquires_);
    }
    for (const PendingVirtualAcquire& req : batch) {
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            if (svc.domain_.findStream(req.streamId) == nullptr) { continue; }
        }
        if (svc.ports_.virtualDisplayPool == nullptr) {
            svc.change([&] {
                return svc.domain_.onVirtualDisplayAcquireFailed(req.displaySourceId,
                                                                 EndReason::EncoderFailed);
            });
            continue;
        }
        VirtualDisplayHandleInfo hinfo{};
        std::string err;
        const VirtualDisplayHandle handle = svc.onPort(
            [&] { return svc.ports_.virtualDisplayPool->acquire(req.spec, hinfo, err); });
        if (handle == INVALID_VIRTUAL_DISPLAY_HANDLE) {
            svc.note(LogLevel::WARN, "Virtual display acquisition failed for stream " +
                                         std::to_string(req.streamId) + ": " + err);
            svc.change([&] {
                return svc.domain_.onVirtualDisplayAcquireFailed(req.displaySourceId,
                                                                 EndReason::EncoderFailed);
            });
            continue;
        }
        bool stillAlive = false;
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            stillAlive = (svc.domain_.findStream(req.streamId) != nullptr);
            if (stillAlive) {
                svc.domain_.onVirtualDisplayAcquired(req.displaySourceId, handle, hinfo.width,
                                                     hinfo.height, hinfo.refreshHz, hinfo.hdr10);
            }
        }
        if (!stillAlive) {
            svc.onPort([&] { svc.ports_.virtualDisplayPool->release(handle); });
            continue;
        }
        svc.sessions_.notifyScreenEpochMoved();
        svc.notifyChanged();
    }
}

void PicturePipelineSupervisor::convergeVirtualReleases(ScreenService& svc) {
    // SAT-P0-2 structural invariant: ALWAYS restore blanked physical monitors strictly
    // BEFORE releasing any departing virtual display lease!
    if (svc.restoreDisplaysRequested_.load(std::memory_order_acquire)) {
        convergeRestoreDisplays(svc);
    }
    std::vector<uint64_t> leases;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (svc.pendingVirtualLeaseReleases_.empty()) { return; }
        leases.swap(svc.pendingVirtualLeaseReleases_);
    }
    if (svc.ports_.virtualDisplayPool == nullptr) { return; }
    for (const uint64_t leaseId : leases) {
        if (leaseId == 0ULL) { continue; }
        svc.onPort([&] { svc.ports_.virtualDisplayPool->release(leaseId); });
    }
}

void PicturePipelineSupervisor::clearOrRebindMultiCursor(ScreenService& svc,
                                                         uint32_t departingStreamId) {
    auto& pool = svc.encodePool_.get();
    ScreenLane* departingLane = nullptr;
    uint32_t nextStreamId = 0U;
    ScreenLane* nextLane = nullptr;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (departingStreamId != CAST_ATTACHMENT_ID) {
            departingLane = svc.lanes_.find(departingStreamId);
        }
        for (const auto& [otherSid, otherAtt] : multiPictures_) {
            if (otherSid == departingStreamId || otherAtt.isCast || !otherAtt.video.cursorChannel) {
                continue;
            }
            if (ScreenLane* candidate = svc.lanes_.find(otherSid)) {
                nextStreamId = otherSid;
                nextLane = candidate;
                break;
            }
        }
    }
    const bool wasTarget =
        (cursorTargetStream_ == departingStreamId) ||
        (departingLane != nullptr && svc.cursorFanout_.currentTarget() == departingLane);
    if (!wasTarget) { return; }

    if (nextLane != nullptr) {
        // setTarget() clears & drains in-flight onCursor() calls before installing nextLane.
        svc.cursorFanout_.setTarget(nextLane, svc.lanes_.senderWake());
        cursorTargetStream_ = nextStreamId;
        svc.onPort([&] { pool.setCursorSink(&svc.cursorFanout_); });
    } else {
        svc.onPort([&] { pool.setCursorSink(nullptr); });
        svc.cursorFanout_.clearTarget(nullptr);
        cursorTargetStream_ = 0U;
    }
}

void PicturePipelineSupervisor::detachMultiStream(ScreenService& svc, uint32_t streamId) {
    const auto it = multiPictures_.find(streamId);
    if (it == multiPictures_.end()) { return; }
    const bool isCast = it->second.isCast;
    auto& pool = svc.encodePool_.get();
    // B-10: clear/rebind & drain cursorFanout_ strictly BEFORE detaching and clearing lane!
    clearOrRebindMultiCursor(svc, streamId);
    svc.onPort([&] { pool.detachStream(streamId); });
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (isCast) {
            svc.lanes_.clearCastPicture();
        } else {
            svc.lanes_.clearPicture(streamId);
        }
    }
    multiPictures_.erase(it);
}

void PicturePipelineSupervisor::detachMultiPictures(ScreenService& svc) {
    if (multiPictures_.empty()) { return; }
    auto& pool = svc.encodePool_.get();
    // B-10: remove cursor sink and drain cursorFanout_ strictly BEFORE tearing down lanes!
    svc.onPort([&] { pool.setCursorSink(nullptr); });
    svc.cursorFanout_.clearTarget(nullptr);
    cursorTargetStream_ = 0U;
    for (const auto& [sid, att] : multiPictures_) {
        (void)att;
        svc.onPort([&] { pool.detachStream(sid); });
    }
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        for (const auto& [sid, att] : multiPictures_) {
            if (att.isCast) {
                svc.lanes_.clearCastPicture();
            } else {
                svc.lanes_.clearPicture(sid);
            }
        }
    }
    multiPictures_.clear();
}

void PicturePipelineSupervisor::detachPicture(ScreenService& svc) {
    if (picture_.stream == 0U) { return; }
    const bool wasExternal = (picture_.stream == GAMESTREAM_ATTACHMENT_ID);
    svc.ports_.picture.setCursorSink(nullptr);
    svc.cursorFanout_.clearTarget(nullptr);
    svc.onPort([&svc] { svc.ports_.picture.stop(); });
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (picture_.stream == CAST_ATTACHMENT_ID) {
            svc.lanes_.clearCastPicture();
        } else if (picture_.stream != GAMESTREAM_ATTACHMENT_ID) {
            svc.lanes_.clearPicture(picture_.stream);
        }
        if (wasExternal) {
            svc.externalPictureActive_ = false;
            svc.externalPictureGen_ = 0U;
        }
        picture_ = {};
    }
    if (wasExternal) { svc.externalStopCv_.notify_all(); }
}

void PicturePipelineSupervisor::convergePicture(ScreenService& svc) {
    const auto& activeCast = svc.castSupervisor_.get().activeCast();
    const bool castReady = activeCast.has_value() && activeCast->srtpReady;
    const bool hasEncodePool = static_cast<bool>(svc.ports_.encodePoolFactories.makeCaptureHub) &&
                               static_cast<bool>(svc.ports_.encodePoolFactories.makeEncodePipeline);

    if (hasEncodePool) {
        struct WantedMultiStream {
            uint32_t streamId = 0U;
            bool isCast = false;
            std::string displaySourceId;
            DisplaySourceKind displayKind = DisplaySourceKind::Physical;
            uint64_t virtualLeaseId = 0ULL;
            StreamParams params{};
            VideoParams video{};
            ViewerDescriptor viewer{};
            QuickSettings quickSettings{};
            HdrMode hdrMode = HdrMode::Auto;
            bool allocatingDisplay = false;
            bool nonPrimaryAttach = false;
        };
        std::map<uint32_t, WantedMultiStream> wantedMulti;
        const HdrMode ownerHdr = svc.configuredHdrMode();
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            for (const auto& [id, stream] : svc.streams_) {
                if (!stream.params.video || svc.lanes_.find(id) == nullptr) { continue; }
                WantedMultiStream w;
                w.streamId = id;
                w.params = stream.params;
                w.video = *stream.params.video;
                w.quickSettings = stream.quickSettings;
                w.hdrMode = (ownerHdr != HdrMode::Sdr && stream.quickSettings.hdr)
                                ? *stream.quickSettings.hdr
                                : ownerHdr;
                if (const StreamEntry* entry = svc.domain_.findStream(id)) {
                    w.displaySourceId = entry->displaySourceId;
                    w.displayKind = entry->displayKind;
                    w.viewer = entry->baseViewer;
                    w.allocatingDisplay = (entry->state == StreamLifecycleState::AllocatingDisplay);
                    if (const DisplaySourceState* disp =
                            svc.domain_.findDisplay(entry->displaySourceId)) {
                        w.virtualLeaseId = disp->virtualLeaseId;
                        w.nonPrimaryAttach =
                            (disp->kind == DisplaySourceKind::Physical && !disp->primary &&
                             entry->displaySourceId != "primary");
                    }
                }
                if (w.displaySourceId.empty()) { w.displaySourceId = "primary"; }
                wantedMulti.emplace(id, std::move(w));
            }
            // WEB-CAST-01: when Cast + Native coexist on a host with EncodePipelinePool,
            // include Cast as a peer stream on the SAME zero-copy DisplayCaptureHub!
            if (castReady && !wantedMulti.empty()) {
                WantedMultiStream cw;
                cw.streamId = CAST_ATTACHMENT_ID;
                cw.isCast = true;
                cw.video = activeCast->video;
                cw.hdrMode = HdrMode::Sdr;
                if (const StreamEntry* cs = svc.domain_.findCastStream(activeCast->device)) {
                    cw.displaySourceId = cs->displaySourceId;
                    cw.displayKind = cs->displayKind;
                }
                if (cw.displaySourceId.empty()) {
                    const std::string primary = svc.domain_.primaryPhysicalDisplayId();
                    cw.displaySourceId = primary.empty() ? std::string("primary") : primary;
                }
                wantedMulti.emplace(CAST_ATTACHMENT_ID, std::move(cw));
            }
        }

        // Preserve single-stream primary/legacy sessions on ports_.picture (WindowsPicturePort
        // physical blanking, legacy DisplayStrategy::Auto, and satdisplay::RingReader). Engage
        // EncodePipelinePool for 2+ concurrent streams (including Cast + Native!), explicit v8
        // CreateVirtual streams, non-primary Attach streams, or a sole survivor already on pool.
        bool useMultiPool = wantedMulti.size() > 1U;
        if (!useMultiPool && wantedMulti.size() == 1U) {
            const auto& [onlySid, onlyW] = *wantedMulti.begin();
            if (onlyW.displayKind == DisplaySourceKind::Virtual || onlyW.nonPrimaryAttach ||
                multiPictures_.contains(onlySid)) {
                useMultiPool = true;
            }
        }

        if (!useMultiPool) {
            detachMultiPictures(svc);
        } else {
            auto& pool = svc.encodePool_.get();
            for (auto it = multiPictures_.begin(); it != multiPictures_.end();) {
                const auto wit = wantedMulti.find(it->first);
                const bool keep = wit != wantedMulti.end() && !wit->second.allocatingDisplay &&
                                  wit->second.displaySourceId == it->second.displaySourceId &&
                                  wit->second.video == it->second.video &&
                                  wit->second.isCast == it->second.isCast;
                if (!keep) {
                    const uint32_t sid = it->first;
                    const bool wasCast = it->second.isCast;
                    // B-10: clear/rebind & drain cursorFanout_ strictly BEFORE detaching lane!
                    clearOrRebindMultiCursor(svc, sid);
                    svc.onPort([&] { pool.detachStream(sid); });
                    {
                        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                        if (wasCast) {
                            svc.lanes_.clearCastPicture();
                        } else {
                            svc.lanes_.clearPicture(sid);
                        }
                    }
                    it = multiPictures_.erase(it);
                } else {
                    const uint64_t capBps = userCapBpsFor(wit->second.quickSettings.maxBitrateKbps);
                    if (capBps != it->second.capBps) {
                        const SendLimits limits =
                            wit->second.isCast
                                ? castLimitsFor(wit->second.video, svc.maxReferenceDistance_)
                                : limitsFor(wit->second.video, wit->second.params.reportEveryFrames,
                                            svc.maxReferenceDistance_,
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

            for (const auto& [sid, w] : wantedMulti) {
                if (w.allocatingDisplay || multiPictures_.contains(sid)) { continue; }
                // Detach single-stream picture_ if it owns a native or Cast stream we're moving
                // onto the shared EncodePipelinePool.
                if (picture_.stream != 0U && picture_.stream != GAMESTREAM_ATTACHMENT_ID) {
                    detachPicture(svc);
                }
                const SendLimits limits =
                    w.isCast ? castLimitsFor(w.video, svc.maxReferenceDistance_)
                             : limitsFor(w.video, w.params.reportEveryFrames,
                                         svc.maxReferenceDistance_, w.quickSettings.maxBitrateKbps,
                                         w.quickSettings.pacingMode.value_or(PacingMode::Balanced));
                PictureLink* link = nullptr;
                {
                    const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                    link = w.isCast ? svc.lanes_.setCastPicture(svc.poolWakePort_, limits)
                                    : svc.lanes_.setPicture(sid, svc.poolWakePort_, limits);
                }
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
                    svc.ports_.virtualDisplayPool != nullptr) {
                    if (const auto vinfo = svc.onPort([&] {
                            return svc.ports_.virtualDisplayPool->info(w.virtualLeaseId);
                        })) {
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
                const AttachedPipelineInfo attached = svc.onPort([&] {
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
                    // M-3 / B-10: wire cursor sink onto EncodePipelinePool only after successful
                    // attachment so failed attaches never install a dangling lane pointer.
                    if (!w.isCast && w.video.cursorChannel) {
                        ScreenLane* cursorLane = nullptr;
                        {
                            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                            cursorLane = svc.lanes_.find(sid);
                        }
                        if (cursorLane != nullptr) {
                            svc.cursorFanout_.setTarget(cursorLane, svc.lanes_.senderWake());
                            cursorTargetStream_ = sid;
                            svc.onPort([&] { pool.setCursorSink(&svc.cursorFanout_); });
                        }
                    }
                    svc.pictureWorks();
                } else {
                    {
                        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                        if (w.isCast) {
                            svc.lanes_.clearCastPicture();
                        } else {
                            svc.lanes_.clearPicture(sid);
                        }
                    }
                    svc.note(LogLevel::WARN, "EncodePipelinePool attach failed for stream " +
                                                 std::to_string(sid) + ": " + attachErr);
                    if (wantedMulti.size() == 1U && multiPictures_.empty()) { break; }
                    if (w.isCast) {
                        svc.failCast(EndReason::EncoderFailed, attachErr);
                        svc.castSupervisor_.get().dropActiveMedia(svc, true);
                    } else {
                        svc.failStream(sid, EndReason::EncoderFailed, attachErr);
                    }
                }
            }

            if (!multiPictures_.empty() &&
                (!castReady || multiPictures_.contains(CAST_ATTACHMENT_ID)) &&
                !svc.externalMedia_) {
                return;
            }
        }
    }

    uint32_t wanted = 0U;
    StreamParams params;
    VideoParams wantedVideo;
    QuickSettings wantedQs;
    std::string viewerDeviceId;
    DisplayStrategy wantedStrategy = svc.configuredDisplayStrategy();
    bool wantedMatchMode = svc.configuredMatchClientMode();
    RefreshMultiplier wantedMult = svc.configuredRefreshMultiplier();
    const bool wantedBlank = svc.configuredBlankPhysicalMonitors();
    HdrMode wantedHdrMode = svc.configuredHdrMode();
    const HdrMode baseHdrMode = wantedHdrMode;
    const std::string wantedPhysicalDisplayId = svc.configuredPhysicalDisplayId();
    uint64_t externalBitrateBps = 20'000'000ULL;
    uint8_t externalSlot = 1U;
    uint64_t externalGen = 0U;
    if (castReady && !multiPictures_.contains(CAST_ATTACHMENT_ID)) {
        wanted = CAST_ATTACHMENT_ID;
        wantedVideo = activeCast->video;
    } else {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        for (const auto& [id, stream] : svc.streams_) {
            if (!stream.params.video || svc.lanes_.find(id) == nullptr) { continue; }
            if (multiPictures_.contains(id)) { continue; }
            if (const StreamEntry* entry = svc.domain_.findStream(id)) {
                if (entry->state == StreamLifecycleState::AllocatingDisplay) { continue; }
            }
            wanted = id;
            params = stream.params;
            wantedVideo = *stream.params.video;
            wantedQs = stream.quickSettings;
            if (const std::string* devId = svc.idOfLocked(stream.device)) {
                viewerDeviceId = *devId;
            }
            if (stream.quickSettings.displayStrategy) {
                wantedStrategy =
                    svc.effectiveDisplayStrategyForLocked(stream.quickSettings.displayStrategy);
            }
            if (baseHdrMode != HdrMode::Sdr && stream.quickSettings.hdr) {
                wantedHdrMode = *stream.quickSettings.hdr;
            }
        }
        if (wanted == 0U && svc.externalMedia_ && !svc.stopping_.load(std::memory_order_seq_cst) &&
            svc.pictureReason_.load(std::memory_order_seq_cst) == PictureReason::None) {
            wanted = GAMESTREAM_ATTACHMENT_ID;
            wantedVideo = svc.externalMedia_->req.video;
            wantedStrategy = svc.externalMedia_->req.displayStrategy;
            wantedMatchMode = svc.externalMedia_->req.matchClientMode;
            wantedMult = svc.externalMedia_->req.refreshMultiplier;
            wantedHdrMode = svc.externalMedia_->req.hdrMode;
            externalBitrateBps = svc.externalMedia_->req.initialBitrateBps;
            externalSlot = svc.externalMedia_->req.clientIdentitySlot;
            externalGen = svc.externalGen_;
        }
    }

    const bool sameConfig =
        wantedStrategy == picture_.strategy && wantedMatchMode == picture_.matchClientMode &&
        wantedMult == picture_.refreshMultiplier && wantedBlank == picture_.blankPhysicalMonitors &&
        wantedHdrMode == picture_.hdrMode && wantedPhysicalDisplayId == picture_.physicalDisplayId;
    const bool sameExternalGen =
        (wanted != GAMESTREAM_ATTACHMENT_ID || svc.externalPictureGen_ == externalGen);
    if (wanted == picture_.stream && wantedVideo == picture_.video && sameConfig &&
        sameExternalGen) {
        return;
    }

    const AttachedPicture prevPicture = picture_;
    const bool inPlaceReconfigure =
        (picture_.stream != 0U && wanted == picture_.stream &&
         (wanted != GAMESTREAM_ATTACHMENT_ID || svc.externalPictureGen_ == externalGen));
    if (!inPlaceReconfigure) {
        detachPicture(svc);
        if (wanted == 0U) { return; }
    }

    const auto recordActiveStrategy = [&](const PictureStartResult& res) {
        if (!res.started) { return; }
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        const bool isPerViewerPhysicalOverride =
            (wantedQs.displayStrategy == DisplayStrategyPreference::Physical &&
             svc.configuredDisplayStrategy() == DisplayStrategy::Auto);
        if (res.activeStrategy != DisplayStrategy::Auto && !isPerViewerPhysicalOverride) {
            svc.domain_.capabilitiesMut().activeDisplayStrategy = res.activeStrategy;
        }
        svc.physicalMonitorsBlanked_ = svc.topologyPort().physicalMonitorsBlanked();
        svc.domain_.onPhysicalMonitorsBlankedChanged(svc.physicalMonitorsBlanked_);
    };

    if (wanted == GAMESTREAM_ATTACHMENT_ID) {
        bool staleExternal = false;
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            if (!svc.externalMedia_ || svc.externalGen_ != externalGen ||
                svc.externalMedia_->sink == nullptr) {
                staleExternal = true;
            } else if (inPlaceReconfigure) {
                svc.externalPictureSink_.reconfigure(externalBitrateBps, wantedVideo.fps,
                                                     STREAM_MAX_FRAME_BYTES);
            } else {
                svc.externalPictureSink_.reset(svc.externalMedia_->sink, externalBitrateBps,
                                               wantedVideo.fps, STREAM_MAX_FRAME_BYTES);
                svc.externalPictureActive_ = true;
                svc.externalPictureGen_ = externalGen;
            }
        }
        if (staleExternal) {
            if (inPlaceReconfigure) { detachPicture(svc); }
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
                    externalSlot,
                    externalBitrateBps,
                    STREAM_MAX_FRAME_BYTES,
                    nullptr,
                    ScreenClock::now()};
        PictureStart what;
        what.video = wantedVideo;
        what.bitsPerSecond = externalBitrateBps;
        what.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
        what.displayStrategy = wantedStrategy;
        what.matchClientMode = wantedMatchMode;
        what.refreshMultiplier = wantedMult;
        what.blankPhysicalMonitors = wantedBlank;
        what.hdrMode = wantedHdrMode;
        what.physicalDisplayId = wantedPhysicalDisplayId;
        what.clientIdentitySlot = externalSlot;
        what.cursorChannel = false;
        const PictureStartResult started = svc.onPort([&] {
            return inPlaceReconfigure
                       ? svc.ports_.picture.reconfigure(what, svc.externalPictureSink_)
                       : svc.ports_.picture.start(what, svc.externalPictureSink_);
        });
        picture_.startedAt = ScreenClock::now();
        if (started.started) {
            recordActiveStrategy(started);
            return;
        }
        detachPicture(svc);
        svc.failPicture(started.reason, started.detail);
        return;
    }

    const SendLimits limits = wanted == CAST_ATTACHMENT_ID
                                  ? castLimitsFor(wantedVideo, svc.maxReferenceDistance_)
                                  : limitsFor(wantedVideo, params.reportEveryFrames,
                                              svc.maxReferenceDistance_, wantedQs.maxBitrateKbps,
                                              wantedQs.pacingMode.value_or(PacingMode::Balanced));
    PictureLink* link = nullptr;
    ScreenLane* nativeCursorLane = nullptr;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        link = wanted == CAST_ATTACHMENT_ID
                   ? svc.lanes_.setCastPicture(svc.ports_.picture, limits)
                   : svc.lanes_.setPicture(wanted, svc.ports_.picture, limits);
        if (wanted != CAST_ATTACHMENT_ID && wantedVideo.cursorChannel) {
            nativeCursorLane = svc.lanes_.find(wanted);
        }
    }
    if (link == nullptr) {
        if (inPlaceReconfigure) { detachPicture(svc); }
        return;
    }
    if (nativeCursorLane != nullptr) {
        svc.cursorFanout_.setTarget(nativeCursorLane, svc.lanes_.senderWake());
        svc.ports_.picture.setCursorSink(&svc.cursorFanout_);
    } else {
        svc.ports_.picture.setCursorSink(nullptr);
        svc.cursorFanout_.clearTarget(nullptr);
    }

    const uint64_t startBps = limits.initialUserCapBps > 0ULL
                                  ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
                                  : limits.bitrate.startBps;
    const uint8_t identitySlot = deriveClientIdentitySlot("satellite", viewerDeviceId);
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
    const PictureStartResult started = svc.onPort([&] {
        return inPlaceReconfigure ? svc.ports_.picture.reconfigure(what, *link)
                                  : svc.ports_.picture.start(what, *link);
    });
    picture_.startedAt = ScreenClock::now();
    if (started.started) {
        recordActiveStrategy(started);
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
            svc.onPort([&] { return svc.ports_.picture.start(rollback, *link); });
        if (rolled.started) {
            picture_ = prevPicture;
            picture_.link = link;
            picture_.startedAt = ScreenClock::now();
            recordActiveStrategy(rolled);
            svc.note(LogLevel::WARN,
                     "In-place picture reconfigure failed; rolled back cleanly to previous mode");
            return;
        }
    }

    detachPicture(svc);
    svc.failPicture(started.reason, started.detail);
    const std::string detail = std::string("the ") + stageName(started.stage) + " did not start (" +
                               std::to_string(started.code) + ")";
    if (wanted == CAST_ATTACHMENT_ID) {
        svc.failCast(reasonFor(started.stage), detail);
        svc.castSupervisor_.get().dropActiveMedia(svc, true);
    } else {
        svc.failStream(wanted, reasonFor(started.stage), detail);
    }
}

void PicturePipelineSupervisor::watchPicture(ScreenService& svc) {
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
            // M-1: frame-stall watchdog on multi-stream EncodePipelinePool pipelines.
            const std::optional<PictureLink::Owed> owed = att.link->owed(now);
            const auto runs = now - att.startedAt;
            if (owed && std::min(owed->waited, runs) >= PICTURE_OWED_FOR) {
                broken.emplace_back(sid, att.isCast, owed->stage,
                                    std::string("the ") + stageName(owed->stage) +
                                        " did not answer for a second");
                continue;
            }
            // M-4: mark virtual displays as having delivered frames once running smoothly.
            if (!owed && runs >= 250ms && att.displaySourceId.rfind("virtual:", 0U) == 0U) {
                firstFrameVirtualDisplays.push_back(att.displaySourceId);
            }
        }
        if (!firstFrameVirtualDisplays.empty()) {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            for (const std::string& did : firstFrameVirtualDisplays) {
                svc.domain_.onVirtualDisplayFirstFrame(did);
            }
        }
        for (const auto& [sid, isCast, stage, why] : broken) {
            if (isCast) {
                svc.failCast(reasonFor(stage), why);
                svc.castSupervisor_.get().dropActiveMedia(svc, true);
            } else {
                svc.failStream(sid, reasonFor(stage), why);
            }
        }
        if (!broken.empty()) {
            convergePicture(svc);
            convergeVirtualReleases(svc);
        }
    }
    if (picture_.stream == 0U) { return; }
    if (picture_.stream == GAMESTREAM_ATTACHMENT_ID) {
        if (svc.externalPictureSink_.failed()) {
            svc.failPicture(PictureReason::GraphicsFailed, "the external picture pipeline failed");
            detachPicture(svc);
        }
        return;
    }
    if (picture_.link == nullptr) { return; }
    const auto failed = [&](PictureStage stage, const std::string& why) {
        svc.failPicture(PictureReason::GraphicsFailed, why);
        if (picture_.stream == CAST_ATTACHMENT_ID) {
            svc.failCast(reasonFor(stage), why);
            svc.castSupervisor_.get().dropActiveMedia(svc, true);
        } else {
            svc.failStream(picture_.stream, reasonFor(stage), why);
        }
        convergePicture(svc);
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
    if (owed && std::min(owed->waited, runs) >= PICTURE_OWED_FOR) {
        failed(owed->stage,
               std::string("the ") + stageName(owed->stage) + " did not answer for a second");
        return;
    }
    if (runs >= PICTURE_OWED_FOR) { svc.pictureWorks(); }
}

void PicturePipelineSupervisor::convergeKeepAwake(ScreenService& svc) {
    bool shown = picture_.stream != 0U || !multiPictures_.empty();
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        shown = shown || svc.domain_.findAnyCastStream() != nullptr;
    }
    if (shown == heldAwake_) { return; }
    heldAwake_ = shown;
    svc.onPort([&] { svc.ports_.keepAwake.hold(shown); });
}

} // namespace satellite::screen
