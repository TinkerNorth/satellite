// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_lanes.h"

#include "core/tracked_mutex.h"
#include "core/sys/hot_thread_priority.h"
#include "net/screen_receiver.h"
#include "net/screen_sender.h"

#include <utility>

namespace satellite::screen {

ScreenLanes::ScreenLanes(IMediaSocket& socket, GfMultiplyAdd parityKernel,
                         PictureLink::Wake changed)
    : socket_(socket), parityKernel_(parityKernel), changed_(changed),
      inbound_(std::make_unique<LaneInboundRing>()) {}

ScreenLanes::~ScreenLanes() {
    stop();
    clear();
}

PictureLink::Wake ScreenLanes::senderWake() noexcept {
    return {[](void* target) noexcept { static_cast<TimedWake*>(target)->notify(); }, &senderWake_};
}

bool ScreenLanes::start(uint16_t port, std::string& error) {
    if (running()) return true;
    if (!socket_.open(port, error)) return false;
    stopping_.store(false, std::memory_order_seq_cst);
    const auto runSender = [this] {
        const ScopedThreadRole role(ThreadRole::ScreenSend);
        const HotThreadPriority priority;
        const auto sender = std::make_unique<ScreenSender>(
            ScreenSender::Shared{socket_, table_, castTable_, *inbound_, counters_, senderWake_,
                                 senderPass_, stopping_, parityKernel_, changed_});
        sender->run();
    };
    const auto runReceiver = [this] {
        const ScopedThreadRole role(ThreadRole::ScreenReceive);
        const HotThreadPriority priority;
        const auto receiver = std::make_unique<ScreenReceiver>(
            ScreenReceiver::Shared{socket_, table_, castTable_, *inbound_, counters_, senderWake_,
                                   receiverPass_, changed_});
        receiver->run();
    };
    sender_ = std::thread(runSender);
    receiver_ = std::thread(runReceiver);
    return true;
}

void ScreenLanes::stop() {
    if (!running()) return;
    stopping_.store(true, std::memory_order_seq_cst);
    senderWake_.notify();
    sender_.join();
    socket_.stopReceiving();
    receiver_.join();
    socket_.close();
}

void ScreenLanes::clear() {
    for (auto& slot : table_) slot.store(nullptr, std::memory_order_seq_cst);
    for (auto& slot : castTable_) slot.store(nullptr, std::memory_order_seq_cst);
    for (Owned& owned : owned_) owned = {};
    for (OwnedCast& owned : castOwned_) owned = {};
    retired_.clear();
}

ScreenLanes::Owned* ScreenLanes::ownedOf(uint32_t streamId) noexcept {
    for (Owned& owned : owned_) {
        if (owned.lane && owned.lane->streamId == streamId) return &owned;
    }
    return nullptr;
}

ScreenLane* ScreenLanes::find(uint32_t streamId) const noexcept {
    for (const Owned& owned : owned_) {
        if (owned.lane && owned.lane->streamId == streamId) return owned.lane.get();
    }
    return nullptr;
}

ScreenLane* ScreenLanes::open(const LaneSetup& setup) {
    for (size_t i = 0; i < MAX_LANES; i++) {
        if (owned_[i].lane) continue;
        owned_[i].lane = std::make_shared<ScreenLane>(setup);
        table_[i].store(owned_[i].lane.get(), std::memory_order_seq_cst);
        senderWake_.notify();
        return owned_[i].lane.get();
    }
    return nullptr;
}

void ScreenLanes::end(uint32_t streamId, EndReason reason) noexcept {
    const Owned* owned = ownedOf(streamId);
    if (owned == nullptr) return;
    uint8_t none = 0;
    owned->lane->endReason.compare_exchange_strong(none, static_cast<uint8_t>(reason),
                                                   std::memory_order_seq_cst);
    senderWake_.notify();
}

void ScreenLanes::setSound(uint32_t streamId, bool on) noexcept {
    const Owned* owned = ownedOf(streamId);
    if (owned == nullptr) return;
    owned->lane->soundOn.store(on, std::memory_order_seq_cst);
    senderWake_.notify();
}

PictureLink* ScreenLanes::setPicture(uint32_t streamId, IPicturePort& port,
                                     const SendLimits& limits) {
    Owned* owned = ownedOf(streamId);
    if (owned == nullptr) return nullptr;
    auto next = std::make_shared<LanePicture>(limits.maxFrameBytes, port, senderWake(), limits,
                                              nextSerial_++);
    owned->lane->picture.store(next.get(), std::memory_order_seq_cst);
    retire(std::exchange(owned->picture, std::move(next)));
    senderWake_.notify();
    return &owned->picture->link;
}

bool ScreenLanes::setPictureRateTuning(uint32_t streamId, uint64_t userCapBps,
                                       PacingMode pacingMode) noexcept {
    Owned* owned = ownedOf(streamId);
    if (owned == nullptr || !owned->picture) return false;
    owned->picture->rateTuningPacked.store(LanePicture::packRateTuning(userCapBps, pacingMode),
                                           std::memory_order_release);
    owned->picture->tuningGen.fetch_add(1U, std::memory_order_release);
    senderWake_.notify();
    return true;
}

void ScreenLanes::clearPicture(uint32_t streamId) {
    Owned* owned = ownedOf(streamId);
    if (owned == nullptr || !owned->picture) return;
    owned->lane->picture.store(nullptr, std::memory_order_seq_cst);
    retire(std::exchange(owned->picture, nullptr));
    senderWake_.notify();
}

// ---- Cast WebRTC lanes (up to MAX_CAST_LANES) -----------------------------------

ScreenLanes::OwnedCast* ScreenLanes::ownedCastOf(uint64_t id) noexcept {
    for (OwnedCast& owned : castOwned_) {
        if (owned.lane && owned.lane->id == id) return &owned;
    }
    return nullptr;
}

ScreenLanes::OwnedCast* ScreenLanes::firstOwnedCast() noexcept {
    for (OwnedCast& owned : castOwned_) {
        if (owned.lane) return &owned;
    }
    return nullptr;
}

CastLane* ScreenLanes::findCast(uint64_t id) const noexcept {
    for (const OwnedCast& owned : castOwned_) {
        if (owned.lane && owned.lane->id == id) return owned.lane.get();
    }
    return nullptr;
}

CastLane* ScreenLanes::cast() const noexcept {
    for (const OwnedCast& owned : castOwned_) {
        if (owned.lane) return owned.lane.get();
    }
    return nullptr;
}

size_t ScreenLanes::liveCastCount() const noexcept {
    size_t count = 0;
    for (const OwnedCast& owned : castOwned_) count += owned.lane ? 1U : 0U;
    return count;
}

CastLane* ScreenLanes::openCast(const CastLaneSetup& setup) {
    dropCast(setup.id);
    for (size_t i = 0; i < MAX_CAST_LANES; i++) {
        if (castOwned_[i].lane) continue;
        castOwned_[i].lane = std::make_shared<CastLane>(setup);
        castTable_[i].store(castOwned_[i].lane.get(), std::memory_order_seq_cst);
        senderWake_.notify();
        return castOwned_[i].lane.get();
    }
    return nullptr;
}

void ScreenLanes::installCastSrtp(uint64_t id, std::unique_ptr<net::SrtpSession> sealer,
                                  std::unique_ptr<net::SrtpSession> opener) {
    OwnedCast* owned = ownedCastOf(id);
    if (owned == nullptr) return;
    std::shared_ptr<net::SrtpSession> newSealer(std::move(sealer));
    std::shared_ptr<net::SrtpSession> newOpener(std::move(opener));
    owned->lane->srtpSealer.store(newSealer.get(), std::memory_order_seq_cst);
    owned->lane->srtcpOpener.store(newOpener.get(), std::memory_order_seq_cst);
    retire(std::exchange(owned->sealer, std::move(newSealer)));
    retire(std::exchange(owned->opener, std::move(newOpener)));
    senderWake_.notify();
}

void ScreenLanes::installCastSrtp(std::unique_ptr<net::SrtpSession> sealer,
                                  std::unique_ptr<net::SrtpSession> opener) {
    if (OwnedCast* owned = firstOwnedCast()) {
        installCastSrtp(owned->lane->id, std::move(sealer), std::move(opener));
    }
}

bool ScreenLanes::installCastSrtpKeys(uint64_t id, const SrtpKeyMaterial& keys) {
    net::SrtpProfile profile = net::SrtpProfile::Aes128Gcm;
    switch (keys.profile) {
    case SrtpProfile::Aes128Gcm:
        profile = net::SrtpProfile::Aes128Gcm;
        break;
    case SrtpProfile::Aes256Gcm:
        profile = net::SrtpProfile::Aes256Gcm;
        break;
    case SrtpProfile::Aes128CmSha1_80:
        profile = net::SrtpProfile::Aes128CmSha1_80;
        break;
    }
    auto sealer = net::SrtpSession::create(
        profile, std::span(keys.localOutbound.key).first(keys.localOutbound.keyLen),
        std::span(keys.localOutbound.salt).first(keys.localOutbound.saltLen),
        net::SrtpSession::Direction::Protect);
    auto opener = net::SrtpSession::create(
        profile, std::span(keys.remoteInbound.key).first(keys.remoteInbound.keyLen),
        std::span(keys.remoteInbound.salt).first(keys.remoteInbound.saltLen),
        net::SrtpSession::Direction::Unprotect);
    if (!sealer || !opener) { return false; }
    installCastSrtp(id, std::move(sealer), std::move(opener));
    return true;
}

PictureLink* ScreenLanes::setCastPicture(uint64_t id, IPicturePort& port,
                                         const SendLimits& limits) {
    OwnedCast* owned = ownedCastOf(id);
    if (owned == nullptr) return nullptr;
    auto next = std::make_shared<LanePicture>(limits.maxFrameBytes, port, senderWake(), limits,
                                              nextSerial_++);
    owned->lane->picture.store(next.get(), std::memory_order_seq_cst);
    retire(std::exchange(owned->picture, std::move(next)));
    senderWake_.notify();
    return &owned->picture->link;
}

PictureLink* ScreenLanes::setCastPicture(IPicturePort& port, const SendLimits& limits) {
    OwnedCast* owned = firstOwnedCast();
    return owned != nullptr ? setCastPicture(owned->lane->id, port, limits) : nullptr;
}

void ScreenLanes::clearCastPicture(uint64_t id) {
    OwnedCast* owned = ownedCastOf(id);
    if (owned == nullptr || !owned->picture) return;
    owned->lane->picture.store(nullptr, std::memory_order_seq_cst);
    retire(std::exchange(owned->picture, nullptr));
    senderWake_.notify();
}

void ScreenLanes::clearCastPicture() {
    if (OwnedCast* owned = firstOwnedCast()) clearCastPicture(owned->lane->id);
}

void ScreenLanes::setCastSound(uint64_t id, bool on) noexcept {
    OwnedCast* owned = ownedCastOf(id);
    if (owned == nullptr) return;
    owned->lane->soundOn.store(on, std::memory_order_seq_cst);
    senderWake_.notify();
}

void ScreenLanes::setCastSound(bool on) noexcept {
    if (OwnedCast* owned = firstOwnedCast()) setCastSound(owned->lane->id, on);
}

void ScreenLanes::setCastRateTuning(uint64_t id, uint64_t userCapBps,
                                    PacingMode pacingMode) noexcept {
    OwnedCast* owned = ownedCastOf(id);
    if (owned == nullptr) return;
    owned->lane->rateTuningPacked.store(LanePicture::packRateTuning(userCapBps, pacingMode),
                                        std::memory_order_release);
    owned->lane->tuningGen.fetch_add(1U, std::memory_order_release);
    senderWake_.notify();
}

void ScreenLanes::setCastRateTuning(uint64_t userCapBps, PacingMode pacingMode) noexcept {
    if (OwnedCast* owned = firstOwnedCast()) {
        setCastRateTuning(owned->lane->id, userCapBps, pacingMode);
    }
}

void ScreenLanes::updateCastMetrics(uint64_t id, uint32_t decodeUs, uint32_t bufferUs,
                                    uint32_t fpsMilli, uint64_t framesDropped) noexcept {
    OwnedCast* owned = ownedCastOf(id);
    if (owned == nullptr) return;
    CastMetricsAtomics& m = owned->lane->metrics;
    m.decodeUs.store(decodeUs, std::memory_order_relaxed);
    m.bufferUs.store(bufferUs, std::memory_order_relaxed);
    m.fpsMilli.store(fpsMilli, std::memory_order_relaxed);
    m.framesDropped.store(framesDropped, std::memory_order_relaxed);
    m.generation.fetch_add(1, std::memory_order_release);
    senderWake_.notify();
}

void ScreenLanes::updateCastMetrics(uint32_t decodeUs, uint32_t bufferUs, uint32_t fpsMilli,
                                    uint64_t framesDropped) noexcept {
    if (OwnedCast* owned = firstOwnedCast()) {
        updateCastMetrics(owned->lane->id, decodeUs, bufferUs, fpsMilli, framesDropped);
    }
}

void ScreenLanes::dropCast(uint64_t id) {
    for (size_t i = 0; i < MAX_CAST_LANES; i++) {
        if (!castOwned_[i].lane || castOwned_[i].lane->id != id) continue;
        castTable_[i].store(nullptr, std::memory_order_seq_cst);
        retire(std::make_shared<OwnedCast>(std::exchange(castOwned_[i], {})));
        senderWake_.notify();
        return;
    }
}

void ScreenLanes::dropCast() {
    bool dropped = false;
    for (size_t i = 0; i < MAX_CAST_LANES; i++) {
        if (!castOwned_[i].lane) continue;
        castTable_[i].store(nullptr, std::memory_order_seq_cst);
        retire(std::make_shared<OwnedCast>(std::exchange(castOwned_[i], {})));
        dropped = true;
    }
    if (dropped) senderWake_.notify();
}

void ScreenLanes::retire(std::shared_ptr<void> what) {
    if (what) retired_.push_back({std::move(what), senderPass_.now(), receiverPass_.now()});
}

std::vector<ScreenLanes::Closed> ScreenLanes::closed() const {
    std::vector<Closed> out;
    for (const Owned& owned : owned_) {
        if (!owned.lane) continue;
        const uint8_t reason = owned.lane->status.closed.load(std::memory_order_acquire);
        if (reason != 0) out.push_back({owned.lane->streamId, static_cast<EndReason>(reason)});
    }
    return out;
}

std::vector<MediaAddress> ScreenLanes::destinations() const {
    std::vector<MediaAddress> out;
    for (const Owned& owned : owned_) {
        if (!owned.lane) continue;
        const MediaAddress to = owned.lane->status.sendsTo.load(std::memory_order_acquire);
        if (to.port != 0) out.push_back(to);
    }
    for (const OwnedCast& owned : castOwned_) {
        if (!owned.lane) continue;
        const MediaAddress to = owned.lane->nominated.load(std::memory_order_acquire);
        if (to.port != 0) out.push_back(to);
    }
    return out;
}

void ScreenLanes::forget(uint32_t streamId) {
    for (size_t i = 0; i < MAX_LANES; i++) {
        if (!owned_[i].lane || owned_[i].lane->streamId != streamId) continue;
        table_[i].store(nullptr, std::memory_order_seq_cst);
        // One object for both: the stream's memory is what names the picture's.
        retire(std::make_shared<Owned>(std::exchange(owned_[i], {})));
    }
}

void ScreenLanes::reclaim() {
    std::erase_if(retired_, [this](const Retired& r) {
        return senderPass_.isPast(r.senderPass) && receiverPass_.isPast(r.receiverPass);
    });
}

size_t ScreenLanes::liveCount() const noexcept {
    size_t live = 0;
    for (const Owned& owned : owned_) live += owned.lane ? 1 : 0;
    return live;
}

void ScreenLanes::forEach(const std::function<void(const ScreenLane&)>& look) const {
    for (const Owned& owned : owned_) {
        if (owned.lane) look(*owned.lane);
    }
}

} // namespace satellite::screen
