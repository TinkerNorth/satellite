// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_lanes.h"

#include "core/tracked_mutex.h"
#include "net/hot_thread_priority.h"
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
            ScreenSender::Shared{socket_, table_, castLane_, *inbound_, counters_, senderWake_,
                                 senderPass_, stopping_, parityKernel_, changed_});
        sender->run();
    };
    const auto runReceiver = [this] {
        const ScopedThreadRole role(ThreadRole::ScreenReceive);
        const HotThreadPriority priority;
        const auto receiver = std::make_unique<ScreenReceiver>(
            ScreenReceiver::Shared{socket_, table_, castLane_, *inbound_, counters_, senderWake_,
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
    castLane_.store(nullptr, std::memory_order_seq_cst);
    for (Owned& owned : owned_) owned = {};
    castOwned_ = {};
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
    owned->picture->userCapBps.store(userCapBps, std::memory_order_relaxed);
    owned->picture->pacingMode.store(static_cast<uint8_t>(pacingMode), std::memory_order_relaxed);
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

// ---- Cast WebRTC lane ------------------------------------------------------------

CastLane* ScreenLanes::openCast(const CastLaneSetup& setup) {
    dropCast();
    castOwned_.lane = std::make_shared<CastLane>(setup);
    castLane_.store(castOwned_.lane.get(), std::memory_order_seq_cst);
    senderWake_.notify();
    return castOwned_.lane.get();
}

void ScreenLanes::installCastSrtp(std::unique_ptr<net::SrtpSession> sealer,
                                  std::unique_ptr<net::SrtpSession> opener) {
    if (!castOwned_.lane) return;
    std::shared_ptr<net::SrtpSession> newSealer(std::move(sealer));
    std::shared_ptr<net::SrtpSession> newOpener(std::move(opener));
    castOwned_.lane->srtpSealer.store(newSealer.get(), std::memory_order_seq_cst);
    castOwned_.lane->srtcpOpener.store(newOpener.get(), std::memory_order_seq_cst);
    retire(std::exchange(castOwned_.sealer, std::move(newSealer)));
    retire(std::exchange(castOwned_.opener, std::move(newOpener)));
    senderWake_.notify();
}

PictureLink* ScreenLanes::setCastPicture(IPicturePort& port, const SendLimits& limits) {
    if (!castOwned_.lane) return nullptr;
    auto next = std::make_shared<LanePicture>(limits.maxFrameBytes, port, senderWake(), limits,
                                              nextSerial_++);
    castOwned_.lane->picture.store(next.get(), std::memory_order_seq_cst);
    retire(std::exchange(castOwned_.picture, std::move(next)));
    senderWake_.notify();
    return &castOwned_.picture->link;
}

void ScreenLanes::clearCastPicture() {
    if (!castOwned_.lane || !castOwned_.picture) return;
    castOwned_.lane->picture.store(nullptr, std::memory_order_seq_cst);
    retire(std::exchange(castOwned_.picture, nullptr));
    senderWake_.notify();
}

void ScreenLanes::setCastSound(bool on) noexcept {
    if (!castOwned_.lane) return;
    castOwned_.lane->soundOn.store(on, std::memory_order_seq_cst);
    senderWake_.notify();
}

void ScreenLanes::updateCastMetrics(uint32_t decodeUs, uint32_t bufferUs, uint32_t fpsMilli,
                                    uint64_t framesDropped) noexcept {
    if (!castOwned_.lane) return;
    CastMetricsAtomics& m = castOwned_.lane->metrics;
    m.decodeUs.store(decodeUs, std::memory_order_relaxed);
    m.bufferUs.store(bufferUs, std::memory_order_relaxed);
    m.fpsMilli.store(fpsMilli, std::memory_order_relaxed);
    m.framesDropped.store(framesDropped, std::memory_order_relaxed);
    m.generation.fetch_add(1, std::memory_order_release);
    senderWake_.notify();
}

void ScreenLanes::dropCast() {
    if (!castOwned_.lane) return;
    castLane_.store(nullptr, std::memory_order_seq_cst);
    retire(std::make_shared<OwnedCast>(std::exchange(castOwned_, {})));
    senderWake_.notify();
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
    if (castOwned_.lane) {
        const MediaAddress to = castOwned_.lane->nominated.load(std::memory_order_acquire);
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
