// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__APPLE__)
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_virtual_display_pool.h"

#include <algorithm>

namespace satellite::screen {

MacVirtualDisplayPool::MacVirtualDisplayPool(uint32_t maxDisplays)
    : maxDisplays_(std::clamp(maxDisplays, 1U, 4U)) {}

MacVirtualDisplayPool::~MacVirtualDisplayPool() {
    std::map<VirtualDisplayHandle, Slot> toStop;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        toStop.swap(slots_);
    }
    for (auto& [h, slot] : toStop) {
        if (slot.port) slot.port->stopVirtualDisplay();
    }
}

VirtualDisplayDriverInfo MacVirtualDisplayPool::probeDriver() { return probePort_.probeDriver(); }

VirtualDisplayHandle MacVirtualDisplayPool::acquire(const VirtualDisplayAcquireSpec& spec,
                                                    VirtualDisplayHandleInfo& outInfo,
                                                    std::string& errorDetail) {
    outInfo = {};
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (slots_.size() >= maxDisplays_) {
            errorDetail = "macOS virtual display pool limit reached";
            return INVALID_VIRTUAL_DISPLAY_HANDLE;
        }
    }

    auto port = std::make_shared<MacVirtualDisplayPort>();
    VirtualDisplayStartSpec startSpec;
    startSpec.strategy = DisplayStrategy::VirtualCapture;
    startSpec.mode = spec.mode;
    startSpec.clientIdentitySlot = spec.clientIdentitySlot;
    startSpec.cursorSeparate = spec.cursorSeparate;
    const VirtualDisplayState st = port->startVirtualDisplay(startSpec, errorDetail);
    if (!st.active) return INVALID_VIRTUAL_DISPLAY_HANDLE;

    VirtualDisplayHandleInfo hinfo;
    hinfo.driverId = st.driverId;
    hinfo.displayId = st.displayId;
    hinfo.stableDisplayId = spec.stableDisplayId;
    hinfo.width = st.width;
    hinfo.height = st.height;
    hinfo.refreshHz = st.refreshHz;
    hinfo.hdr10 = st.hdr10;
    hinfo.active = true;

    const std::lock_guard<TrackedMutex> lock(mtx_);
    const VirtualDisplayHandle h = nextHandle_++;
    hinfo.handle = h;
    outInfo = hinfo;
    slots_.emplace(h, Slot{std::move(port), hinfo});
    return h;
}

bool MacVirtualDisplayPool::updateMode(VirtualDisplayHandle handle,
                                       const VirtualDisplayAcquireSpec& spec,
                                       VirtualDisplayHandleInfo& outInfo,
                                       std::string& errorDetail) {
    std::shared_ptr<MacVirtualDisplayPort> port;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        const auto it = slots_.find(handle);
        if (it == slots_.end() || !it->second.port) {
            errorDetail = "macOS virtual display handle not found";
            return false;
        }
        port = it->second.port;
    }
    // Never hold mac.vdisplay.pool across blocking CoreGraphics applySettings: calls.
    VirtualDisplayStartSpec startSpec;
    startSpec.strategy = DisplayStrategy::VirtualCapture;
    startSpec.mode = spec.mode;
    startSpec.clientIdentitySlot = spec.clientIdentitySlot;
    startSpec.cursorSeparate = spec.cursorSeparate;
    if (!port->updateVirtualDisplayMode(startSpec, errorDetail)) return false;
    const VirtualDisplayState st = port->currentState();
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const auto it = slots_.find(handle);
    if (it == slots_.end()) return false;
    it->second.info.width = st.width;
    it->second.info.height = st.height;
    it->second.info.refreshHz = st.refreshHz;
    it->second.info.hdr10 = st.hdr10;
    outInfo = it->second.info;
    return true;
}

void MacVirtualDisplayPool::release(VirtualDisplayHandle handle) {
    std::shared_ptr<MacVirtualDisplayPort> port;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        const auto it = slots_.find(handle);
        if (it == slots_.end()) return;
        port = std::move(it->second.port);
        slots_.erase(it);
    }
    if (port) port->stopVirtualDisplay();
}

std::optional<VirtualDisplayHandleInfo>
MacVirtualDisplayPool::info(VirtualDisplayHandle handle) const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const auto it = slots_.find(handle);
    if (it == slots_.end()) return std::nullopt;
    return it->second.info;
}

std::vector<VirtualDisplayHandleInfo> MacVirtualDisplayPool::activeDisplays() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    std::vector<VirtualDisplayHandleInfo> out;
    out.reserve(slots_.size());
    for (const auto& [h, slot] : slots_) out.push_back(slot.info);
    return out;
}

uint32_t MacVirtualDisplayPool::cgDisplayIdFor(VirtualDisplayHandle handle) const noexcept {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const auto it = slots_.find(handle);
    if (it == slots_.end() || !it->second.port) return 0U;
    return it->second.port->activeDisplayId();
}

} // namespace satellite::screen
#endif
