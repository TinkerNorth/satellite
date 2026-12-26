// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>

namespace satellite::screen {

// What a reducer asks its owner to do, in order. The capacity is the most one
// event can ask for, so a list is returned by value and never allocates.
template <typename Effect, size_t CAPACITY> class EffectList {
  public:
    void add(const Effect& effect) noexcept {
        if (count_ < CAPACITY) items_[count_++] = effect;
    }

    const Effect* begin() const noexcept { return items_.data(); }
    const Effect* end() const noexcept { return items_.data() + count_; }
    size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    const Effect& operator[](size_t i) const noexcept { return items_[i]; }

  private:
    std::array<Effect, CAPACITY> items_{};
    size_t count_ = 0;
};

} // namespace satellite::screen
