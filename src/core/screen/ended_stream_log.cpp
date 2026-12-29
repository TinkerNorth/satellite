// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/ended_stream_log.h"

#include <algorithm>

namespace satellite::screen {

namespace {
constexpr uint64_t ENDED_FOR_US = 600'000'000ULL;
} // namespace

void EndedStreamLog::record(DeviceRef device, uint32_t streamId, EndReason reason, EndedWhat what,
                            std::optional<AppRef> currentApp, uint32_t currentEpoch) {
    if (device != 0U) { clearForDevice(device); }
    EndedEntry e;
    e.device = device;
    e.streamId = streamId;
    e.reason = reason;
    e.what = what;
    e.app = currentApp;
    e.epoch = 0U; // stamped on next stampEpoch()
    e.lapsesAtUs = 0ULL;
    endedEntries_.insert(endedEntries_.begin(), e);
    if (endedEntries_.size() > MAX_ENDED_RECORDS) { endedEntries_.resize(MAX_ENDED_RECORDS); }

    EndedStreamRecord pub;
    pub.streamId = streamId;
    pub.ownerDevice = device;
    pub.reason = reason;
    pub.what = what;
    pub.app = currentApp;
    pub.epoch = currentEpoch;
    if (ended_.size() >= MAX_ENDED_RECORDS) { ended_.erase(ended_.begin()); }
    ended_.push_back(pub);
}

bool EndedStreamLog::clearForDevice(DeviceRef device) {
    if (device == 0U) { return false; }
    const size_t before = endedEntries_.size();
    std::erase_if(endedEntries_, [device](const EndedEntry& e) { return e.device == device; });
    return endedEntries_.size() != before;
}

void EndedStreamLog::stampEpoch(uint32_t epoch) noexcept {
    for (EndedEntry& e : endedEntries_) {
        if (e.device != 0U && e.epoch == 0U) { e.epoch = epoch; }
    }
    for (EndedStreamRecord& r : ended_) {
        if (r.epoch == 0U) { r.epoch = epoch; }
    }
}

bool EndedStreamLog::expire(uint64_t nowUs) {
    for (EndedEntry& e : endedEntries_) {
        if (e.device != 0U && e.lapsesAtUs == 0ULL) { e.lapsesAtUs = nowUs + ENDED_FOR_US; }
    }
    const size_t before = endedEntries_.size();
    std::erase_if(endedEntries_, [nowUs](const EndedEntry& e) {
        return e.lapsesAtUs > 0ULL && nowUs >= e.lapsesAtUs;
    });
    return endedEntries_.size() != before;
}

std::optional<uint64_t> EndedStreamLog::nextDueUs() const noexcept {
    std::optional<uint64_t> due;
    for (const EndedEntry& e : endedEntries_) {
        if (e.device != 0U) {
            due = due ? std::min(*due, e.lapsesAtUs) : e.lapsesAtUs;
        }
    }
    return due;
}

std::optional<ScreenView::Ended> EndedStreamLog::latestFor(DeviceRef caller) const noexcept {
    if (caller == 0U) { return std::nullopt; }
    for (const EndedEntry& e : endedEntries_) {
        if (e.device == caller) { return ScreenView::Ended{e.reason, e.what, e.app, e.epoch}; }
    }
    return std::nullopt;
}

bool EndedStreamLog::namesApp(AppRef app) const noexcept {
    return std::any_of(endedEntries_.begin(), endedEntries_.end(),
                       [app](const EndedEntry& e) { return e.device != 0U && e.app == app; });
}

} // namespace satellite::screen
