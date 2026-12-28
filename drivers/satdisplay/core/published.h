// SPDX-License-Identifier: MIT
#pragma once

#include "core/lease_book.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <span>

namespace satdisplay {

class Published {
  public:
    void publish(const DisplaySpec& spec);
    void unpublish(std::uint32_t connector);

    std::optional<DisplaySpec> find(std::span<const std::uint8_t> edid) const;
    std::optional<DisplaySpec> at(std::uint32_t connector) const;

  private:
    struct Slot {
        std::atomic<bool> published{false};
        mutable std::atomic<std::uint32_t> readers{0};
        DisplaySpec spec;
    };

    void waitForReaders(const Slot& slot) const;

    std::array<Slot, MAX_DISPLAYS> slots_{};
};

} // namespace satdisplay
