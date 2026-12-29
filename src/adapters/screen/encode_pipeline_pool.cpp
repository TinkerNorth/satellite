// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/encode_pipeline_pool.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace satellite::screen {

namespace {

constexpr auto KEYFRAME_COOLDOWN = std::chrono::milliseconds(250);

} // namespace

bool FanoutPictureSink::addSubscriber(uint32_t streamId, IPictureSink* sink) noexcept {
    if (streamId == 0U || sink == nullptr) return false;
    // Update in place if streamId already present.
    for (Slot& slot : slots_) {
        if (slot.streamId.load(std::memory_order_acquire) == streamId) {
            slot.needsInitialKeyframe.store(true, std::memory_order_release);
            slot.sink.store(sink, std::memory_order_seq_cst);
            return true;
        }
    }
    for (Slot& slot : slots_) {
        if (slot.sink.load(std::memory_order_seq_cst) == nullptr) {
            slot.streamId.store(streamId, std::memory_order_relaxed);
            slot.needsInitialKeyframe.store(true, std::memory_order_release);
            slot.sink.store(sink, std::memory_order_seq_cst);
            return true;
        }
    }
    return false;
}

void FanoutPictureSink::removeSubscriber(uint32_t streamId) noexcept {
    bool removed = false;
    for (Slot& slot : slots_) {
        if (slot.streamId.load(std::memory_order_acquire) == streamId) {
            // Dekker sync with hotPass_.enter() (both seq_cst) guarantees the encode
            // thread either observes nullptr before entering or finishes before waitForHotPass.
            slot.sink.store(nullptr, std::memory_order_seq_cst);
            slot.needsInitialKeyframe.store(false, std::memory_order_release);
            slot.streamId.store(0U, std::memory_order_release);
            removed = true;
        }
    }
    if (removed) waitForHotPass();
}

size_t FanoutPictureSink::subscriberCount() const noexcept {
    size_t count = 0U;
    for (const Slot& slot : slots_) {
        if (slot.sink.load(std::memory_order_seq_cst) != nullptr) ++count;
    }
    return count;
}

void FanoutPictureSink::waitForHotPass() const noexcept {
    const uint64_t seen = hotPass_.now();
    if ((seen & 1U) == 0U) return;
    while (!hotPass_.isPast(seen)) { std::this_thread::yield(); }
}

IPictureSink* FanoutPictureSink::findAttachedSink(uint32_t streamId) const noexcept {
    if (streamId == 0U) return nullptr;
    for (const Slot& slot : slots_) {
        IPictureSink* const sub = slot.sink.load(std::memory_order_seq_cst);
        if (sub != nullptr && slot.streamId.load(std::memory_order_relaxed) == streamId) {
            return sub;
        }
    }
    return nullptr;
}

void FanoutPictureSink::clearInitialKeyframeFlag(uint32_t streamId) noexcept {
    if (streamId == 0U) return;
    for (Slot& slot : slots_) {
        if (slot.streamId.load(std::memory_order_relaxed) == streamId) {
            slot.needsInitialKeyframe.store(false, std::memory_order_release);
            return;
        }
    }
}

std::optional<PictureOrder> FanoutPictureSink::takeOrder(bool fresh) noexcept {
    hotPass_.enter();
    pendingCount_ = 0U;
    std::optional<PictureOrder> aggregated;
    bool wantsKeyframe = false;
    bool anyNeedsInitialKeyframe = false;
    bool wantsAgain = false;
    uint32_t repairRef = 0U;
    bool hasRepair = false;

    for (const Slot& slot : slots_) {
        IPictureSink* const sub = slot.sink.load(std::memory_order_seq_cst);
        if (sub == nullptr) continue;
        const uint32_t sid = slot.streamId.load(std::memory_order_relaxed);
        const bool subNeedsInitialKey = slot.needsInitialKeyframe.load(std::memory_order_acquire);
        const std::optional<PictureOrder> ord = sub->takeOrder(fresh);
        if (!ord) continue;
        if (pendingCount_ < pendingStreamIds_.size()) {
            pendingStreamIds_[pendingCount_] = sid;
            pendingFrames_[pendingCount_] = ord->frame;
            pendingRefFrames_[pendingCount_] = ord->refFrame;
            pendingWantedKeyframe_[pendingCount_] =
                (ord->kind == PictureOrderKind::Keyframe) || subNeedsInitialKey;
            ++pendingCount_;
        }
        if (subNeedsInitialKey) anyNeedsInitialKeyframe = true;
        if (!aggregated) {
            aggregated = *ord;
        } else {
            aggregated->targetBytes = std::max(aggregated->targetBytes, ord->targetBytes);
            aggregated->maxBytes = (aggregated->maxBytes == 0U || ord->maxBytes == 0U)
                                       ? std::max(aggregated->maxBytes, ord->maxBytes)
                                       : std::min(aggregated->maxBytes, ord->maxBytes);
            aggregated->bitsPerSecond = std::max(aggregated->bitsPerSecond, ord->bitsPerSecond);
        }
        if (ord->kind == PictureOrderKind::Keyframe) {
            wantsKeyframe = true;
        } else if (ord->kind == PictureOrderKind::Repair) {
            hasRepair = true;
            repairRef = (repairRef == 0U) ? ord->refFrame : std::min(repairRef, ord->refFrame);
        } else if (ord->kind == PictureOrderKind::Again) {
            wantsAgain = true;
        }
    }

    if (aggregated) {
        // Shared encoder Repair orders cannot satisfy differing per-subscriber refFrames;
        // promote Repair to Keyframe whenever 2+ subscribers share the pipeline (MS-SAT-2B).
        if (hasRepair && pendingCount_ > 1U) wantsKeyframe = true;

        if (wantsKeyframe || anyNeedsInitialKeyframe) {
            const auto now = std::chrono::steady_clock::now();
            // Newly joined subscribers bypass KEYFRAME_COOLDOWN so they receive their opening
            // IDR immediately (ERR-WIRE-19).
            if (anyNeedsInitialKeyframe ||
                lastKeyframeAt_ == std::chrono::steady_clock::time_point{} ||
                (now - lastKeyframeAt_) >= KEYFRAME_COOLDOWN || pendingCount_ <= 1U) {
                aggregated->kind = PictureOrderKind::Keyframe;
                aggregated->refFrame = 0U;
                lastKeyframeAt_ = now;
            } else {
                aggregated->kind = PictureOrderKind::Next;
            }
        } else if (hasRepair) {
            aggregated->kind = PictureOrderKind::Repair;
            aggregated->refFrame = repairRef;
        } else if (wantsAgain && !fresh) {
            aggregated->kind = PictureOrderKind::Again;
        }
    }
    hotPass_.leave();
    return aggregated;
}

void FanoutPictureSink::onPicture(const EncodedPicture& picture) noexcept {
    hotPass_.enter();
    const bool isKeyframe = (picture.refFrame == 0U);
    for (size_t i = 0U; i < pendingCount_; ++i) {
        const uint32_t sid = pendingStreamIds_[i];
        IPictureSink* const sub = findAttachedSink(sid);
        if (sub == nullptr) continue;
        if (isKeyframe) {
            EncodedPicture perSub = picture;
            perSub.frame = pendingFrames_[i];
            perSub.refFrame = 0U;
            clearInitialKeyframeFlag(sid);
            sub->onPicture(perSub);
        } else if (pendingWantedKeyframe_[i] || pendingRefFrames_[i] == 0U) {
            // ERR-WIRE-19: NEVER stamp refFrame = 0 onto a delta P-frame! Signal LeftOut so
            // the subscriber's SendController preserves its keyframe order cleanly.
            sub->onLeftOut();
        } else {
            EncodedPicture perSub = picture;
            perSub.frame = pendingFrames_[i];
            perSub.refFrame = pendingRefFrames_[i];
            sub->onPicture(perSub);
        }
    }
    pendingCount_ = 0U;
    hotPass_.leave();
}

void FanoutPictureSink::onCannot() noexcept {
    hotPass_.enter();
    for (size_t i = 0U; i < pendingCount_; ++i) {
        if (IPictureSink* const sub = findAttachedSink(pendingStreamIds_[i])) { sub->onCannot(); }
    }
    pendingCount_ = 0U;
    hotPass_.leave();
}

void FanoutPictureSink::onLeftOut() noexcept {
    hotPass_.enter();
    for (size_t i = 0U; i < pendingCount_; ++i) {
        if (IPictureSink* const sub = findAttachedSink(pendingStreamIds_[i])) { sub->onLeftOut(); }
    }
    pendingCount_ = 0U;
    hotPass_.leave();
}

void FanoutPictureSink::onBlocked(bool blocked) noexcept {
    hotPass_.enter();
    for (const Slot& slot : slots_) {
        if (IPictureSink* const sub = slot.sink.load(std::memory_order_seq_cst)) {
            sub->onBlocked(blocked);
        }
    }
    hotPass_.leave();
}

void FanoutPictureSink::onFailed(PictureStage stage, int64_t code) noexcept {
    hotPass_.enter();
    for (const Slot& slot : slots_) {
        if (IPictureSink* const sub = slot.sink.load(std::memory_order_seq_cst)) {
            sub->onFailed(stage, code);
        }
    }
    hotPass_.leave();
}

void PipelineOrderWakeHub::registerPipeline(IEncodePipeline* pipeline) noexcept {
    if (pipeline == nullptr) return;
    for (auto& slot : slots_) {
        if (slot.load(std::memory_order_relaxed) == pipeline) return;
    }
    for (auto& slot : slots_) {
        IEncodePipeline* expected = nullptr;
        if (slot.compare_exchange_strong(expected, pipeline, std::memory_order_seq_cst)) return;
    }
}

void PipelineOrderWakeHub::unregisterPipeline(IEncodePipeline* pipeline) noexcept {
    if (pipeline == nullptr) return;
    bool removed = false;
    for (auto& slot : slots_) {
        if (slot.load(std::memory_order_relaxed) == pipeline) {
            slot.store(nullptr, std::memory_order_seq_cst);
            removed = true;
        }
    }
    if (!removed) return;
    const uint64_t seen = pass_.now();
    if ((seen & 1ULL) == 0ULL) return;
    while (!pass_.isPast(seen)) { std::this_thread::yield(); }
}

void PipelineOrderWakeHub::notifyAll() noexcept {
    pass_.enter();
    for (const auto& slot : slots_) {
        if (IEncodePipeline* const p = slot.load(std::memory_order_seq_cst)) { p->orderChanged(); }
    }
    pass_.leave();
}

EncodePipelinePool::EncodePipelinePool(EncodePoolFactories factories,
                                       PipelineOrderWakeHub* orderWakeHub)
    : factories_(std::move(factories)), orderWakeHub_(orderWakeHub) {}

EncodePipelinePool::~EncodePipelinePool() { shutdownAll(); }

void EncodePipelinePool::setCursorSink(ICursorSink* sink) noexcept {
    cursorSink_ = sink;
    for (auto& [id, entry] : hubs_) {
        if (entry.hub) entry.hub->setCursorSink(sink);
    }
}

AttachedPipelineInfo
EncodePipelinePool::attachStream(uint32_t streamId, const DisplayCaptureHubStart& hubSpec,
                                 const EncodeProfileKey& requestedKey,
                                 const ViewerDescriptor& viewer, const VideoParams& video,
                                 uint64_t initialBps, uint32_t maxFrameBytes, HdrMode hdrMode,
                                 IPictureSink& subscriberSink, std::string& errorDetail) {
    AttachedPipelineInfo info;
    detachStream(streamId);

    const std::vector<ActivePipelineSummary> summaries = activePipelineSummaries();
    const std::vector<EncodeAdapterCapacity> adapters =
        factories_.probeAdapters ? factories_.probeAdapters()
                                 : std::vector<EncodeAdapterCapacity>{
                                       EncodeAdapterCapacity{0U, true, true, 8U, 0U, 0.0}};

    EncodeAllocationDecision dec =
        EncodeBudgetManager::decideAllocation(requestedKey, viewer, summaries, adapters, false);
    info.level = dec.level;
    info.effectiveKey = dec.effectiveKey;
    info.softwareEncoder = dec.softwareEncoder;
    info.degradationReason = dec.degradationReason;

    if (dec.level == EncodeAllocationLevel::Exhausted) {
        errorDetail = "Hardware and software encoder session budgets are exhausted.";
        return info;
    }

    // Reuse existing pipeline (Level 0 exact match or Level 3 closest active snap).
    if (dec.reuseExistingPipeline) {
        auto it = pipelines_.find(dec.existingPipelineId);
        if (it != pipelines_.end() && it->second.fanout &&
            it->second.fanout->addSubscriber(streamId, &subscriberSink)) {
            it->second.subscriberBps[streamId] = initialBps;
            if (auto hubIt = hubs_.find(it->second.sourceId); hubIt != hubs_.end()) {
                ++hubIt->second.refCount;
            }
            bindings_[streamId] = StreamBinding{dec.existingPipelineId, it->second.sourceId};
            info.pipelineId = dec.existingPipelineId;
            info.reusedExisting = true;
            if (it->second.pipeline) it->second.pipeline->requestKeyframe();
            return info;
        }
    }

    if (!factories_.makeCaptureHub || !factories_.makeEncodePipeline) {
        errorDetail = "Capture hub or encode pipeline factory is unavailable.";
        info.level = EncodeAllocationLevel::Exhausted;
        return info;
    }

    // Ensure a DisplayCaptureHub is running for hubSpec.sourceId.
    auto hubIt = hubs_.find(hubSpec.sourceId);
    bool createdHub = false;
    if (hubIt == hubs_.end()) {
        std::unique_ptr<IDisplayCaptureHub> hub = factories_.makeCaptureHub();
        if (!hub) {
            errorDetail = "Failed to instantiate capture hub.";
            info.level = EncodeAllocationLevel::Exhausted;
            return info;
        }
        hub->setCursorSink(cursorSink_);
        if (!hub->start(hubSpec, errorDetail)) {
            info.level = EncodeAllocationLevel::Exhausted;
            return info;
        }
        const auto [inserted, didInsert] =
            hubs_.emplace(hubSpec.sourceId, HubEntry{hubSpec.sourceId, std::move(hub), 0U});
        hubIt = inserted;
        createdHub = didInsert;
    }

    auto fanout = std::make_unique<FanoutPictureSink>();
    fanout->addSubscriber(streamId, &subscriberSink);

    std::unique_ptr<IEncodePipeline> pipe = factories_.makeEncodePipeline();
    EncodePipelineStart startSpec;
    startSpec.pipelineId = nextPipelineId_;
    startSpec.profile = dec.effectiveKey;
    startSpec.video = video;
    startSpec.video.codec = dec.effectiveKey.codec;
    startSpec.video.width = dec.effectiveKey.width;
    startSpec.video.height = dec.effectiveKey.height;
    startSpec.video.fps = dec.effectiveKey.fps;
    startSpec.video.hdr10 = dec.effectiveKey.hdr10;
    startSpec.video.chroma = dec.effectiveKey.chroma;
    startSpec.initialBps =
        dec.softwareEncoder ? std::min<uint64_t>(initialBps, SW_FALLBACK_MAX_BPS) : initialBps;
    startSpec.maxFrameBytes = maxFrameBytes;
    startSpec.adapterIndex = dec.chosenAdapterIndex;
    startSpec.allowSoftwareFallback = dec.softwareEncoder;
    startSpec.hdrMode = hdrMode;

    if (!pipe || !pipe->start(*hubIt->second.hub, startSpec, *fanout, errorDetail)) {
        // Retry degradation ladder assuming primary HW open failed (e.g. NVENC session limit):
        // handles Level 2 (SecondaryGpuOffload), Level 3 (ReuseClosest), and Level 4 (BoundedSW).
        bool startedFallback = false;
        if (dec.level == EncodeAllocationLevel::Level1PrimaryHw) {
            const EncodeAllocationDecision fallback = EncodeBudgetManager::decideAllocation(
                requestedKey, viewer, summaries, adapters, true);
            if (fallback.reuseExistingPipeline) {
                auto pit = pipelines_.find(fallback.existingPipelineId);
                if (pit != pipelines_.end() && pit->second.fanout &&
                    pit->second.fanout->addSubscriber(streamId, &subscriberSink)) {
                    pit->second.subscriberBps[streamId] = initialBps;
                    ++hubIt->second.refCount;
                    bindings_[streamId] =
                        StreamBinding{fallback.existingPipelineId, pit->second.sourceId};
                    info.pipelineId = fallback.existingPipelineId;
                    info.level = fallback.level;
                    info.reusedExisting = true;
                    info.effectiveKey = fallback.effectiveKey;
                    info.softwareEncoder = fallback.softwareEncoder;
                    info.degradationReason = fallback.degradationReason;
                    if (pit->second.pipeline) pit->second.pipeline->requestKeyframe();
                    return info;
                }
            } else if (fallback.level != EncodeAllocationLevel::Exhausted) {
                std::unique_ptr<IEncodePipeline> retryPipe = factories_.makeEncodePipeline();
                EncodePipelineStart retrySpec = startSpec;
                retrySpec.profile = fallback.effectiveKey;
                retrySpec.video.codec = fallback.effectiveKey.codec;
                retrySpec.video.width = fallback.effectiveKey.width;
                retrySpec.video.height = fallback.effectiveKey.height;
                retrySpec.video.fps = fallback.effectiveKey.fps;
                retrySpec.video.hdr10 = fallback.effectiveKey.hdr10;
                retrySpec.video.chroma = fallback.effectiveKey.chroma;
                retrySpec.adapterIndex = fallback.chosenAdapterIndex;
                retrySpec.allowSoftwareFallback = fallback.softwareEncoder;
                if (fallback.softwareEncoder) {
                    retrySpec.initialBps = std::min<uint64_t>(initialBps, SW_FALLBACK_MAX_BPS);
                }
                if (retryPipe &&
                    retryPipe->start(*hubIt->second.hub, retrySpec, *fanout, errorDetail)) {
                    pipe = std::move(retryPipe);
                    dec = fallback;
                    info.level = fallback.level;
                    info.effectiveKey = fallback.effectiveKey;
                    info.softwareEncoder = fallback.softwareEncoder;
                    info.degradationReason = fallback.degradationReason;
                    startedFallback = true;
                }
            }
        }
        if (!startedFallback) {
            if (createdHub && hubIt->second.refCount == 0U) {
                hubIt->second.hub->stop();
                hubs_.erase(hubIt);
            }
            info.level = EncodeAllocationLevel::Exhausted;
            return info;
        }
    }

    const uint32_t pid = nextPipelineId_++;
    ++hubIt->second.refCount;
    PipelineEntry pe;
    pe.pipelineId = pid;
    pe.sourceId = hubSpec.sourceId;
    pe.key = dec.effectiveKey;
    pe.adapterIndex = dec.chosenAdapterIndex;
    pe.softwareEncoder = dec.softwareEncoder;
    pe.fanout = std::move(fanout);
    pe.pipeline = std::move(pipe);
    pe.subscriberBps[streamId] = initialBps;
    if (orderWakeHub_ != nullptr && pe.pipeline) {
        orderWakeHub_->registerPipeline(pe.pipeline.get());
    }
    pipelines_.emplace(pid, std::move(pe));
    bindings_[streamId] = StreamBinding{pid, hubSpec.sourceId};

    info.pipelineId = pid;
    info.reusedExisting = false;
    return info;
}

void EncodePipelinePool::detachStream(uint32_t streamId) {
    auto bit = bindings_.find(streamId);
    if (bit == bindings_.end()) return;
    const uint32_t pid = bit->second.pipelineId;
    const std::string sourceId = bit->second.sourceId;
    bindings_.erase(bit);

    if (auto pit = pipelines_.find(pid); pit != pipelines_.end()) {
        pit->second.subscriberBps.erase(streamId);
        if (pit->second.fanout) pit->second.fanout->removeSubscriber(streamId);
        if (!pit->second.fanout || pit->second.fanout->empty()) {
            if (orderWakeHub_ != nullptr && pit->second.pipeline) {
                orderWakeHub_->unregisterPipeline(pit->second.pipeline.get());
            }
            if (pit->second.pipeline) pit->second.pipeline->stop();
            pipelines_.erase(pit);
        }
    }

    if (auto hit = hubs_.find(sourceId); hit != hubs_.end()) {
        if (hit->second.refCount > 0U) --hit->second.refCount;
        if (hit->second.refCount == 0U) {
            if (hit->second.hub) hit->second.hub->stop();
            hubs_.erase(hit);
        }
    }
}

PipelineReconfigureResult
EncodePipelinePool::reconfigureStream(uint32_t streamId, const EncodeProfileKey& nextKey,
                                      const VideoParams& nextVideo, uint64_t nextBps,
                                      uint32_t maxFrameBytes, HdrMode nextHdrMode,
                                      std::string& errorDetail) {
    const auto bit = bindings_.find(streamId);
    if (bit == bindings_.end()) return PipelineReconfigureResult::UnsupportedOrFailed;
    auto pit = pipelines_.find(bit->second.pipelineId);
    if (pit == pipelines_.end() || !pit->second.pipeline || pit->second.subscriberBps.size() != 1U) {
        return PipelineReconfigureResult::UnsupportedOrFailed;
    }
    EncodePipelineStart nextSpec;
    nextSpec.pipelineId = pit->second.pipelineId;
    nextSpec.profile = nextKey;
    nextSpec.video = nextVideo;
    nextSpec.initialBps =
        pit->second.softwareEncoder ? std::min<uint64_t>(nextBps, SW_FALLBACK_MAX_BPS) : nextBps;
    nextSpec.maxFrameBytes = maxFrameBytes;
    nextSpec.adapterIndex = pit->second.adapterIndex;
    nextSpec.allowSoftwareFallback = pit->second.softwareEncoder;
    nextSpec.hdrMode = nextHdrMode;

    const PipelineReconfigureResult res = pit->second.pipeline->reconfigure(nextSpec, errorDetail);
    if (res == PipelineReconfigureResult::Applied) {
        pit->second.key = nextKey;
        pit->second.subscriberBps[streamId] = nextBps;
    }
    return res;
}

uint64_t EncodePipelinePool::virtualFramesDeliveredForSource(
    const std::string& sourceId) const noexcept {
    const auto it = hubs_.find(sourceId);
    if (it == hubs_.end() || !it->second.hub) return 0ULL;
    return it->second.hub->virtualFramesDelivered();
}

void EncodePipelinePool::updateStreamBitrate(uint32_t streamId, uint64_t targetBps) {
    const auto bit = bindings_.find(streamId);
    if (bit == bindings_.end()) return;
    auto pit = pipelines_.find(bit->second.pipelineId);
    if (pit == pipelines_.end() || !pit->second.pipeline) return;
    pit->second.subscriberBps[streamId] = targetBps;
    uint64_t maxBps = 0U;
    for (const auto& [sid, bps] : pit->second.subscriberBps) { maxBps = std::max(maxBps, bps); }
    if (pit->second.softwareEncoder) maxBps = std::min<uint64_t>(maxBps, SW_FALLBACK_MAX_BPS);
    if (maxBps > 0U) pit->second.pipeline->setTargetBitrate(maxBps);
}

void EncodePipelinePool::requestKeyframe(uint32_t streamId) noexcept {
    const auto bit = bindings_.find(streamId);
    if (bit == bindings_.end()) return;
    if (auto pit = pipelines_.find(bit->second.pipelineId);
        pit != pipelines_.end() && pit->second.pipeline) {
        pit->second.pipeline->requestKeyframe();
    }
}

bool EncodePipelinePool::shouldSplitStream(uint32_t streamId,
                                           const SharedSplitMetrics& metrics) const noexcept {
    const auto bit = bindings_.find(streamId);
    if (bit == bindings_.end()) return false;
    const auto pit = pipelines_.find(bit->second.pipelineId);
    if (pit == pipelines_.end() || pit->second.subscriberBps.size() < 2U) return false;
    return EncodeBudgetManager::shouldSplitSharedSubscriber(metrics);
}

std::vector<ActivePipelineSummary> EncodePipelinePool::activePipelineSummaries() const {
    std::vector<ActivePipelineSummary> out;
    out.reserve(pipelines_.size());
    for (const auto& [pid, entry] : pipelines_) {
        ActivePipelineSummary s;
        s.pipelineId = pid;
        s.key = entry.key;
        s.adapterIndex = entry.adapterIndex;
        s.softwareEncoder = entry.softwareEncoder;
        s.subscriberCount = static_cast<uint32_t>(entry.subscriberBps.size());
        out.push_back(s);
    }
    return out;
}

void EncodePipelinePool::shutdownAll() noexcept {
    for (auto& [pid, entry] : pipelines_) {
        if (orderWakeHub_ != nullptr && entry.pipeline) {
            orderWakeHub_->unregisterPipeline(entry.pipeline.get());
        }
        if (entry.pipeline) entry.pipeline->stop();
    }
    pipelines_.clear();
    for (auto& [sid, entry] : hubs_) {
        if (entry.hub) entry.hub->stop();
    }
    hubs_.clear();
    bindings_.clear();
}

} // namespace satellite::screen
