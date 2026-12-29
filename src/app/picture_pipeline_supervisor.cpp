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

namespace {

VirtualDisplayAcquireSpec buildAutoVirtualAcquireSpec(const PictureConvergenceSnapshot& snap,
                                                      const WantedVideoRuntime& w) {
    VirtualDisplayModeRequest req;
    req.platform = currentHostPlatform();
    req.driverId = snap.virtualDriverId;
    req.windowsBuild = snap.windowsBuild;
    req.viewerDisplayWidth = w.video.width;
    req.viewerDisplayHeight = w.video.height;
    req.viewerDisplayRefreshHz = w.video.fps;
    req.viewerCodecMaxWidth = std::max(w.video.width, 3840U);
    req.viewerCodecMaxHeight = std::max(w.video.height, 2160U);
    req.viewerCodecMaxFps = std::max(w.video.fps, 240U);
    req.hostEncoderMaxWidth = std::max(w.video.width, 3840U);
    req.hostEncoderMaxHeight = std::max(w.video.height, 2160U);
    req.hostEncoderMaxFps = std::max(w.video.fps, 240U);
    req.refreshMultiplier = w.refreshMultiplier;
    req.hdr10Requested = w.video.hdr10 && w.hdrMode != HdrMode::Sdr;
    req.hdr10Supported = req.hdr10Requested;

    VirtualDisplayAcquireSpec spec;
    spec.mode = computeVirtualDisplayMode(req);
    spec.hdr10 = req.hdr10Requested;
    spec.wideColor = req.hdr10Requested;
    spec.cursorSeparate = !w.isCast && !w.isExternal && w.video.cursorChannel;
    spec.clientIdentitySlot =
        w.isExternal ? w.externalSlot : deriveClientIdentitySlot("satellite", w.viewerDeviceId);
    spec.label = "Virtual Display";
    return spec;
}

SendLimits limitsForWanted(const WantedVideoRuntime& w, uint32_t maxRefDistance) {
    if (w.isCast) { return castLimitsFor(w.video, maxRefDistance); }
    return limitsFor(w.video, w.params.reportEveryFrames, maxRefDistance,
                     w.quickSettings.maxBitrateKbps,
                     w.quickSettings.pacingMode.value_or(PacingMode::Balanced));
}

uint64_t initialBpsForWanted(const WantedVideoRuntime& w, const SendLimits& limits) noexcept {
    if (w.isExternal) { return w.externalBitrateBps; }
    return limits.initialUserCapBps > 0ULL
               ? std::min(limits.bitrate.startBps, limits.initialUserCapBps)
               : limits.bitrate.startBps;
}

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
    if (vddPool->activeDisplays().empty()) { host.topologyPort().setVirtualFramesDelivered(0ULL); }
}

bool PicturePipelineSupervisor::acquireOrReuseAutoVirtual(IPictureSupervisorHost& host,
                                                          const PictureConvergenceSnapshot& snap,
                                                          const WantedVideoRuntime& w,
                                                          const std::string& autoVirtualKey,
                                                          VirtualDisplayHandle& outHandle,
                                                          std::string& outOsDisplayId) {
    auto it = autoVirtualLeases_.find(autoVirtualKey);
    if (it != autoVirtualLeases_.end()) {
        ++it->second.refCount;
        outHandle = it->second.handle;
        outOsDisplayId = it->second.osDisplayId;
        return true;
    }
    IVirtualDisplayPool* const vddPool = host.virtualDisplayPool();
    if (vddPool == nullptr) { return false; }
    const VirtualDisplayAcquireSpec vspec = buildAutoVirtualAcquireSpec(snap, w);
    VirtualDisplayHandleInfo hinfo{};
    std::string err;
    const VirtualDisplayHandle handle =
        invokeOnPort(host, [&] { return vddPool->acquire(vspec, hinfo, err); });
    if (handle == INVALID_VIRTUAL_DISPLAY_HANDLE) {
        host.log(LogLevel::WARN,
                 "Auto virtual display acquire failed for " + w.displaySourceId + ": " + err);
        return false;
    }
    autoVirtualLeases_[autoVirtualKey] = AutoVirtualLease{handle, hinfo.displayId, 1U};
    outHandle = handle;
    outOsDisplayId = hinfo.displayId;
    return true;
}

void PicturePipelineSupervisor::releaseAutoVirtualRef(IPictureSupervisorHost& host,
                                                      const std::string& autoVirtualKey) {
    auto it = autoVirtualLeases_.find(autoVirtualKey);
    if (it == autoVirtualLeases_.end()) { return; }
    if (it->second.refCount > 1U) {
        --it->second.refCount;
        return;
    }
    const VirtualDisplayHandle handle = it->second.handle;
    autoVirtualLeases_.erase(it);
    IVirtualDisplayPool* const vddPool = host.virtualDisplayPool();
    if (vddPool == nullptr || handle == INVALID_VIRTUAL_DISPLAY_HANDLE) { return; }

    // SAT-P0-2: NEVER release the last active virtual display while physical monitors are
    // blanked; restore physical monitors strictly BEFORE releasing the virtual display!
    const bool lastVirtual = vddPool->activeDisplays().size() <= 1U;
    if (lastVirtual && host.topologyPort().physicalMonitorsBlanked()) {
        std::string restoreErr;
        invokeOnPort(host, [&] {
            (void)host.topologyPort().restorePhysicalMonitorsEx(
                restoreErr, /*keepActiveVirtualDisplays=*/false);
        });
        host.onPhysicalDisplaysRestored(host.topologyPort().physicalMonitorsBlanked());
    }
    invokeOnPort(host, [&] { vddPool->release(handle); });
    if (lastVirtual) { host.topologyPort().setVirtualFramesDelivered(0ULL); }
}

void PicturePipelineSupervisor::clearOrRebindMultiCursor(IPictureSupervisorHost& host,
                                                         uint32_t departingStreamId) {
    auto& pool = host.encodePool().get();
    ScreenLane* const departingLane =
        (departingStreamId != CAST_ATTACHMENT_ID && departingStreamId != GAMESTREAM_ATTACHMENT_ID)
            ? host.findNativeLane(departingStreamId)
            : nullptr;
    uint32_t nextStreamId = 0U;
    ScreenLane* nextLane = nullptr;
    for (const auto& [otherSid, otherAtt] : multiPictures_) {
        if (otherSid == departingStreamId || otherAtt.isCast || otherAtt.isExternal ||
            !otherAtt.video.cursorChannel) {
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
    const AttachedMultiPicture departing = it->second;
    auto& pool = host.encodePool().get();
    clearOrRebindMultiCursor(host, streamId);
    invokeOnPort(host, [&] { pool.detachStream(streamId); });
    if (departing.isExternal) {
        host.onExternalPictureDetached();
    } else {
        host.clearLanePicture(streamId, departing.isCast);
    }
    multiPictures_.erase(it);
    if (departing.isVirtual) { releaseAutoVirtualRef(host, departing.hubSourceId); }
}

void PicturePipelineSupervisor::detachMultiPictures(IPictureSupervisorHost& host) {
    if (multiPictures_.empty()) { return; }
    auto& pool = host.encodePool().get();
    invokeOnPort(host, [&] { pool.setCursorSink(nullptr); });
    host.cursorFanout().clearTarget(nullptr);
    cursorTargetStream_ = 0U;
    std::vector<AttachedMultiPicture> departing;
    departing.reserve(multiPictures_.size());
    for (const auto& [sid, att] : multiPictures_) {
        departing.push_back(att);
        invokeOnPort(host, [&] { pool.detachStream(sid); });
    }
    multiPictures_.clear();
    for (const AttachedMultiPicture& att : departing) {
        if (att.isExternal) {
            host.onExternalPictureDetached();
        } else {
            host.clearLanePicture(att.stream, att.isCast);
        }
        if (att.isVirtual) { releaseAutoVirtualRef(host, att.hubSourceId); }
    }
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

void PicturePipelineSupervisor::convergePoolPictures(IPictureSupervisorHost& host,
                                                     const PictureConvergenceSnapshot& snap) {
    detachPicture(host);
    auto& pool = host.encodePool().get();

    // 1. Reconcile existing streams: detach gone/changed-source, reconfigure in-place, or tune bps.
    std::vector<uint32_t> toDetach;
    for (auto& [sid, att] : multiPictures_) {
        const auto wit = snap.wantedMulti.find(sid);
        const bool structurallySame =
            wit != snap.wantedMulti.end() && !wit->second.allocatingDisplay &&
            wit->second.displaySourceId == att.displaySourceId &&
            wit->second.isCast == att.isCast && wit->second.isExternal == att.isExternal &&
            wit->second.effectiveDisplayStrategy == att.strategy &&
            (!att.isExternal || snap.externalPictureGen == wit->second.externalGen);
        if (!structurallySame) {
            toDetach.push_back(sid);
            continue;
        }
        const WantedVideoRuntime& w = wit->second;
        const SendLimits limits = limitsForWanted(w, snap.maxReferenceDistance);
        const uint64_t nextBps = initialBpsForWanted(w, limits);
        if (w.video != att.video || w.hdrMode != att.hdrMode) {
            const bool alreadyRejected = att.rejectedReconfigureVideo.has_value() &&
                                         *att.rejectedReconfigureVideo == w.video &&
                                         att.rejectedReconfigureHdrMode.has_value() &&
                                         *att.rejectedReconfigureHdrMode == w.hdrMode;
            if (!alreadyRejected) {
                // Item 9: in-place reconfigure() preserving mounted VDD & D3D11 hub + RES-7
                // rollback!
                if (auto leaseIt = autoVirtualLeases_.find(att.hubSourceId);
                    leaseIt != autoVirtualLeases_.end() && leaseIt->second.refCount == 1U &&
                    host.virtualDisplayPool() != nullptr) {
                    VirtualDisplayHandleInfo updatedInfo{};
                    std::string modeErr;
                    const auto nextVspec = buildAutoVirtualAcquireSpec(snap, w);
                    const bool modeUpdated = invokeOnPort(host, [&] {
                        return host.virtualDisplayPool()->updateMode(
                            leaseIt->second.handle, nextVspec, updatedInfo, modeErr);
                    });
                    if (!modeUpdated) {
                        host.log(LogLevel::WARN,
                                 "Virtual display mode update requires re-acquire: " + modeErr);
                        toDetach.push_back(sid);
                        continue;
                    }
                }
                EncodeProfileKey nextKey;
                nextKey.displaySourceKey = displayKeyFromId(att.hubSourceId);
                nextKey.codec = w.video.codec;
                nextKey.width = w.video.width;
                nextKey.height = w.video.height;
                nextKey.fps = w.video.fps;
                nextKey.hdr10 = w.video.hdr10;
                nextKey.chroma = w.video.chroma;
                nextKey.bitrateBucketMbps = quantizeBitrateBucketMbps(nextBps);
                std::string reconfErr;
                const PipelineReconfigureResult r = invokeOnPort(host, [&] {
                    return pool.reconfigureStream(sid, nextKey, w.video, nextBps,
                                                  limits.maxFrameBytes, w.hdrMode, reconfErr);
                });
                if (r == PipelineReconfigureResult::Applied) {
                    att.video = w.video;
                    att.hdrMode = w.hdrMode;
                    att.rejectedReconfigureVideo.reset();
                    att.rejectedReconfigureHdrMode.reset();
                    att.capBps = userCapBpsFor(w.quickSettings.maxBitrateKbps);
                    if (att.isExternal) {
                        (void)host.tryActivateExternalPicture(
                            w.externalGen, /*inPlaceReconfigure=*/true, w.externalBitrateBps,
                            w.video.fps, STREAM_MAX_FRAME_BYTES);
                    }
                } else if (r == PipelineReconfigureResult::RolledBack) {
                    att.rejectedReconfigureVideo = w.video;
                    att.rejectedReconfigureHdrMode = w.hdrMode;
                    host.log(LogLevel::WARN,
                             "In-place pool reconfigure failed; rolled back cleanly: " + reconfErr);
                } else {
                    toDetach.push_back(sid);
                }
                continue;
            }
        }
        const uint64_t capBps = userCapBpsFor(w.quickSettings.maxBitrateKbps);
        if (capBps != att.capBps) {
            pool.updateStreamBitrate(sid, nextBps);
            att.capBps = capBps;
        }
    }
    for (const uint32_t sid : toDetach) { detachMultiStream(host, sid); }

    // 2. Attach newly wanted streams (Native, Cast, and GameStream unified on EncodePipelinePool).
    for (const auto& [sid, w] : snap.wantedMulti) {
        if (w.allocatingDisplay || multiPictures_.contains(sid)) { continue; }
        const SendLimits limits = limitsForWanted(w, snap.maxReferenceDistance);
        const uint64_t initialBps = initialBpsForWanted(w, limits);
        const uint32_t maxFrameBytes = w.isExternal ? STREAM_MAX_FRAME_BYTES : limits.maxFrameBytes;

        DisplayCaptureHubStart hubSpec;
        hubSpec.sourceId = w.displaySourceId;
        hubSpec.kind = w.displayKind;
        hubSpec.virtualLeaseId = w.virtualLeaseId;
        hubSpec.cursorChannel = !w.isCast && !w.isExternal && w.video.cursorChannel;

        bool usedAutoVirtual = false;
        std::string osVirtualDisplayId;
        DisplayStrategy activeStrategy = DisplayStrategy::PhysicalMirror;

        if (w.displayKind == DisplaySourceKind::Virtual && w.virtualLeaseId != 0ULL &&
            host.virtualDisplayPool() != nullptr) {
            activeStrategy = DisplayStrategy::VirtualCapture;
            if (const auto vinfo = invokeOnPort(
                    host, [&] { return host.virtualDisplayPool()->info(w.virtualLeaseId); })) {
                hubSpec.captureDisplayId = vinfo->displayId;
                osVirtualDisplayId = vinfo->displayId;
            }
        } else if (w.displayKind != DisplaySourceKind::Virtual &&
                   isVirtualDisplayStrategy(w.effectiveDisplayStrategy) &&
                   host.virtualDisplayPool() != nullptr) {
            VirtualDisplayHandle autoHandle = INVALID_VIRTUAL_DISPLAY_HANDLE;
            const std::string autoVirtualKey = "auto-virtual:" + w.displaySourceId;
            if (acquireOrReuseAutoVirtual(host, snap, w, autoVirtualKey, autoHandle,
                                          osVirtualDisplayId)) {
                hubSpec.sourceId = autoVirtualKey;
                hubSpec.kind = DisplaySourceKind::Virtual;
                hubSpec.virtualLeaseId = autoHandle;
                hubSpec.captureDisplayId = osVirtualDisplayId;
                usedAutoVirtual = true;
                activeStrategy = w.effectiveDisplayStrategy;
            } else if (snap.configuredDisplayStrategy == DisplayStrategy::VirtualCapture ||
                       snap.configuredDisplayStrategy == DisplayStrategy::VirtualDriverEncode) {
                const std::string detail = "Virtual display acquisition failed";
                if (w.isExternal) {
                    host.onPictureFailed(PictureReason::GraphicsFailed, detail);
                } else if (w.isCast) {
                    host.onCastPictureFailed(EndReason::CaptureFailed, detail);
                } else {
                    host.onStreamFailed(sid, EndReason::CaptureFailed, detail);
                }
                continue;
            }
            // Item 8: under DisplayStrategy::Auto, failed VDD acquire falls back to PhysicalMirror.
        }

        IPictureSink* sinkPtr = nullptr;
        PictureLink* link = nullptr;
        if (w.isExternal) {
            if (!host.tryActivateExternalPicture(w.externalGen, /*inPlaceReconfigure=*/false,
                                                 w.externalBitrateBps, w.video.fps,
                                                 STREAM_MAX_FRAME_BYTES)) {
                if (usedAutoVirtual) releaseAutoVirtualRef(host, hubSpec.sourceId);
                continue;
            }
            sinkPtr = &host.externalPictureSink();
        } else {
            link = host.bindLanePicture(sid, w.isCast, host.poolWakePort(), limits);
            if (link == nullptr) {
                if (usedAutoVirtual) releaseAutoVirtualRef(host, hubSpec.sourceId);
                continue;
            }
            sinkPtr = link;
        }

        EncodeProfileKey profileKey;
        profileKey.displaySourceKey = displayKeyFromId(hubSpec.sourceId);
        profileKey.codec = w.video.codec;
        profileKey.width = w.video.width;
        profileKey.height = w.video.height;
        profileKey.fps = w.video.fps;
        profileKey.hdr10 = w.video.hdr10;
        profileKey.chroma = w.video.chroma;
        profileKey.bitrateBucketMbps = quantizeBitrateBucketMbps(initialBps);

        std::string attachErr;
        const AttachedPipelineInfo attached = invokeOnPort(host, [&] {
            return pool.attachStream(sid, hubSpec, profileKey, w.viewer, w.video, initialBps,
                                     maxFrameBytes, w.hdrMode, *sinkPtr, attachErr);
        });
        if (attached.pipelineId != 0U) {
            multiPictures_.emplace(
                sid,
                AttachedMultiPicture{sid, attached.pipelineId, w.isCast, w.isExternal,
                                     hubSpec.kind == DisplaySourceKind::Virtual, w.displaySourceId,
                                     hubSpec.sourceId, osVirtualDisplayId, w.video, w.hdrMode,
                                     w.effectiveDisplayStrategy, w.externalGen,
                                     userCapBpsFor(w.quickSettings.maxBitrateKbps), false, link,
                                     ScreenClock::now(), std::nullopt, std::nullopt});
            if (!w.isCast && !w.isExternal && w.video.cursorChannel) {
                if (ScreenLane* cursorLane = host.findNativeLane(sid)) {
                    host.cursorFanout().setTarget(cursorLane, host.senderWake());
                    cursorTargetStream_ = sid;
                    invokeOnPort(host, [&] { pool.setCursorSink(&host.cursorFanout()); });
                }
            }
            host.recordActiveDisplayStrategy(activeStrategy, w.quickSettings.displayStrategy,
                                             host.topologyPort().physicalMonitorsBlanked());
            host.onPictureWorking();
        } else {
            if (w.isExternal) {
                host.onExternalPictureDetached();
                host.onPictureFailed(PictureReason::GraphicsFailed, attachErr);
            } else {
                host.clearLanePicture(sid, w.isCast);
                host.log(LogLevel::WARN, "EncodePipelinePool attach failed for stream " +
                                             std::to_string(sid) + ": " + attachErr);
                if (w.isCast) {
                    host.onCastPictureFailed(EndReason::EncoderFailed, attachErr);
                } else {
                    host.onStreamFailed(sid, EndReason::EncoderFailed, attachErr);
                }
            }
            if (usedAutoVirtual) releaseAutoVirtualRef(host, hubSpec.sourceId);
        }
    }
}

void PicturePipelineSupervisor::convergeLegacySinglePicture(
    IPictureSupervisorHost& host, const PictureConvergenceSnapshot& snap) {
    std::optional<WantedVideoRuntime> chosenSingle;
    if (snap.castReady && snap.wantedCastSingle) {
        chosenSingle = snap.wantedCastSingle;
    } else {
        for (const auto& [id, w] : snap.wantedMulti) {
            if (w.isCast || w.isExternal || w.allocatingDisplay) { continue; }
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
    const bool sameConfig =
        wantedStrategy == picture_.strategy && single.matchClientMode == picture_.matchClientMode &&
        single.refreshMultiplier == picture_.refreshMultiplier &&
        snap.configuredBlankPhysicalMonitors == picture_.blankPhysicalMonitors &&
        single.hdrMode == picture_.hdrMode &&
        snap.configuredPhysicalDisplayId == picture_.physicalDisplayId;
    const bool sameExternalGen =
        (wanted != GAMESTREAM_ATTACHMENT_ID || snap.externalPictureGen == single.externalGen);
    if (wanted == picture_.stream && wantedVideo == picture_.video && sameConfig &&
        sameExternalGen) {
        return;
    }

    const AttachedPicture prevPicture = picture_;
    const bool inPlaceReconfigure =
        (picture_.stream != 0U && wanted == picture_.stream && sameExternalGen);
    if (!inPlaceReconfigure) { detachPicture(host); }

    const auto recordStrategy = [&](const PictureStartResult& res) {
        if (!res.started) { return; }
        host.recordActiveDisplayStrategy(res.activeStrategy, single.quickSettings.displayStrategy,
                                         host.topologyPort().physicalMonitorsBlanked());
    };

    const SendLimits limits = limitsForWanted(single, snap.maxReferenceDistance);
    const uint64_t startBps = initialBpsForWanted(single, limits);
    const uint32_t maxBytes =
        wanted == GAMESTREAM_ATTACHMENT_ID ? STREAM_MAX_FRAME_BYTES : limits.maxFrameBytes;
    const uint8_t identitySlot = wanted == GAMESTREAM_ATTACHMENT_ID
                                     ? single.externalSlot
                                     : deriveClientIdentitySlot("satellite", single.viewerDeviceId);

    IPictureSink* sinkPtr = nullptr;
    PictureLink* link = nullptr;
    if (wanted == GAMESTREAM_ATTACHMENT_ID) {
        if (!host.tryActivateExternalPicture(single.externalGen, inPlaceReconfigure,
                                             single.externalBitrateBps, wantedVideo.fps,
                                             STREAM_MAX_FRAME_BYTES)) {
            if (inPlaceReconfigure) { detachPicture(host); }
            return;
        }
        sinkPtr = &host.externalPictureSink();
    } else {
        ScreenLane* nativeCursorLane = nullptr;
        link = host.bindLanePicture(
            wanted, wanted == CAST_ATTACHMENT_ID, host.picturePort(), limits,
            (wanted != CAST_ATTACHMENT_ID && wantedVideo.cursorChannel) ? &nativeCursorLane
                                                                        : nullptr);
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
        sinkPtr = link;
    }

    picture_ = {wanted,
                wantedVideo,
                wantedStrategy,
                single.hdrMode,
                single.matchClientMode,
                single.refreshMultiplier,
                snap.configuredBlankPhysicalMonitors,
                snap.configuredPhysicalDisplayId,
                identitySlot,
                startBps,
                maxBytes,
                link,
                ScreenClock::now()};
    PictureStart what;
    what.video = wantedVideo;
    what.bitsPerSecond = startBps;
    what.maxFrameBytes = maxBytes;
    what.displayStrategy = wantedStrategy;
    what.matchClientMode = single.matchClientMode;
    what.refreshMultiplier = single.refreshMultiplier;
    what.blankPhysicalMonitors = snap.configuredBlankPhysicalMonitors;
    what.hdrMode = single.hdrMode;
    what.physicalDisplayId = snap.configuredPhysicalDisplayId;
    what.clientIdentitySlot = identitySlot;
    what.cursorChannel = wanted != GAMESTREAM_ATTACHMENT_ID && wantedVideo.cursorChannel;

    const PictureStartResult started = invokeOnPort(host, [&] {
        return inPlaceReconfigure ? host.picturePort().reconfigure(what, *sinkPtr)
                                  : host.picturePort().start(what, *sinkPtr);
    });
    picture_.startedAt = ScreenClock::now();
    if (started.started) {
        recordStrategy(started);
        return;
    }

    if (inPlaceReconfigure && wanted != GAMESTREAM_ATTACHMENT_ID && prevPicture.stream == wanted &&
        prevPicture.bitsPerSecond > 0ULL && link != nullptr) {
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
    if (wanted != GAMESTREAM_ATTACHMENT_ID) {
        const std::string detail = std::string("the ") + stageName(started.stage) +
                                   " did not start (" + std::to_string(started.code) + ")";
        if (wanted == CAST_ATTACHMENT_ID) {
            host.onCastPictureFailed(reasonFor(started.stage), detail);
        } else {
            host.onStreamFailed(wanted, reasonFor(started.stage), detail);
        }
    }
}

void PicturePipelineSupervisor::convergePicture(IPictureSupervisorHost& host) {
    const PictureConvergenceSnapshot snap = host.snapshotPictureConvergence();
    if (snap.hasEncodePool) {
        convergePoolPictures(host, snap);
        return;
    }
    detachMultiPictures(host);
    convergeLegacySinglePicture(host, snap);
}

void PicturePipelineSupervisor::watchPicture(IPictureSupervisorHost& host) {
    const auto now = ScreenClock::now();
    if (!multiPictures_.empty()) {
        std::vector<std::tuple<uint32_t, bool, bool, PictureStage, std::string>> broken;
        std::vector<std::string> firstFrameVirtualDisplays;
        auto& pool = host.encodePool().get();

        for (auto& [sid, att] : multiPictures_) {
            if (att.isExternal) {
                if (host.externalPictureSink().failed()) {
                    broken.emplace_back(sid, false, true, PictureStage::Encode,
                                        "the external picture pipeline failed");
                    continue;
                }
                const uint64_t delivered =
                    std::max<uint64_t>(pool.virtualFramesDeliveredForSource(att.hubSourceId),
                                       host.externalPictureSink().framesSent());
                if (att.isVirtual && delivered > 0ULL && !att.blankAttempted &&
                    !att.osVirtualDisplayId.empty()) {
                    att.blankAttempted = host.maybeBlankPhysicalMonitorsForVirtual(
                        att.osVirtualDisplayId, delivered);
                }
                continue;
            }
            if (att.link == nullptr) { continue; }
            if (const std::optional<PictureLink::Failure> failure = att.link->failure()) {
                broken.emplace_back(
                    sid, att.isCast, false, failure->stage,
                    failure->unusable
                        ? std::string("the encoder gave hardly a frame that can be sent")
                        : std::string("the ") + stageName(failure->stage) + " stopped by itself (" +
                              std::to_string(failure->code) + ")");
                continue;
            }
            const std::optional<PictureLink::Owed> owed = att.link->owed(now);
            const auto runs = now - att.startedAt;
            if (owed && std::min(owed->waited, runs) >= pictureOwedFor_) {
                broken.emplace_back(sid, att.isCast, false, owed->stage,
                                    std::string("the ") + stageName(owed->stage) +
                                        " did not answer for a second");
                continue;
            }
            const uint64_t virtFrames = pool.virtualFramesDeliveredForSource(att.hubSourceId);
            if (!owed && (virtFrames > 0ULL || runs >= 250ms) && att.isVirtual) {
                if (att.displaySourceId.rfind("virtual:", 0U) == 0U) {
                    firstFrameVirtualDisplays.push_back(att.displaySourceId);
                }
                if (!att.blankAttempted && !att.osVirtualDisplayId.empty()) {
                    att.blankAttempted = host.maybeBlankPhysicalMonitorsForVirtual(
                        att.osVirtualDisplayId, std::max<uint64_t>(virtFrames, 1ULL));
                }
            }
        }
        if (!firstFrameVirtualDisplays.empty()) {
            host.onVirtualDisplayFirstFrames(firstFrameVirtualDisplays);
        }
        for (const auto& [sid, isCast, isExt, stage, why] : broken) {
            if (isExt) {
                host.onPictureFailed(PictureReason::GraphicsFailed, why);
                detachMultiStream(host, sid);
            } else if (isCast) {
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
