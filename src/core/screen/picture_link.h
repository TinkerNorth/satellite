// SPDX-License-Identifier: LGPL-3.0-or-later

// What passes between a picture pipeline's thread and the send thread: orders one
// way, encoded frames the other. One thread on each side; no lock, and nothing is
// allocated after the constructor.
#pragma once

#include "core/screen/picture_port.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace satellite::screen {

// A single-producer single-consumer ring of whole frames whose consumer lets go of
// a frame only KEPT frames later: a repair is computed from the bytes of a frame
// that was already sent.
class PictureRing {
  public:
    static constexpr size_t KEPT = 4;
    static constexpr size_t CELLS = 8;

    struct Cell {
        std::unique_ptr<uint8_t[]> bytes;
        uint32_t size = 0;
        uint32_t frame = 0;
        uint32_t refFrame = 0;
        uint32_t captureWaitUs = 0;
        uint32_t encodeUs = 0;
        bool hdr10 = false;
        bool chroma444 = false;
        bool changed = false; // it shows what no frame before it did
        std::chrono::steady_clock::time_point capturedAt;

        std::span<const uint8_t> annexB() const noexcept { return {bytes.get(), size}; }
    };

    explicit PictureRing(uint32_t maxFrameBytes);

    uint32_t maxFrameBytes() const noexcept { return maxFrameBytes_; }

    // Producer: a cell to fill, or null while the consumer holds them all.
    Cell* claim() noexcept;
    void publish() noexcept;

    // Consumer.
    bool any() const noexcept;
    bool hasPending() const noexcept { return any(); }
    bool hasFreeSlot() const noexcept;
    const Cell* next() const noexcept; // the oldest one not taken yet
    void take() noexcept;              // it stays readable for KEPT more
    const Cell* kept(uint32_t frame) const noexcept;

  private:
    static_assert(KEPT < CELLS && (CELLS & (CELLS - 1)) == 0);
    Cell& at(uint64_t position) noexcept { return cells_[static_cast<size_t>(position % CELLS)]; }
    const Cell& at(uint64_t position) const noexcept {
        return cells_[static_cast<size_t>(position % CELLS)];
    }

#if defined(__APPLE__) && defined(__aarch64__)
    static constexpr size_t PICTURE_RING_LINE_BYTES = 128;
#else
    static constexpr size_t PICTURE_RING_LINE_BYTES = 64;
#endif

    struct PaddedAtomicU64 {
        std::atomic<uint64_t> value{0};
        std::array<uint8_t, PICTURE_RING_LINE_BYTES - sizeof(std::atomic<uint64_t>)> pad{};
    };

    std::array<Cell, CELLS> cells_;
    uint32_t maxFrameBytes_;
    PaddedAtomicU64 published_{};
    PaddedAtomicU64 released_{};
    uint64_t taken_ = 0; // the consumer's own
};

// One order at a time, in one of five states. Whoever moves it out of a ready one has
// it: the pipeline to take it, the sender to rewrite or withdraw it.
class PictureOrders {
  public:
    // Sender. Replaces an order nobody took. False while one is out.
    bool offer(const PictureOrder& order) noexcept;
    // Sender. False when the pipeline has it; its answer will come.
    bool withdraw() noexcept;
    // Sender: the order that was taken is answered.
    void settle() noexcept { state_.store(State::Empty, std::memory_order_release); }
    bool out() const noexcept { return state_.load(std::memory_order_acquire) == State::Taken; }

    // Pipeline.
    std::optional<PictureOrder> take(bool fresh) noexcept;

  private:
    enum class State : uint8_t { Empty, Writing, ReadyForNext, ReadyAtOnce, Taken };

    // Out of either ready state into `to`; false when it was in neither.
    bool leaveReady(State to) noexcept;

    std::atomic<State> state_{State::Empty};
    PictureOrder order_;
};

// The sink a pipeline is started with.
class PictureLink final : public IPictureSink {
  public:
    using Clock = std::chrono::steady_clock;
    // Wakes the send thread: an atomic and a semaphore, nothing that waits.
    struct Wake {
        void (*wake)(void* target) noexcept = nullptr;
        void* target = nullptr;
    };

    PictureLink(uint32_t maxFrameBytes, IPicturePort& port, const Wake& sender)
        : ring_(maxFrameBytes), port_(port), sender_(sender) {}

    // The pipeline's side.
    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override;
    void onPicture(const EncodedPicture& picture) noexcept override;
    void onCannot() noexcept override;
    void onLeftOut() noexcept override;
    void onBlocked(bool blocked) noexcept override;
    void onFailed(PictureStage stage, int64_t code) noexcept override;

    // The send thread's side.
    enum class Answer : uint8_t {
        None,
        Picture,  // ring().next()
        Cannot,   // the encoder cannot predict from that frame
        TooLarge, // larger than the order allowed; dropped
        Empty,    // the encoder gave no bytes, and no reason
        LeftOut,  // the encoder says it left this one out; the next one is as good
    };
    Answer answer() noexcept;
    bool answered() const noexcept { return answer_.load(std::memory_order_acquire) != 0; }
    void offer(const PictureOrder& order) noexcept;
    // False when the pipeline has the order: its answer will come.
    bool withdraw() noexcept;
    // Nothing it makes can be sent, so nothing more is ordered.
    void giveUp() noexcept;
    PictureRing& ring() noexcept { return ring_; }
    bool blocked() const noexcept { return blocked_.load(std::memory_order_acquire); }

    // The watcher's side.
    struct Failure {
        PictureStage stage = PictureStage::Capture;
        int64_t code = 0;
        bool unusable = false; // it runs, and giveUp was called
    };
    std::optional<Failure> failure() const noexcept;
    // How long the pipeline has owed an answer: since it took an order, which it does
    // to encode, or since a keyframe was asked for that could be sent, which it need
    // not wait for the screen to make: the encoder's if it answered, with what cannot be
    // sent, and the capture's until then. Nothing while neither is so or the screen is
    // blocked.
    struct Owed {
        Clock::duration waited{};
        PictureStage stage = PictureStage::Capture;
    };
    std::optional<Owed> owed(Clock::time_point now) const noexcept;

  private:
    void give(Answer answer) noexcept;

    PictureRing ring_;
    PictureOrders orders_;
    IPicturePort& port_;
    Wake sender_;
    std::atomic<uint8_t> answer_{0};
    std::atomic<bool> blocked_{false};
    std::atomic<int64_t> keyframeAskedAt_{0};  // steady clock ticks; 0: none is asked for
    std::atomic<bool> keyframeRefused_{false}; // it was answered, with one that cannot be sent
    std::atomic<int64_t> takenAt_{0};          // of the order the pipeline holds; 0: none
    std::atomic<uint8_t> failedStage_{0};      // PictureStage + 1; 0: it has not
    std::atomic<int64_t> failedCode_{0};
    std::atomic<bool> gaveUp_{false};
    uint32_t orderMaxBytes_ = 0; // the pipeline's own, of the order it holds
    bool unshown_ = false;       // the pipeline's own too: a new picture no frame shows yet
    PictureOrder offered_;       // the sender's own copy of what stands
    bool standing_ = false;
};

} // namespace satellite::screen
