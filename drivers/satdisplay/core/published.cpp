// SPDX-License-Identifier: MIT
#include "core/published.h"

#include <algorithm>
#include <thread>

namespace satdisplay {

void Published::waitForReaders(const Slot& slot) const {
    while (slot.readers.load() != 0) { std::this_thread::yield(); }
}

void Published::publish(const DisplaySpec& spec) {
    Slot& slot = slots_[spec.connectorIndex];
    slot.published.store(false);
    waitForReaders(slot);
    slot.spec = spec;
    slot.published.store(true);
}

void Published::unpublish(const std::uint32_t connector) {
    Slot& slot = slots_[connector];
    slot.published.store(false);
    waitForReaders(slot);
}

std::optional<DisplaySpec> Published::find(const std::span<const std::uint8_t> edid) const {
    for (const Slot& slot : slots_) {
        slot.readers.fetch_add(1);
        std::optional<DisplaySpec> found;
        if (slot.published.load() && edid.size() == slot.spec.edid.size() &&
            std::equal(edid.begin(), edid.end(), slot.spec.edid.begin())) {
            found = slot.spec;
        }
        slot.readers.fetch_sub(1);
        if (found) { return found; }
    }
    return std::nullopt;
}

std::optional<DisplaySpec> Published::at(const std::uint32_t connector) const {
    if (connector >= MAX_DISPLAYS) { return std::nullopt; }
    const Slot& slot = slots_[connector];
    slot.readers.fetch_add(1);
    std::optional<DisplaySpec> found;
    if (slot.published.load()) { found = slot.spec; }
    slot.readers.fetch_sub(1);
    return found;
}

} // namespace satdisplay
