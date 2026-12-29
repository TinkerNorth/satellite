// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/external_media_bridge.h"

#include <mutex>

namespace satellite::screen {

void ExternalMediaBridge::requestKeyframe(IPicturePort& orderPort) noexcept {
    pictureSink_.requestKeyframe();
    orderPort.orderChanged();
}

void ExternalMediaBridge::requestRepair(uint32_t refFrame, IPicturePort& orderPort) noexcept {
    pictureSink_.requestRepair(refFrame);
    orderPort.orderChanged();
}

void ExternalMediaBridge::setTargetBitrateBps(uint64_t bps, IPicturePort& orderPort) noexcept {
    pictureSink_.setTargetBitrateBps(bps);
    orderPort.orderChanged();
}

DomainEffects ExternalMediaBridge::startLocked(const ExternalMediaRequest& req,
                                               IExternalMediaSink* sink,
                                               const std::string& physDisplayId, uint64_t nowUs,
                                               ScreenDomain& domain) {
    ++gen_;
    media_ = ActiveExternalMedia{req, sink};
    DomainEffects effects =
        domain.cmdUnregisterExternalPeer(GAMESTREAM_ATTACHMENT_ID, EndReason::Restarted).effects;
    const DomainCreateStreamOutcome reg = domain.cmdRegisterExternalPeer(
        GAMESTREAM_ATTACHMENT_ID, "gamestream", "Moonlight / GameStream", physDisplayId, req.video,
        req.audioChannels > 0U, req.audioChannels, nowUs);
    effects.insert(effects.end(), reg.effects.begin(), reg.effects.end());
    return effects;
}

bool ExternalMediaBridge::updateLocked(const ExternalMediaRequest& req,
                                       bool& outNeedsImmediateKeyframe) {
    if (!media_) { return false; }
    const ExternalMediaRequest& prev = media_->req;
    outNeedsImmediateKeyframe = (prev.video == req.video && prev.hdrMode == req.hdrMode &&
                                 prev.displayStrategy == req.displayStrategy &&
                                 prev.matchClientMode == req.matchClientMode &&
                                 prev.refreshMultiplier == req.refreshMultiplier);
    media_->req = req;
    return true;
}

DomainEffects ExternalMediaBridge::stopLocked(ScreenDomain& domain) {
    ++gen_;
    media_.reset();
    return domain.cmdUnregisterExternalPeer(GAMESTREAM_ATTACHMENT_ID, EndReason::Stopped).effects;
}

bool ExternalMediaBridge::tryActivatePictureLocked(uint64_t externalGen, bool inPlaceReconfigure,
                                                   uint64_t bitrateBps, uint32_t fps,
                                                   uint32_t maxFrameBytes) {
    if (!media_ || gen_ != externalGen || media_->sink == nullptr) { return false; }
    if (inPlaceReconfigure) {
        pictureSink_.reconfigure(bitrateBps, fps, maxFrameBytes);
    } else {
        pictureSink_.reset(media_->sink, bitrateBps, fps, maxFrameBytes);
        pictureActive_ = true;
        pictureGen_ = externalGen;
    }
    return true;
}

void ExternalMediaBridge::onPictureDetachedLocked() noexcept {
    pictureActive_ = false;
    pictureGen_ = 0U;
}

bool ExternalMediaBridge::tryActivateAudioLocked(uint64_t externalGen, uint8_t channels) {
    if (!media_ || gen_ != externalGen || media_->sink == nullptr) { return false; }
    soundSink_.reset(media_->sink, channels);
    soundActive_ = true;
    soundGen_ = externalGen;
    return true;
}

void ExternalMediaBridge::onAudioDetachedLocked() noexcept {
    soundActive_ = false;
    soundGen_ = 0U;
}

void ExternalMediaBridge::detachSinksOffLock() noexcept {
    pictureSink_.detachSink();
    soundSink_.detachSink();
}

void ExternalMediaBridge::waitUntilDetached(TrackedMutex& mutex,
                                            std::chrono::milliseconds timeout) {
    std::unique_lock<TrackedMutex> lock(mutex);
    stopCv_.wait_for(lock, timeout, [this] { return !pictureActive_ && !soundActive_; });
}

} // namespace satellite::screen
