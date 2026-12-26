// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace satellite::screen {

// The media lane's replay rule: the highest packet number accepted and the
// 16,384 below it. A number below the window, or already accepted in it, is
// refused. `fresh` asks and `accept` marks, so a caller can verify the tag in
// between; a forged datagram never moves the window.
class ReplayWindow {
  public:
    static constexpr uint64_t WINDOW = 16384;

    bool fresh(uint64_t number) const noexcept {
        if (!any_ || number > highest_) return true;
        if (highest_ - number > WINDOW) return false;
        return (words_[wordOf(number)] & bitOf(number)) == 0;
    }

    void accept(uint64_t number) noexcept {
        if (!any_ || number > highest_) {
            advanceTo(number);
        } else if (highest_ - number > WINDOW) {
            return;
        }
        words_[wordOf(number)] |= bitOf(number);
    }

    bool any() const noexcept { return any_; }
    uint64_t highest() const noexcept { return highest_; }

  private:
    static constexpr uint64_t WORD_BITS = 64;
    // The highest number and the window below it touch at most this many words,
    // so a word that is entered holds nothing the window still covers.
    static constexpr size_t WORDS = WINDOW / WORD_BITS + 1;

    static size_t wordOf(uint64_t number) noexcept {
        return static_cast<size_t>((number / WORD_BITS) % WORDS);
    }
    static uint64_t bitOf(uint64_t number) noexcept { return uint64_t{1} << (number % WORD_BITS); }

    void advanceTo(uint64_t number) noexcept {
        const uint64_t from = any_ ? highest_ / WORD_BITS : 0;
        const uint64_t entered = std::min<uint64_t>(number / WORD_BITS - from, WORDS);
        for (uint64_t i = 0; i < entered; i++) {
            words_[static_cast<size_t>((number / WORD_BITS - i) % WORDS)] = 0;
        }
        highest_ = number;
        any_ = true;
    }

    std::array<uint64_t, WORDS> words_{};
    uint64_t highest_ = 0;
    bool any_ = false;
};

} // namespace satellite::screen
